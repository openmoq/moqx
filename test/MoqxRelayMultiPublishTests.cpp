/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// A second PUBLISH for a live track joins its TrackSplice instead of replacing the first.

#include "MoqxRelayTestFixture.h"
#include <folly/synchronization/Baton.h>

namespace openmoq::moqx::test {

namespace {

PublishDone trackEnded() {
  return PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"};
}

} // namespace

class MultiPublishTest : public MoQRelayTest {
protected:
  // A subscriber whose subgroups all go to sg.
  std::shared_ptr<MockTrackConsumer> subscriberConsumer(std::shared_ptr<MockSubgroupConsumer> sg) {
    ON_CALL(*sg, object(_, _, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    auto consumer = createMockConsumer();
    ON_CALL(*consumer, beginSubgroup(_, _, _, _))
        .WillByDefault(Return(
            folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(sg))
        ));
    return consumer;
  }

  // Sends one object in its own subgroup of group, then ends the subgroup.
  void sendGroup(const std::shared_ptr<TrackConsumer>& publisher, uint64_t group) {
    auto sg = publisher->beginSubgroup(group, 0, 0);
    ASSERT_TRUE(sg.hasValue());
    driveIfMultiThread();
    EXPECT_TRUE(sg.value()->object(0, nullptr, {}, false).hasValue());
    driveIfMultiThread();
    EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
    driveIfMultiThread();
  }

  void drain() {
    for (int i = 0; i < 5; ++i) {
      exec_->drive();
      driveIfMultiThread();
    }
  }

  // publisher answers one SUBSCRIBE with OK, or with an error if fail is set, and keeps its
  // consumer.
  // The handle the relay gets back, if handle is set.
  void expectUpstreamSubscribe(
      const std::shared_ptr<MockMoQSession>& publisher,
      std::shared_ptr<TrackConsumer>& consumer,
      bool fail = false,
      std::shared_ptr<NiceMock<MockSubscriptionHandle>>* handle = nullptr
  ) {
    SubscribeOk ok;
    ok.trackAlias = TrackAlias(1);
    ok.expires = std::chrono::milliseconds(0);
    ok.groupOrder = GroupOrder::OldestFirst;
    auto upstreamHandle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
    ON_CALL(*upstreamHandle, requestUpdateResult())
        .WillByDefault(Return(folly::makeExpected<RequestError>(RequestOk{})));
    if (handle) {
      *handle = upstreamHandle;
    }
    EXPECT_CALL(*publisher, subscribe(_, _))
        .WillOnce(
            [&consumer, fail, upstreamHandle](
                SubscribeRequest req,
                std::shared_ptr<TrackConsumer> c
            ) -> folly::coro::Task<Publisher::SubscribeResult> {
              if (fail) {
                co_return folly::makeUnexpected(
                    SubscribeError{req.requestID, SubscribeErrorCode::INTERNAL_ERROR, "refused"}
                );
              }
              consumer = std::move(c);
              co_return upstreamHandle;
            }
        );
  }
};

TEST_P(MultiPublishTest, SecondPublishJoinsAndEachObjectArrivesOnce) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  auto h1 = makePublishHandle();
  auto h2 = makePublishHandle();
  EXPECT_CALL(*h1, unsubscribe(_)).Times(0);
  EXPECT_CALL(*h2, unsubscribe(_)).Times(0);

  auto sg = createMockSubgroupConsumer();
  EXPECT_CALL(*sg, object(0, _, _, _)).Times(1);
  auto consumer = subscriberConsumer(sg);
  EXPECT_CALL(*consumer, beginSubgroup(0, 0, _, _)).Times(1);

  auto c1 = doPublishWithHandle(p1, kTestTrackName, h1);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  auto c2 = doPublishWithHandle(p2, kTestTrackName, h2);
  ASSERT_TRUE(c1 && c2);

  // Both send the same subgroup at once.
  auto sg1 = c1->beginSubgroup(0, 0, 0);
  auto sg2 = c2->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg1.hasValue() && sg2.hasValue());
  driveIfMultiThread();
  for (const auto& publisherSg : {sg1.value(), sg2.value()}) {
    EXPECT_TRUE(publisherSg->object(0, nullptr, {}, false).hasValue());
    driveIfMultiThread();
  }
  EXPECT_TRUE(sg1.value()->endOfSubgroup().hasValue());
  driveIfMultiThread();
  // The subgroup is complete, so the splice may refuse the second copy's end.
  (void)sg2.value()->endOfSubgroup();
  driveIfMultiThread();
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h1.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h2.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

TEST_P(MultiPublishTest, FirstPublisherLeavingKeepsTheTrack) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();

  auto sg = createMockSubgroupConsumer();
  auto consumer = subscriberConsumer(sg);
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);
  EXPECT_CALL(*consumer, beginSubgroup(1, 0, _, _)).Times(1);

  auto c1 = doPublish(p1, kTestTrackName, /*addToState=*/false);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  auto c2 = doPublish(p2, kTestTrackName);
  ASSERT_TRUE(c1 && c2);

  EXPECT_TRUE(c1->publishDone(trackEnded()).hasValue());
  drain();
  sendGroup(c2, 1);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

TEST_P(MultiPublishTest, LastPublisherLeavingEndsTheTrack) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, publishDone(_)).Times(1);

  auto c1 = doPublish(p1, kTestTrackName, /*addToState=*/false);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  auto c2 = doPublish(p2, kTestTrackName, /*addToState=*/false);
  ASSERT_TRUE(c1 && c2);

  EXPECT_TRUE(c1->publishDone(trackEnded()).hasValue());
  EXPECT_TRUE(c2->publishDone(trackEnded()).hasValue());
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));

  // The track is gone, so a new PUBLISH starts it again rather than joining.
  auto p3 = createMockSession();
  EXPECT_NE(doPublish(p3, kTestTrackName), nullptr);

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  removeSession(p3);
  driveIfMultiThread();
}

TEST_P(MultiPublishTest, PublisherPastTheLimitEvictsTheLongestIdle) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto p3 = createMockSession();
  auto sub = createMockSession();
  auto h1 = makePublishHandle();
  auto h2 = makePublishHandle();
  auto h3 = makePublishHandle();
  // The default limit is 2. p1 has not sent anything since p2 joined.
  EXPECT_CALL(*h1, unsubscribe(_)).Times(1);
  EXPECT_CALL(*h2, unsubscribe(_)).Times(0);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  doPublishWithHandle(p1, kTestTrackName, h1);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  auto c2 = doPublishWithHandle(p2, kTestTrackName, h2);
  sendGroup(c2, 0);
  doPublishWithHandle(p3, kTestTrackName, h3);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h1.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h2.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  removeSession(p3);
  driveIfMultiThread();
}

TEST_P(MultiPublishTest, ForwardChangesReachEveryPublisher) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  auto h1 = makePublishHandle();
  auto h2 = makePublishHandle();

  doPublishWithHandle(p1, kTestTrackName, h1);
  auto subHandle = subscribeToTrack(
      sub,
      kTestTrackName,
      createMockConsumer(),
      RequestID(1),
      /*addToState=*/false
  );
  doPublishWithHandle(p2, kTestTrackName, h2);
  drain();

  // The last subscriber leaving pauses both publishers.
  for (const auto& handle : {h1, h2}) {
    EXPECT_CALL(*handle, requestUpdateCalled(_)).WillOnce([](const RequestUpdate& update) {
      ASSERT_TRUE(update.forward.has_value());
      EXPECT_FALSE(*update.forward);
    });
  }
  subHandle->unsubscribe();
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h1.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h2.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

TEST_P(MultiPublishTest, SameSessionPublishesTwiceOnlyFromDraft22) {
  auto old = createMockSession();
  doPublish(old, kTestTrackName);
  withSessionContext(old, [&] {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    // MultiThread mode answers through the reply.
    auto error = res.hasError() ? res.error()
                                : folly::coro::blockingWait(
                                      folly::coro::co_withExecutor(
                                          static_cast<folly::DrivableExecutor*>(exec_.get()),
                                          std::move(res->reply)
                                      ),
                                      exec_.get()
                                  )
                                      .error();
    EXPECT_EQ(error.errorCode, PublishErrorCode::DUPLICATE_SUBSCRIPTION);
  });

  const FullTrackName other{kTestNamespace, "other"};
  auto current = createMockSession(kVersionDraft22);
  doPublish(current, other);
  EXPECT_NE(doPublish(current, other), nullptr);

  removeSession(old);
  removeSession(current);
  driveIfMultiThread();
}

// A pulled track is subscribed at every local route of its namespace, and each object reaches
// the subscriber once.
TEST_P(MultiPublishTest, PulledTrackSubscribesEveryRoute) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  std::shared_ptr<TrackConsumer> up2;
  expectUpstreamSubscribe(p1, up1);
  expectUpstreamSubscribe(p2, up2);
  doPublishNamespace(p1, kTestNamespace);
  doPublishNamespace(p2, kTestNamespace);

  auto sg = createMockSubgroupConsumer();
  EXPECT_CALL(*sg, object(0, _, _, _)).Times(1);
  auto consumer = subscriberConsumer(sg);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  ASSERT_TRUE(driveUntil([&] { return up1 && up2; }));

  auto sg1 = up1->beginSubgroup(0, 0, 0);
  auto sg2 = up2->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg1.hasValue() && sg2.hasValue());
  driveIfMultiThread();
  for (const auto& upstreamSg : {sg1.value(), sg2.value()}) {
    EXPECT_TRUE(upstreamSg->object(0, nullptr, {}, false).hasValue());
    driveIfMultiThread();
  }
  EXPECT_TRUE(sg1.value()->endOfSubgroup().hasValue());
  (void)sg2.value()->endOfSubgroup();
  drain();

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

// A standby SUBSCRIBE takes a free input only. A full track keeps its publishers.
TEST_P(MultiPublishTest, StandbyDoesNotEvictAPublisher) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto route = createMockSession();
  auto sub = createMockSession();
  auto h1 = makePublishHandle();
  auto h2 = makePublishHandle();
  EXPECT_CALL(*h1, unsubscribe(_)).Times(0);
  EXPECT_CALL(*h2, unsubscribe(_)).Times(0);
  EXPECT_CALL(*route, subscribe(_, _)).Times(0);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  auto c1 = doPublishWithHandle(p1, kTestTrackName, h1);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  auto c2 = doPublishWithHandle(p2, kTestTrackName, h2);
  doPublishNamespace(route, kTestNamespace);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h1.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h2.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(route.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  removeSession(route);
  driveIfMultiThread();
}

// A namespace publisher that announces again keeps feeding the track.
TEST_P(MultiPublishTest, ReannouncedRouteStaysASource) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  std::shared_ptr<TrackConsumer> up2;
  expectUpstreamSubscribe(p1, up1);
  expectUpstreamSubscribe(p2, up2);
  doPublishNamespace(p1, kTestNamespace);
  doPublishNamespace(p2, kTestNamespace);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  ASSERT_TRUE(driveUntil([&] { return up1 && up2; }));
  drain();

  EXPECT_CALL(*p1, subscribe(_, _)).Times(0);
  doPublishNamespace(p1, kTestNamespace);
  EXPECT_TRUE(up2->publishDone(trackEnded()).hasValue());
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(p1.get()));

  EXPECT_CALL(*consumer, publishDone(_)).Times(1);
  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

// A route that refuses the SUBSCRIBE is left out, and the track carries on from the first one.
TEST_P(MultiPublishTest, RefusedStandbyLeavesTheTrack) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  std::shared_ptr<TrackConsumer> up2;
  expectUpstreamSubscribe(p1, up1);
  doPublishNamespace(p1, kTestNamespace);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(0, 0, _, _)).Times(1);
  EXPECT_CALL(*consumer, publishDone(_)).Times(1);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  ASSERT_TRUE(driveUntil([&] { return up1 != nullptr; }));

  expectUpstreamSubscribe(p2, up2, /*fail=*/true);
  doPublishNamespace(p2, kTestNamespace);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(p2.get()));

  sendGroup(up1, 0);
  // The refused standby's input is gone, so the first route's end ends the track.
  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

// LocalForwarder: a PUBLISH that arrives while the first one is still installing its forwarder
// joins the pending track. It does not replace it.
TEST_P(MultiPublishTest, PublishDuringTheFirstOnesSetupJoins) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LocalForwarder installs the first forwarder on another thread";
  }
  auto& firstAux = makeAuxExec("first-publisher");
  auto& secondAux = makeAuxExec("second-publisher");
  auto p1 = createMockSessionOn(firstAux.exec);
  auto p2 = createMockSessionOn(secondAux.exec);
  auto h1 = makePublishHandle();
  EXPECT_CALL(*h1, unsubscribe(_)).Times(0);

  std::atomic<int> ok{0};
  auto issuePublish = [&](const std::shared_ptr<MockMoQSession>& session,
                          folly::EventBase* evb,
                          std::shared_ptr<Publisher::SubscriptionHandle> handle) {
    std::shared_ptr<TrackConsumer> consumer;
    evb->runInEventBaseThreadAndWait([&] {
      withSessionContext(session, [&] {
        PublishRequest pub;
        pub.fullTrackName = kTestTrackName;
        auto res = subscriberInterface()->publish(std::move(pub), std::move(handle));
        ASSERT_TRUE(res.hasValue());
        consumer = res->consumer;
        folly::coro::co_withExecutor(
            folly::getKeepAliveToken(evb),
            folly::coro::co_invoke(
                [reply = std::move(res->reply), &ok]() mutable -> folly::coro::Task<void> {
                  auto result = co_await std::move(reply);
                  EXPECT_TRUE(result.hasValue());
                  ok.fetch_add(result.hasValue() ? 1 : 0);
                }
            )
        ).start();
      });
    });
    return consumer;
  };

  // Queue both PUBLISHes' relay steps, in order, behind the gate.
  auto relayGate = parkRelayExec();
  auto c1 = issuePublish(p1, firstAux.evb, h1);
  auto c2 = issuePublish(p2, secondAux.evb, makePublishHandle());
  // Hold the first publisher's thread, where its forwarder install waits.
  folly::Baton<> installGate;
  firstAux.evb->runInEventBaseThread([&] { installGate.wait(); });
  relayGate.release();
  verifyOnRelayExec([] {});
  verifyOnRelayExec([] {});
  installGate.post();

  EXPECT_TRUE(driveUntil([&] { return ok.load() == 2; })) << "a PUBLISH was refused";
  drainExecs(4);
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h1.get()));

  firstAux.evb->runInEventBaseThreadAndWait([&] {
    removeSession(p1);
    removeSession(p2);
  });
  drainExecs(4);
}

// A PUBLISH joins a track the relay pulls, and the pull stays a source.
TEST_P(MultiPublishTest, PublishJoinsAPulledTrack) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  std::shared_ptr<NiceMock<MockSubscriptionHandle>> pull;
  expectUpstreamSubscribe(p1, up1, /*fail=*/false, &pull);
  doPublishNamespace(p1, kTestNamespace);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(1, 0, _, _)).Times(1);
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  ASSERT_TRUE(driveUntil([&] { return up1 != nullptr; }));
  EXPECT_CALL(*pull, unsubscribe(_)).Times(0);

  auto c2 = doPublish(p2, kTestTrackName);
  ASSERT_NE(c2, nullptr);
  drain();
  // The pull ends, and the PUBLISH carries the track on.
  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  drain();
  sendGroup(c2, 1);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(pull.get()));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

// Once a PUBLISH joins it, a pulled track outlives its subscribers: its sources pause, and the
// next subscriber gets the track.
TEST_P(MultiPublishTest, PulledTrackThatAPublishJoinedOutlivesItsSubscribers) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto first = createMockSession();
  auto second = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  std::shared_ptr<NiceMock<MockSubscriptionHandle>> pull;
  expectUpstreamSubscribe(p1, up1, /*fail=*/false, &pull);
  doPublishNamespace(p1, kTestNamespace);
  auto firstHandle = subscribeToTrack(
      first,
      kTestTrackName,
      subscriberConsumer(createMockSubgroupConsumer()),
      RequestID(1),
      /*addToState=*/false
  );
  ASSERT_TRUE(driveUntil([&] { return up1 != nullptr; }));
  auto c2 = doPublish(p2, kTestTrackName);
  ASSERT_NE(c2, nullptr);
  drain();

  EXPECT_CALL(*pull, unsubscribe(_)).Times(0);
  firstHandle->unsubscribe();
  drain();

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(2, 0, _, _)).Times(1);
  subscribeToTrack(second, kTestTrackName, consumer, RequestID(2));
  drain();
  sendGroup(c2, 2);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(pull.get()));

  EXPECT_TRUE(c2->publishDone(trackEnded()).hasValue());
  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  drain();
  removeSession(first);
  removeSession(second);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

INSTANTIATE_TEST_SUITE_P(
    AllModes,
    MultiPublishTest,
    ::testing::Values(RelayMode::SingleThread, RelayMode::MultiThread, RelayMode::LocalForwarderMT),
    [](const ::testing::TestParamInfo<RelayMode>& info) {
      std::ostringstream os;
      PrintTo(info.param, &os);
      return os.str();
    }
);

} // namespace openmoq::moqx::test
