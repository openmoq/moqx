/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayTestFixture.h"
#include <moxygen/openmoq/extensions/TopTracksExtension.h>

#include <array>
#include <folly/coro/Baton.h>

namespace openmoq::moqx::test {

namespace {

const FullTrackName kSiblingTrackName{kTestNamespace, "track2"};

// The REQUEST_UPDATEs that change the upstream Forward State.
struct ForwardUpdates {
  std::atomic<int> pauses{0};
  std::atomic<int> resumes{0};
};

void countForwardUpdates(
    const std::shared_ptr<NiceMock<MockSubscriptionHandle>>& handle,
    ForwardUpdates& updates
) {
  ON_CALL(*handle, requestUpdateCalled(_)).WillByDefault([&updates](const RequestUpdate& update) {
    if (update.forward.has_value()) {
      (*update.forward ? updates.resumes : updates.pauses).fetch_add(1);
    }
  });
}

} // namespace

// kTestTrackName is active; kSiblingTrackName, in the same namespace, is not.
class MoQRelayActiveTrackTest : public MoQRelayTest {
protected:
  void SetUp() override {
    MoQRelayTest::SetUp();
    resetActiveTracks({testTrackRule()});
  }

  static config::ActiveTrackRule testTrackRule() {
    return {
        .namespaceSegments = kTestNamespace.trackNamespace,
        .namespaceMatchMode = auth::MatchRuleType::Exact,
        .trackName = kTestTrackName.trackName,
        .trackMatchMode = auth::MatchRuleType::Exact,
    };
  }

  // A cached relay with these active tracks.
  void resetActiveTracks(std::vector<config::ActiveTrackRule> rules, uint64_t relayHopID = 0) {
    resetRelay(
        MoqxRelay::Config{
            .cache = {.maxCachedTracks = 10},
            .activeTracks = std::move(rules),
        },
        "",
        relayHopID
    );
    relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  }

  void drive() {
    for (int i = 0; i < 20; ++i) {
      exec_->drive();
      driveIfMultiThread();
    }
  }

  // Publishes with `forward` and returns the Forward State of the PUBLISH_OK.
  bool publishOkForward(
      const std::shared_ptr<MoQSession>& session,
      const FullTrackName& ftn,
      std::shared_ptr<Publisher::SubscriptionHandle> handle,
      bool forward = true
  ) {
    bool okForward = false;
    withSessionContext(session, [&]() {
      PublishRequest pub;
      pub.fullTrackName = ftn;
      pub.forward = forward;
      auto res = subscriberInterface()->publish(std::move(pub), std::move(handle));
      ASSERT_TRUE(res.hasValue());
      getOrCreateMockState(session)->publishConsumers.push_back(res->consumer);
      auto reply = folly::coro::blockingWait(std::move(res->reply), exec_.get());
      ASSERT_TRUE(reply.hasValue());
      okForward = reply->forward;
    });
    driveIfMultiThread();
    return okForward;
  }

  // SUBSCRIBE_NAMESPACE with a TRACK_FILTER for the top track under kTestNamespace.
  std::shared_ptr<Publisher::SubscribeNamespaceHandle>
  subscribeTopTrack(const std::shared_ptr<MoQSession>& session, bool forward) {
    SubscribeNamespace subNs;
    subNs.trackNamespacePrefix = kTestNamespace;
    subNs.options = SubscribeNamespaceOptions::PUBLISH;
    subNs.forward = forward;
    subNs.params.insertParam(TopTracksExtension::encode(
        TrackFilter{/*propertyType=*/0x100, /*maxSelected=*/1},
        kVersionDraft16
    ));
    auto res = withSessionContext(session, [&]() {
      return folly::coro::blockingWait(
          publisherInterface()->subscribeNamespace(std::move(subNs), nullptr),
          exec_.get()
      );
    });
    EXPECT_TRUE(res.hasValue());
    return res.hasValue() ? *res : nullptr;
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

  // The upstream side of a track pulled by SUBSCRIBE.
  struct Upstream {
    std::shared_ptr<NiceMock<MockSubscriptionHandle>> handle;
    ForwardUpdates updates;
    std::atomic<int> unsubscribes{0};
    std::atomic<bool> forward{false};
    std::shared_ptr<TrackConsumer> consumer;
  };

  // The publisher receives exactly one SUBSCRIBE; later subscribers join it.
  void
  expectOneUpstreamSubscribe(const std::shared_ptr<MockMoQSession>& publisher, Upstream& upstream) {
    SubscribeOk ok;
    ok.requestID = RequestID(1);
    ok.trackAlias = TrackAlias(1);
    ok.expires = std::chrono::milliseconds(0);
    ok.groupOrder = GroupOrder::OldestFirst;
    upstream.handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
    ON_CALL(*upstream.handle, requestUpdateResult())
        .WillByDefault(Return(folly::makeExpected<RequestError>(RequestOk{})));
    countForwardUpdates(upstream.handle, upstream.updates);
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

  // Two active tracks PUBLISHed with FORWARD=0 and a forwarding TRACK_FILTER for the top one,
  // subscribed before or after them: only the track it selects starts.
  void expectTrackFilterStartsOnlyItsSelection(bool filterFirst) {
    resetActiveTracks({{
        .namespaceSegments = kTestNamespace.trackNamespace,
        .namespaceMatchMode = auth::MatchRuleType::Exact,
    }});
    auto viewer = createMockSession();
    setupPublishSucceeds(viewer);
    std::shared_ptr<Publisher::SubscribeNamespaceHandle> filter;
    if (filterFirst) {
      filter = subscribeTopTrack(viewer, /*forward=*/true);
      ASSERT_NE(filter, nullptr);
    }

    auto publisher = createMockSession();
    const std::array<const FullTrackName*, 2> tracks{&kTestTrackName, &kSiblingTrackName};
    std::array<ForwardUpdates, 2> updates;
    std::array<bool, 2> okForward{};
    for (size_t i = 0; i < tracks.size(); ++i) {
      auto handle = makePublishHandle();
      countForwardUpdates(handle, updates[i]);
      okForward[i] = publishOkForward(publisher, *tracks[i], handle, /*forward=*/false);
    }
    if (!filterFirst) {
      filter = subscribeTopTrack(viewer, /*forward=*/true);
      ASSERT_NE(filter, nullptr);
    }
    drive();

    // A track starts in its PUBLISH_OK or by a REQUEST_UPDATE.
    int started = 0;
    for (size_t i = 0; i < tracks.size(); ++i) {
      const int starts = static_cast<int>(okForward[i]) + updates[i].resumes.load();
      EXPECT_LE(starts, 1) << tracks[i]->trackName;
      started += starts;
    }
    EXPECT_EQ(started, 1);

    filter->unsubscribeNamespace();
    removeSession(publisher);
    removeSession(viewer);
    driveIfMultiThread();
  }

  // LocalForwarderMT only. With firstLeaves, the subscriber that starts the pull leaves before
  // the pull completes.
  void expectPublishDuringAPullServesTheNextSubscriber(bool firstLeaves) {
    auto& oldAux = makeAuxExec("old-publisher");
    auto& newAux = makeAuxExec("new-publisher");
    auto oldPublisher = createMockSessionOn(oldAux.exec);
    auto newPublisher = createMockSessionOn(newAux.exec);
    auto first = createMockSession();
    auto second = createMockSessionOn(oldAux.exec);
    doPublishNamespace(oldPublisher, kTestNamespace);

    SubscribeOk ok;
    ok.requestID = RequestID(1);
    ok.trackAlias = TrackAlias(1);
    ok.expires = std::chrono::milliseconds(0);
    ok.groupOrder = GroupOrder::OldestFirst;
    folly::coro::Baton gate;
    std::atomic<bool> pulled{false};
    std::shared_ptr<TrackConsumer> oldConsumer;
    EXPECT_CALL(*oldPublisher, subscribe(_, _))
        .WillOnce([&](const SubscribeRequest&, std::shared_ptr<TrackConsumer> consumer) {
          oldConsumer = std::move(consumer);
          pulled.store(true);
          return folly::coro::co_invoke(
              [&gate, ok]() -> folly::coro::Task<Publisher::SubscribeResult> {
                co_await gate;
                auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
                co_return folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(
                    handle
                );
              }
          );
        });
    auto releaseGate = folly::makeGuard([&]() noexcept { gate.post(); });
    // A failed write removes the first subscriber, as when its session goes away.
    auto firstConsumer = createMockConsumer();
    std::atomic<bool> firstRemoved{false};
    if (firstLeaves) {
      ON_CALL(*firstConsumer, beginSubgroup(_, _, _, _))
          .WillByDefault([](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
            return folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError>(
                folly::makeUnexpected(MoQPublishError(MoQPublishError::CANCELLED, "gone"))
            );
          });
      ON_CALL(*firstConsumer, publishDone(_)).WillByDefault([&firstRemoved](const PublishDone&) {
        firstRemoved.store(true);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      });
    }
    auto sub =
        startSubscribe(sessionExec(), first, makeSubscribeRequest(RequestID(0)), firstConsumer);
    ASSERT_TRUE(driveUntil([&] { return pulled.load(); }));
    if (firstLeaves) {
      oldAux.evb->runInEventBaseThreadAndWait([&] {
        auto group = oldConsumer->beginSubgroup(0, 0, 0);
        ASSERT_TRUE(group.hasValue()) << group.error().describe();
        // The forwarder reports itself empty only once its open subgroups end.
        EXPECT_TRUE(group.value()->endOfSubgroup().hasValue());
      });
      ASSERT_TRUE(driveUntil([&] { return firstRemoved.load(); }));
      drainExecs(10);
    }

    std::shared_ptr<TrackConsumer> published;
    newAux.evb->runInEventBaseThreadAndWait([&] {
      withSessionContext(newPublisher, [&] {
        PublishRequest pub;
        pub.fullTrackName = kTestTrackName;
        auto res = subscriberInterface()->publish(std::move(pub), makePublishHandle());
        ASSERT_TRUE(res.hasValue());
        published = res->consumer;
        co_withExecutor(folly::getKeepAliveToken(newAux.evb), std::move(res->reply)).start();
      });
    });
    ASSERT_NE(published, nullptr);
    drainExecs(10);

    releaseGate.dismiss();
    gate.post();
    ASSERT_TRUE(driveUntil([&] { return sub.ready(); }));
    ASSERT_TRUE(sub.result->hasValue());
    ASSERT_TRUE(sub.result->value().hasError());
    EXPECT_EQ(
        sub.result->value().error().reasonPhrase,
        firstLeaves ? "all subscribers cancelled during setup"
                    : "publisher reconnected during subscribe"
    );
    drainExecs(10);

    auto consumer = createMockConsumer();
    auto sg = createMockSubgroupConsumer();
    std::atomic<bool> gotGroup{false};
    ON_CALL(*consumer, beginSubgroup(0, 0, _, _))
        .WillByDefault([&](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
          gotGroup.store(true);
          return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(sg);
        });
    auto late = launchSubscribeOn(oldAux.evb, second, makeSubscribeRequest(RequestID(0)), consumer);
    ASSERT_TRUE(driveUntil([&] { return late.ready(); }));
    ASSERT_NE(late.handle(), nullptr);
    newAux.evb->runInEventBaseThreadAndWait([&] {
      auto group = published->beginSubgroup(0, 0, 0);
      ASSERT_TRUE(group.hasValue()) << group.error().describe();
      EXPECT_TRUE(group.value()->endOfSubgroup().hasValue());
    });
    EXPECT_TRUE(driveUntil([&] { return gotGroup.load(); }));

    oldAux.evb->runInEventBaseThreadAndWait([&] {
      late.handle()->unsubscribe();
      oldConsumer.reset();
    });
    newAux.evb->runInEventBaseThreadAndWait([&] {
      published->publishDone({RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "ended"});
      published.reset();
    });
    drainExecs(10);
    removeSession(second);
    removeSession(first);
    removeSession(newPublisher);
    removeSession(oldPublisher);
    drainExecs(10);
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
  ForwardUpdates active;
  ForwardUpdates sibling;
  countForwardUpdates(activeHandle, active);
  countForwardUpdates(siblingHandle, sibling);
  EXPECT_TRUE(publishOkForward(publisher, kTestTrackName, activeHandle));
  EXPECT_FALSE(publishOkForward(publisher, kSiblingTrackName, siblingHandle));

  // The forwarding subscriber leaves first, then the paused one.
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

  EXPECT_EQ(active.pauses.load(), 0);
  EXPECT_GT(sibling.pauses.load(), 0);

  removeSession(publisher);
  driveIfMultiThread();
}

// The subscriber of an active PUBLISHed track leaves without pausing it, so a later SUBSCRIBE's
// SUBSCRIBE_OK does not wait for or report the resume's reply.
TEST_P(MoQRelayActiveTrackTest, ActivePublishResubscribeDoesNotTakeResumeReply) {
  auto publisher = createMockSession();
  auto handle = makePublishHandle();
  EXPECT_TRUE(publishOkForward(publisher, kTestTrackName, handle));
  auto first = createMockSession();
  ASSERT_NE(subscribe(first, kTestTrackName, RequestID(0), true, createMockConsumer()), nullptr);
  removeSession(first);
  drive();

  RequestOk probe;
  probe.requestSpecificParams.emplace_back(
      folly::to_underlying(TrackRequestParamKey::LARGEST_OBJECT),
      AbsoluteLocation{9, 0}
  );
  ON_CALL(*handle, requestUpdateResult())
      .WillByDefault(Return(folly::makeExpected<RequestError>(probe)));
  auto second = createMockSession();
  auto secondHandle = subscribe(second, kTestTrackName, RequestID(0), true, createMockConsumer());
  ASSERT_NE(secondHandle, nullptr);
  EXPECT_NE(secondHandle->subscribeOk().largest, (AbsoluteLocation{9, 0}));

  removeSession(second);
  removeSession(publisher);
  driveIfMultiThread();
}

// A paused subscriber does not start an active track PUBLISHed with FORWARD=0; a forwarding one
// does, and the track keeps flowing once both leave.
TEST_P(MoQRelayActiveTrackTest, Forward0PublishWaitsForAForwardingSubscriber) {
  auto publisher = createMockSession();
  auto handle = makePublishHandle();
  ForwardUpdates updates;
  countForwardUpdates(handle, updates);
  EXPECT_FALSE(publishOkForward(publisher, kTestTrackName, handle, /*forward=*/false));

  auto paused = createMockSession();
  ASSERT_NE(subscribe(paused, kTestTrackName, RequestID(0), false, createMockConsumer()), nullptr);
  drive();
  EXPECT_EQ(updates.resumes.load(), 0);

  auto forwarding = createMockSession();
  ASSERT_NE(
      subscribe(forwarding, kTestTrackName, RequestID(0), true, createMockConsumer()),
      nullptr
  );
  drive();
  EXPECT_EQ(updates.resumes.load(), 1);

  removeSession(forwarding);
  drive();
  removeSession(paused);
  drive();
  EXPECT_EQ(updates.pauses.load(), 0);
  EXPECT_EQ(updates.resumes.load(), 1);

  removeSession(publisher);
  driveIfMultiThread();
}

// A paused TRACK_FILTER subscriber does not start an active track PUBLISHed with FORWARD=0, but
// still starts a FORWARD=0 track that is not active, for ranking.
TEST_P(MoQRelayActiveTrackTest, PausedTrackFilterDoesNotStartAForward0Publish) {
  auto viewer = createMockSession();
  setupPublishSucceeds(viewer);
  auto viewerHandle = subscribeTopTrack(viewer, /*forward=*/false);
  ASSERT_NE(viewerHandle, nullptr);

  auto publisher = createMockSession();
  auto handle = makePublishHandle();
  ForwardUpdates updates;
  countForwardUpdates(handle, updates);
  EXPECT_FALSE(publishOkForward(publisher, kTestTrackName, handle, /*forward=*/false));
  EXPECT_TRUE(publishOkForward(publisher, kSiblingTrackName, makePublishHandle(), false));
  drive();
  EXPECT_EQ(updates.resumes.load(), 0);

  viewerHandle->unsubscribeNamespace();
  removeSession(publisher);
  removeSession(viewer);
  driveIfMultiThread();
}

// A session's own forwarding TRACK_FILTER does not start its active track PUBLISHed with FORWARD=0.
TEST_P(MoQRelayActiveTrackTest, OwnTrackFilterDoesNotStartAForward0Publish) {
  auto session = createMockSession();
  setupPublishSucceeds(session);
  auto filter = subscribeTopTrack(session, /*forward=*/true);
  ASSERT_NE(filter, nullptr);

  auto handle = makePublishHandle();
  ForwardUpdates updates;
  countForwardUpdates(handle, updates);
  EXPECT_FALSE(publishOkForward(session, kTestTrackName, handle, /*forward=*/false));
  drive();
  EXPECT_EQ(updates.resumes.load(), 0);

  filter->unsubscribeNamespace();
  removeSession(session);
  driveIfMultiThread();
}

// A forwarding TRACK_FILTER starts an active track PUBLISHed with FORWARD=0 only by selecting it,
// whether it subscribes before or after the PUBLISH.
TEST_P(MoQRelayActiveTrackTest, TrackFilterBeforePublishStartsOnlyTheForward0TrackItSelects) {
  expectTrackFilterStartsOnlyItsSelection(/*filterFirst=*/true);
}

TEST_P(MoQRelayActiveTrackTest, TrackFilterAfterPublishStartsOnlyTheForward0TrackItSelects) {
  expectTrackFilterStartsOnlyItsSelection(/*filterFirst=*/false);
}

// A paused subscriber starts the flow, which outlives it until the publisher ends the track.
TEST_P(MoQRelayActiveTrackTest, PausedSubscribePullsUnpausedAndTheTrackOutlivesIt) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectOneUpstreamSubscribe(publisher, upstream);

  auto standby = createMockSession();
  ASSERT_NE(subscribe(standby, kTestTrackName, RequestID(0), false, createMockConsumer()), nullptr);
  ASSERT_NE(upstream.consumer, nullptr);
  EXPECT_TRUE(upstream.forward.load());

  removeSession(standby);
  drive();
  EXPECT_EQ(upstream.unsubscribes.load(), 0);
  EXPECT_EQ(upstream.updates.pauses.load(), 0);

  // Objects keep reaching the cache with no subscriber.
  auto group0 = upstream.consumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(group0.hasValue()) << group0.error().describe();
  EXPECT_TRUE(group0.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE(group0.value()->endOfSubgroup().hasValue());
  drive();
  verifyOnRelayExec([&] {
    auto match = relay_->matchTracks(kTestNamespace, &kTestTrackName.trackName, 1);
    ASSERT_EQ(match.tracks.size(), 1);
    EXPECT_EQ(match.tracks[0].cachedBytes, 3);
    EXPECT_TRUE(match.tracks[0].active);
  });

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

  auto group1 = upstream.consumer->beginSubgroup(1, 0, 0);
  ASSERT_TRUE(group1.hasValue());
  EXPECT_TRUE(group1.value()->endOfSubgroup().hasValue());
  EXPECT_TRUE(driveUntil([&] { return gotGroup1.load(); }));

  upstream.consumer->publishDone(
      {RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "publisher ended the track"}
  );
  drive();
  EXPECT_EQ(upstream.updates.pauses.load(), 0);

  removeSession(viewer);
  removeSession(fetchSession);
  removeSession(publisher);
  driveIfMultiThread();
}

// The forwarding subscriber that pulled the track leaves without pausing or ending it upstream,
// and a later subscriber joins the same upstream subscription. The upstream never paused, so
// that subscriber's SUBSCRIBE_OK does not wait for or report the resume's reply.
TEST_P(MoQRelayActiveTrackTest, ForwardingSubscriberLeavesAPulledTrackRunning) {
  auto publisher = createMockSession();
  doPublishNamespace(publisher, kTestNamespace);
  Upstream upstream;
  expectOneUpstreamSubscribe(publisher, upstream);

  auto first = createMockSession();
  ASSERT_NE(subscribe(first, kTestTrackName, RequestID(0), true, createMockConsumer()), nullptr);
  ASSERT_NE(upstream.consumer, nullptr);
  EXPECT_TRUE(upstream.forward.load());
  removeSession(first);
  drive();
  EXPECT_EQ(upstream.unsubscribes.load(), 0);
  EXPECT_EQ(upstream.updates.pauses.load(), 0);

  RequestOk probe;
  probe.requestSpecificParams.emplace_back(
      folly::to_underlying(TrackRequestParamKey::LARGEST_OBJECT),
      AbsoluteLocation{9, 0}
  );
  ON_CALL(*upstream.handle, requestUpdateResult())
      .WillByDefault(Return(folly::makeExpected<RequestError>(probe)));
  auto second = createMockSession();
  auto handle = subscribe(second, kTestTrackName, RequestID(0), true, createMockConsumer());
  ASSERT_NE(handle, nullptr);
  EXPECT_NE(handle->subscribeOk().largest, (AbsoluteLocation{9, 0}));
  removeSession(second);
  drive();
  EXPECT_EQ(upstream.unsubscribes.load(), 0);
  EXPECT_EQ(upstream.updates.pauses.load(), 0);

  upstream.consumer->publishDone(
      {RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "publisher ended the track"}
  );
  drive();
  removeSession(publisher);
  driveIfMultiThread();
}

// A publisher that reconnects before its old session closes takes over a pulled track that no one
// is subscribed to: the next SUBSCRIBE goes to the new session and gets its objects.
TEST_P(MoQRelayActiveTrackTest, ReconnectedPublisherServesTheNextSubscriber) {
  auto oldPublisher = createMockSession();
  doPublishNamespace(oldPublisher, kTestNamespace);
  Upstream oldUpstream;
  expectOneUpstreamSubscribe(oldPublisher, oldUpstream);
  auto first = createMockSession();
  ASSERT_NE(subscribe(first, kTestTrackName, RequestID(0), true, createMockConsumer()), nullptr);
  removeSession(first);
  drive();
  ASSERT_EQ(oldUpstream.unsubscribes.load(), 0);

  auto newPublisher = createMockSession();
  doPublishNamespace(newPublisher, kTestNamespace);
  drive();
  EXPECT_EQ(oldUpstream.unsubscribes.load(), 1);

  Upstream newUpstream;
  expectOneUpstreamSubscribe(newPublisher, newUpstream);
  auto second = createMockSession();
  auto consumer = createMockConsumer();
  auto sg = createMockSubgroupConsumer();
  std::atomic<bool> gotGroup{false};
  EXPECT_CALL(*consumer, beginSubgroup(0, 0, _, _))
      .WillOnce([&sg, &gotGroup](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        gotGroup.store(true);
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(sg);
      });
  ASSERT_NE(subscribe(second, kTestTrackName, RequestID(0), true, consumer), nullptr);
  ASSERT_NE(newUpstream.consumer, nullptr);

  auto group = newUpstream.consumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(group.hasValue()) << group.error().describe();
  EXPECT_TRUE(group.value()->endOfSubgroup().hasValue());
  EXPECT_TRUE(driveUntil([&] { return gotGroup.load(); }));

  newUpstream.consumer->publishDone(
      {RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "publisher ended the track"}
  );
  drive();
  removeSession(second);
  removeSession(newPublisher);
  removeSession(oldPublisher);
  driveIfMultiThread();
}

// Replacing the publisher ends a pulled track for the subscribers it still has.
TEST_P(MoQRelayActiveTrackTest, ReconnectedPublisherEndsThePulledTrackForItsSubscribers) {
  auto oldPublisher = createMockSession();
  doPublishNamespace(oldPublisher, kTestNamespace);
  Upstream oldUpstream;
  expectOneUpstreamSubscribe(oldPublisher, oldUpstream);
  auto viewer = createMockSession();
  auto consumer = createMockConsumer();
  std::atomic<int> dones{0};
  ON_CALL(*consumer, publishDone(_)).WillByDefault([&dones](const PublishDone&) {
    dones.fetch_add(1);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  ASSERT_NE(subscribe(viewer, kTestTrackName, RequestID(0), true, consumer), nullptr);
  drive();

  auto newPublisher = createMockSession();
  doPublishNamespace(newPublisher, kTestNamespace);
  drive();
  EXPECT_EQ(oldUpstream.unsubscribes.load(), 1);
  EXPECT_EQ(dones.load(), 1);

  Upstream newUpstream;
  expectOneUpstreamSubscribe(newPublisher, newUpstream);
  ASSERT_NE(subscribe(viewer, kTestTrackName, RequestID(2), true, createMockConsumer()), nullptr);
  ASSERT_NE(newUpstream.consumer, nullptr);

  newUpstream.consumer->publishDone(
      {RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "publisher ended the track"}
  );
  drive();
  removeSession(viewer);
  removeSession(newPublisher);
  removeSession(oldPublisher);
  driveIfMultiThread();
}

// A cluster route that moves to a new origin ends a pulled track it served, for the subscribers it
// still has. The next SUBSCRIBE pulls the track again.
TEST_P(MoQRelayActiveTrackTest, NewOriginEndsThePulledTrack) {
  constexpr uint64_t kRelayHop = 900;
  resetActiveTracks({testTrackRule()}, kRelayHop);
  auto publisher = createMockSession();
  negotiateCluster(*publisher);
  auto route = doPublishNamespaceMsg(publisher, clusterAdvert({100}, 5));
  ASSERT_NE(route, nullptr);
  Upstream oldUpstream;
  expectOneUpstreamSubscribe(publisher, oldUpstream);
  auto viewer = createMockSession();
  auto consumer = createMockConsumer();
  std::atomic<int> dones{0};
  ON_CALL(*consumer, publishDone(_)).WillByDefault([&dones](const PublishDone&) {
    dones.fetch_add(1);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  ASSERT_NE(subscribe(viewer, kTestTrackName, RequestID(0), true, consumer), nullptr);
  drive();

  RequestUpdate update;
  update.requestID = RequestID(7);
  update.params.insertParam(Parameter(
      MoQClusterExtension::kHopPathParam,
      encodeRelayHopPath({300}, kVersionDraft18).value()
  ));
  auto updated = folly::coro::blockingWait(route->requestUpdate(std::move(update)), exec_.get());
  ASSERT_TRUE(updated.hasValue());
  drive();
  EXPECT_EQ(oldUpstream.unsubscribes.load(), 1);
  EXPECT_EQ(dones.load(), 1);

  Upstream newUpstream;
  expectOneUpstreamSubscribe(publisher, newUpstream);
  ASSERT_NE(subscribe(viewer, kTestTrackName, RequestID(2), false, createMockConsumer()), nullptr);
  ASSERT_NE(newUpstream.consumer, nullptr);
  EXPECT_TRUE(newUpstream.forward.load());

  newUpstream.consumer->publishDone(
      {RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "publisher ended the track"}
  );
  drive();
  removeSession(viewer);
  removeSession(publisher);
  driveIfMultiThread();
}

// A PUBLISH from another session that replaces an active track while it is being pulled leaves
// nothing of the pull behind: a subscriber on the old publisher's thread gets the PUBLISH.
TEST_P(MoQRelayActiveTrackTest, PublishDuringAPullServesTheNextSubscriber) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF keeps a forwarder per thread";
  }
  expectPublishDuringAPullServesTheNextSubscriber(/*firstLeaves=*/false);
}

// The same when the subscriber that started the pull leaves before it completes.
TEST_P(MoQRelayActiveTrackTest, PublishDuringAPullServesTheNextSubscriberAfterTheFirstLeaves) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF keeps a forwarder per thread";
  }
  expectPublishDuringAPullServesTheNextSubscriber(/*firstLeaves=*/true);
}

// A PUBLISH after PUBLISH_DONE is active again: answered unpaused, not paused when its subscriber
// leaves, and cached with no subscriber.
TEST_P(MoQRelayActiveTrackTest, RepublishAfterPublishDoneIsActiveAgain) {
  auto publisher = createMockSession();
  EXPECT_TRUE(publishOkForward(publisher, kTestTrackName, makePublishHandle()));
  auto first = getOrCreateMockState(publisher)->publishConsumers.back();
  withSessionContext(publisher, [&]() {
    first->publishDone({RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "track ended"});
  });
  drive();

  auto handle = makePublishHandle();
  ForwardUpdates updates;
  countForwardUpdates(handle, updates);
  EXPECT_TRUE(publishOkForward(publisher, kTestTrackName, handle));
  auto second = getOrCreateMockState(publisher)->publishConsumers.back();

  auto viewer = createMockSession();
  ASSERT_NE(subscribe(viewer, kTestTrackName, RequestID(0), true, createMockConsumer()), nullptr);
  drive();
  removeSession(viewer);
  drive();
  EXPECT_EQ(updates.pauses.load(), 0);

  withSessionContext(publisher, [&]() {
    auto group = second->beginSubgroup(0, 0, 0);
    ASSERT_TRUE(group.hasValue()) << group.error().describe();
    EXPECT_TRUE(group.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
    EXPECT_TRUE(group.value()->endOfSubgroup().hasValue());
  });
  drive();
  verifyOnRelayExec([&] {
    auto match = relay_->matchTracks(kTestNamespace, &kTestTrackName.trackName, 1);
    ASSERT_EQ(match.tracks.size(), 1);
    EXPECT_EQ(match.tracks[0].cachedBytes, 3);
    EXPECT_TRUE(match.tracks[0].active);
  });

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

namespace {

// One segment whose bytes end in the length field and bytes of `segment`.
std::string segmentEndingIn(const std::string& segment) {
  std::string out("x\0\0\0", 4);
  out.push_back(static_cast<char>(segment.size()));
  return out + segment;
}

bool isActive(const MoqxRelay& relay, std::vector<std::string> ns, std::string track) {
  return relay.isActiveTrack(FullTrackName{TrackNamespace{std::move(ns)}, std::move(track)});
}

} // namespace

// Namespace modes compare whole segments; track modes compare the name's bytes.
TEST(MoqxRelayActiveTrackRules, MatchModes) {
  using auth::MatchRuleType;
  MoqxRelay relay(MoqxRelay::Config{
      .activeTracks =
          {
              {.namespaceSegments = std::vector<std::string>{"live"},
               .namespaceMatchMode = MatchRuleType::Prefix},
              {.namespaceSegments = std::vector<std::string>{"cam"},
               .namespaceMatchMode = MatchRuleType::Suffix,
               .trackName = "-hd",
               .trackMatchMode = MatchRuleType::Suffix},
              {.namespaceSegments = std::vector<std::string>{"studio"},
               .namespaceMatchMode = MatchRuleType::Contains,
               .trackName = "audio",
               .trackMatchMode = MatchRuleType::Contains},
          },
  });

  EXPECT_TRUE(isActive(relay, {"live"}, "x"));
  EXPECT_TRUE(isActive(relay, {"live", "a"}, "x"));
  EXPECT_FALSE(isActive(relay, {"lively"}, "x"));
  EXPECT_FALSE(isActive(relay, {"a", "live"}, "x"));

  EXPECT_TRUE(isActive(relay, {"a", "cam"}, "video-hd"));
  EXPECT_FALSE(isActive(relay, {"a", "cam"}, "video-sd"));
  EXPECT_FALSE(isActive(relay, {"a", "webcam"}, "video-hd"));
  EXPECT_FALSE(isActive(relay, {"cam", "a"}, "video-hd"));

  EXPECT_TRUE(isActive(relay, {"a", "studio", "b"}, "main-audio-1"));
  EXPECT_FALSE(isActive(relay, {"a", "studio", "b"}, "video"));
  EXPECT_FALSE(isActive(relay, {"a", "studios"}, "audio"));

  EXPECT_FALSE(isActive(relay, {segmentEndingIn("cam")}, "video-hd"));
  EXPECT_FALSE(isActive(relay, {segmentEndingIn("studio")}, "audio"));
}

// A rule with no namespace matches every namespace; one with no track name matches every track.
TEST(MoqxRelayActiveTrackRules, OmittedFieldsMatchAnything) {
  MoqxRelay none;
  EXPECT_FALSE(isActive(none, {"live"}, "video"));

  MoqxRelay all(MoqxRelay::Config{.activeTracks = {config::ActiveTrackRule{}}});
  EXPECT_TRUE(isActive(all, {"live"}, "video"));
  EXPECT_TRUE(isActive(all, {}, ""));

  MoqxRelay byTrack(MoqxRelay::Config{.activeTracks = {{.trackName = "video"}}});
  EXPECT_TRUE(isActive(byTrack, {"live"}, "video"));
  EXPECT_TRUE(isActive(byTrack, {"a", "b"}, "video"));
  EXPECT_FALSE(isActive(byTrack, {"live"}, "audio"));
}

// An empty namespace list is a namespace to match, not an omitted one.
TEST(MoqxRelayActiveTrackRules, EmptyNamespaceMatchesOnlyTheEmptyNamespace) {
  MoqxRelay relay(
      MoqxRelay::Config{.activeTracks = {{.namespaceSegments = std::vector<std::string>{}}}}
  );
  EXPECT_TRUE(isActive(relay, {}, "video"));
  EXPECT_FALSE(isActive(relay, {"live"}, "video"));
}

} // namespace openmoq::moqx::test
