/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// A track the relay pulls with its own SUBSCRIBE reaches namespace subscribers as a PUBLISH.

#include "MoqxRelayTestFixture.h"

#include <mutex>

namespace openmoq::moqx::test {

namespace {

constexpr uint64_t kTestExtensionType = 0xA0;
const AbsoluteLocation kUpstreamLargest{5, 2};

} // namespace

class MoQRelayPulledTrackTest : public MoQRelayTest {
protected:
  void drive() {
    for (int i = 0; i < 20; ++i) {
      exec_->drive();
      driveIfMultiThread();
    }
  }

  // The upstream side of the pulled track.
  struct Upstream {
    std::shared_ptr<NiceMock<MockSubscriptionHandle>> handle;
    std::atomic<int> unsubscribes{0};
    std::atomic<int> pauses{0};
    std::atomic<int> resumes{0};
    std::atomic<bool> forward{false};
    std::shared_ptr<TrackConsumer> consumer;
  };

  // The publisher answers one SUBSCRIBE with a Largest, a group order and an extension.
  void
  expectUpstreamSubscribe(const std::shared_ptr<MockMoQSession>& publisher, Upstream& upstream) {
    SubscribeOk ok;
    ok.requestID = RequestID(1);
    ok.trackAlias = TrackAlias(1);
    ok.expires = std::chrono::milliseconds(0);
    ok.groupOrder = GroupOrder::NewestFirst;
    ok.largest = kUpstreamLargest;
    ok.extensions.insertMutableExtension(
        Extension{kPublisherGroupOrderExtensionType, folly::to_underlying(GroupOrder::NewestFirst)}
    );
    ok.extensions.insertMutableExtension(Extension{kTestExtensionType, 7});
    upstream.handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
    ON_CALL(*upstream.handle, requestUpdateResult())
        .WillByDefault(Return(folly::makeExpected<RequestError>(RequestOk{})));
    ON_CALL(*upstream.handle, requestUpdateCalled(_))
        .WillByDefault([&upstream](const RequestUpdate& update) {
          if (update.forward.has_value()) {
            (*update.forward ? upstream.resumes : upstream.pauses).fetch_add(1);
          }
        });
    ON_CALL(*upstream.handle, unsubscribe(_)).WillByDefault([&upstream]() {
      upstream.unsubscribes.fetch_add(1);
    });
    EXPECT_CALL(*publisher, subscribe(_, _))
        .WillOnce([&upstream](
                      const SubscribeRequest& req,
                      std::shared_ptr<TrackConsumer> consumer
                  ) {
          upstream.forward.store(req.forward);
          upstream.consumer = std::move(consumer);
          return folly::coro::makeTask<Publisher::SubscribeResult>(
              folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(upstream.handle)
          );
        });
  }

  // The PUBLISHes the relay sends one session, and what reaches the track they open.
  struct Published {
    std::mutex mutex;
    std::vector<PublishRequest> requests;
    std::atomic<int> count{0};
    std::atomic<bool> gotGroup6{false};
    std::atomic<bool> ended{false};
    std::shared_ptr<MockTrackConsumer> consumer;
    std::shared_ptr<MockSubgroupConsumer> subgroup;

    PublishRequest only() {
      std::lock_guard<std::mutex> guard(mutex);
      EXPECT_EQ(requests.size(), 1);
      return requests.empty() ? PublishRequest{} : requests.front();
    }
  };

  void capturePublishes(const std::shared_ptr<MockMoQSession>& session, Published& published) {
    published.consumer = createMockConsumer();
    published.subgroup = createMockSubgroupConsumer();
    ON_CALL(*published.consumer, publishDone(_)).WillByDefault([&published](const PublishDone&) {
      published.ended.store(true);
      return folly::makeExpected<MoQPublishError>(folly::unit);
    });
    ON_CALL(*published.consumer, beginSubgroup(6, 0, _, _))
        .WillByDefault([&published](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
          published.gotGroup6.store(true);
          return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(
              published.subgroup
          );
        });
    ON_CALL(*session, publish(_, _))
        .WillByDefault(
            [this, key = session.get(), &published](
                PublishRequest pub,
                std::shared_ptr<Publisher::SubscriptionHandle> handle
            ) -> Subscriber::PublishResult {
              peerHandles_[key] = std::move(handle);
              PublishOk ok{
                  pub.requestID,
                  /*forward=*/pub.forward,
                  /*priority=*/128,
                  std::nullopt,
                  LocationFilter::nextObject()
              };
              {
                std::lock_guard<std::mutex> guard(published.mutex);
                published.requests.push_back(std::move(pub));
              }
              published.count.fetch_add(1);
              return Subscriber::PublishConsumerAndReplyTask{
                  published.consumer,
                  folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok))
              };
            }
        );
  }

  std::shared_ptr<MockMoQSession> createV18Session() {
    auto session = std::make_shared<NiceMock<MockMoQSession>>(exec_);
    ON_CALL(*session, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft18));
    getOrCreateMockState(session);
    return session;
  }

  std::shared_ptr<Publisher::SubscribeTracksHandle>
  subscribeTracks(const std::shared_ptr<MoQSession>& session) {
    SubscribeTracks subTracks;
    subTracks.trackNamespacePrefix = kTestNamespace;
    subTracks.forward = true;
    auto res = withSessionContext(session, [&]() {
      return folly::coro::blockingWait(
          publisherInterface()->subscribeTracks(std::move(subTracks)),
          exec_.get()
      );
    });
    EXPECT_TRUE(res.hasValue());
    return res.hasValue() ? *res : nullptr;
  }

  std::shared_ptr<SubscriptionHandle> subscribe(
      const std::shared_ptr<MoQSession>& session,
      RequestID requestID,
      bool forward,
      std::shared_ptr<TrackConsumer> consumer
  ) {
    auto sub = makeSubscribeRequest(requestID, kTestTrackName);
    sub.forward = forward;
    std::shared_ptr<SubscriptionHandle> handle;
    withSessionContext(session, [&]() {
      auto res = folly::coro::blockingWait(
          publisherInterface()->subscribe(std::move(sub), std::move(consumer)),
          exec_.get()
      );
      ASSERT_TRUE(res.hasValue()) << res.error().reasonPhrase;
      handle = *res;
      getOrCreateMockState(session)->subscribeHandles.push_back(handle);
    });
    return handle;
  }

  // Each PUBLISH of the pulled track carries the upstream SUBSCRIBE_OK's track state.
  static void expectUpstreamTrackState(const PublishRequest& pub) {
    EXPECT_EQ(pub.fullTrackName, kTestTrackName);
    EXPECT_EQ(pub.groupOrder, GroupOrder::NewestFirst);
    EXPECT_EQ(pub.largest, std::optional<AbsoluteLocation>(kUpstreamLargest));
    EXPECT_EQ(pub.extensions.getIntExtension(kTestExtensionType), std::optional<uint64_t>(7));
  }
};

// (a) Namespace subscribers present when the pull goes live get a PUBLISH for it.
TEST_P(MoQRelayPulledTrackTest, PulledTrackIsPublishedToExistingNamespaceSubscribers) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, true), nullptr);

  auto tracksViewer = createV18Session();
  Published tracksPublished;
  capturePublishes(tracksViewer, tracksPublished);
  auto tracksHandle = subscribeTracks(tracksViewer);
  ASSERT_NE(tracksHandle, nullptr);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  ASSERT_TRUE(driveUntil([&] {
    return nsPublished.count.load() > 0 && tracksPublished.count.load() > 0;
  }));
  drive();
  expectUpstreamTrackState(nsPublished.only());
  expectUpstreamTrackState(tracksPublished.only());

  tracksHandle->unsubscribeTracks();
  // A closing session ends the PUBLISHes it was sent; these mock sessions do not.
  peerUnsubscribe(tracksViewer);
  peerUnsubscribe(nsViewer);
  removeSession(viewer);
  removeSession(tracksViewer);
  removeSession(nsViewer);
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// (b) A namespace subscriber that arrives after the pull went live gets a PUBLISH for it.
TEST_P(MoQRelayPulledTrackTest, LaterNamespaceSubscribersGetThePulledTrack) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  drive();

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, true), nullptr);

  auto tracksViewer = createV18Session();
  Published tracksPublished;
  capturePublishes(tracksViewer, tracksPublished);
  auto tracksHandle = subscribeTracks(tracksViewer);
  ASSERT_NE(tracksHandle, nullptr);

  ASSERT_TRUE(driveUntil([&] {
    return nsPublished.count.load() > 0 && tracksPublished.count.load() > 0;
  }));
  drive();
  expectUpstreamTrackState(nsPublished.only());
  expectUpstreamTrackState(tracksPublished.only());

  tracksHandle->unsubscribeTracks();
  // A closing session ends the PUBLISHes it was sent; these mock sessions do not.
  peerUnsubscribe(tracksViewer);
  peerUnsubscribe(nsViewer);
  removeSession(viewer);
  removeSession(tracksViewer);
  removeSession(nsViewer);
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// (c) A session that SUBSCRIBEs to the track and also subscribes to its namespace, in either
// order, is sent the track once: by its SUBSCRIBE.
TEST_P(MoQRelayPulledTrackTest, ASubscribedSessionIsNotAlsoSentAPublish) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto namespaceFirst = createMockSession();
  Published namespaceFirstPublished;
  capturePublishes(namespaceFirst, namespaceFirstPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(namespaceFirst, kTestNamespace, true), nullptr);
  ASSERT_NE(subscribe(namespaceFirst, RequestID(0), true, createMockConsumer()), nullptr);
  drive();

  auto subscribeFirst = createMockSession();
  Published subscribeFirstPublished;
  capturePublishes(subscribeFirst, subscribeFirstPublished);
  ASSERT_NE(subscribe(subscribeFirst, RequestID(0), true, createMockConsumer()), nullptr);
  ASSERT_NE(doSubscribeNamespaceWithForward(subscribeFirst, kTestNamespace, true), nullptr);
  drive();

  EXPECT_EQ(namespaceFirstPublished.count.load(), 0);
  EXPECT_EQ(subscribeFirstPublished.count.load(), 0);

  removeSession(subscribeFirst);
  removeSession(namespaceFirst);
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// (d) When its last subscriber leaves, the pulled track is unsubscribed upstream and later
// namespace subscribers are not sent it.
TEST_P(MoQRelayPulledTrackTest, LastSubscriberLeavingWithdrawsThePulledTrack) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  drive();
  removeSession(viewer);
  ASSERT_TRUE(driveUntil([&] { return upstream.unsubscribes.load() == 1; }));
  verifyOnRelayExec([&] {
    EXPECT_TRUE(relay_->matchTracks(kTestNamespace, &kTestTrackName.trackName, 1).tracks.empty());
  });

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, true), nullptr);
  drive();
  EXPECT_EQ(nsPublished.count.load(), 0);

  removeSession(nsViewer);
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// (e) The upstream's PUBLISH_DONE ends the namespace subscriber's PUBLISH, and later namespace
// subscribers are not sent the track.
TEST_P(MoQRelayPulledTrackTest, UpstreamPublishDoneEndsThePublishedTrack) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, true), nullptr);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  ASSERT_TRUE(driveUntil([&] { return nsPublished.count.load() == 1; }));
  drive();

  upstream.consumer->publishDone(
      {RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "publisher ended the track"}
  );
  ASSERT_TRUE(driveUntil([&] { return nsPublished.ended.load(); }));
  drive();

  auto nsLate = createMockSession();
  Published nsLatePublished;
  capturePublishes(nsLate, nsLatePublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsLate, kTestNamespace, true), nullptr);
  drive();
  EXPECT_EQ(nsLatePublished.count.load(), 0);

  removeSession(nsLate);
  removeSession(viewer);
  removeSession(nsViewer);
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// (f, g) The namespace subscriber keeps the pulled track after the SUBSCRIBE that pulled it
// leaves, and its Forward State drives the upstream's.
TEST_P(MoQRelayPulledTrackTest, NamespaceSubscriberKeepsThePulledTrackAndDrivesForward) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, false), nullptr);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  EXPECT_TRUE(upstream.forward.load());
  ASSERT_TRUE(driveUntil([&] { return nsPublished.count.load() == 1; }));
  EXPECT_FALSE(nsPublished.only().forward);
  drive();

  // Only the paused namespace subscriber remains.
  removeSession(viewer);
  ASSERT_TRUE(driveUntil([&] { return upstream.pauses.load() == 1; }));
  drive();
  EXPECT_EQ(upstream.unsubscribes.load(), 0);
  EXPECT_EQ(upstream.resumes.load(), 0);

  auto handle = peerHandle(nsViewer);
  ASSERT_NE(handle, nullptr);
  RequestUpdate update;
  update.requestID = RequestID(0);
  update.forward = true;
  withSessionContext(nsViewer, [&]() {
    auto res = folly::coro::blockingWait(handle->requestUpdate(std::move(update)), exec_.get());
    EXPECT_TRUE(res.hasValue());
  });
  ASSERT_TRUE(driveUntil([&] { return upstream.resumes.load() == 1; }));

  auto group = upstream.consumer->beginSubgroup(6, 0, 0);
  ASSERT_TRUE(group.hasValue()) << group.error().describe();
  EXPECT_TRUE(group.value()->endOfSubgroup().hasValue());
  EXPECT_TRUE(driveUntil([&] { return nsPublished.gotGroup6.load(); }));
  EXPECT_EQ(upstream.unsubscribes.load(), 0);

  handle.reset();
  peerUnsubscribe(nsViewer);
  ASSERT_TRUE(driveUntil([&] { return upstream.unsubscribes.load() == 1; }));
  removeSession(nsViewer);
  removeSession(publisher);
  driveIfMultiThread();
}

// LocalForwarder: the fan-out reaches the subscriber's thread while that thread's SUBSCRIBE is
// still setting the track up. The namespace subscriber there waits for it, and the subscribing
// session is not also sent a PUBLISH.
TEST_P(MoQRelayPulledTrackTest, FanoutWaitsForASubscribeSettingUpOnItsThread) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "per-thread forwarder setup is LocalForwarder-only";
  }
  auto& aux = makeAuxExec("publisher");
  auto publisher = createMockSessionOn(aux.exec);
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, true), nullptr);

  auto viewer = createMockSession();
  Published viewerPublished;
  capturePublishes(viewer, viewerPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(viewer, kTestNamespace, true), nullptr);
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);

  ASSERT_TRUE(driveUntil([&] { return nsPublished.count.load() == 1; }));
  drainExecs(10);
  expectUpstreamTrackState(nsPublished.only());
  EXPECT_EQ(viewerPublished.count.load(), 0);

  peerUnsubscribe(nsViewer);
  removeSession(viewer);
  removeSession(nsViewer);
  drainExecs(10);
  removeSession(publisher);
  drainExecs(10);
}

// A relay peer reaches a pulled track through its namespace route, so it is not sent a PUBLISH
// for one: not when the pull goes live, and not when the peer subscribes later.
TEST_P(MoQRelayPulledTrackTest, PulledTrackIsNotPublishedToARelayPeer) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 0}, "", /*relayHopID=*/900);
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);

  auto earlyPeer = createMockSession();
  negotiateCluster(*earlyPeer, /*peerHop=*/100);
  Published earlyPeerPublished;
  capturePublishes(earlyPeer, earlyPeerPublished);
  auto earlyPeerHandle = subscribeTracks(earlyPeer);
  ASSERT_NE(earlyPeerHandle, nullptr);

  // A client session shows that the PUBLISH went out.
  auto client = createV18Session();
  Published clientPublished;
  capturePublishes(client, clientPublished);
  auto clientHandle = subscribeTracks(client);
  ASSERT_NE(clientHandle, nullptr);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  ASSERT_TRUE(driveUntil([&] { return clientPublished.count.load() == 1; }));

  auto latePeer = createMockSession();
  negotiateCluster(*latePeer, /*peerHop=*/200);
  Published latePeerPublished;
  capturePublishes(latePeer, latePeerPublished);
  auto latePeerHandle = subscribeTracks(latePeer);
  ASSERT_NE(latePeerHandle, nullptr);
  drive();

  EXPECT_EQ(earlyPeerPublished.count.load(), 0);
  EXPECT_EQ(latePeerPublished.count.load(), 0);

  latePeerHandle->unsubscribeTracks();
  earlyPeerHandle->unsubscribeTracks();
  clientHandle->unsubscribeTracks();
  peerUnsubscribe(client);
  removeSession(viewer);
  removeSession(client);
  removeSession(latePeer);
  removeSession(earlyPeer);
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// The session the track is pulled from is not sent the track back.
TEST_P(MoQRelayPulledTrackTest, PulledTrackIsNotPublishedToItsUpstreamSession) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(publisher, upstream);
  Published publisherPublished;
  capturePublishes(publisher, publisherPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(publisher, kTestNamespace, true), nullptr);

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, true), nullptr);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  ASSERT_TRUE(driveUntil([&] { return nsPublished.count.load() == 1; }));
  drive();
  EXPECT_EQ(publisherPublished.count.load(), 0);

  peerUnsubscribe(nsViewer);
  removeSession(viewer);
  removeSession(nsViewer);
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// A PUBLISH for a track the relay already pulls leaves the track published: the pull's
// subscriber leaving does not withdraw it, and a later namespace subscriber is sent it once.
TEST_P(MoQRelayPulledTrackTest, PublishForAPulledTrackKeepsItsPublication) {
  auto puller = createMockSession();
  doPublishNamespace(puller, kTestNamespace);
  Upstream upstream;
  expectUpstreamSubscribe(puller, upstream);

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, RequestID(0), true, createMockConsumer()), nullptr);
  drive();

  auto publisher = createMockSession();
  auto publishConsumer = doPublish(publisher, kTestTrackName);
  ASSERT_NE(publishConsumer, nullptr);
  drive();
  removeSession(viewer);
  drive();

  auto nsViewer = createMockSession();
  Published nsPublished;
  capturePublishes(nsViewer, nsPublished);
  ASSERT_NE(doSubscribeNamespaceWithForward(nsViewer, kTestNamespace, true), nullptr);
  ASSERT_TRUE(driveUntil([&] { return nsPublished.count.load() == 1; }));

  peerUnsubscribe(nsViewer);
  removeSession(nsViewer);
  removeSession(publisher);
  drive();
  removeSession(puller);
  driveIfMultiThread();
}

INSTANTIATE_TEST_SUITE_P(
    AllModes,
    MoQRelayPulledTrackTest,
    ::testing::Values(RelayMode::SingleThread, RelayMode::MultiThread, RelayMode::LocalForwarderMT),
    [](const ::testing::TestParamInfo<RelayMode>& info) {
      std::ostringstream os;
      PrintTo(info.param, &os);
      return os.str();
    }
);

} // namespace openmoq::moqx::test
