/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayTestFixture.h"
#include <atomic>

#include <folly/coro/Baton.h>
#include <moxygen/openmoq/extensions/TopTracksExtension.h>

namespace openmoq::moqx::test {

// Test: Verify allowed namespace prefix is set correctly
TEST_P(MoQRelayTest, AllowedNamespacePrefix) {
  // This just verifies the relay can be constructed with a namespace prefix
  // More detailed testing requires full session setup
  auto relay2 = std::make_shared<MoqxRelay>(MoqxRelay::Config{
      .cache =
          {
              .maxCachedTracks = openmoq::moqx::kDefaultMaxCachedTracks,
              .maxCachedGroupsPerTrack = openmoq::moqx::kDefaultMaxCachedGroupsPerTrack,
          },
  });
  relay2->setAllowedNamespacePrefix(kTestNamespace);
  EXPECT_NE(relay2, nullptr);
}

// Test: Publish a track through the relay
TEST_P(MoQRelayTest, PublishSuccess) {
  auto publisherSession = createMockSession();

  // Publish the namespace
  doPublishNamespace(publisherSession, kTestNamespace);

  // Publish the track
  doPublish(publisherSession, kTestTrackName);

  // Cleanup: remove the session from relay to avoid mock leak warning
  exec_->drive();
  removeSession(publisherSession);
}

// Test: PUBLISH with an empty namespace is rejected pre-draft-18.
TEST_P(MoQRelayTest, PublishEmptyNamespaceRejectedPreV18) {
  relay_->setAllowedNamespacePrefix(TrackNamespace{{}});
  auto session = createMockSession();
  // Default session negotiates kVersionDraft16 (< 18)

  PublishRequest pub;
  pub.fullTrackName = FullTrackName{TrackNamespace{{}}, "track1"};
  withSessionContext(session, [&]() {
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    if (res.hasValue()) {
      // MT mode: the cross-exec filter acks synchronously; rejection surfaces
      // in the reply task instead.
      auto reply = folly::coro::blockingWait(std::move(res->reply), exec_.get());
      ASSERT_FALSE(reply.hasValue()) << "Empty namespace should be rejected for pre-v18 sessions";
      EXPECT_EQ(reply.error().errorCode, PublishErrorCode::INTERNAL_ERROR);
    } else {
      EXPECT_EQ(res.error().errorCode, PublishErrorCode::INTERNAL_ERROR);
    }
  });

  removeSession(session);
}

// Test: PUBLISH with an empty namespace is accepted on draft-18+.
TEST_P(MoQRelayTest, PublishEmptyNamespaceAllowedV18) {
  relay_->setAllowedNamespacePrefix(TrackNamespace{{}});
  auto session = createMockSession();
  ON_CALL(*session, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft18));

  PublishRequest pub;
  pub.fullTrackName = FullTrackName{TrackNamespace{{}}, "track1"};
  withSessionContext(session, [&]() {
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    ASSERT_TRUE(res.hasValue()) << "Empty namespace should be allowed for v18+ sessions";
    // MT mode: the cross-exec filter acks synchronously above; the real
    // result resolves in the reply task.
    auto reply = folly::coro::blockingWait(std::move(res->reply), exec_.get());
    EXPECT_TRUE(reply.hasValue()) << "Empty namespace should be allowed for v18+ sessions";
  });

  exec_->drive();
  removeSession(session);
}

// Namespace tree tests (Prune*, MixedContent*, ActiveChildCount, PublishKeepsNode)
// are in NamespaceTreeTest.cpp.
// MoQForwarder unit tests (draining, tombstoning, hard errors, etc.)
// are covered by moxygen's MoQForwarderTest.

// ============================================================
// Extensions Tests
// ============================================================

// Test: Extensions from publish are forwarded to subscribers via
// subscribeNamespace
TEST_P(MoQRelayTest, PublishExtensionsForwardedToSubscribers) {
  auto publisherSession = createMockSession();
  auto subscriber = createMockSession();

  // Subscribe to namespace first
  auto mockConsumer = createMockConsumer();
  Extensions receivedExtensions;
  std::atomic<bool> published{false};
  EXPECT_CALL(*subscriber, publish(testing::_, testing::_))
      .WillOnce([&mockConsumer,
                 &receivedExtensions,
                 &published](const PublishRequest& pubReq, auto /*subHandle*/) {
        receivedExtensions = pubReq.extensions;
        published.store(true);
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            mockConsumer,
            []() -> folly::coro::Task<folly::Expected<PublishOk, PublishError>> {
              co_return PublishOk{
                  RequestID(1),
                  true,
                  0,
                  GroupOrder::OldestFirst,
                  LocationFilter::nextObject()
              };
            }()
        });
      });

  doSubscribeNamespace(subscriber, kTestNamespace);

  // Publish with extensions (both known and unknown)
  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.extensions.insertMutableExtension(Extension{kDeliveryTimeoutExtensionType, 5000});
  pub.extensions.insertMutableExtension(Extension{0xBEEF'0000, 42});

  withSessionContext(publisherSession, [&]() {
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    EXPECT_TRUE(res.hasValue());
    if (res.hasValue()) {
      getOrCreateMockState(publisherSession)->publishConsumers.push_back(res->consumer);
      awaitPublishReply(std::move(res->reply));
    }
  });

  // Wait until the relay has actually forwarded the publish to the subscriber
  // (the mock sets `published`), rather than reading receivedExtensions after a
  // fixed drive — under parallel load the forwarding may not have completed yet.
  ASSERT_TRUE(driveUntil([&] { return published.load(); }))
      << "publish was not forwarded to the subscriber";

  // Verify extensions were forwarded
  EXPECT_EQ(receivedExtensions.getIntExtension(kDeliveryTimeoutExtensionType), 5000);
  EXPECT_EQ(receivedExtensions.getIntExtension(0xBEEF'0000), 42);

  removeSession(publisherSession);
  removeSession(subscriber);
  driveIfMultiThread(); // flush relay cleanup so it drops session refs before mocks are destroyed
}

// ============================================================
// Dynamic Groups Extension Tests
// ============================================================

// Test: Extensions from publish are forwarded to late-joining subscribers
TEST_P(MoQRelayTest, PublishExtensionsForwardedToLateJoiners) {
  auto publisherSession = createMockSession();
  auto subscriber1 = createMockSession();
  auto subscriber2 = createMockSession();

  // Subscriber 1 subscribes first
  auto mockConsumer1 = createMockConsumer();
  EXPECT_CALL(*subscriber1, publish(testing::_, testing::_))
      .WillOnce([&mockConsumer1](const auto&, auto) {
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            mockConsumer1,
            []() -> folly::coro::Task<folly::Expected<PublishOk, PublishError>> {
              co_return PublishOk{
                  RequestID(1),
                  true,
                  0,
                  GroupOrder::OldestFirst,
                  LocationFilter::nextObject()
              };
            }()
        });
      });

  doSubscribeNamespace(subscriber1, kTestNamespace);

  // Publish with extensions
  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.extensions.insertMutableExtension(Extension{kDeliveryTimeoutExtensionType, 3000});
  pub.extensions.insertMutableExtension(Extension{0xCAFE'0000, 99});

  withSessionContext(publisherSession, [&]() {
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    EXPECT_TRUE(res.hasValue());
    if (res.hasValue()) {
      getOrCreateMockState(publisherSession)->publishConsumers.push_back(res->consumer);
      co_withExecutor(static_cast<folly::DrivableExecutor*>(exec_.get()), std::move(res->reply))
          .start();
    }
  });
  exec_->drive();

  // Late-joining subscriber 2 should also get extensions
  Extensions receivedExtensions;
  std::atomic<bool> published2{false};
  auto mockConsumer2 = createMockConsumer();
  EXPECT_CALL(*subscriber2, publish(testing::_, testing::_))
      .WillOnce(
          [&mockConsumer2, &receivedExtensions, &published2](const PublishRequest& pubReq, auto) {
            receivedExtensions = pubReq.extensions;
            published2.store(true);
            return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
                mockConsumer2,
                []() -> folly::coro::Task<folly::Expected<PublishOk, PublishError>> {
                  co_return PublishOk{
                      RequestID(2),
                      true,
                      0,
                      GroupOrder::OldestFirst,
                      LocationFilter::nextObject()
                  };
                }()
            });
          }
      );

  doSubscribeNamespace(subscriber2, kTestNamespace);
  exec_->drive();

  // Wait until the relay forwards the publish to the late joiner before reading
  // the extensions (async under parallel load).
  ASSERT_TRUE(driveUntil([&] { return published2.load(); }))
      << "publish was not forwarded to the late-joining subscriber";

  // Verify late-joiner received extensions
  EXPECT_EQ(receivedExtensions.getIntExtension(kDeliveryTimeoutExtensionType), 3000);
  EXPECT_EQ(receivedExtensions.getIntExtension(0xCAFE'0000), 99);

  removeSession(publisherSession);
  removeSession(subscriber1);
  removeSession(subscriber2);
  driveIfMultiThread(); // flush relay cleanup so it drops session refs before mocks are destroyed
  driveIfMultiThread(); // flush relay cleanup so it drops session refs before mocks are destroyed
}

// Regression test: publisher reconnect after disconnect with active subscriber
// crashes with SIGSEGV at MoqxRelay.cpp:463.
//
// Scenario (relay chain with downstream subscriber that has an open subgroup):
//   1. Publisher session A publishes a track and opens a subgroup.
//   2. Subscriber session B subscribes; the open subgroup is forwarded to B,
//      so B has a live subgroup entry in the forwarder.
//   3. Session A's connection breaks: publishDone fires, onPublishDone() resets
//      handle to null.  The forwarder does NOT remove B because B still has an
//      open subgroup (drainSubscriber marks B as receivedPublishDone_ instead).
//      The subscriptions_ entry therefore survives with handle == nullptr.
//   4. Session A reconnects and re-publishes the same track.  The multipublisher
//      check finds the surviving entry and calls it->second.handle->unsubscribe()
//      — null-pointer dereference, SIGSEGV.
TEST_P(MoQRelayTest, PublisherReconnectWithOpenSubgroupNoSegfault) {
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();

  doPublishNamespace(publisherSession, kTestNamespace);

  // Step 1: publisher session A publishes the track.
  // Don't add consumer to state — we control cleanup manually.
  auto consumer = doPublish(publisherSession, kTestTrackName, /*addToState=*/false);
  ASSERT_NE(consumer, nullptr);

  // Step 2: subscriber session B subscribes.  Wire its mock consumer to return
  // a live SubgroupConsumer so the forwarder stores an open subgroup for B.
  auto mockSubgroupConsumer = createMockSubgroupConsumer();
  auto mockConsumer = createMockConsumer();
  ON_CALL(*mockConsumer, beginSubgroup(_, _, _, _))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(
          std::static_pointer_cast<SubgroupConsumer>(mockSubgroupConsumer)
      )));
  auto subHandle = subscribeToTrack(subscriberSession, kTestTrackName, mockConsumer);
  ASSERT_NE(subHandle, nullptr);

  // Open a subgroup through the publisher consumer so that B gets a live entry
  // in its subgroups map inside the forwarder.
  withSessionContext(publisherSession, [&]() {
    auto sgRes = consumer->beginSubgroup(
        /*groupID=*/0,
        /*subgroupID=*/0,
        /*priority=*/0,
        moxygen::BeginSubgroupOptions{}
    );
    ASSERT_TRUE(sgRes.hasValue()) << "beginSubgroup should succeed";
    // Simulate QUIC resetting the open stream on connection drop.
    (*sgRes)->reset(moxygen::ResetStreamErrorCode::INTERNAL_ERROR);
  });

  // Step 3: session A's connection drops WITHOUT closing the subgroup.
  // publishDone → onPublishDone (handle = null) + forwarder drainSubscriber.
  // Because B has an open subgroup, B stays in the forwarder
  // (receivedPublishDone_ = true) — subscriptions_ entry survives with
  // handle == nullptr.
  withSessionContext(publisherSession, [&]() {
    consumer->publishDone(
        {RequestID(0), PublishDoneStatusCode::SESSION_CLOSED, 0, "upstream disconnect"}
    );
  });

  // Step 4: session A reconnects and re-publishes the same track.
  // Before the fix this crashes (null handle->unsubscribe()).
  auto reconnectedSession = createMockSession();
  doPublishNamespace(reconnectedSession, kTestNamespace);
  auto consumer2 = doPublish(reconnectedSession, kTestTrackName);
  EXPECT_NE(consumer2, nullptr) << "re-publish after reconnect should succeed";

  exec_->drive();
  removeSession(publisherSession);
  removeSession(subscriberSession);
  removeSession(reconnectedSession);
}

// PUBLISH_DONE arrives before the last objects of an open subgroup (#903). MoQSession
// drops its TrackConsumer right after delivering publishDone. The remaining objects
// must still reach the subscriber, and the stream must end with a FIN.
TEST_P(MoQRelayTest, PublishDoneBeforeSubgroupTailDeliversTail) {
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  // addToState=false: the test holds the only session-side ref, as MoQSession does.
  auto consumer = doPublish(publisherSession, kTestTrackName, /*addToState=*/false);
  ASSERT_NE(consumer, nullptr);

  auto mockSg = createMockSubgroupConsumer();
  auto mockConsumer = createMockConsumer();
  EXPECT_CALL(*mockConsumer, beginSubgroup(0, 0, _, _))
      .WillOnce(Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(mockSg))
      ));
  std::atomic<bool> gotPublishDone{false};
  EXPECT_CALL(*mockConsumer, publishDone(_)).WillOnce([&](const PublishDone&) {
    gotPublishDone.store(true);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  std::atomic<int> objects{0};
  EXPECT_CALL(*mockSg, object(_, _, _, _))
      .Times(2)
      .WillRepeatedly([&](uint64_t, Payload, Extensions, bool) {
        objects.fetch_add(1);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      });
  std::atomic<bool> gotFin{false};
  EXPECT_CALL(*mockSg, endOfSubgroup()).WillOnce([&]() {
    gotFin.store(true);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  EXPECT_CALL(*mockSg, reset(_)).Times(0);

  auto subHandle = subscribeToTrack(subscriberSession, kTestTrackName, mockConsumer);
  ASSERT_NE(subHandle, nullptr);

  std::shared_ptr<SubgroupConsumer> sg;
  withSessionContext(publisherSession, [&]() {
    auto sgRes = consumer->beginSubgroup(0, 0, 0, moxygen::BeginSubgroupOptions{});
    ASSERT_TRUE(sgRes.hasValue());
    sg = *sgRes;
  });
  driveIfMultiThread();
  ASSERT_TRUE(sg->object(0, folly::IOBuf::copyBuffer("head")).hasValue());
  ASSERT_TRUE(driveUntil([&] { return objects.load() == 1; }));

  withSessionContext(publisherSession, [&]() {
    consumer->publishDone({RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 1, "track ended"});
  });
  consumer.reset();
  ASSERT_TRUE(driveUntil([&] { return gotPublishDone.load(); }));

  // The tail of the subgroup arrives after PUBLISH_DONE.
  EXPECT_TRUE(sg->object(1, folly::IOBuf::copyBuffer("tail")).hasValue());
  EXPECT_TRUE(sg->endOfSubgroup().hasValue());
  EXPECT_TRUE(driveUntil([&] { return gotFin.load(); }));
  EXPECT_EQ(objects.load(), 2);

  sg.reset();
  removeSession(publisherSession);
  removeSession(subscriberSession);
  driveIfMultiThread();
}

namespace {
// Counts the REQUEST_UPDATEs that tell a publisher to stop forwarding.
void expectNeverToldToStopForwarding(
    const std::shared_ptr<NiceMock<MockSubscriptionHandle>>& handle,
    std::atomic<int>& stops
) {
  ON_CALL(*handle, requestUpdateCalled(_)).WillByDefault([&stops](const RequestUpdate& update) {
    if (update.forward.has_value() && !*update.forward) {
      stops.fetch_add(1);
    }
  });
}
} // namespace

// A replaced publisher's forwarder can empty long after its replacement registered, here because
// a subscriber still has a subgroup open on it. That onEmpty is not about the replacement.
TEST_P(MoQRelayTest, LateOnEmptyFromAReplacedForwarderLeavesTheReplacementForwarding) {
  auto oldSession = createMockSession();
  auto newSession = createMockSession();
  auto oldSubscriber = createMockSession();
  auto newSubscriber = createMockSession();
  doPublishNamespace(oldSession, kTestNamespace);
  auto oldConsumer = doPublishWithHandle(oldSession, kTestTrackName, makePublishHandle());
  ASSERT_NE(oldConsumer, nullptr);

  auto mockSg = createMockSubgroupConsumer();
  auto oldDownstream = createMockConsumer();
  ON_CALL(*oldDownstream, beginSubgroup(_, _, _, _))
      .WillByDefault(Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(mockSg))
      ));
  ASSERT_NE(subscribeToTrack(oldSubscriber, kTestTrackName, oldDownstream), nullptr);
  std::shared_ptr<SubgroupConsumer> sg;
  withSessionContext(oldSession, [&]() {
    auto sgRes = oldConsumer->beginSubgroup(0, 0, 0, moxygen::BeginSubgroupOptions{});
    ASSERT_TRUE(sgRes.hasValue());
    sg = *sgRes;
  });
  driveIfMultiThread();

  std::atomic<int> stops{0};
  auto newHandle = makePublishHandle();
  expectNeverToldToStopForwarding(newHandle, stops);
  ASSERT_NE(doPublishWithHandle(newSession, kTestTrackName, newHandle), nullptr);
  ASSERT_NE(
      subscribeToTrack(newSubscriber, kTestTrackName, createMockConsumer(), RequestID(1)),
      nullptr
  );

  // The old subgroup ends, so the old forwarder loses its last subscriber now.
  EXPECT_TRUE(sg->endOfSubgroup().hasValue());
  sg.reset();
  for (int i = 0; i < 20; ++i) {
    exec_->drive();
    driveIfMultiThread();
  }
  EXPECT_EQ(stops.load(), 0);

  removeSession(oldSession);
  removeSession(newSession);
  removeSession(oldSubscriber);
  removeSession(newSubscriber);
  driveIfMultiThread();
}

// Draining a replaced forwarder can drop its forwarding count to zero while others remain, which
// is not about the replacement either.
TEST_P(MoQRelayTest, ForwardChangeFromADrainedForwarderLeavesTheReplacementForwarding) {
  auto oldSession = createMockSession();
  auto newSession = createMockSession();
  auto forwardingSubscriber = createMockSession();
  doPublishNamespace(oldSession, kTestNamespace);
  ASSERT_NE(doPublishWithHandle(oldSession, kTestTrackName, makePublishHandle()), nullptr);
  std::vector<std::shared_ptr<MockMoQSession>> paused;
  for (uint64_t i = 0; i < 4; ++i) {
    auto session = paused.emplace_back(createMockSession());
    SubscribeRequest sub;
    sub.fullTrackName = kTestTrackName;
    sub.requestID = RequestID(i + 1);
    sub.filter = LocationFilter::nextObject();
    sub.forward = false;
    auto consumer = createMockConsumer();
    withSessionContext(session, [&]() {
      auto res = folly::coro::blockingWait(
          publisherInterface()->subscribe(std::move(sub), consumer),
          exec_.get()
      );
      ASSERT_TRUE(res.hasValue());
      getOrCreateMockState(session)->subscribeHandles.push_back(*res);
    });
  }
  // Last in, so that it is drained while the paused ones remain.
  ASSERT_NE(subscribeToTrack(forwardingSubscriber, kTestTrackName, createMockConsumer()), nullptr);
  driveIfMultiThread();

  std::atomic<int> stops{0};
  auto newHandle = makePublishHandle();
  expectNeverToldToStopForwarding(newHandle, stops);
  ASSERT_NE(doPublishWithHandle(newSession, kTestTrackName, newHandle), nullptr);
  for (int i = 0; i < 20; ++i) {
    exec_->drive();
    driveIfMultiThread();
  }
  EXPECT_EQ(stops.load(), 0);

  removeSession(oldSession);
  removeSession(newSession);
  removeSession(forwardingSubscriber);
  for (auto& session : paused) {
    removeSession(session);
  }
  driveIfMultiThread();
}

// Events from a forwarder that is not the one registered for the name are not sent upstream.
TEST_P(MoQRelayTest, UpstreamUpdatesFromAReplacedForwarderAreDropped) {
  auto publisherSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);
  auto handle = makePublishHandle();
  ASSERT_NE(doPublishWithHandle(publisherSession, kTestTrackName, handle), nullptr);
  driveIfMultiThread();

  std::atomic<int> updates{0};
  ON_CALL(*handle, requestUpdateCalled(_)).WillByDefault([&](const RequestUpdate&) {
    updates.fetch_add(1);
  });
  MoQForwarder stale(kTestTrackName);
  verifyOnRelayExec([&] {
    MoQForwarder::Callback& callback = *relay_;
    callback.forwardChanged(&stale, false, MoQForwarder::LargestPromise());
    callback.newGroupRequested(&stale, 7);
  });
  for (int i = 0; i < 20; ++i) {
    exec_->drive();
    driveIfMultiThread();
  }
  EXPECT_EQ(updates.load(), 0);

  removeSession(publisherSession);
  driveIfMultiThread();
}

// The forwarder's onEmpty waits for an open subgroup, so the publisher is paused when its last
// subscriber leaves, not when the subgroup ends.
TEST_P(MoQRelayTest, LastSubscriberLeavingWithAnOpenSubgroupPausesThePublisher) {
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);
  auto handle = makePublishHandle();
  // The relay pauses again from onEmpty when the subgroup closes, which can be in teardown.
  auto stops = std::make_shared<std::atomic<int>>(0);
  ON_CALL(*handle, requestUpdateCalled(_)).WillByDefault([stops](const RequestUpdate& update) {
    if (update.forward.has_value() && !*update.forward) {
      stops->fetch_add(1);
    }
  });
  auto publisher = doPublishWithHandle(publisherSession, kTestTrackName, handle);
  ASSERT_NE(publisher, nullptr);

  auto mockSg = createMockSubgroupConsumer();
  auto downstream = createMockConsumer();
  auto gotSubgroup = std::make_shared<std::atomic<bool>>(false);
  ON_CALL(*downstream, beginSubgroup(_, _, _, _))
      .WillByDefault([gotSubgroup,
                      mockSg](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        gotSubgroup->store(true);
        return folly::makeExpected<MoQPublishError>(
            std::static_pointer_cast<SubgroupConsumer>(mockSg)
        );
      });
  auto subHandle = subscribeToTrack(
      subscriberSession,
      kTestTrackName,
      downstream,
      RequestID(0),
      /*addToState=*/false
  );
  ASSERT_NE(subHandle, nullptr);

  std::shared_ptr<SubgroupConsumer> sg;
  withSessionContext(publisherSession, [&]() {
    auto sgRes = publisher->beginSubgroup(0, 0, 0, moxygen::BeginSubgroupOptions{});
    ASSERT_TRUE(sgRes.hasValue());
    sg = *sgRes;
  });
  ASSERT_TRUE(driveUntil([&] { return gotSubgroup->load(); }));

  subHandle->unsubscribe();
  EXPECT_TRUE(driveUntil([&] { return stops->load() > 0; }))
      << "the publisher kept forwarding with nobody subscribed";

  EXPECT_TRUE(sg->endOfSubgroup().hasValue());
  sg.reset();
  removeSession(subscriberSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// ============================================================
// Publish Replaces Subscribe Tests
// ============================================================

// Regression test: When a PUBLISH replaces a subscribe-path subscription, the
// old forwarder's subscribers must receive publishDone, and the new
// publish-path subscription must be fully functional (accepting data from the
// new publisher).
TEST_P(MoQRelayTest, PublishReplacesSubscribeDrainsOldAndServesNew) {
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();

  doPublishNamespace(publisherSession, kTestNamespace);

  // Set up upstream subscribe that succeeds
  SubscribeOk upstreamOk;
  upstreamOk.requestID = RequestID(1);
  upstreamOk.trackAlias = TrackAlias(1);
  upstreamOk.expires = std::chrono::milliseconds(0);
  upstreamOk.groupOrder = GroupOrder::OldestFirst;

  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce([upstreamOk](const auto& /*req*/, auto /*consumer*/) {
        auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(upstreamOk);
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(handle)
        );
      });

  // Subscribe to the track (creates subscribe-path subscription)
  auto oldConsumer = createMockConsumer();
  std::atomic<bool> publishDoneReceived{false};
  EXPECT_CALL(*oldConsumer, publishDone(_)).WillOnce([&publishDoneReceived](const PublishDone&) {
    publishDoneReceived.store(true);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  auto handle = subscribeToTrack(
      subscriberSession,
      kTestTrackName,
      oldConsumer,
      RequestID(1),
      /*addToState=*/false
  );
  ASSERT_NE(handle, nullptr);

  // PUBLISH arrives for the same track — replaces subscribe-path subscription
  auto publishConsumer = doPublish(publisherSession, kTestTrackName);
  ASSERT_NE(publishConsumer, nullptr);

  // Old subscriber must have been drained. publishDone crosses executors to the
  // old subscribe-path consumer, so wait for it rather than asserting after a
  // fixed drive.
  EXPECT_TRUE(driveUntil([&] { return publishDoneReceived.load(); }))
      << "Old subscribe-path subscriber should receive publishDone";

  // New publish-path subscription should be functional: subscribe a new
  // downstream consumer and verify it receives data from the publisher
  auto newConsumer = createMockConsumer();
  auto sg = createMockSubgroupConsumer();
  EXPECT_CALL(*newConsumer, beginSubgroup(0, 0, _, _))
      .WillOnce([&sg](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(sg);
      });
  EXPECT_CALL(*sg, endOfSubgroup()).WillOnce(Return(folly::unit));

  subscribeToTrack(subscriberSession, kTestTrackName, newConsumer, RequestID(2));

  auto sgRes = publishConsumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sgRes.hasValue());
  EXPECT_TRUE(sgRes.value()->endOfSubgroup().hasValue());
  driveIfMultiThread(); // flush relayExec_ so beginSubgroup/endOfSubgroup reach subscribers

  removeSession(publisherSession);
  removeSession(subscriberSession);
  driveIfMultiThread(); // flush relay cleanup so it drops session refs before mocks are destroyed
}

// Regression test: publisher reconnects while a subscribe coroutine is
// suspended at co_await upstreamSession->subscribe().  The reconnect
// (doPublishNamespace for publisher 2) erases the subscribe-path subscriptions_
// entry (upstream == publisherSession1 == nodePtr->sourceSession), then
// publish() for the same FTN creates a new entry whose promise is already
// satisfied.  The subscribe parent guard then calls setException() on the
// already-satisfied promise → folly::PromiseAlreadySatisfied →
// ScopeGuardImplBase::terminate() → std::terminate (exit code 139).
//
// Without the fix: crashes.  With the fix: subscribe returns an error cleanly.
TEST_P(MoQRelayTest, PublishReconnectDuringSubscribeParentGuardCrash) {
  auto publisherSession1 = createMockSession();
  auto publisherSession2 = createMockSession();
  auto subscriberSession = createMockSession();

  // Publisher 1 announces the namespace so subscribe() will find it as the
  // upstream session and call publisherSession1->subscribe().
  PublishNamespace pn;
  pn.trackNamespace = kTestNamespace;
  relay_->doPublishNamespace(pn, participantOf(publisherSession1), nullptr);

  // Configure publisher 1's subscribe() mock to simulate publisher reconnect
  // inline (the relay calls this during co_await upstreamSession->subscribe()):
  //   1. Publisher 2 re-announces the namespace — doPublishNamespace erases the
  //      subscribe-path subscriptions_ entry because its upstream field equals
  //      publisherSession1 == nodePtr->sourceSession.
  //   2. Publisher 2 publishes the FTN — publish() emplaces a new subscriptions_
  //      entry and immediately calls rsub.promise.setValue(folly::unit).
  //   3. Returns an error, simulating the old session being cancelled.
  // After the mock returns, the subscribe error path fires the parent guard which
  // does subscriptions_.find(trackName), finds the new publish-path entry, and
  // calls it->second.promise.setException() on an already-satisfied promise →
  // PromiseAlreadySatisfied → terminate().
  std::shared_ptr<TrackConsumer> pub2Consumer;
  EXPECT_CALL(*publisherSession1, subscribe(_, _))
      .WillOnce(
          [this, publisherSession2, &pub2Consumer](SubscribeRequest, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            // Step 1: publisher 2 takes over the namespace.
            PublishNamespace pn2;
            pn2.trackNamespace = kTestNamespace;
            relay_->doPublishNamespace(pn2, participantOf(publisherSession2), nullptr);

            // Step 2: publisher 2 publishes the FTN, creating a new
            // subscriptions_ entry with the promise already satisfied.
            {
              folly::RequestContextScopeGuard ctx;
              folly::RequestContext::get()->setContextData(
                  sessionRequestToken(),
                  std::make_unique<MoQSession::MoQSessionRequestData>(publisherSession2)
              );
              attachParticipant(SessionParticipant::makeParticipant(
                  publisherSession2,
                  relay_->getRelayExec(),
                  peering_.get()
              ));
              PublishRequest pub;
              pub.fullTrackName = kTestTrackName;
              auto res =
                  subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
              EXPECT_TRUE(res.hasValue()) << "publish in mock unexpectedly failed";
              if (res.hasValue()) {
                pub2Consumer = res->consumer;
                co_await std::move(res->reply);
              }
            }

            // Step 3: return error — simulates the old upstream session being cancelled.
            co_return folly::makeUnexpected(SubscribeError{
                RequestID(0),
                SubscribeErrorCode::INTERNAL_ERROR,
                "upstream session cancelled"
            });
          }
      );

  withSessionContext(subscriberSession, [&]() {
    SubscribeRequest sub;
    sub.fullTrackName = kTestTrackName;
    sub.requestID = RequestID(1);
    sub.filter = LocationFilter::nextObject();
    auto result = folly::coro::blockingWait(
        publisherInterface()->subscribe(std::move(sub), createMockConsumer()),
        exec_.get()
    );
    // With the fix: subscribe returns an error without crashing.
    // Without the fix: std::terminate is called before this assertion runs.
    EXPECT_FALSE(result.hasValue()) << "subscribe should have failed (upstream cancelled)";
  });

  if (pub2Consumer) {
    pub2Consumer->publishDone(
        {RequestID(0), PublishDoneStatusCode::SESSION_CLOSED, 0, "test cleanup"}
    );
  }
  // Relay state mutations must run on the relay executor; doPublishNamespaceDone
  // touches the namespace tree, which publishDone also cleans up via relayEvb_.
  verifyOnRelayExec([&] {
    relay_->doPublishNamespaceDone(kTestNamespace, publisherSession2->sessionId());
  });
  // The publisher forwarder reaches the relay through relayExec_, so it drops its session
  // refs a hop after the calls above.
  driveIfMultiThread();
}

// Same reconnect scenario but the upstream subscribe returns OK instead of an
// error.  Without the fix, the crash moves from the parent guard to the success
// path: after g.dismiss(), subscriptions_.find() returns the new publish-path
// entry (promise already satisfied), and rsub.promise.setValue() throws
// PromiseAlreadySatisfied, which propagates as an unhandled coroutine exception.
// With the fix: subscribe returns SUBSCRIBE_ERROR "publisher reconnected".
TEST_P(MoQRelayTest, PublishReconnectDuringSubscribeSuccessPathCrash) {
  auto publisherSession1 = createMockSession();
  auto publisherSession2 = createMockSession();
  auto subscriberSession = createMockSession();

  PublishNamespace pn;
  pn.trackNamespace = kTestNamespace;
  relay_->doPublishNamespace(pn, participantOf(publisherSession1), nullptr);

  std::shared_ptr<TrackConsumer> pub2Consumer;
  EXPECT_CALL(*publisherSession1, subscribe(_, _))
      .WillOnce(
          [this,
           publisherSession2,
           &pub2Consumer](SubscribeRequest subReq, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            PublishNamespace pn2;
            pn2.trackNamespace = kTestNamespace;
            relay_->doPublishNamespace(pn2, participantOf(publisherSession2), nullptr);

            {
              folly::RequestContextScopeGuard ctx;
              folly::RequestContext::get()->setContextData(
                  sessionRequestToken(),
                  std::make_unique<MoQSession::MoQSessionRequestData>(publisherSession2)
              );
              attachParticipant(SessionParticipant::makeParticipant(
                  publisherSession2,
                  relay_->getRelayExec(),
                  peering_.get()
              ));
              PublishRequest pub;
              pub.fullTrackName = kTestTrackName;
              auto res =
                  subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
              EXPECT_TRUE(res.hasValue()) << "publish in mock unexpectedly failed";
              if (res.hasValue()) {
                pub2Consumer = res->consumer;
                co_await std::move(res->reply);
              }
            }

            // Return success — the crash moves to rsub.promise.setValue() in the
            // success path (after g.dismiss()), which finds the new publish-path
            // entry whose promise is already satisfied.
            SubscribeOk ok;
            ok.requestID = subReq.requestID;
            ok.trackAlias = TrackAlias(subReq.requestID.value);
            ok.expires = std::chrono::milliseconds(0);
            ok.groupOrder = GroupOrder::OldestFirst;
            co_return std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
          }
      );

  withSessionContext(subscriberSession, [&]() {
    SubscribeRequest sub;
    sub.fullTrackName = kTestTrackName;
    sub.requestID = RequestID(1);
    sub.filter = LocationFilter::nextObject();
    auto result = folly::coro::blockingWait(
        publisherInterface()->subscribe(std::move(sub), createMockConsumer()),
        exec_.get()
    );
    EXPECT_FALSE(result.hasValue()) << "subscribe should fail (publisher reconnected)";
    if (result.hasError()) {
      EXPECT_EQ(result.error().reasonPhrase, "publisher reconnected during subscribe");
    }
  });

  if (pub2Consumer) {
    pub2Consumer->publishDone(
        {RequestID(0), PublishDoneStatusCode::SESSION_CLOSED, 0, "test cleanup"}
    );
  }
  // Relay state mutations must run on the relay executor; doPublishNamespaceDone
  // touches the namespace tree, which publishDone also cleans up via relayEvb_.
  verifyOnRelayExec([&] {
    relay_->doPublishNamespaceDone(kTestNamespace, publisherSession2->sessionId());
  });
}

// The upstream SUBSCRIBE_OK's Largest reaches the cache, so a FETCH up to it is
// answered at once and fetches the uncached part upstream.
TEST_P(MoQRelayTest, SubscribeOkLargestReachesCache) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();
  auto fetchSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce(
          [](SubscribeRequest subReq,
             std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            SubscribeOk ok;
            ok.requestID = subReq.requestID;
            ok.trackAlias = TrackAlias(subReq.requestID.value);
            ok.expires = std::chrono::milliseconds(0);
            ok.groupOrder = GroupOrder::OldestFirst;
            ok.largest = AbsoluteLocation{5, 0};
            co_return std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
          }
      );
  auto handle =
      subscribeToTrack(subscriberSession, kTestTrackName, createMockConsumer(), RequestID(1));
  ASSERT_NE(handle, nullptr);

  std::atomic<bool> upstreamFetched{false};
  EXPECT_CALL(*publisherSession, fetch(_, _))
      .WillOnce([&upstreamFetched](Fetch, std::shared_ptr<FetchConsumer> consumer) {
        upstreamFetched.store(true);
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{2, 0}, {}}
        ));
      });
  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{6, 0});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue());
    EXPECT_EQ(res.value()->fetchOk().endLocation, (AbsoluteLocation{5, 1}));
  });
  EXPECT_TRUE(driveUntil([&] { return upstreamFetched.load(); }));

  handle->unsubscribe();
  removeSession(subscriberSession);
  removeSession(fetchSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// The relay frees its cache after the registry entries whose writebacks update it.
TEST_P(MoQRelayTest, RelayDestroyedWithACachedTrackStillRegistered) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisherSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);
  ASSERT_NE(doPublishWithHandle(publisherSession, kTestTrackName, makePublishHandle()), nullptr);
  driveIfMultiThread();
  // No removeSession: TearDown destroys the relay with the track still registered.
}

// A SUBSCRIBE_OK that arrives after a reconnect replaced its entry leaves the
// cache's Largest alone, so a FETCH waits for the new publisher's answer.
TEST_P(MoQRelayTest, ReplacedSubscribeOkLeavesCacheLargest) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisherSession1 = createMockSession();
  auto publisherSession2 = createMockSession();
  auto subscriberSession = createMockSession();
  auto fetchSession = createMockSession();

  PublishNamespace pn;
  pn.trackNamespace = kTestNamespace;
  relay_->doPublishNamespace(pn, participantOf(publisherSession1), nullptr);

  std::shared_ptr<TrackConsumer> pub2Consumer;
  EXPECT_CALL(*publisherSession1, subscribe(_, _))
      .WillOnce(
          [this,
           publisherSession2,
           &pub2Consumer](SubscribeRequest subReq, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            PublishNamespace pn2;
            pn2.trackNamespace = kTestNamespace;
            relay_->doPublishNamespace(pn2, participantOf(publisherSession2), nullptr);
            {
              folly::RequestContextScopeGuard ctx;
              folly::RequestContext::get()->setContextData(
                  sessionRequestToken(),
                  std::make_unique<MoQSession::MoQSessionRequestData>(publisherSession2)
              );
              attachParticipant(SessionParticipant::makeParticipant(
                  publisherSession2,
                  relay_->getRelayExec(),
                  peering_.get()
              ));
              PublishRequest pub;
              pub.fullTrackName = kTestTrackName;
              auto res =
                  subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
              EXPECT_TRUE(res.hasValue()) << "publish in mock unexpectedly failed";
              if (res.hasValue()) {
                pub2Consumer = res->consumer;
                co_await std::move(res->reply);
              }
            }
            SubscribeOk ok;
            ok.requestID = subReq.requestID;
            ok.trackAlias = TrackAlias(subReq.requestID.value);
            ok.expires = std::chrono::milliseconds(0);
            ok.groupOrder = GroupOrder::OldestFirst;
            ok.largest = AbsoluteLocation{5, 0};
            co_return std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
          }
      );

  withSessionContext(subscriberSession, [&]() {
    SubscribeRequest sub;
    sub.fullTrackName = kTestTrackName;
    sub.requestID = RequestID(1);
    sub.filter = LocationFilter::nextObject();
    auto result = folly::coro::blockingWait(
        publisherInterface()->subscribe(std::move(sub), createMockConsumer()),
        exec_.get()
    );
    EXPECT_FALSE(result.hasValue()) << "subscribe should fail (publisher reconnected)";
  });

  EXPECT_CALL(*publisherSession2, fetch(_, _))
      .WillOnce([](Fetch, std::shared_ptr<FetchConsumer> consumer) {
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{0, 1}, {}}
        ));
      });
  // Ends inside the stale Largest, which would answer it from the cache.
  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{3, 0});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue());
    EXPECT_EQ(res.value()->fetchOk().endLocation, (AbsoluteLocation{0, 1}));
  });

  if (pub2Consumer) {
    pub2Consumer->publishDone(
        {RequestID(0), PublishDoneStatusCode::SESSION_CLOSED, 0, "test cleanup"}
    );
  }
  verifyOnRelayExec([&] {
    relay_->doPublishNamespaceDone(kTestNamespace, publisherSession2->sessionId());
  });
  removeSession(fetchSession);
  driveIfMultiThread();
}

// Regression: after publishDone the namespace-tree node must be pruned when
// the track was the only remaining content.  (Was a bug before unpublishTrack
// gained a NodeMutationGuard; kept as a regression guard.)
TEST_P(MoQRelayTest, PublishDonePrunesNamespaceTreeNode) {
  auto publisher = createMockSession();

  doPublishNamespace(publisher, kTestNamespace);
  auto consumer = doPublish(publisher, kTestTrackName);

  // Verify the publish is visible in the tree
  verifyOnRelayExec([&] {
    auto state = relay_->findPublishState(kTestTrackName);
    EXPECT_TRUE(state.nodeExists);
    EXPECT_EQ(state.publisher, publisher->sessionId());
  });

  // publishNamespaceDone — node stays alive because the track publish is still active
  withSessionContext(publisher, [&]() {
    getOrCreateMockState(publisher)->publishNamespaceHandles[0]->publishNamespaceDone();
    getOrCreateMockState(publisher)->publishNamespaceHandles.clear();
  });

  verifyOnRelayExec([&] {
    auto state = relay_->findPublishState(kTestTrackName);
    EXPECT_TRUE(state.nodeExists);
    EXPECT_EQ(state.publisher, publisher->sessionId());
  });

  // End the track publish — node should now be pruned
  withSessionContext(publisher, [&]() {
    consumer->publishDone(
        {RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "publisher done"}
    );
  });

  verifyOnRelayExec([&] {
    auto state = relay_->findPublishState(kTestTrackName);
    EXPECT_EQ(state.publisher, std::nullopt);
    EXPECT_FALSE(state.nodeExists) << "Node persists after publish ended; pruning did not run";
  });

  exec_->drive();
  removeSession(publisher);
  driveIfMultiThread(); // flush relay cleanup so it drops session refs before mocks are destroyed
}

// Empty namespace: publishNamespace with an empty TrackNamespace must not crash.
TEST_P(MoQRelayTest, EmptyNamespacePublishNamespaceDone) {
  auto publisher = createMockSession();

  TrackNamespace emptyNs{{}};
  PublishNamespace ann;
  ann.trackNamespace = emptyNs;
  withSessionContext(publisher, [&]() {
    auto task = subscriberInterface()->publishNamespace(std::move(ann), nullptr);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    if (res.hasValue()) {
      getOrCreateMockState(publisher)->publishNamespaceHandles.push_back(res.value());
    }
  });

  removeSession(publisher);
}

// Holds the track consumer that opened it, as MoQSession's StreamPublisherImpl does.
class ConsumerHoldingSubgroup : public NiceMock<MockSubgroupConsumer> {
public:
  explicit ConsumerHoldingSubgroup(std::shared_ptr<TrackConsumer> owner)
      : owner_(std::move(owner)) {}

private:
  std::shared_ptr<TrackConsumer> owner_;
};

// Holds the subscription handle it was published with, as MoQSession's
// TrackPublisherImpl does, and hands out subgroups that hold it back.
class HandleHoldingConsumer : public NiceMock<MockTrackConsumer>,
                              public std::enable_shared_from_this<HandleHoldingConsumer> {
public:
  explicit HandleHoldingConsumer(std::shared_ptr<Publisher::SubscriptionHandle> handle)
      : handle_(std::move(handle)) {
    ON_CALL(*this, beginSubgroup(_, _, _, _)).WillByDefault([this](auto, auto, auto, auto) {
      return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(
          std::make_shared<ConsumerHoldingSubgroup>(shared_from_this())
      );
    });
  }

private:
  std::shared_ptr<Publisher::SubscriptionHandle> handle_;
};

// A downstream that rejects the relay's PUBLISH must not leave the relay holding
// its consumer, which holds the relay's handle in turn.
TEST_P(MoQRelayTest, RejectedPublishReleasesDownstreamConsumer) {
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  bool published = false;
  std::weak_ptr<TrackConsumer> downstream;
  EXPECT_CALL(*subscriberSession, publish(_, _))
      .WillOnce([&](PublishRequest pub, std::shared_ptr<Publisher::SubscriptionHandle> handle) {
        auto consumer = std::make_shared<HandleHoldingConsumer>(std::move(handle));
        downstream = consumer;
        published = true;
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            std::move(consumer),
            folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(folly::makeUnexpected(
                PublishError{pub.requestID, PublishErrorCode::UNINTERESTED, "not interested"}
            ))
        });
      });
  doSubscribeNamespace(subscriberSession, kTestNamespace);
  doPublish(publisherSession, kTestTrackName);

  EXPECT_TRUE(driveUntil([&] { return published && downstream.expired(); }));

  removeSession(subscriberSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// The same holds when the downstream already has a subgroup open for the track
// when it refuses: the subgroup holds the consumer, too.
TEST_P(MoQRelayTest, RejectedPublishReleasesConsumerWithOpenSubgroup) {
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  auto refuse = std::make_shared<folly::coro::Baton>();
  bool published = false;
  std::weak_ptr<TrackConsumer> downstream;
  EXPECT_CALL(*subscriberSession, publish(_, _))
      .WillOnce([&](PublishRequest pub, std::shared_ptr<Publisher::SubscriptionHandle> handle) {
        auto consumer = std::make_shared<HandleHoldingConsumer>(std::move(handle));
        downstream = consumer;
        published = true;
        auto reply = [](std::shared_ptr<folly::coro::Baton> gate, RequestID requestID
                     ) -> folly::coro::Task<folly::Expected<PublishOk, PublishError>> {
          co_await *gate;
          co_return folly::makeUnexpected(
              PublishError{requestID, PublishErrorCode::UNINTERESTED, "not interested"}
          );
        };
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            std::move(consumer),
            reply(refuse, pub.requestID)
        });
      });
  doSubscribeNamespace(subscriberSession, kTestNamespace);
  auto publisher = doPublish(publisherSession, kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return published; }));

  auto subgroup = publisher->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(subgroup.hasValue());
  driveIfMultiThread();
  ASSERT_FALSE(downstream.expired());

  refuse->post();
  EXPECT_TRUE(driveUntil([&] { return downstream.expired(); }));
  subgroup.value()->reset(ResetStreamErrorCode::CANCELLED);

  removeSession(subscriberSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

namespace {

Subscriber::PublishResult
acceptPublish(const PublishRequest& pub, std::shared_ptr<TrackConsumer> consumer) {
  PublishOk ok{pub.requestID, true, 128, GroupOrder::OldestFirst, LocationFilter::nextObject()};
  return Subscriber::PublishConsumerAndReplyTask{
      std::move(consumer),
      folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok))
  };
}

// SUBSCRIBE_NAMESPACE for the single highest-ranked track under "test".
SubscribeNamespace topOneSubscription() {
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = TrackNamespace{{"test"}};
  subNs.options = SubscribeNamespaceOptions::PUBLISH;
  subNs.forward = true;
  subNs.params.insertParam(TopTracksExtension::encode(
      TrackFilter{/*propertyType=*/0x100, /*maxSelected=*/1},
      kVersionDraft16
  ));
  return subNs;
}

} // namespace

// A replacement is a new track to the rankings: top-N subscribers of the old one are offered it,
// and the replaced publisher finishing late does not take it out again.
TEST_P(MoQRelayTest, AReplacedTrackStaysRankedAndIsOfferedToTopNSubscribers) {
  auto publisherSession = createMockSession();
  auto replacementSession = createMockSession();
  auto otherPublisherSession = createMockSession();
  auto viewer = createMockSession();
  const FullTrackName otherTrack{TrackNamespace{{"test", "other"}}, "track1"};

  std::atomic<int> offeredFirst{0};
  std::atomic<int> offeredOther{0};
  ON_CALL(*viewer, publish(testing::_, testing::_))
      .WillByDefault([&](const PublishRequest& pub, auto) {
        ++(pub.fullTrackName == otherTrack ? offeredOther : offeredFirst);
        return acceptPublish(pub, createMockConsumer());
      });
  auto viewerHandle = withSessionContext(viewer, [&]() {
    return folly::coro::blockingWait(
        publisherInterface()->subscribeNamespace(topOneSubscription(), nullptr),
        exec_.get()
    );
  });
  ASSERT_TRUE(viewerHandle.hasValue());

  auto replacedConsumer = doPublish(publisherSession, kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return offeredFirst == 1; }));
  doPublish(replacementSession, kTestTrackName);
  EXPECT_TRUE(driveUntil([&] { return offeredFirst == 2; })) << "never offered the replacement";

  doPublish(otherPublisherSession, otherTrack);
  replacedConsumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "late"}
  );
  for (int i = 0; i < 20; ++i) {
    exec_->drive();
    driveIfMultiThread();
  }
  EXPECT_EQ(offeredOther, 0) << "the replacement still holds the only top-1 place";

  (*viewerHandle)->unsubscribeNamespace();
  removeSession(publisherSession);
  removeSession(replacementSession);
  removeSession(otherPublisherSession);
  removeSession(viewer);
  driveIfMultiThread();
}

// The replaced publisher finishing late must not take the track from its replacement.
TEST_P(MoQRelayTest, LatePublishDoneFromAReplacedPublisherLeavesTheReplacement) {
  auto oldPublisher = createMockSession();
  auto newPublisher = createMockSession();
  auto subSession = createMockSession();
  auto oldConsumer = doPublish(oldPublisher, kTestTrackName);
  doPublish(newPublisher, kTestTrackName);

  oldConsumer->publishDone(PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "late"}
  );
  for (int i = 0; i < 20; ++i) {
    exec_->drive();
    driveIfMultiThread();
  }

  EXPECT_NE(
      subscribeToTrack(subSession, kTestTrackName, createMockConsumer(), RequestID(0)),
      nullptr
  );

  removeSession(oldPublisher);
  removeSession(newPublisher);
  removeSession(subSession);
  driveIfMultiThread();
}

namespace {
std::shared_ptr<NiceMock<MockSubscriptionHandle>> upstreamHandle() {
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  ok.trackAlias = TrackAlias(1);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  return std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
}
} // namespace

// With auth on, the relay's SUBSCRIBE to a publisher ends when the publisher's authorization for
// the namespace is revoked, and the track's subscribers get PUBLISH_DONE.
TEST_P(MoQRelayTest, RevokingANamespaceParentEndsTheUpstreamSubscribe) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  auto parent =
      addDepTracker(publisherSession)->addParent(ChildRequest::Type::Subscribe, kTestNamespace);
  doPublishNamespace(publisherSession, kTestNamespace);

  auto upstream = upstreamHandle();
  std::atomic<bool> unsubscribed{false};
  EXPECT_CALL(*upstream, unsubscribe(_)).WillOnce([&] { unsubscribed = true; });
  // A session holds the relay's consumer for the life of the subscription.
  std::shared_ptr<TrackConsumer> heldConsumer;
  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce([upstream, &heldConsumer](auto, std::shared_ptr<TrackConsumer> relayConsumer) {
        heldConsumer = std::move(relayConsumer);
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            std::shared_ptr<SubscriptionHandle>(upstream)
        );
      });
  auto consumer = createMockConsumer();
  std::atomic<bool> ended{false};
  EXPECT_CALL(*consumer, publishDone(_)).WillRepeatedly([&](auto) {
    ended = true;
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  ASSERT_NE(subscribeToTrack(subSession, kTestTrackName, consumer), nullptr);

  parent->revoke();
  EXPECT_TRUE(driveUntil([&] { return unsubscribed.load() && ended.load(); }));

  removeSession(subSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// With auth on, the relay does not send a SUBSCRIBE that no authorized namespace covers.
TEST_P(MoQRelayTest, AnUpstreamSubscribeWithoutAParentIsRefused) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  addDepTracker(publisherSession);
  doPublishNamespace(publisherSession, kTestNamespace);
  EXPECT_CALL(*publisherSession, subscribe(_, _)).Times(0);

  subscribeToTrack(
      subSession,
      kTestTrackName,
      createMockConsumer(),
      RequestID(0),
      /*addToState=*/false,
      SubscribeErrorCode::INTERNAL_ERROR
  );

  removeSession(subSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// A second PUBLISH replaces a track's publisher, and the first one's teardown finishes late
// (#1070). A subscriber on another thread, which finds the track through the relay's registry,
// is attached to the replacement.
TEST_P(MoQRelayTest, CrossThreadSubscriberReachesAReplacementAfterLateTeardown) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF keeps a publisher forwarder apart from the registry";
  }
  auto& subAux = makeAuxExec("sub-iothread");
  auto oldPublisher = createMockSession();
  auto newPublisher = createMockSession();
  auto subSession = createMockSessionOn(subAux.exec);
  auto oldConsumer = doPublish(oldPublisher, kTestTrackName);
  auto newConsumer = doPublish(newPublisher, kTestTrackName);
  ASSERT_NE(oldConsumer, nullptr);
  ASSERT_NE(newConsumer, nullptr);
  drainExecs(4);
  oldConsumer->publishDone(PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "late"}
  );
  drainExecs(4);

  auto consumer = createMockConsumer();
  auto subgroup = createMockSubgroupConsumer();
  std::atomic<bool> gotData{false};
  ON_CALL(*consumer, beginSubgroup(_, _, _, _))
      .WillByDefault([&](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        gotData.store(true);
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(subgroup);
      });
  auto sub =
      launchSubscribeOn(subAux.evb, subSession, makeSubscribeRequest(RequestID(0)), consumer);
  ASSERT_TRUE(driveUntil([&] { return sub.ready(); }));
  auto handle = sub.handle();
  EXPECT_NE(handle, nullptr);

  auto res = newConsumer->beginSubgroup(0, 0, 0);
  EXPECT_TRUE(res.hasValue());
  if (res.hasValue()) {
    EXPECT_TRUE(res.value()->endOfSubgroup().hasValue());
  }
  EXPECT_TRUE(driveUntil([&] { return gotData.load(); }))
      << "the subscriber does not receive the replacement's objects";

  subAux.evb->runInEventBaseThreadAndWait([&] {
    if (handle) {
      handle->unsubscribe();
      handle.reset();
    }
  });
  removeSession(subSession);
  removeSession(oldPublisher);
  removeSession(newPublisher);
  drainExecs(4);
}

// The cache finds a malformed track while its publisher is still sending (#1069). The relay ends
// the track for its subscribers and upstream, and a later subscriber on another thread is
// served by a new subscription.
TEST_P(MoQRelayTest, MalformedTrackInTheCacheEndsTheTrackEverywhere) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF attaches the cache behind a relay-thread hop";
  }
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto& subAux = makeAuxExec("sub-iothread");
  auto& lateAux = makeAuxExec("late-sub-iothread");
  auto publisherSession = createMockSession();
  auto subSession = createMockSessionOn(subAux.exec);
  auto lateSession = createMockSessionOn(lateAux.exec);
  doPublishNamespace(publisherSession, kTestNamespace);

  // Shared, not stack: the mocks outlive this body.
  auto unsubscribed = std::make_shared<std::atomic<bool>>(false);
  auto publishHandle = makePublishHandle();
  ON_CALL(*publishHandle, unsubscribe(_)).WillByDefault([unsubscribed](ResetStreamErrorCode) {
    unsubscribed->store(true);
  });
  auto publisher = doPublishWithHandle(publisherSession, kTestTrackName, publishHandle);
  ASSERT_NE(publisher, nullptr);
  ON_CALL(*publisherSession, subscribe(_, _))
      .WillByDefault([](const SubscribeRequest&, std::shared_ptr<TrackConsumer>) {
        SubscribeOk ok;
        ok.requestID = RequestID(1);
        ok.trackAlias = TrackAlias(1);
        ok.expires = std::chrono::milliseconds(0);
        ok.groupOrder = GroupOrder::OldestFirst;
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(
                std::make_shared<NiceMock<MockSubscriptionHandle>>(ok)
            )
        );
      });

  auto consumer = createMockConsumer();
  ON_CALL(*consumer, beginSubgroup(_, _, _, _))
      .WillByDefault([this](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        auto sg = createMockSubgroupConsumer();
        ON_CALL(*sg, object(_, _, _, _))
            .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(sg);
      });
  auto doneStatus = std::make_shared<std::atomic<int>>(-1);
  ON_CALL(*consumer, publishDone(_)).WillByDefault([doneStatus](const PublishDone& done) {
    doneStatus->store(static_cast<int>(folly::to_underlying(done.statusCode)));
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  auto sub =
      launchSubscribeOn(subAux.evb, subSession, makeSubscribeRequest(RequestID(0)), consumer);
  ASSERT_TRUE(driveUntil([&] { return sub.ready(); }));
  auto subHandle = sub.handle();
  ASSERT_NE(subHandle, nullptr);

  // End of Track at {0, 1}, then objects in group 1.
  auto lastSubgroup = publisher->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(lastSubgroup.hasValue());
  EXPECT_TRUE((*lastSubgroup)->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE((*lastSubgroup)->endOfTrackAndGroup(1).hasValue());
  drainExecs(4);
  auto pastTheEnd = publisher->beginSubgroup(1, 0, 0);
  ASSERT_TRUE(pastTheEnd.hasValue());
  // The cache's error comes back through the relay thread, so a later object reports it. The
  // relay can refuse these objects.
  for (uint64_t id = 0; id < 4; ++id) {
    (void)(*pastTheEnd)->object(id, folly::IOBuf::copyBuffer("abc"));
    drainExecs(4);
  }

  EXPECT_EQ(
      doneStatus->load(),
      static_cast<int>(folly::to_underlying(PublishDoneStatusCode::MALFORMED_TRACK))
  ) << "-1 means that the subscriber did not get a PUBLISH_DONE";
  EXPECT_TRUE(unsubscribed->load()) << "the relay kept its subscription to a malformed track";

  auto late = launchSubscribeOn(
      lateAux.evb,
      lateSession,
      makeSubscribeRequest(RequestID(0)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return late.ready(); }));
  auto lateHandle = late.handle();
  EXPECT_NE(lateHandle, nullptr);

  subAux.evb->runInEventBaseThreadAndWait([&] {
    subHandle->unsubscribe();
    subHandle.reset();
  });
  lateAux.evb->runInEventBaseThreadAndWait([&] {
    if (lateHandle) {
      lateHandle->unsubscribe();
      lateHandle.reset();
    }
  });
  (*pastTheEnd)->reset(ResetStreamErrorCode::CANCELLED);
  removeSession(subSession);
  removeSession(lateSession);
  removeSession(publisherSession);
  drainExecs(4);
}

namespace {
// What a track's subscriber and publisher observe. Shared because the mocks outlive the test body.
struct TrackEvents {
  std::atomic<int> doneStatus{-1};
  std::atomic<int> subgroups{0};
  std::atomic<bool> unsubscribed{false};
};

constexpr int kMalformed =
    static_cast<int>(folly::to_underlying(PublishDoneStatusCode::MALFORMED_TRACK));

std::shared_ptr<TrackConsumer> consumerRecording(std::shared_ptr<TrackEvents> events) {
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  ON_CALL(*consumer, setTrackAlias(_))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*consumer, beginSubgroup(_, _, _, _))
      .WillByDefault([events](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        events->subgroups++;
        auto sg = std::make_shared<NiceMock<MockSubgroupConsumer>>();
        ON_CALL(*sg, object(_, _, _, _))
            .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
        ON_CALL(*sg, endOfTrackAndGroup(_))
            .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(sg);
      });
  ON_CALL(*consumer, publishDone(_)).WillByDefault([events](const PublishDone& done) {
    // A session sends only the first PUBLISH_DONE.
    int none = -1;
    events->doneStatus.compare_exchange_strong(
        none,
        static_cast<int>(folly::to_underlying(done.statusCode))
    );
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  return consumer;
}

void recordUnsubscribe(MockSubscriptionHandle& handle, std::shared_ptr<TrackEvents> events) {
  ON_CALL(handle, unsubscribe(_)).WillByDefault([events](ResetStreamErrorCode) {
    events->unsubscribed = true;
  });
}

// Object {0, 0}, then End of Track at {0, 1}.
void sendWholeTrack(TrackConsumer& publisher) {
  auto subgroup = publisher.beginSubgroup(0, 0, 0);
  ASSERT_TRUE(subgroup.hasValue());
  EXPECT_TRUE((*subgroup)->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE((*subgroup)->endOfTrackAndGroup(1).hasValue());
}

// An object in group 1. The relay can refuse it.
void sendPastTheEnd(TrackConsumer& publisher) {
  if (auto subgroup = publisher.beginSubgroup(1, 0, 0)) {
    (void)(*subgroup)->object(0, folly::IOBuf::copyBuffer("abc"));
    (*subgroup)->reset(ResetStreamErrorCode::CANCELLED);
  }
}
} // namespace

// The publisher sends past its End of Track, which ends the track for its subscriber and upstream.
// The cached End of Track is kept, so a second publication that sends past it ends too.
TEST_P(MoQRelayTest, ObjectsPastACachedEndOfTrackEndEachPublication) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto firstPublisher = createMockSession();
  auto secondPublisher = createMockSession();
  auto subSession = createMockSession();

  auto first = std::make_shared<TrackEvents>();
  auto firstHandle = makePublishHandle();
  recordUnsubscribe(*firstHandle, first);
  auto publisher = doPublishWithHandle(firstPublisher, kTestTrackName, firstHandle);
  ASSERT_NE(publisher, nullptr);
  auto sub = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(0)),
      consumerRecording(first)
  );
  ASSERT_TRUE(driveUntil([&] { return sub.ready(); }));
  ASSERT_NE(sub.handle(), nullptr);

  sendWholeTrack(*publisher);
  exec_->driveFor(10);
  EXPECT_EQ(first->doneStatus, -1);
  sendPastTheEnd(*publisher);
  EXPECT_TRUE(driveUntil([&] { return first->doneStatus != -1 && first->unsubscribed; }));
  EXPECT_EQ(first->doneStatus, kMalformed);

  auto second = std::make_shared<TrackEvents>();
  auto secondHandle = makePublishHandle();
  recordUnsubscribe(*secondHandle, second);
  auto republisher = doPublishWithHandle(secondPublisher, kTestTrackName, secondHandle);
  ASSERT_NE(republisher, nullptr);
  auto resub = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(2)),
      consumerRecording(second)
  );
  ASSERT_TRUE(driveUntil([&] { return resub.ready(); }));
  ASSERT_NE(resub.handle(), nullptr);
  sendPastTheEnd(*republisher);
  EXPECT_TRUE(driveUntil([&] { return second->doneStatus != -1 && second->unsubscribed; }));
  EXPECT_EQ(second->doneStatus, kMalformed);

  removeSession(subSession);
  removeSession(firstPublisher);
  removeSession(secondPublisher);
  driveIfMultiThread();
}

// A PUBLISH whose Largest is past the cached End of Track (#1176). The relay unsubscribes before
// the publisher sends an object.
TEST_P(MoQRelayTest, PublishPastACachedEndOfTrackIsMalformed) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto firstPublisher = createMockSession();
  auto secondPublisher = createMockSession();

  auto publisher = doPublish(firstPublisher, kTestTrackName);
  ASSERT_NE(publisher, nullptr);
  sendWholeTrack(*publisher);
  publisher->publishDone({RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "ended"});
  exec_->driveFor(10);

  auto events = std::make_shared<TrackEvents>();
  auto handle = makePublishHandle();
  recordUnsubscribe(*handle, events);
  auto republisher =
      doPublishWithHandle(secondPublisher, kTestTrackName, handle, AbsoluteLocation{5, 0});
  ASSERT_NE(republisher, nullptr);
  EXPECT_TRUE(driveUntil([&] { return events->unsubscribed.load(); }));

  removeSession(firstPublisher);
  removeSession(secondPublisher);
  driveIfMultiThread();
}

// A subscriber resumes a paused PUBLISH, and the REQUEST_UPDATE_OK reports a Largest past the
// cached End of Track.
TEST_P(MoQRelayTest, RequestUpdateOkPastACachedEndOfTrackIsMalformed) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();

  auto events = std::make_shared<TrackEvents>();
  auto handle = makePublishHandle();
  recordUnsubscribe(*handle, events);
  ON_CALL(*handle, requestUpdateResult()).WillByDefault([] {
    RequestOk ok;
    ok.requestSpecificParams.emplace_back(
        folly::to_underlying(TrackRequestParamKey::LARGEST_OBJECT),
        AbsoluteLocation{5, 0}
    );
    return folly::makeExpected<RequestError>(std::move(ok));
  });
  auto publisher = doPublishWithHandle(publisherSession, kTestTrackName, handle);
  ASSERT_NE(publisher, nullptr);
  sendWholeTrack(*publisher);
  exec_->driveFor(10);
  EXPECT_FALSE(events->unsubscribed);

  auto sub = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(0)),
      consumerRecording(events)
  );
  EXPECT_TRUE(driveUntil([&] {
    return sub.ready() && events->doneStatus != -1 && events->unsubscribed;
  }));
  EXPECT_EQ(events->doneStatus, kMalformed);

  removeSession(subSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// SUBSCRIBE_OK reports a Largest past the cached End of Track. The subscriber gets PUBLISH_DONE
// before the publisher sends an object.
TEST_P(MoQRelayTest, SubscribeOkPastACachedEndOfTrackIsMalformed) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto firstPublisher = createMockSession();
  auto secondPublisher = createMockSession();
  auto subSession = createMockSession();

  auto publisher = doPublish(firstPublisher, kTestTrackName);
  ASSERT_NE(publisher, nullptr);
  sendWholeTrack(*publisher);
  publisher->publishDone({RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "ended"});
  exec_->driveFor(10);

  doPublishNamespace(secondPublisher, kTestNamespace);
  auto events = std::make_shared<TrackEvents>();
  std::shared_ptr<TrackConsumer> upstreamConsumer;
  EXPECT_CALL(*secondPublisher, subscribe(_, _))
      .WillOnce([&](const SubscribeRequest&, std::shared_ptr<TrackConsumer> consumer) {
        upstreamConsumer = std::move(consumer);
        SubscribeOk ok;
        ok.requestID = RequestID(1);
        ok.trackAlias = TrackAlias(1);
        ok.expires = std::chrono::milliseconds(0);
        ok.groupOrder = GroupOrder::OldestFirst;
        ok.largest = AbsoluteLocation{5, 0};
        auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
        recordUnsubscribe(*handle, events);
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(handle)
        );
      });
  auto sub = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(0)),
      consumerRecording(events)
  );
  EXPECT_TRUE(driveUntil([&] {
    return sub.ready() && events->doneStatus != -1 && events->unsubscribed;
  }));
  EXPECT_EQ(events->doneStatus, kMalformed);

  upstreamConsumer.reset();
  removeSession(subSession);
  removeSession(firstPublisher);
  removeSession(secondPublisher);
  driveIfMultiThread();
}

// The upstream sends a malformed track before its SUBSCRIBE_OK. The relay unsubscribes once the
// SUBSCRIBE_OK arrives.
TEST_P(MoQRelayTest, MalformedTrackBeforeSubscribeOkIsUnsubscribed) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  auto events = std::make_shared<TrackEvents>();
  folly::coro::Baton upstreamGate;
  std::shared_ptr<TrackConsumer> upstreamConsumer;
  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce(
          [&](const SubscribeRequest&, std::shared_ptr<TrackConsumer> consumer
          ) -> folly::coro::Task<Publisher::SubscribeResult> {
            upstreamConsumer = std::move(consumer);
            co_await upstreamGate;
            auto handle = makePublishHandle();
            recordUnsubscribe(*handle, events);
            co_return folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(handle);
          }
      );
  auto releaseGate = folly::makeGuard([&]() noexcept { upstreamGate.post(); });
  auto sub = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(0)),
      consumerRecording(events)
  );
  ASSERT_TRUE(driveUntil([&] { return upstreamConsumer != nullptr; }));

  sendWholeTrack(*upstreamConsumer);
  exec_->driveFor(10);
  sendPastTheEnd(*upstreamConsumer);
  exec_->driveFor(10);
  EXPECT_FALSE(events->unsubscribed);

  releaseGate.dismiss();
  upstreamGate.post();
  EXPECT_TRUE(driveUntil([&] {
    return sub.ready() && events->doneStatus != -1 && events->unsubscribed;
  }));
  EXPECT_EQ(events->doneStatus, kMalformed);

  upstreamConsumer.reset();
  removeSession(subSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// The publisher ends the track before the relay acts on the malformed object. SingleThread forces
// this order.
TEST_P(MoQRelayTest, PublishDoneRightAfterAMalformedObjectReportsMalformed) {
  if (relayMode() == RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "LF delivers PUBLISH_DONE before the relay thread sees the malformed object";
  }
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  auto publisher = doPublish(publisherSession, kTestTrackName);
  ASSERT_NE(publisher, nullptr);
  auto events = std::make_shared<TrackEvents>();
  auto sub = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(0)),
      consumerRecording(events)
  );
  ASSERT_TRUE(driveUntil([&] { return sub.ready(); }));
  ASSERT_NE(sub.handle(), nullptr);

  sendWholeTrack(*publisher);
  sendPastTheEnd(*publisher);
  publisher->publishDone({RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "ended"});
  EXPECT_TRUE(driveUntil([&] { return events->doneStatus != -1; }));
  EXPECT_EQ(events->doneStatus, kMalformed);

  removeSession(subSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

// A second PUBLISH arrives before the relay acts on the first one's malformed track. SingleThread
// forces this order.
TEST_P(MoQRelayTest, AReplacedPublishersMalformedTrackDoesNotEndTheReplacement) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto firstPublisher = createMockSession();
  auto secondPublisher = createMockSession();
  auto publisher = doPublish(firstPublisher, kTestTrackName);
  ASSERT_NE(publisher, nullptr);
  sendWholeTrack(*publisher);
  driveIfMultiThread();
  sendPastTheEnd(*publisher);

  auto events = std::make_shared<TrackEvents>();
  auto handle = makePublishHandle();
  recordUnsubscribe(*handle, events);
  auto republisher = doPublishWithHandle(secondPublisher, kTestTrackName, handle);
  ASSERT_NE(republisher, nullptr);
  exec_->driveFor(10);
  EXPECT_FALSE(events->unsubscribed);
  verifyOnRelayExec([&] { EXPECT_TRUE(relay_->findPublishState(kTestTrackName).nodeExists); });

  removeSession(firstPublisher);
  removeSession(secondPublisher);
  driveIfMultiThread();
}

} // namespace openmoq::moqx::test
