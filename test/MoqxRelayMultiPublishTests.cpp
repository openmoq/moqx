/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// A second PUBLISH for a live track joins its TrackSplice instead of replacing the first.

#include "MoqxRelayTestFixture.h"
#include <folly/coro/Baton.h>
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

  // publisher answers one SUBSCRIBE, after gate if one is given. It refuses if fail is set.
  // Otherwise it keeps the consumer and answers OK in groupOrder, with the handle that goes to
  // handle if one is given.
  void expectUpstreamSubscribe(
      const std::shared_ptr<MockMoQSession>& publisher,
      std::shared_ptr<TrackConsumer>& consumer,
      bool fail = false,
      std::shared_ptr<NiceMock<MockSubscriptionHandle>>* handle = nullptr,
      folly::coro::Baton* gate = nullptr,
      GroupOrder groupOrder = GroupOrder::OldestFirst
  ) {
    SubscribeOk ok;
    ok.trackAlias = TrackAlias(1);
    ok.expires = std::chrono::milliseconds(0);
    ok.groupOrder = groupOrder;
    auto upstreamHandle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
    ON_CALL(*upstreamHandle, requestUpdateResult())
        .WillByDefault(Return(folly::makeExpected<RequestError>(RequestOk{})));
    if (handle) {
      *handle = upstreamHandle;
    }
    EXPECT_CALL(*publisher, subscribe(_, _))
        .WillOnce(
            [&consumer, fail, upstreamHandle, gate](
                SubscribeRequest req,
                std::shared_ptr<TrackConsumer> c
            ) -> folly::coro::Task<Publisher::SubscribeResult> {
              if (gate) {
                co_await *gate;
              }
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

  // A SUBSCRIBE whose answer the test waits for later.
  std::shared_ptr<std::optional<Publisher::SubscribeResult>> startSubscribe(
      std::shared_ptr<MoQSession> session,
      std::shared_ptr<TrackConsumer> consumer,
      RequestID requestID
  ) {
    SubscribeRequest sub;
    sub.fullTrackName = kTestTrackName;
    sub.requestID = requestID;
    sub.filter = LocationFilter::nextObject();
    auto result = std::make_shared<std::optional<Publisher::SubscribeResult>>();
    withSessionContext(session, [&]() {
      co_withExecutor(
          static_cast<folly::DrivableExecutor*>(exec_.get()),
          folly::coro::co_invoke(
              [task = publisherInterface()->subscribe(std::move(sub), std::move(consumer)),
               result]() mutable -> folly::coro::Task<void> { *result = co_await std::move(task); }
          )
      ).start();
    });
    return result;
  }

  // A PUBLISH from a session on evb's thread. Its PUBLISH_OK counts in publishOks.
  std::shared_ptr<TrackConsumer> publishOn(
      folly::EventBase* evb,
      const std::shared_ptr<MockMoQSession>& session,
      std::shared_ptr<Publisher::SubscriptionHandle> handle,
      std::shared_ptr<std::atomic<int>> publishOks
  ) {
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
                [reply = std::move(res->reply), publishOks]() mutable -> folly::coro::Task<void> {
                  auto result = co_await std::move(reply);
                  EXPECT_TRUE(result.hasValue());
                  publishOks->fetch_add(result.hasValue() ? 1 : 0);
                }
            )
        ).start();
      });
    });
    return consumer;
  }

  // Sends one object in a subgroup of group from evb's thread.
  void sendGroupOn(
      folly::EventBase* evb,
      const std::shared_ptr<TrackConsumer>& publisher,
      uint64_t group
  ) {
    evb->runInEventBaseThreadAndWait([&] {
      auto sg = publisher->beginSubgroup(group, 0, 0);
      ASSERT_TRUE(sg.hasValue());
      EXPECT_TRUE(sg.value()->object(0, nullptr, {}, false).hasValue());
      EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
    });
  }

  // A PUBLISH whose reply the test waits for later.
  struct StartedPublish {
    std::shared_ptr<TrackConsumer> consumer;
    std::shared_ptr<std::atomic<bool>> replied;
  };
  StartedPublish startPublish(std::shared_ptr<MoQSession> session) {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    StartedPublish started;
    withSessionContext(session, [&]() {
      auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
      ASSERT_TRUE(res.hasValue());
      started.consumer = std::move(res->consumer);
      started.replied = startPublishReply(std::move(res->reply));
    });
    return started;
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
  // The default limit is 2. p1, the older source, sent the newest object, so p2 is evicted.
  EXPECT_CALL(*h1, unsubscribe(_)).Times(0);
  EXPECT_CALL(*h2, unsubscribe(_)).Times(1);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  auto c1 = doPublishWithHandle(p1, kTestTrackName, h1);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  auto c2 = doPublishWithHandle(p2, kTestTrackName, h2);
  sendGroup(c2, 0);
  sendGroup(c1, 1);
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

// A source that leaves frees its input, and a route that stood by takes it.
TEST_P(MultiPublishTest, StandbyTakesAnInputThatASourceFreed) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto p3 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  std::shared_ptr<TrackConsumer> up2;
  std::shared_ptr<TrackConsumer> up3;
  expectUpstreamSubscribe(p1, up1);
  expectUpstreamSubscribe(p2, up2);
  doPublishNamespace(p1, kTestNamespace);
  doPublishNamespace(p2, kTestNamespace);
  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  ASSERT_TRUE(driveUntil([&] { return up1 && up2; }));

  // Both inputs are taken.
  EXPECT_CALL(*p3, subscribe(_, _)).Times(0);
  doPublishNamespace(p3, kTestNamespace);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(p3.get()));

  expectUpstreamSubscribe(p3, up3);
  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  ASSERT_TRUE(driveUntil([&] { return up3 != nullptr; }));

  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  removeSession(p3);
  driveIfMultiThread();
}

// Group order sets only a subscription's default priority, so a source in another order joins.
TEST_P(MultiPublishTest, PublishInAnotherGroupOrderJoins) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto c1 = doPublish(p1, kTestTrackName);
  ASSERT_NE(c1, nullptr);

  auto refused = std::make_shared<std::optional<bool>>();
  withSessionContext(p2, [&] {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    pub.groupOrder = GroupOrder::NewestFirst;
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    if (res.hasError()) {
      *refused = true;
      return;
    }
    co_withExecutor(
        static_cast<folly::DrivableExecutor*>(exec_.get()),
        folly::coro::co_invoke(
            [reply = std::move(res->reply), refused]() mutable -> folly::coro::Task<void> {
              auto result = co_await folly::coro::co_awaitTry(std::move(reply));
              *refused = result.hasValue() && result->hasError();
            }
        )
    ).start();
  });
  ASSERT_TRUE(driveUntil([&] { return refused->has_value(); }));
  EXPECT_FALSE(refused->value());

  EXPECT_TRUE(c1->publishDone(trackEnded()).hasValue());
  drain();
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

// A standby whose SUBSCRIBE_OK names another group order joins the track.
TEST_P(MultiPublishTest, StandbyInAnotherGroupOrderJoins) {
  auto newest = createMockSession();
  auto oldest = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> upNewest;
  std::shared_ptr<TrackConsumer> upOldest;
  std::shared_ptr<NiceMock<MockSubscriptionHandle>> standby;
  expectUpstreamSubscribe(newest, upNewest, false, &standby, nullptr, GroupOrder::NewestFirst);
  expectUpstreamSubscribe(oldest, upOldest);
  EXPECT_CALL(*standby, unsubscribe(_)).Times(0);
  // The newer route is the one pulled, so the standby goes to the first.
  doPublishNamespace(newest, kTestNamespace);
  doPublishNamespace(oldest, kTestNamespace);

  subscribeToTrack(
      sub,
      kTestTrackName,
      subscriberConsumer(createMockSubgroupConsumer()),
      RequestID(1)
  );
  ASSERT_TRUE(driveUntil([&] { return upNewest && upOldest; }));
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(standby.get()));

  EXPECT_TRUE(upOldest->publishDone(trackEnded()).hasValue());
  drain();
  removeSession(sub);
  removeSession(newest);
  removeSession(oldest);
  driveIfMultiThread();
}

// A session that subscribes to a pulled track and to its namespace gets the track once when a
// PUBLISH joins it, and keeps its SUBSCRIBE.
TEST_P(MultiPublishTest, JoinedPullIsNotOfferedToItsSubscriber) {
  auto route = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  expectUpstreamSubscribe(route, up1);
  doPublishNamespace(route, kTestNamespace);
  setupPublishSucceeds(sub);
  doSubscribeNamespace(sub, kTestNamespace);
  EXPECT_CALL(*sub, publish(_, _)).Times(0);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(1, 0, _, _)).Times(1);
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);
  subscribeToTrack(sub, kTestTrackName, consumer, RequestID(1));
  ASSERT_TRUE(driveUntil([&] { return up1 != nullptr; }));
  auto c2 = doPublish(p2, kTestTrackName);
  ASSERT_NE(c2, nullptr);
  drain();
  sendGroup(c2, 1);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(sub.get()));

  EXPECT_TRUE(c2->publishDone(trackEnded()).hasValue());
  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  drain();
  removeSession(sub);
  removeSession(route);
  removeSession(p2);
  driveIfMultiThread();
}

// A PUBLISH that joins a pending pull starts in the forward state its subscribers set, and
// later changes reach it.
TEST_P(MultiPublishTest, PublishJoiningAPendingPullFollowsItsSubscribers) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  folly::coro::Baton pullGate;
  auto releasePull = folly::makeGuard([&]() noexcept { pullGate.post(); });
  expectUpstreamSubscribe(p1, up1, /*fail=*/false, nullptr, &pullGate);
  doPublishNamespace(p1, kTestNamespace);
  auto subscribed =
      startSubscribe(sub, subscriberConsumer(createMockSubgroupConsumer()), RequestID(1));
  drain();

  auto h2 = makePublishHandle();
  auto paused = std::make_shared<std::atomic<bool>>(false);
  ON_CALL(*h2, requestUpdateCalled(_)).WillByDefault([paused](const RequestUpdate& update) {
    if (update.forward.has_value() && !*update.forward) {
      paused->store(true);
    }
  });
  auto forwarded = std::make_shared<std::optional<bool>>();
  withSessionContext(p2, [&] {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    auto res = subscriberInterface()->publish(std::move(pub), h2);
    ASSERT_TRUE(res.hasValue());
    getOrCreateMockState(p2)->publishConsumers.push_back(res->consumer);
    co_withExecutor(
        static_cast<folly::DrivableExecutor*>(exec_.get()),
        folly::coro::co_invoke(
            [reply = std::move(res->reply), forwarded]() mutable -> folly::coro::Task<void> {
              auto ok = co_await std::move(reply);
              *forwarded = ok.hasValue() && ok->forward;
            }
        )
    ).start();
  });
  ASSERT_TRUE(driveUntil([&] { return forwarded->has_value(); }));
  EXPECT_TRUE(forwarded->value()) << "the subscriber is forwarding";

  releasePull.dismiss();
  pullGate.post();
  ASSERT_TRUE(driveUntil([&] { return subscribed->has_value(); }));
  ASSERT_TRUE((*subscribed)->hasValue());
  (*subscribed)->value()->unsubscribe();
  EXPECT_TRUE(driveUntil([&] { return paused->load(); })) << "the PUBLISH kept forwarding";

  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  drain();
  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

// max_publishers_per_track reaches the splice: with 3, a third PUBLISH joins without evicting.
TEST_P(MultiPublishTest, PublisherLimitComesFromTheConfig) {
  MoqxRelay::Config config;
  config.maxPublishersPerTrack = 3;
  resetRelay(std::move(config));
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto p3 = createMockSession();
  auto h1 = makePublishHandle();
  auto h2 = makePublishHandle();
  EXPECT_CALL(*h1, unsubscribe(_)).Times(0);
  EXPECT_CALL(*h2, unsubscribe(_)).Times(0);
  auto c1 = doPublishWithHandle(p1, kTestTrackName, h1);
  auto c2 = doPublishWithHandle(p2, kTestTrackName, h2);
  auto c3 = doPublish(p3, kTestTrackName);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h1.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h2.get()));

  for (const auto& c : {c1, c2, c3}) {
    EXPECT_TRUE(c->publishDone(trackEnded()).hasValue());
  }
  drain();
  removeSession(p1);
  removeSession(p2);
  removeSession(p3);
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
TEST_P(MultiPublishTest, RefusedStandbyDoesNotHoldTheTrackOpen) {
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
TEST_P(MultiPublishTest, PublishDuringTheFirstPublishSetupJoins) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LocalForwarder installs the first forwarder on another thread";
  }
  auto& firstAux = makeAuxExec("first-publisher");
  auto& secondAux = makeAuxExec("second-publisher");
  auto p1 = createMockSessionOn(firstAux.exec);
  auto p2 = createMockSessionOn(secondAux.exec);
  auto h1 = makePublishHandle();
  EXPECT_CALL(*h1, unsubscribe(_)).Times(0);

  auto publishOks = std::make_shared<std::atomic<int>>(0);

  // Queue both PUBLISHes' relay steps, in order, behind the gate.
  auto relayGate = parkRelayExec();
  auto c1 = publishOn(firstAux.evb, p1, h1, publishOks);
  // One more turn there, so the first reply queues its relay step first.
  firstAux.evb->runInEventBaseThreadAndWait([] {});
  auto c2 = publishOn(secondAux.evb, p2, makePublishHandle(), publishOks);
  // Hold the first publisher's thread, where its forwarder install waits.
  folly::Baton<> installGate;
  firstAux.evb->runInEventBaseThread([&] { installGate.wait(); });
  relayGate.release();
  verifyOnRelayExec([] {});
  verifyOnRelayExec([] {});
  installGate.post();

  EXPECT_TRUE(driveUntil([&] { return publishOks->load() == 2; })) << "a PUBLISH was refused";
  drainExecs(4);
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(h1.get()));

  firstAux.evb->runInEventBaseThreadAndWait([&] {
    removeSession(p1);
    removeSession(p2);
  });
  drainExecs(4);
}

// LocalForwarder: a PUBLISH that joins from a thread where the track already has a follower
// leaves that follower's subscriber in place, and both publishers reach it.
TEST_P(MultiPublishTest, JoinFromAFollowersThreadKeepsItsSubscriber) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LocalForwarder has followers on other threads";
  }
  auto& rootAux = makeAuxExec("root-publisher");
  auto& followerAux = makeAuxExec("follower");
  auto p1 = createMockSessionOn(rootAux.exec);
  auto p2 = createMockSessionOn(followerAux.exec);
  auto sub = createMockSessionOn(followerAux.exec);
  auto publishOks = std::make_shared<std::atomic<int>>(0);
  auto c1 = publishOn(rootAux.evb, p1, makePublishHandle(), publishOks);
  ASSERT_TRUE(driveUntil([&] { return publishOks->load() == 1; }));

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(1, 0, _, _)).Times(1);
  EXPECT_CALL(*consumer, beginSubgroup(2, 0, _, _)).Times(1);
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);
  auto subscribed =
      launchSubscribeOn(followerAux.evb, sub, makeSubscribeRequest(RequestID(1)), consumer);
  ASSERT_TRUE(driveUntil([&] { return subscribed.ready(); }));
  auto handle = subscribed.handle();
  ASSERT_NE(handle, nullptr);

  auto c2 = publishOn(followerAux.evb, p2, makePublishHandle(), publishOks);
  ASSERT_TRUE(driveUntil([&] { return publishOks->load() == 2; }));
  drainExecs(4);
  sendGroupOn(rootAux.evb, c1, 1);
  sendGroupOn(followerAux.evb, c2, 2);
  drainExecs(4);
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));

  followerAux.evb->runInEventBaseThreadAndWait([&] { handle->unsubscribe(); });
  rootAux.evb->runInEventBaseThreadAndWait([&] { (void)c1->publishDone(trackEnded()); });
  followerAux.evb->runInEventBaseThreadAndWait([&] { (void)c2->publishDone(trackEnded()); });
  drainExecs(4);
  rootAux.evb->runInEventBaseThreadAndWait([&] { removeSession(p1); });
  followerAux.evb->runInEventBaseThreadAndWait([&] {
    removeSession(p2);
    removeSession(sub);
  });
  drainExecs(4);
}

// LocalForwarder: a SUBSCRIBE that arrives while the first PUBLISH installs its forwarder
// waits for it, then attaches.
TEST_P(MultiPublishTest, SubscribeDuringTheFirstPublishSetupAttaches) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LocalForwarder installs the first forwarder on another thread";
  }
  auto& rootAux = makeAuxExec("root-publisher");
  auto& subscriberAux = makeAuxExec("subscriber");
  auto p1 = createMockSessionOn(rootAux.exec);
  auto sub = createMockSessionOn(subscriberAux.exec);
  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(1, 0, _, _)).Times(1);
  auto publishOks = std::make_shared<std::atomic<int>>(0);

  // Queue the PUBLISH's relay step, then the SUBSCRIBE's, behind the gate.
  auto relayGate = parkRelayExec();
  auto c1 = publishOn(rootAux.evb, p1, makePublishHandle(), publishOks);
  // One more turn there, so the reply queues its relay step before the SUBSCRIBE does.
  rootAux.evb->runInEventBaseThreadAndWait([] {});
  auto subscribed =
      launchSubscribeOn(subscriberAux.evb, sub, makeSubscribeRequest(RequestID(1)), consumer);
  // Hold the publisher's thread, where its forwarder install waits.
  folly::Baton<> installGate;
  rootAux.evb->runInEventBaseThread([&] { installGate.wait(); });
  relayGate.release();
  verifyOnRelayExec([] {});
  verifyOnRelayExec([] {});
  EXPECT_FALSE(subscribed.ready());
  installGate.post();

  ASSERT_TRUE(driveUntil([&] { return publishOks->load() == 1 && subscribed.ready(); }));
  auto handle = subscribed.handle();
  ASSERT_NE(handle, nullptr);
  drainExecs(4);
  sendGroupOn(rootAux.evb, c1, 1);
  drainExecs(4);
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));

  subscriberAux.evb->runInEventBaseThreadAndWait([&] { handle->unsubscribe(); });
  rootAux.evb->runInEventBaseThreadAndWait([&] { (void)c1->publishDone(trackEnded()); });
  drainExecs(4);
  rootAux.evb->runInEventBaseThreadAndWait([&] { removeSession(p1); });
  subscriberAux.evb->runInEventBaseThreadAndWait([&] { removeSession(sub); });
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

// A PUBLISH for a track whose pull is still waiting for SUBSCRIBE_OK joins it at once.
TEST_P(MultiPublishTest, PublishDuringAPendingPullJoinsIt) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto sub = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  std::shared_ptr<NiceMock<MockSubscriptionHandle>> pull;
  folly::coro::Baton pullGate;
  auto releasePull = folly::makeGuard([&]() noexcept { pullGate.post(); });
  expectUpstreamSubscribe(p1, up1, /*fail=*/false, &pull, &pullGate);
  doPublishNamespace(p1, kTestNamespace);

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(1, 0, _, _)).Times(1);
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);
  auto subscribed = startSubscribe(sub, consumer, RequestID(1));
  drain();
  auto published = startPublish(p2);
  ASSERT_TRUE(driveUntil([&] { return published.replied->load(); }));
  EXPECT_FALSE(subscribed->has_value());

  EXPECT_CALL(*pull, unsubscribe(_)).Times(0);
  releasePull.dismiss();
  pullGate.post();
  ASSERT_TRUE(driveUntil([&] { return subscribed->has_value(); }));
  ASSERT_TRUE((*subscribed)->hasValue());
  // The pull ends, and the PUBLISH carries the track on.
  EXPECT_TRUE(up1->publishDone(trackEnded()).hasValue());
  drain();
  sendGroup(published.consumer, 1);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(pull.get()));

  EXPECT_TRUE(published.consumer->publishDone(trackEnded()).hasValue());
  drain();
  removeSession(sub);
  removeSession(p1);
  removeSession(p2);
  driveIfMultiThread();
}

// When that pull fails, the PUBLISH that joined carries the track, and the SUBSCRIBE that
// started the pull gets it.
TEST_P(MultiPublishTest, PublishThatJoinedAFailedPullKeepsTheTrack) {
  auto p1 = createMockSession();
  auto p2 = createMockSession();
  auto first = createMockSession();
  auto second = createMockSession();
  std::shared_ptr<TrackConsumer> up1;
  folly::coro::Baton pullGate;
  auto releasePull = folly::makeGuard([&]() noexcept { pullGate.post(); });
  expectUpstreamSubscribe(p1, up1, /*fail=*/true, nullptr, &pullGate);
  doPublishNamespace(p1, kTestNamespace);

  auto firstConsumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*firstConsumer, beginSubgroup(2, 0, _, _)).Times(1);
  EXPECT_CALL(*firstConsumer, publishDone(_)).Times(0);
  auto subscribed = startSubscribe(first, firstConsumer, RequestID(1));
  drain();
  auto published = startPublish(p2);
  ASSERT_TRUE(driveUntil([&] { return published.replied->load(); }));

  // The track's standby SUBSCRIBE to p1, once it no longer feeds the track.
  EXPECT_CALL(*p1, subscribe(_, _)).WillRepeatedly(refuseSubscribe);
  releasePull.dismiss();
  pullGate.post();
  ASSERT_TRUE(driveUntil([&] { return subscribed->has_value(); }));
  ASSERT_TRUE((*subscribed)->hasValue());

  auto consumer = subscriberConsumer(createMockSubgroupConsumer());
  EXPECT_CALL(*consumer, beginSubgroup(2, 0, _, _)).Times(1);
  subscribeToTrack(second, kTestTrackName, consumer, RequestID(2));
  drain();
  sendGroup(published.consumer, 2);
  drain();
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(firstConsumer.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(consumer.get()));

  EXPECT_TRUE(published.consumer->publishDone(trackEnded()).hasValue());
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
