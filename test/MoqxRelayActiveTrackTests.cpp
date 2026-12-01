/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayTestFixture.h"

namespace openmoq::moqx::test {

namespace {

const FullTrackName kSiblingTrackName{kTestNamespace, "track2"};

// Counts the REQUEST_UPDATEs that pause the upstream subscription.
void countPauses(
    const std::shared_ptr<NiceMock<MockSubscriptionHandle>>& handle,
    std::atomic<int>& pauses
) {
  ON_CALL(*handle, requestUpdateCalled(_)).WillByDefault([&pauses](const RequestUpdate& update) {
    if (update.forward.has_value() && !*update.forward) {
      pauses.fetch_add(1);
    }
  });
}

} // namespace

// kTestTrackName is active; kSiblingTrackName, in the same namespace, is not.
class MoQRelayActiveTrackTest : public MoQRelayTest {
protected:
  void SetUp() override {
    MoQRelayTest::SetUp();
    resetRelay(config::CacheConfig{.maxCachedTracks = 10});
    relay_->setAllowedNamespacePrefix(kAllowedPrefix);
    relay_->setActiveTracks({config::ActiveTrackRule{
        .namespaceSegments = kTestNamespace.trackNamespace,
        .namespaceMatchMode = auth::MatchRuleType::Exact,
        .trackName = kTestTrackName.trackName,
        .trackMatchMode = auth::MatchRuleType::Exact,
    }});
  }

  void drive() {
    for (int i = 0; i < 20; ++i) {
      exec_->drive();
      driveIfMultiThread();
    }
  }

  // The Forward State of the PUBLISH_OK the relay answers with.
  bool publishOkForward(
      const std::shared_ptr<MoQSession>& session,
      const FullTrackName& ftn,
      std::shared_ptr<Publisher::SubscriptionHandle> handle
  ) {
    bool forward = false;
    withSessionContext(session, [&]() {
      PublishRequest pub;
      pub.fullTrackName = ftn;
      auto res = subscriberInterface()->publish(std::move(pub), std::move(handle));
      ASSERT_TRUE(res.hasValue());
      getOrCreateMockState(session)->publishConsumers.push_back(res->consumer);
      auto reply = folly::coro::blockingWait(std::move(res->reply), exec_.get());
      ASSERT_TRUE(reply.hasValue());
      forward = reply->forward;
    });
    return forward;
  }

  std::shared_ptr<SubscriptionHandle> subscribe(
      const std::shared_ptr<MoQSession>& session,
      const FullTrackName& ftn,
      RequestID requestID,
      bool forward,
      std::shared_ptr<TrackConsumer> consumer
  ) {
    auto sub = makeSubscribeRequest(requestID, ftn);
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
};

TEST_P(MoQRelayActiveTrackTest, PublishIsAnsweredUnpausedWithNoSubscriber) {
  auto publisher = createMockSession();
  EXPECT_TRUE(publishOkForward(publisher, kTestTrackName, makePublishHandle()));
  EXPECT_FALSE(publishOkForward(publisher, kSiblingTrackName, makePublishHandle()));

  removeSession(publisher);
  driveIfMultiThread();
}

TEST_P(MoQRelayActiveTrackTest, PublishIsNotPausedWhenItsSubscribersPauseOrLeave) {
  auto publisher = createMockSession();
  auto activeHandle = makePublishHandle();
  auto siblingHandle = makePublishHandle();
  std::atomic<int> activePauses{0};
  std::atomic<int> siblingPauses{0};
  countPauses(activeHandle, activePauses);
  countPauses(siblingHandle, siblingPauses);
  ASSERT_NE(doPublishWithHandle(publisher, kTestTrackName, activeHandle), nullptr);
  ASSERT_NE(doPublishWithHandle(publisher, kSiblingTrackName, siblingHandle), nullptr);

  // Each track gets a forwarding and a paused subscriber. The forwarding one leaves first, then
  // the paused one.
  auto forwarding = createMockSession();
  auto paused = createMockSession();
  uint64_t requestID = 0;
  for (const auto* ftn : {&kTestTrackName, &kSiblingTrackName}) {
    ASSERT_NE(
        subscribe(forwarding, *ftn, RequestID(requestID), true, createMockConsumer()),
        nullptr
    );
    ASSERT_NE(subscribe(paused, *ftn, RequestID(requestID), false, createMockConsumer()), nullptr);
    requestID += 2;
  }
  drive();
  removeSession(forwarding);
  drive();
  removeSession(paused);
  drive();

  EXPECT_EQ(activePauses.load(), 0);
  EXPECT_GT(siblingPauses.load(), 0);

  removeSession(publisher);
  driveIfMultiThread();
}

// A paused standby subscriber starts the flow, and the flow outlives it until the publisher ends
// the track.
TEST_P(MoQRelayActiveTrackTest, PausedSubscribePullsUnpausedAndTheTrackOutlivesIt) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);

  SubscribeOk ok;
  ok.requestID = RequestID(1);
  ok.trackAlias = TrackAlias(1);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  auto upstreamHandle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  std::atomic<int> pauses{0};
  std::atomic<int> unsubscribes{0};
  countPauses(upstreamHandle, pauses);
  ON_CALL(*upstreamHandle, unsubscribe()).WillByDefault([&unsubscribes]() {
    unsubscribes.fetch_add(1);
  });
  std::shared_ptr<TrackConsumer> upstreamConsumer;
  std::atomic<bool> upstreamForward{false};
  // Once: the later subscriber joins the same upstream subscription.
  EXPECT_CALL(*publisher, subscribe(_, _))
      .WillOnce([&](const SubscribeRequest& req, std::shared_ptr<TrackConsumer> consumer) {
        upstreamForward.store(req.forward);
        upstreamConsumer = std::move(consumer);
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(upstreamHandle)
        );
      });

  auto standby = createMockSession();
  ASSERT_NE(subscribe(standby, kTestTrackName, RequestID(0), false, createMockConsumer()), nullptr);
  ASSERT_NE(upstreamConsumer, nullptr);
  EXPECT_TRUE(upstreamForward.load());

  removeSession(standby);
  drive();
  EXPECT_EQ(unsubscribes.load(), 0);
  EXPECT_EQ(pauses.load(), 0);

  // Objects keep reaching the cache with no subscriber.
  auto group0 = upstreamConsumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(group0.hasValue()) << group0.error().describe();
  EXPECT_TRUE(group0.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE(group0.value()->endOfSubgroup().hasValue());
  drive();

  EXPECT_CALL(*publisher, fetch(_, _)).Times(0);
  auto fetchSession = createMockSession();
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, object(0, _, 0, _, _, _, _))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(fetchSession, [&]() {
    Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{0, 1});
    auto res = folly::coro::blockingWait(
        publisherInterface()->fetch(std::move(fetch), fetchConsumer),
        exec_.get()
    );
    ASSERT_TRUE(res.hasValue()) << res.error().reasonPhrase;
  });
  drive();

  auto viewer = createMockSession();
  auto consumer = createMockConsumer();
  auto sg = createMockSubgroupConsumer();
  std::atomic<bool> gotGroup1{false};
  EXPECT_CALL(*consumer, beginSubgroup(1, 0, _, _))
      .WillOnce([&sg, &gotGroup1](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        gotGroup1.store(true);
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(sg);
      });
  ASSERT_NE(subscribe(viewer, kTestTrackName, RequestID(1), true, consumer), nullptr);

  auto group1 = upstreamConsumer->beginSubgroup(1, 0, 0);
  ASSERT_TRUE(group1.hasValue());
  EXPECT_TRUE(group1.value()->endOfSubgroup().hasValue());
  EXPECT_TRUE(driveUntil([&] { return gotGroup1.load(); }));

  // The publisher ends the track.
  upstreamConsumer->publishDone(
      {RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "publisher ended the track"}
  );
  drive();
  EXPECT_EQ(pauses.load(), 0);

  removeSession(viewer);
  removeSession(fetchSession);
  removeSession(publisher);
  driveIfMultiThread();
}

INSTANTIATE_TEST_SUITE_P(
    AllModes,
    MoQRelayActiveTrackTest,
    ::testing::Values(RelayMode::SingleThread, RelayMode::MultiThread, RelayMode::LocalForwarderMT),
    [](const ::testing::TestParamInfo<RelayMode>& info) {
      std::ostringstream os;
      PrintTo(info.param, &os);
      return os.str();
    }
);

} // namespace openmoq::moqx::test
