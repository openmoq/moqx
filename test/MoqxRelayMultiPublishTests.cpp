/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// A second PUBLISH for a live track joins its TrackSplice instead of replacing the first.

#include "MoqxRelayTestFixture.h"

namespace openmoq::moqx::test {

namespace {

PublishDone trackEnded() {
  return PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"};
}

} // namespace

class MultiPublishTest : public MoQRelayTest {
protected:
  void SetUp() override {
    MoQRelayTest::SetUp();
    if (relayMode() == RelayMode::LocalForwarderMT) {
      GTEST_SKIP() << "TODO: LocalForwarder joins in a later commit";
    }
  }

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
