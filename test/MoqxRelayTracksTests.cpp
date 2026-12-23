/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// Draft 18+: SUBSCRIBE_TRACKS relay tests.
// Ported from moxygen moxygen/relay/test/MoQRelayTest.cpp

#include "MoqxRelayTestFixture.h"

#include <folly/CancellationToken.h>
#include <folly/Synchronized.h>
#include <folly/coro/WithCancellation.h>
#include <moxygen/openmoq/extensions/TopTracksExtension.h>

namespace openmoq::moqx::test {

// ============================================================================
// MoqxRelayTracksTest fixture
// ============================================================================

class MoqxRelayTracksTest : public MoQRelayTest {
protected:
  // Like createMockSession() but reports draft 18 for the negotiated version.
  std::shared_ptr<MockMoQSession> createV18Session() {
    auto session = std::make_shared<NiceMock<MockMoQSession>>(exec_);
    ON_CALL(*session, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft18));
    getOrCreateMockState(session);
    return session;
  }

  Publisher::SubscribeTracksResult subscribeTracks(
      std::shared_ptr<MoQSession> session,
      const TrackNamespace& nsPrefix,
      bool forward = true
  ) {
    SubscribeTracks subTracks;
    subTracks.trackNamespacePrefix = nsPrefix;
    subTracks.forward = forward;
    return subscribeTracks(std::move(session), std::move(subTracks));
  }

  Publisher::SubscribeTracksResult
  subscribeTracks(std::shared_ptr<MoQSession> session, SubscribeTracks subTracks) {
    return withSessionContext(session, [&]() {
      auto task = publisherInterface()->subscribeTracks(std::move(subTracks));
      return folly::coro::blockingWait(std::move(task), exec_.get());
    });
  }

  // Helper mirroring doSubscribeNamespace but for SUBSCRIBE_TRACKS.
  // The handle is stashed for cleanup so unsubscribeTracks() fires before
  // the relay is torn down.
  std::shared_ptr<Publisher::SubscribeTracksHandle>
  doSubscribeTracks(std::shared_ptr<MoQSession> session, const TrackNamespace& nsPrefix) {
    SubscribeTracks subTracks;
    subTracks.trackNamespacePrefix = nsPrefix;
    return doSubscribeTracks(std::move(session), std::move(subTracks));
  }

  std::shared_ptr<Publisher::SubscribeTracksHandle>
  doSubscribeTracks(std::shared_ptr<MoQSession> session, SubscribeTracks subTracks) {
    auto res = subscribeTracks(std::move(session), std::move(subTracks));
    EXPECT_TRUE(res.hasValue());
    if (!res.hasValue()) {
      return nullptr;
    }
    auto handle = *res;
    cleanupHandles_.push_back(handle);
    return handle;
  }

  std::shared_ptr<TrackConsumer>
  publishTrack(std::shared_ptr<MoQSession> session, PublishRequest pub) {
    return withSessionContext(session, [&]() -> std::shared_ptr<TrackConsumer> {
      auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
      EXPECT_TRUE(res.hasValue());
      if (!res.hasValue()) {
        return nullptr;
      }
      getOrCreateMockState(session)->publishConsumers.push_back(res->consumer);
      co_withExecutor(sessionExec(), std::move(res->reply)).start();
      driveIfMultiThread();
      return res->consumer;
    });
  }

  void TearDown() override {
    // Drop handle refs before MoQRelayTest tears down the relay.
    for (auto& handle : cleanupHandles_) {
      if (handle) {
        handle->unsubscribeTracks();
      }
    }
    cleanupHandles_.clear();
    MoQRelayTest::TearDown();
  }

  // Stash handles here for automatic cleanup in TearDown.
  // Tests that manually call unsubscribeTracks() should clear this.
  std::vector<std::shared_ptr<Publisher::SubscribeTracksHandle>> cleanupHandles_;
};

// ============================================================================
// Tests
// ============================================================================

// Pre-draft-18 sessions can't issue SUBSCRIBE_TRACKS at all.
TEST_P(MoqxRelayTracksTest, SubscribeTracksRejectsPreV18) {
  // createMockSession() defaults to kVersionDraft16.
  auto session = createMockSession();
  auto res = subscribeTracks(session, TrackNamespace{{"test"}});
  ASSERT_FALSE(res.hasValue());
  EXPECT_EQ(res.error().errorCode, SubscribeTracksErrorCode::NOT_SUPPORTED);
  removeSession(session);
}

// SUBSCRIBE_TRACKS and SUBSCRIBE_NAMESPACE live in independent overlap spaces,
// so the same prefix in both trees must be allowed simultaneously.
TEST_P(MoqxRelayTracksTest, SamePrefixInBothTreesAllowed) {
  auto session = createV18Session();
  TrackNamespace prefix{{"test", "live"}};
  doSubscribeNamespace(session, prefix);
  auto tracksHandle = doSubscribeTracks(session, prefix);
  EXPECT_NE(tracksHandle, nullptr);
  removeSession(session);
}

// New tracks published after a SUBSCRIBE_TRACKS are forwarded to the
// subscribing session as PUBLISH messages.
TEST_P(MoqxRelayTracksTest, NewPublishFanoutToTracksSubscriber) {
  auto subscriber = createV18Session();
  auto publisher = createMockSession();
  setupPublishSucceeds(subscriber);

  doSubscribeTracks(subscriber, kTestNamespace);

  // The relay must issue exactly one PUBLISH to subscriber when the
  // matching track appears.
  EXPECT_CALL(*subscriber, publish(_, _)).Times(1);

  doPublish(publisher, kTestTrackName);
  exec_->driveFor(5);

  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(subscriber.get()));
  removeSession(subscriber);
  removeSession(publisher);
  // Flush the async forwarder teardown onto the relay exec (MT modes), else
  // the forwarder keeps the subscriber session + consumer alive past exit.
  driveIfMultiThread();
}

// The session closes while the relay registers its SUBSCRIBE_TRACKS. The caller still gets the
// handle, and ends it as moxygen does for a cancelled request.
TEST_P(MoqxRelayTracksTest, CancelledSubscribeTracksLeavesNoSubscriber) {
  auto subscriber = createV18Session();
  auto publisher = createMockSession();
  setupPublishSucceeds(subscriber);
  folly::CancellationSource cancel;
  cancel.requestCancellation();
  withSessionContext(subscriber, [&]() {
    SubscribeTracks subTracks;
    subTracks.trackNamespacePrefix = kTestNamespace;
    subTracks.forward = true;
    auto res = folly::coro::blockingWait(
        folly::coro::co_withCancellation(
            cancel.getToken(),
            publisherInterface()->subscribeTracks(std::move(subTracks))
        ),
        exec_.get()
    );
    ASSERT_TRUE(res.hasValue());
    res.value()->unsubscribeTracks(ResetStreamErrorCode::CANCELLED);
  });
  driveIfMultiThread();

  EXPECT_CALL(*subscriber, publish(_, _)).Times(0);
  doPublish(publisher, kTestTrackName);
  exec_->driveFor(5);

  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(subscriber.get()));
  removeSession(subscriber);
  removeSession(publisher);
  driveIfMultiThread();
}

// A SUBSCRIBE_TRACKS from a session that already has a registration at an
// exact / ancestor / descendant prefix must be rejected with PREFIX_OVERLAP.
// Cross-session overlap is permitted.
TEST_P(MoqxRelayTracksTest, OverlappingSubscribeTracksRejected) {
  auto session = createV18Session();
  const TrackNamespace base{{"a", "b"}};
  const TrackNamespace ancestor{{"a"}};
  const TrackNamespace descendant{{"a", "b", "c"}};

  // Establish the base registration.
  auto baseHandle = doSubscribeTracks(session, base);
  ASSERT_NE(baseHandle, nullptr);

  // Exact duplicate, ancestor, and descendant must all fail.
  for (const auto& [label, prefix] : std::vector<std::pair<std::string, TrackNamespace>>{
           {"exact", base},
           {"ancestor", ancestor},
           {"descendant", descendant},
       }) {
    SCOPED_TRACE(label);
    auto res = subscribeTracks(session, prefix);
    ASSERT_FALSE(res.hasValue());
    EXPECT_EQ(res.error().errorCode, SubscribeTracksErrorCode::PREFIX_OVERLAP);
  }

  // A different session subscribing to the same prefix is fine — the
  // overlap check is per-session.
  auto otherSession = createV18Session();
  auto otherHandle = doSubscribeTracks(otherSession, base);
  EXPECT_NE(otherHandle, nullptr);

  removeSession(session);
  removeSession(otherSession);
}

// A SUBSCRIBE_TRACKS that arrives after a track is already published must
// receive the existing track immediately via PUBLISH (backfill).
TEST_P(MoqxRelayTracksTest, ExistingPublishEchoedToNewTracksSubscriber) {
  auto subscriber = createV18Session();
  auto publisher = createMockSession();
  setupPublishSucceeds(subscriber);

  doPublish(publisher, kTestTrackName);

  EXPECT_CALL(*subscriber, publish(_, _)).Times(1);
  doSubscribeTracks(subscriber, kTestNamespace);
  exec_->driveFor(5);

  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(subscriber.get()));
  removeSession(subscriber);
  removeSession(publisher);
  driveIfMultiThread();
}

// The publisher's own tracks must NOT be echoed back when it issues
// SUBSCRIBE_TRACKS on the same namespace prefix it publishes into.
TEST_P(MoqxRelayTracksTest, NoSelfEchoOnSubscribeTracks) {
  auto publisherSubscriber = createV18Session();
  setupPublishSucceeds(publisherSubscriber);

  doPublish(publisherSubscriber, kTestTrackName);

  // Even though the session subscribes to the namespace it published into,
  // publish() must NOT be called on that session.
  EXPECT_CALL(*publisherSubscriber, publish(_, _)).Times(0);
  doSubscribeTracks(publisherSubscriber, kTestNamespace);
  exec_->driveFor(5);

  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(publisherSubscriber.get()));
  removeSession(publisherSubscriber);
  driveIfMultiThread();
}

// The same holds when SUBSCRIBE_TRACKS comes first: the publisher's later
// PUBLISH fans out to other tracks subscribers, not back to it.
TEST_P(MoqxRelayTracksTest, NoSelfEchoWhenPublishFollowsSubscribeTracks) {
  auto publisherSubscriber = createV18Session();
  setupPublishSucceeds(publisherSubscriber);
  doSubscribeTracks(publisherSubscriber, kTestNamespace);

  EXPECT_CALL(*publisherSubscriber, publish(_, _)).Times(0);
  doPublish(publisherSubscriber, kTestTrackName);
  exec_->driveFor(5);

  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(publisherSubscriber.get()));
  removeSession(publisherSubscriber);
  driveIfMultiThread();
}

// Verify that unsubscribeTracks() stops future fan-out to that session.
TEST_P(MoqxRelayTracksTest, UnsubscribeTracksStopsFanout) {
  auto subscriber = createV18Session();
  auto publisher = createMockSession();
  setupPublishSucceeds(subscriber);

  auto handle = doSubscribeTracks(subscriber, kTestNamespace);
  ASSERT_NE(handle, nullptr);

  // Unsubscribe before any publish arrives.
  withSessionContext(subscriber, [&]() { handle->unsubscribeTracks(); });
  // Remove from cleanupHandles_ since we already unsubscribed manually.
  cleanupHandles_.clear();

  // No PUBLISH should reach subscriber after unsubscribe.
  EXPECT_CALL(*subscriber, publish(_, _)).Times(0);
  doPublish(publisher, kTestTrackName);
  exec_->driveFor(5);

  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(subscriber.get()));
  removeSession(subscriber);
  removeSession(publisher);
  driveIfMultiThread();
}

namespace {
// Accepts each PUBLISH with consumer and records the relay's handle for session.
void acceptPublishesWith(
    MockMoQSession& session,
    std::shared_ptr<TrackConsumer> consumer,
    std::shared_ptr<Publisher::SubscriptionHandle>& handle
) {
  ON_CALL(session, publish(_, _))
      .WillByDefault([consumer, &handle](PublishRequest pub, auto relayHandle) {
        handle = std::move(relayHandle);
        PublishOk ok{pub.requestID, pub.forward, 128, std::nullopt, LocationFilter::nextObject()};
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            consumer,
            folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok))
        });
      });
}
} // namespace

// With auth on, the relay's PUBLISHes under a SUBSCRIBE_TRACKS end when its authorization is
// revoked: the subscriber gets PUBLISH_DONE EXPIRED.
TEST_P(MoqxRelayTracksTest, RevokingASubscribeTracksParentEndsItsPublishes) {
  auto subscriber = createV18Session();
  auto publisher = createMockSession();
  auto parent = addDepTracker(subscriber)->addParent(ChildRequest::Type::Publish, kTestNamespace);
  auto consumer = createMockConsumer();
  std::shared_ptr<Publisher::SubscriptionHandle> relayHandle;
  acceptPublishesWith(*subscriber, consumer, relayHandle);
  std::atomic<bool> ended{false};
  EXPECT_CALL(
      *consumer,
      publishDone(testing::Field(&PublishDone::statusCode, PublishDoneStatusCode::EXPIRED))
  )
      .WillOnce([&](auto) {
        ended = true;
        return folly::makeExpected<MoQPublishError>(folly::unit);
      });

  doSubscribeTracks(subscriber, kTestNamespace);
  doPublish(publisher, kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return relayHandle != nullptr; }));

  parent->revoke();
  EXPECT_TRUE(driveUntil([&] { return ended.load(); }));

  removeSession(publisher);
  removeSession(subscriber);
  driveIfMultiThread();
}

// With auth on, the relay does not send a PUBLISH that no authorized SUBSCRIBE_TRACKS covers.
TEST_P(MoqxRelayTracksTest, APublishWithoutAParentIsNotSent) {
  auto subscriber = createV18Session();
  auto publisher = createMockSession();
  addDepTracker(subscriber);
  EXPECT_CALL(*subscriber, publish(_, _)).Times(0);

  doSubscribeTracks(subscriber, kTestNamespace);
  doPublish(publisher, kTestTrackName);
  driveUntil([] { return false; }, 20);

  removeSession(publisher);
  removeSession(subscriber);
  driveIfMultiThread();
}

namespace {
constexpr uint64_t kTestProperty = 0x100;
constexpr uint8_t kTestPriority = 7;
constexpr uint64_t kTestTimeoutMs = 1500;

SubscribeTracks subscribeTracksWithParams(uint64_t version) {
  SubscribeTracks subTracks;
  subTracks.trackNamespacePrefix = kTestNamespace;
  subTracks.includeProperties = false;
  subTracks.params.setMajorVersion(getDraftMajorVersion(version));
  auto add = [&](TrackRequestParamKey key, auto value) {
    auto inserted = subTracks.params.insertParam(Parameter(folly::to_underlying(key), value));
    EXPECT_TRUE(inserted.hasValue()) << folly::to_underlying(key);
  };
  add(TrackRequestParamKey::OBJECT_DELIVERY_TIMEOUT, kTestTimeoutMs);
  add(TrackRequestParamKey::SUBSCRIBER_PRIORITY, uint64_t{kTestPriority});
  add(TrackRequestParamKey::GROUP_ORDER, uint64_t{folly::to_underlying(GroupOrder::NewestFirst)});
  add(TrackRequestParamKey::LOCATION_FILTER, LocationFilter::absoluteStart({2, 0}));
  add(TrackRequestParamKey::AUTHORIZATION_TOKEN, AuthToken{.tokenValue = "secret"});
  return subTracks;
}

void expectCarriesTestParams(const PublishRequest& pub) {
  const auto& params = pub.params;
  EXPECT_EQ(params.size(), 4);
  EXPECT_EQ(
      getFirstIntParam(params, TrackRequestParamKey::OBJECT_DELIVERY_TIMEOUT),
      kTestTimeoutMs
  );
  EXPECT_EQ(getFirstIntParam(params, TrackRequestParamKey::SUBSCRIBER_PRIORITY), kTestPriority);
  EXPECT_EQ(getGroupOrderParam(params), GroupOrder::NewestFirst);
  const auto* filter =
      params.getFirstParam(folly::to_underlying(TrackRequestParamKey::LOCATION_FILTER));
  ASSERT_NE(filter, nullptr);
  EXPECT_EQ(filter->asLocationFilter, LocationFilter::absoluteStart({2, 0}));
}

PublishRequest publishWithProperty(uint64_t value) {
  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.extensions.insertMutableExtension(Extension{kTestProperty, value});
  return pub;
}

// What a subscriber's session was sent.
struct Received {
  folly::Synchronized<std::vector<PublishRequest>> publishes;
  folly::Synchronized<std::vector<uint64_t>> groups;

  bool published() const { return !publishes.rlock()->empty(); }
  bool hasGroup(uint64_t group) const {
    auto locked = groups.rlock();
    return std::find(locked->begin(), locked->end(), group) != locked->end();
  }
};

void recordReceived(
    MockMoQSession& session,
    std::shared_ptr<MockTrackConsumer> consumer,
    Received& received
) {
  ON_CALL(*consumer, objectStream(_, _, _))
      .WillByDefault([&received](const ObjectHeader& header, auto&&...) {
        received.groups.wlock()->push_back(header.group);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      });
  const uint64_t version = session.getNegotiatedVersion();
  ON_CALL(session, publish(_, _))
      .WillByDefault([consumer, version, &received](PublishRequest pub, auto) {
        PublishOk ok{pub.requestID, pub.forward, 128, std::nullopt, LocationFilter::none()};
        ok.params.setMajorVersion(getDraftMajorVersion(version));
        received.publishes.wlock()->push_back(std::move(pub));
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            consumer,
            folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok))
        });
      });
}
} // namespace

// Covers a track published after the SUBSCRIBE_TRACKS and one published before it.
TEST_P(MoqxRelayTracksTest, SubscribeTracksParametersAreCopiedToPublish) {
  Received early;
  Received late;
  auto publisher = createMockSession();
  auto earlySubscriber = createMockSession(kVersionDraft22);
  auto lateSubscriber = createMockSession(kVersionDraft22);
  recordReceived(*earlySubscriber, createMockConsumer(), early);
  recordReceived(*lateSubscriber, createMockConsumer(), late);

  doSubscribeTracks(earlySubscriber, subscribeTracksWithParams(kVersionDraft22));
  publishTrack(publisher, publishWithProperty(1));
  ASSERT_TRUE(driveUntil([&] { return early.published(); }));
  driveUntil([] { return false; }, 20);
  doSubscribeTracks(lateSubscriber, subscribeTracksWithParams(kVersionDraft22));
  ASSERT_TRUE(driveUntil([&] { return late.published(); }));

  for (auto* received : {&early, &late}) {
    const auto publishes = received->publishes.copy();
    ASSERT_EQ(publishes.size(), 1);
    expectCarriesTestParams(publishes[0]);
    EXPECT_FALSE(publishes[0].extensions.getIntExtension(kTestProperty).has_value());
  }

  removeSession(publisher);
  removeSession(earlySubscriber);
  removeSession(lateSubscriber);
  driveIfMultiThread();
}

// PUBLISH cannot carry the subscriber's parameters before draft 22.
TEST_P(MoqxRelayTracksTest, SubscribeTracksParametersStayOutOfOlderPublish) {
  Received received;
  auto publisher = createMockSession();
  auto subscriber = createV18Session();
  recordReceived(*subscriber, createMockConsumer(), received);

  doSubscribeTracks(subscriber, subscribeTracksWithParams(kVersionDraft18));
  publishTrack(publisher, publishWithProperty(1));
  ASSERT_TRUE(driveUntil([&] { return received.published(); }));

  const auto publishes = received.publishes.copy();
  EXPECT_EQ(publishes[0].params.size(), 0);
  EXPECT_EQ(publishes[0].extensions.getIntExtension(kTestProperty), 1);

  removeSession(publisher);
  removeSession(subscriber);
  driveIfMultiThread();
}

TEST_P(MoqxRelayTracksTest, TopTracksPublishCarriesSubscribeTracksParameters) {
  Received received;
  auto publisher = createMockSession();
  auto subscriber = createMockSession(kVersionDraft22);
  recordReceived(*subscriber, createMockConsumer(), received);

  auto subTracks = subscribeTracksWithParams(kVersionDraft22);
  auto inserted = subTracks.params.insertParam(
      TopTracksExtension::encode(TrackFilter{kTestProperty, /*maxSelected=*/1}, kVersionDraft22)
  );
  ASSERT_TRUE(inserted.hasValue());
  doSubscribeTracks(subscriber, std::move(subTracks));
  publishTrack(publisher, publishWithProperty(1));
  ASSERT_TRUE(driveUntil([&] { return received.published(); }));

  expectCarriesTestParams(received.publishes.copy()[0]);

  removeSession(publisher);
  removeSession(subscriber);
  driveIfMultiThread();
}

// One subscriber's filter starts at group 2. Another on the same thread has no filter.
TEST_P(MoqxRelayTracksTest, SubscribeTracksFilterLimitsDeliveredGroups) {
  Received filtered;
  Received whole;
  auto publisher = createMockSession();
  auto filteredSubscriber = createMockSession(kVersionDraft22);
  auto wholeSubscriber = createMockSession(kVersionDraft22);
  recordReceived(*filteredSubscriber, createMockConsumer(), filtered);
  recordReceived(*wholeSubscriber, createMockConsumer(), whole);

  // A subscriber that joins while a local forwarder is being set up is dropped.
  auto consumer = publishTrack(publisher, publishWithProperty(1));
  doSubscribeTracks(filteredSubscriber, subscribeTracksWithParams(kVersionDraft22));
  ASSERT_TRUE(driveUntil([&] { return filtered.published(); }));
  driveUntil([] { return false; }, 20);
  doSubscribeTracks(wholeSubscriber, kTestNamespace);
  ASSERT_TRUE(driveUntil([&] { return whole.published(); }));
  driveUntil([] { return false; }, 20);

  for (uint64_t group = 0; group < 4; ++group) {
    ObjectHeader header;
    header.group = group;
    header.length = 0;
    withSessionContext(publisher, [&] {
      EXPECT_TRUE(consumer->objectStream(header, nullptr, /*lastInGroup=*/false).hasValue());
    });
  }
  ASSERT_TRUE(driveUntil([&] { return whole.hasGroup(3) && filtered.hasGroup(3); }));

  EXPECT_EQ(whole.groups.copy(), (std::vector<uint64_t>{0, 1, 2, 3}));
  EXPECT_EQ(filtered.groups.copy(), (std::vector<uint64_t>{2, 3}));

  consumer.reset();
  removeSession(publisher);
  removeSession(filteredSubscriber);
  removeSession(wholeSubscriber);
  driveIfMultiThread();
}

// The filter starts at group 2 and the track's Largest Object is in group 10.
TEST_P(MoqxRelayTracksTest, SubscribeTracksFilterBehindLargestPassesLateObjects) {
  Received received;
  auto publisher = createMockSession();
  auto subscriber = createMockSession(kVersionDraft22);
  recordReceived(*subscriber, createMockConsumer(), received);

  auto pub = publishWithProperty(1);
  pub.largest = AbsoluteLocation{10, 0};
  auto consumer = publishTrack(publisher, std::move(pub));
  doSubscribeTracks(subscriber, subscribeTracksWithParams(kVersionDraft22));
  ASSERT_TRUE(driveUntil([&] { return received.published(); }));
  driveUntil([] { return false; }, 20);

  for (uint64_t group : {1, 5, 11}) {
    ObjectHeader header;
    header.group = group;
    header.length = 0;
    withSessionContext(publisher, [&] {
      EXPECT_TRUE(consumer->objectStream(header, nullptr, /*lastInGroup=*/false).hasValue());
    });
  }
  ASSERT_TRUE(driveUntil([&] { return received.hasGroup(11); }));

  EXPECT_EQ(received.groups.copy(), (std::vector<uint64_t>{5, 11}));

  consumer.reset();
  removeSession(publisher);
  removeSession(subscriber);
  driveIfMultiThread();
}

INSTANTIATE_TEST_SUITE_P(
    AllModes,
    MoqxRelayTracksTest,
    ::testing::Values(RelayMode::SingleThread, RelayMode::MultiThread, RelayMode::LocalForwarderMT),
    [](const ::testing::TestParamInfo<RelayMode>& info) -> std::string {
      switch (info.param) {
      case RelayMode::SingleThread:
        return "SingleThread";
      case RelayMode::MultiThread:
        return "MultiThread";
      case RelayMode::LocalForwarderMT:
        return "LocalForwarderMT";
      }
      return "Unknown";
    }
);

} // namespace openmoq::moqx::test
