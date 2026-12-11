/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayTestFixture.h"

#include <folly/ScopeGuard.h>
#include <folly/coro/Baton.h>

namespace openmoq::moqx::test {

namespace {
// Fails any upstream fetch, and records that one was made.
void failUpstreamFetches(MockMoQSession& session, std::atomic<bool>& fetched) {
  ON_CALL(session, fetch(_, _)).WillByDefault([&fetched](Fetch, std::shared_ptr<FetchConsumer>) {
    fetched.store(true);
    return folly::coro::makeTask<Publisher::FetchResult>(folly::makeUnexpected(
        FetchError{RequestID(0), FetchErrorCode::INTERNAL_ERROR, "unexpected upstream fetch"}
    ));
  });
}

// Answers the upstream SUBSCRIBE with `largest`.
void answerUpstreamSubscribe(MockMoQSession& session, AbsoluteLocation largest) {
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  ok.trackAlias = TrackAlias(1);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  ok.largest = largest;
  EXPECT_CALL(session, subscribe(_, _)).WillOnce([ok](const auto& /*req*/, auto /*consumer*/) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(
            std::make_shared<NiceMock<MockSubscriptionHandle>>(ok)
        )
    );
  });
}

// Records the upstream FETCH into `captured` and ends it at once.
void answerUpstreamFetch(MockMoQSession& session, std::shared_ptr<Fetch> captured) {
  EXPECT_CALL(session, fetch(_, _))
      .WillOnce([captured](Fetch f, std::shared_ptr<FetchConsumer> consumer) {
        *captured = std::move(f);
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{5, 0}, {}}
        ));
      });
}

// Accepts one fill for `requestID` on `consumer` and sets `ended` when the fill ends.
void acceptFill(MockTrackConsumer& consumer, RequestID requestID, std::atomic<bool>& ended) {
  auto fill = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fill, endOfFetch()).WillOnce([&ended]() {
    ended.store(true);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  EXPECT_CALL(consumer, beginFill(requestID))
      .WillOnce(Return(
          folly::makeExpected<MoQPublishError>(std::shared_ptr<FetchConsumer>(std::move(fill)))
      ));
}

FillParameters fillFrom(AbsoluteLocation start) {
  FillParameters fill;
  fill.locationFilter = LocationFilter::absoluteStart(start);
  return fill;
}
} // namespace

// Test: FETCH with an empty namespace is rejected pre-draft-18.
TEST_P(MoQRelayTest, FetchEmptyNamespaceRejectedPreV18) {
  auto session = createMockSession();
  // Default session negotiates kVersionDraft16 (< 18)

  Fetch fetch(
      RequestID(0),
      FullTrackName{TrackNamespace{{}}, "track1"},
      AbsoluteLocation{0, 0},
      AbsoluteLocation{1, 0}
  );
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  withSessionContext(session, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_FALSE(res.hasValue());
    EXPECT_EQ(res.error().errorCode, FetchErrorCode::DOES_NOT_EXIST);
    EXPECT_EQ(res.error().reasonPhrase, "namespace required");
  });

  removeSession(session);
}

// Test: FETCH with an empty namespace is not rejected for its namespace on
// draft-18+ — it falls through to the normal "no such upstream" resolution.
TEST_P(MoQRelayTest, FetchEmptyNamespaceAllowedV18) {
  auto session = createMockSession();
  ON_CALL(*session, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft18));

  Fetch fetch(
      RequestID(0),
      FullTrackName{TrackNamespace{{}}, "track1"},
      AbsoluteLocation{0, 0},
      AbsoluteLocation{1, 0}
  );
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  withSessionContext(session, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_FALSE(res.hasValue());
    EXPECT_EQ(res.error().errorCode, FetchErrorCode::DOES_NOT_EXIST);
    EXPECT_EQ(res.error().reasonPhrase, "no upstream for fetch");
  });

  removeSession(session);
}

// Test: fetch fallback to subscriptions_ after publisher termination must not
// crash. When findNamespacePublisher is unset (no publishNamespace),
// fetch falls back to subscriptions_. After onPublishDone, upstream is null
// but the subscription entry remains if the forwarder has subscribers.
TEST_P(MoQRelayTest, FetchAfterPublisherTermination) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  auto fetchSession = createMockSession();

  // Publish WITHOUT publishNamespace so findNamespacePublisher is unset
  // and fetch falls back to subscriptions_
  auto publishConsumer = doPublish(publisherSession, kTestTrackName, /*addToState=*/false);

  // Subscriber with open subgroup so subscription survives publisher drain
  auto consumer = createMockConsumer();
  auto sg = createMockSubgroupConsumer();
  EXPECT_CALL(*consumer, beginSubgroup(0, 0, _, _))
      .WillOnce([&sg](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(sg);
      });
  auto handle = subscribeToTrack(subSession, kTestTrackName, consumer, RequestID(0));
  ASSERT_NE(handle, nullptr);

  // Begin subgroup to keep subscriber alive
  auto subgroupRes = publishConsumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(subgroupRes.hasValue());

  // Publisher terminates — clears upstream but subscription stays
  EXPECT_CALL(*consumer, publishDone(_))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  publishConsumer->publishDone(
      {RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "publisher ended"}
  );

  // Fetch from a different session — falls back to subscriptions_, gets null
  // upstream, then crashes at line 1011 dereferencing null upstreamSession
  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{1, 0});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    // Should return an error, not crash
    EXPECT_FALSE(res.hasValue());
    EXPECT_EQ(res.error().errorCode, FetchErrorCode::DOES_NOT_EXIST);
  });

  // Clean up
  EXPECT_CALL(*sg, reset(_)).Times(1);
  subgroupRes.value()->reset(ResetStreamErrorCode::CANCELLED);
  handle->unsubscribe();
  removeSession(publisherSession);
  removeSession(subSession);
  removeSession(fetchSession);
}

// Test: FETCH must prefer an exact-track upstream over a broader
// namespace-level publisher when both exist for the same track.
TEST_P(MoQRelayTest, FetchPrefersExactTrackOverNamespace) {
  auto namespacePublisher = createMockSession();
  auto trackPublisher = createMockSession();
  auto fetchSession = createMockSession();

  // Broad, namespace-level publisher for kTestNamespace.
  doPublishNamespace(namespacePublisher, kTestNamespace);

  // A distinct, more specific publisher for the exact track, landing in the
  // registry rather than the namespace tree.
  doPublish(trackPublisher, kTestTrackName, /*addToState=*/true);

  EXPECT_CALL(*namespacePublisher, fetch(_, _)).Times(0);
  EXPECT_CALL(*trackPublisher, fetch(_, _))
      .WillOnce([](Fetch, std::shared_ptr<FetchConsumer> consumer) {
        // Terminate the fetch so the cross-exec consumer drops its
        // self-anchor; a real upstream always ends the fetch.
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{0, 0}, {}}
        ));
      });

  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{1, 0});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, endOfFetch()).WillOnce([]() {
    return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
  });
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    EXPECT_TRUE(res.hasValue());
  });

  removeSession(namespacePublisher);
  removeSession(trackPublisher);
  removeSession(fetchSession);
}

// A republished track's PUBLISH Largest is past the cached objects, so a FETCH
// up to it goes upstream for the rest.
TEST_P(MoQRelayTest, FetchAfterRepublishRunsToPublishLargest) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto firstPublisher = createMockSession();
  auto secondPublisher = createMockSession();
  auto fetchSession = createMockSession();

  auto firstConsumer = doPublish(firstPublisher, kTestTrackName, /*addToState=*/false);
  auto sg = firstConsumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  firstConsumer->publishDone(
      {RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "publisher ended"}
  );
  driveIfMultiThread();

  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.largest = AbsoluteLocation{5, 0};
  withSessionContext(secondPublisher, [&]() {
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    ASSERT_TRUE(res.hasValue());
    getOrCreateMockState(secondPublisher)->publishConsumers.push_back(res->consumer);
    co_withExecutor(static_cast<folly::DrivableExecutor*>(exec_.get()), std::move(res->reply))
        .start();
  });
  driveIfMultiThread();

  std::atomic<bool> upstreamFetched{false};
  auto capturedFetch = std::make_shared<Fetch>();
  EXPECT_CALL(*secondPublisher, fetch(_, _))
      .WillOnce([capturedFetch,
                 &upstreamFetched](Fetch f, std::shared_ptr<FetchConsumer> consumer) {
        *capturedFetch = std::move(f);
        upstreamFetched.store(true);
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{5, 1}, {}}
        ));
      });

  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{6, 0});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, object(0, _, 0, _, _, _, _))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue());
    EXPECT_EQ(res.value()->fetchOk().endLocation, (AbsoluteLocation{5, 1}));
  });
  ASSERT_TRUE(driveUntil([&] { return upstreamFetched.load(); }))
      << "fetch past the cached Largest did not go upstream";
  auto [standalone, joining] = fetchType(*capturedFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{0, 1}));

  removeSession(firstPublisher);
  removeSession(secondPublisher);
  removeSession(fetchSession);
  driveIfMultiThread();
}

// matchTracks reports the payload bytes the cache holds for each track.
TEST_P(MoQRelayTest, MatchTracksReportsCachedBytes) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisher = createMockSession();
  auto consumer = doPublish(publisher, kTestTrackName);
  withSessionContext(publisher, [&]() {
    auto sg = consumer->beginSubgroup(0, 0, 0);
    ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
    EXPECT_TRUE(sg.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
    EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  });
  for (int i = 0; i < 20; ++i) {
    exec_->drive();
    driveIfMultiThread();
  }

  verifyOnRelayExec([&] {
    auto match = relay_->matchTracks(kTestNamespace, nullptr, 10);
    ASSERT_EQ(match.tracks.size(), 1);
    EXPECT_EQ(match.tracks[0].ftn, kTestTrackName);
    EXPECT_EQ(match.tracks[0].cachedBytes, 3);
  });

  removeSession(publisher);
  driveIfMultiThread();
}

// A fetch on a live track that starts after the Largest Object is refused without going upstream.
TEST_P(MoQRelayTest, FetchAfterLargestIsInvalidRange) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisher = createMockSession();
  auto fetchSession = createMockSession();

  auto consumer = doPublish(publisher, kTestTrackName, /*addToState=*/false);
  auto sg = consumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE(sg.value()->object(1, folly::IOBuf::copyBuffer("def")).hasValue());
  driveIfMultiThread();

  EXPECT_CALL(*publisher, fetch(_, _)).Times(0);
  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{1, 0}, AbsoluteLocation{2, 0});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasError());
    EXPECT_EQ(res.error().errorCode, FetchErrorCode::INVALID_RANGE);
  });

  EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  consumer->publishDone(
      {RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "publisher ended"}
  );
  driveIfMultiThread();

  removeSession(publisher);
  removeSession(fetchSession);
  driveIfMultiThread();
}

// A fetch on a live track that starts at the Largest Object is served.
TEST_P(MoQRelayTest, FetchAtLargestIsServed) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisher = createMockSession();
  auto fetchSession = createMockSession();

  auto consumer = doPublish(publisher, kTestTrackName, /*addToState=*/false);
  auto sg = consumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE(sg.value()->object(1, folly::IOBuf::copyBuffer("def")).hasValue());
  driveIfMultiThread();

  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 1}, AbsoluteLocation{0, 2});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, object(0, _, 1, _, _, _, _))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue());
  });
  driveIfMultiThread();

  EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  consumer->publishDone(
      {RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "publisher ended"}
  );
  driveIfMultiThread();

  removeSession(publisher);
  removeSession(fetchSession);
  driveIfMultiThread();
}

// Joining fetch referencing a PUBLISH: onPublishOk must store the PUBLISH_OK
// request id so the fetch matches the fanned-out subscription and resolves.
TEST_P(MoQRelayTest, JoiningFetchAgainstPublish) {
  auto publisherSession = createMockSession();
  auto subscriber = createMockSession();

  doPublishNamespace(publisherSession, kTestNamespace);

  std::atomic<bool> published{false};
  auto mockConsumer = createMockConsumer();
  EXPECT_CALL(*subscriber, publish(_, _))
      .WillOnce([&mockConsumer, &published](const PublishRequest&, auto) {
        published.store(true);
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            mockConsumer,
            []() -> folly::coro::Task<folly::Expected<PublishOk, PublishError>> {
              co_return PublishOk{
                  RequestID(7),
                  /*forward=*/true,
                  0,
                  GroupOrder::OldestFirst,
                  LocationFilter::nextObject()
              };
            }()
        });
      });

  doSubscribeNamespace(subscriber, kTestNamespace);

  // Publish the track with an initial largest so the fanned-out subscriber
  // snapshots a join point.
  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.largest = AbsoluteLocation{0, 0};
  withSessionContext(publisherSession, [&]() {
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    ASSERT_TRUE(res.hasValue());
    getOrCreateMockState(publisherSession)->publishConsumers.push_back(res->consumer);
    co_withExecutor(static_cast<folly::DrivableExecutor*>(exec_.get()), std::move(res->reply))
        .start();
  });
  exec_->drive();
  ASSERT_TRUE(driveUntil([&] { return published.load(); }))
      << "publish was not forwarded to the subscriber";
  // Flush the PUBLISH_OK reply so onPublishOk stores the request id before the fetch.
  for (int i = 0; i < 5; ++i) {
    exec_->drive();
  }

  std::atomic<bool> upstreamFetched{false};
  auto capturedFetch = std::make_shared<Fetch>();
  EXPECT_CALL(*publisherSession, fetch(_, _))
      .WillOnce([capturedFetch,
                 &upstreamFetched](Fetch f, std::shared_ptr<FetchConsumer> consumer) {
        *capturedFetch = std::move(f);
        upstreamFetched.store(true);
        // Terminate the fetch so the cross-exec consumer drops its self-anchor;
        // a real upstream always ends the fetch (here the resolved range is empty).
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{0, 0}, {}}
        ));
      });

  Fetch joiningFetch(RequestID(0), RequestID(7), /*joiningStart=*/0, FetchType::RELATIVE_JOINING);
  joiningFetch.fullTrackName = kTestTrackName;
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, endOfFetch()).WillOnce([]() {
    return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
  });
  withSessionContext(subscriber, [&]() {
    auto task = publisherInterface()->fetch(std::move(joiningFetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    EXPECT_TRUE(res.hasValue());
  });
  ASSERT_TRUE(driveUntil([&] { return upstreamFetched.load(); }))
      << "joining fetch was not resolved/forwarded upstream";

  auto [standalone, joining] = fetchType(*capturedFetch);
  EXPECT_EQ(joining, nullptr) << "joining fetch was not resolved to standalone";
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{0, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{0, 1}));

  removeSession(publisherSession);
  removeSession(subscriber);
  driveIfMultiThread();
}

// A joining FETCH pipelined behind its SUBSCRIBE, sent while that subscribe is still setting up
// this thread's forwarder, resolves against the joiner's subscription once setup completes.
TEST_P(MoQRelayTest, JoiningFetchWaitsForItsSubscribeSetup) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF sets up a per-thread forwarder the fetch can race";
  }

  // Publisher on its own iothread, so the subscriber thread's entry stays Pending while the
  // upstream SUBSCRIBE is held.
  auto& pubAux = makeAuxExec("pub-iothread");
  auto* pubEvb = pubAux.evb;
  auto publisherSession = std::make_shared<NiceMock<MockMoQSession>>(pubAux.exec);
  ON_CALL(*publisherSession, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft16));
  getOrCreateMockState(publisherSession);
  auto subSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  SubscribeOk upstreamOk;
  upstreamOk.requestID = RequestID(1);
  upstreamOk.trackAlias = TrackAlias(1);
  upstreamOk.expires = std::chrono::milliseconds(0);
  upstreamOk.groupOrder = GroupOrder::OldestFirst;
  upstreamOk.largest = AbsoluteLocation{3, 2};

  folly::coro::Baton upstreamGate;
  std::atomic<bool> upstreamSubscribeCalled{false};
  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce(
          [&](const SubscribeRequest&,
              std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            upstreamSubscribeCalled.store(true);
            co_await upstreamGate;
            auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(upstreamOk);
            co_return folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(handle);
          }
      );
  auto releaseGate = folly::makeGuard([&]() noexcept { upstreamGate.post(); });

  std::atomic<bool> upstreamFetched{false};
  auto capturedFetch = std::make_shared<Fetch>();
  EXPECT_CALL(*publisherSession, fetch(_, _))
      .WillOnce([capturedFetch,
                 &upstreamFetched](Fetch f, std::shared_ptr<FetchConsumer> consumer) {
        *capturedFetch = std::move(f);
        upstreamFetched.store(true);
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{3, 3}, {}}
        ));
      });

  auto pump = [&](auto pred) {
    for (int i = 0; i < 1000 && !pred(); ++i) {
      exec_->drive();
      pubEvb->runInEventBaseThreadAndWait([] {});
    }
    return pred();
  };

  auto subResult = std::make_shared<std::optional<Publisher::SubscribeResult>>();
  std::atomic<bool> subscribeDone{false};
  auto fetchResult = std::make_shared<std::optional<Publisher::FetchResult>>();
  std::atomic<bool> fetchDone{false};
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, endOfFetch()).WillOnce([]() {
    return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
  });
  withSessionContext(subSession, [&]() {
    SubscribeRequest sub;
    sub.fullTrackName = kTestTrackName;
    sub.requestID = RequestID(0);
    sub.filter = LocationFilter::nextObject();
    auto subTask = publisherInterface()->subscribe(std::move(sub), createMockConsumer());
    co_withExecutor(
        static_cast<folly::DrivableExecutor*>(exec_.get()),
        folly::coro::co_invoke(
            [t = std::move(subTask), subResult, &subscribeDone](
            ) mutable -> folly::coro::Task<void> {
              *subResult = co_await std::move(t);
              subscribeDone.store(true);
            }
        )
    ).start();
  });
  ASSERT_TRUE(pump([&] { return upstreamSubscribeCalled.load(); }))
      << "subscribe should park in the gated upstream SUBSCRIBE";

  withSessionContext(subSession, [&]() {
    Fetch joining(RequestID(2), RequestID(0), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
    joining.fullTrackName = kTestTrackName;
    auto fetchTask = publisherInterface()->fetch(std::move(joining), fetchConsumer);
    co_withExecutor(
        static_cast<folly::DrivableExecutor*>(exec_.get()),
        folly::coro::co_invoke(
            [t = std::move(fetchTask), fetchResult, &fetchDone](
            ) mutable -> folly::coro::Task<void> {
              *fetchResult = co_await std::move(t);
              fetchDone.store(true);
            }
        )
    ).start();
  });
  for (int i = 0; i < 50; ++i) {
    exec_->drive();
    pubEvb->runInEventBaseThreadAndWait([] {});
  }
  EXPECT_FALSE(upstreamFetched.load()) << "the joining fetch went upstream before its subscribe";

  releaseGate.dismiss();
  upstreamGate.post();
  ASSERT_TRUE(pump([&] { return subscribeDone.load() && fetchDone.load(); }));
  ASSERT_TRUE(subResult->value().hasValue());
  EXPECT_TRUE(fetchResult->value().hasValue());
  ASSERT_TRUE(upstreamFetched.load());

  // One group back from Largest {3, 2}.
  auto [standalone, joiningArgs] = fetchType(*capturedFetch);
  EXPECT_EQ(joiningArgs, nullptr) << "joining fetch was deferred instead of resolved";
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{2, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{3, 3}));

  subResult->value().value()->unsubscribe();
  subResult->reset();
  fetchResult->reset();
  removeSession(publisherSession);
  removeSession(subSession);
  for (int i = 0; i < 4; ++i) {
    driveIfMultiThread();
    pubEvb->runInEventBaseThreadAndWait([] {});
  }
}

// Same as above, with the publisher on the subscriber's thread, so the subscriber attaches
// directly to the publisher forwarder.
TEST_P(MoQRelayTest, JoiningFetchWaitsForItsSubscribeSetupOnPublisherThread) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF sets up a per-thread forwarder the fetch can race";
  }
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  SubscribeOk upstreamOk;
  upstreamOk.requestID = RequestID(1);
  upstreamOk.trackAlias = TrackAlias(1);
  upstreamOk.expires = std::chrono::milliseconds(0);
  upstreamOk.groupOrder = GroupOrder::OldestFirst;
  upstreamOk.largest = AbsoluteLocation{3, 2};

  folly::coro::Baton upstreamGate;
  std::atomic<bool> upstreamSubscribeCalled{false};
  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce(
          [&](const SubscribeRequest&,
              std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            upstreamSubscribeCalled.store(true);
            co_await upstreamGate;
            auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(upstreamOk);
            co_return folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(handle);
          }
      );
  auto releaseGate = folly::makeGuard([&]() noexcept { upstreamGate.post(); });

  auto capturedFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession, capturedFetch);

  auto subResult = std::make_shared<std::optional<Publisher::SubscribeResult>>();
  std::atomic<bool> subscribeDone{false};
  auto fetchResult = std::make_shared<std::optional<Publisher::FetchResult>>();
  std::atomic<bool> fetchDone{false};
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(subSession, [&]() {
    SubscribeRequest sub;
    sub.fullTrackName = kTestTrackName;
    sub.requestID = RequestID(0);
    sub.filter = LocationFilter::nextObject();
    auto subTask = publisherInterface()->subscribe(std::move(sub), createMockConsumer());
    co_withExecutor(
        sessionExec(),
        folly::coro::co_invoke(
            [t = std::move(subTask), subResult, &subscribeDone](
            ) mutable -> folly::coro::Task<void> {
              *subResult = co_await std::move(t);
              subscribeDone.store(true);
            }
        )
    ).start();
  });
  ASSERT_TRUE(driveUntil([&] { return upstreamSubscribeCalled.load(); }))
      << "subscribe should wait in the gated upstream SUBSCRIBE";

  withSessionContext(subSession, [&]() {
    Fetch joining(RequestID(2), RequestID(0), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
    joining.fullTrackName = kTestTrackName;
    auto fetchTask = publisherInterface()->fetch(std::move(joining), fetchConsumer);
    co_withExecutor(
        sessionExec(),
        folly::coro::co_invoke(
            [t = std::move(fetchTask), fetchResult, &fetchDone](
            ) mutable -> folly::coro::Task<void> {
              *fetchResult = co_await std::move(t);
              fetchDone.store(true);
            }
        )
    ).start();
  });
  exec_->driveFor(10);

  releaseGate.dismiss();
  upstreamGate.post();
  ASSERT_TRUE(driveUntil([&] { return subscribeDone.load() && fetchDone.load(); }));
  ASSERT_TRUE(subResult->value().hasValue());
  ASSERT_TRUE(fetchResult->value().hasValue()) << fetchResult->value().error().reasonPhrase;

  // One group back from Largest {3, 2}.
  auto [standalone, joiningArgs] = fetchType(*capturedFetch);
  EXPECT_EQ(joiningArgs, nullptr) << "joining fetch was not resolved to standalone";
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{2, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{3, 3}));

  subResult->value().value()->unsubscribe();
  subResult->reset();
  fetchResult->reset();
  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

// A joining FETCH pipelined behind a SUBSCRIBE that fails gets an error from the relay.
TEST_P(MoQRelayTest, JoiningFetchFailsWithItsSubscribe) {
  if (relayMode() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF sets up a per-thread forwarder the fetch can race";
  }

  auto& pubAux = makeAuxExec("pub-iothread");
  auto* pubEvb = pubAux.evb;
  auto publisherSession = std::make_shared<NiceMock<MockMoQSession>>(pubAux.exec);
  ON_CALL(*publisherSession, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft16));
  getOrCreateMockState(publisherSession);
  auto subSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);

  folly::coro::Baton upstreamGate;
  std::atomic<bool> upstreamSubscribeCalled{false};
  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce(
          [&](const SubscribeRequest&,
              std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            upstreamSubscribeCalled.store(true);
            co_await upstreamGate;
            co_return folly::makeUnexpected(
                SubscribeError{RequestID(1), SubscribeErrorCode::INTERNAL_ERROR, "upstream failed"}
            );
          }
      );
  auto releaseGate = folly::makeGuard([&]() noexcept { upstreamGate.post(); });
  std::atomic<bool> upstreamFetched{false};
  failUpstreamFetches(*publisherSession, upstreamFetched);

  auto pump = [&](auto pred) {
    for (int i = 0; i < 1000 && !pred(); ++i) {
      exec_->drive();
      pubEvb->runInEventBaseThreadAndWait([] {});
    }
    return pred();
  };

  auto subResult = std::make_shared<std::optional<Publisher::SubscribeResult>>();
  std::atomic<bool> subscribeDone{false};
  auto fetchResult = std::make_shared<std::optional<Publisher::FetchResult>>();
  std::atomic<bool> fetchDone{false};
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  withSessionContext(subSession, [&]() {
    auto subTask =
        publisherInterface()->subscribe(makeSubscribeRequest(RequestID(0)), createMockConsumer());
    co_withExecutor(
        static_cast<folly::DrivableExecutor*>(exec_.get()),
        folly::coro::co_invoke(
            [t = std::move(subTask), subResult, &subscribeDone](
            ) mutable -> folly::coro::Task<void> {
              *subResult = co_await std::move(t);
              subscribeDone.store(true);
            }
        )
    ).start();
  });
  ASSERT_TRUE(pump([&] { return upstreamSubscribeCalled.load(); }))
      << "subscribe should wait in the gated upstream SUBSCRIBE";

  withSessionContext(subSession, [&]() {
    Fetch joining(RequestID(2), RequestID(0), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
    joining.fullTrackName = kTestTrackName;
    auto fetchTask = publisherInterface()->fetch(std::move(joining), fetchConsumer);
    co_withExecutor(
        static_cast<folly::DrivableExecutor*>(exec_.get()),
        folly::coro::co_invoke(
            [t = std::move(fetchTask), fetchResult, &fetchDone](
            ) mutable -> folly::coro::Task<void> {
              *fetchResult = co_await std::move(t);
              fetchDone.store(true);
            }
        )
    ).start();
  });

  releaseGate.dismiss();
  upstreamGate.post();
  ASSERT_TRUE(pump([&] { return subscribeDone.load() && fetchDone.load(); }));
  EXPECT_FALSE(subResult->value().hasValue());
  EXPECT_FALSE(fetchResult->value().hasValue());
  EXPECT_FALSE(upstreamFetched.load()) << "the joining fetch went upstream unresolved";

  subResult->reset();
  fetchResult->reset();
  removeSession(publisherSession);
  removeSession(subSession);
  for (int i = 0; i < 4; ++i) {
    driveIfMultiThread();
    pubEvb->runInEventBaseThreadAndWait([] {});
  }
}

// A joining FETCH that names a subscription the session does not have gets an error from the
// relay.
TEST_P(MoQRelayTest, JoiningFetchWithoutSubscriptionFails) {
  auto publisherSession = createMockSession();
  auto fetchSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);
  std::atomic<bool> upstreamFetched{false};
  failUpstreamFetches(*publisherSession, upstreamFetched);

  Fetch joining(RequestID(2), RequestID(0), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
  joining.fullTrackName = kTestTrackName;
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(joining), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_FALSE(res.hasValue());
    EXPECT_EQ(res.error().errorCode, FetchErrorCode::DOES_NOT_EXIST);
  });
  EXPECT_FALSE(upstreamFetched.load()) << "the joining fetch went upstream unresolved";

  removeSession(publisherSession);
  removeSession(fetchSession);
}

// A joining FETCH that names the wrong request for the session's subscription gets an error
// from the relay.
TEST_P(MoQRelayTest, JoiningFetchForWrongRequestFails) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  doPublish(publisherSession, kTestTrackName);
  auto handle = subscribeToTrack(subSession, kTestTrackName, createMockConsumer(), RequestID(0));
  ASSERT_NE(handle, nullptr);
  std::atomic<bool> upstreamFetched{false};
  failUpstreamFetches(*publisherSession, upstreamFetched);

  Fetch joining(RequestID(2), RequestID(5), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
  joining.fullTrackName = kTestTrackName;
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  withSessionContext(subSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(joining), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    EXPECT_FALSE(res.hasValue());
  });
  EXPECT_FALSE(upstreamFetched.load()) << "the joining fetch went upstream unresolved";

  handle->unsubscribe();
  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

// A track's first subscriber, on the publisher's executor, gets its joining FETCH resolved
// after SUBSCRIBE_OK (#883).
TEST_P(MoQRelayTest, FirstSubscriberJoiningFetchOnPublisherExec) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);
  answerUpstreamSubscribe(*publisherSession, AbsoluteLocation{3, 2});
  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession, upstreamFetch);

  auto handle = subscribeToTrack(subSession, kTestTrackName, createMockConsumer(), RequestID(0));
  ASSERT_NE(handle, nullptr);

  Fetch joining(RequestID(2), RequestID(0), /*joiningStart=*/0, FetchType::RELATIVE_JOINING);
  joining.fullTrackName = kTestTrackName;
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(subSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(joining), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue()) << res.error().reasonPhrase;
  });

  auto [standalone, joiningArgs] = fetchType(*upstreamFetch);
  EXPECT_EQ(joiningArgs, nullptr) << "joining fetch was not resolved to standalone";
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{3, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{3, 3}));

  handle->unsubscribe();
  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

// Same as above, but the publisher session has its own executor on the subscriber's EventBase,
// as an upstream peering session does.
TEST_P(MoQRelayTest, FirstSubscriberJoiningFetchOnPublisherEventBase) {
  auto publisherSession =
      createMockSessionOn(std::make_shared<MoQFollyExecutorImpl>(exec_->getBackingEventBase()));
  auto subSession = createMockSession();
  doPublishNamespace(publisherSession, kTestNamespace);
  answerUpstreamSubscribe(*publisherSession, AbsoluteLocation{3, 2});
  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession, upstreamFetch);

  auto handle = subscribeToTrack(subSession, kTestTrackName, createMockConsumer(), RequestID(0));
  ASSERT_NE(handle, nullptr);

  Fetch joining(RequestID(2), RequestID(0), /*joiningStart=*/0, FetchType::RELATIVE_JOINING);
  joining.fullTrackName = kTestTrackName;
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(subSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(joining), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue()) << res.error().reasonPhrase;
  });

  auto [standalone, joiningArgs] = fetchType(*upstreamFetch);
  EXPECT_EQ(joiningArgs, nullptr) << "joining fetch was not resolved to standalone";
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{3, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{3, 3}));

  handle->unsubscribe();
  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

// A draft 22 SUBSCRIBE's fill opens on the subscriber's consumer and is served by an
// upstream FETCH that ends at upstream's Largest Object.
TEST_P(MoQRelayTest, SubscribeFillFetchesUpstreamThroughLargest) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession(kVersionDraft22);
  doPublishNamespace(publisherSession, kTestNamespace);
  answerUpstreamSubscribe(*publisherSession, AbsoluteLocation{5, 0});
  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession, upstreamFetch);

  auto consumer = createMockConsumer();
  std::atomic<bool> fillEnded{false};
  acceptFill(*consumer, RequestID(1), fillEnded);

  auto sub = makeSubscribeRequest(RequestID(1));
  sub.fill = fillFrom({3, 0});
  auto pending = startSubscribe(sessionExec(), subSession, std::move(sub), consumer);
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  getOrCreateMockState(subSession)->subscribeHandles.push_back(pending.handle());

  ASSERT_TRUE(driveUntil([&] { return fillEnded.load(); })) << "the fill did not end";
  auto [standalone, joining] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{3, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 1}));

  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

// A subscription that starts the track: upstream's SUBSCRIBE_OK has no Largest, and object
// {0,0} arrives before the relay resumes. The subscriber gets {0,0} live, so its fill is empty.
TEST_P(MoQRelayTest, FillOmitsObjectsDeliveredBeforeUpstreamOk) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession(kVersionDraft22);
  doPublishNamespace(publisherSession, kTestNamespace);

  SubscribeOk upstreamOk;
  upstreamOk.requestID = RequestID(1);
  upstreamOk.trackAlias = TrackAlias(1);
  upstreamOk.expires = std::chrono::milliseconds(0);
  upstreamOk.groupOrder = GroupOrder::OldestFirst;
  EXPECT_CALL(*publisherSession, subscribe(_, _))
      .WillOnce([upstreamOk](const auto& /*req*/, std::shared_ptr<TrackConsumer> upstreamConsumer) {
        EXPECT_TRUE(upstreamConsumer
                        ->objectStream(
                            ObjectHeader(0, 0, 0, 0, uint64_t(1)),
                            folly::IOBuf::copyBuffer("a"),
                            false
                        )
                        .hasValue());
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(
                std::make_shared<NiceMock<MockSubscriptionHandle>>(upstreamOk)
            )
        );
      });
  std::atomic<bool> upstreamFetched{false};
  failUpstreamFetches(*publisherSession, upstreamFetched);

  auto consumer = createMockConsumer();
  std::atomic<bool> delivered{false};
  EXPECT_CALL(*consumer, objectStream(_, _, _))
      .WillOnce([&delivered](const ObjectHeader&, Payload, bool) {
        delivered.store(true);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      });
  EXPECT_CALL(*consumer, beginFill(_)).Times(0);

  auto sub = makeSubscribeRequest(RequestID(1));
  sub.fill = FillParameters{};
  sub.fill->locationFilter = LocationFilter::relativeStart(1);
  auto pending = startSubscribe(sessionExec(), subSession, std::move(sub), consumer);
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  getOrCreateMockState(subSession)->subscribeHandles.push_back(pending.handle());

  ASSERT_TRUE(driveUntil([&] { return delivered.load(); })) << "{0,0} did not arrive live";
  exec_->drive();
  EXPECT_FALSE(upstreamFetched.load());

  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

// A subscriber that joins an existing subscription gets its fill too.
TEST_P(MoQRelayTest, JoiningSubscriberFillFetchesUpstream) {
  auto publisherSession = createMockSession();
  auto firstSession = createMockSession(kVersionDraft22);
  auto secondSession = createMockSession(kVersionDraft22);
  doPublishNamespace(publisherSession, kTestNamespace);
  answerUpstreamSubscribe(*publisherSession, AbsoluteLocation{5, 0});
  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession, upstreamFetch);

  ASSERT_NE(
      subscribeToTrack(firstSession, kTestTrackName, createMockConsumer(), RequestID(1)),
      nullptr
  );

  auto consumer = createMockConsumer();
  std::atomic<bool> fillEnded{false};
  acceptFill(*consumer, RequestID(2), fillEnded);
  auto sub = makeSubscribeRequest(RequestID(2));
  sub.fill = fillFrom({4, 0});
  auto pending = startSubscribe(sessionExec(), secondSession, std::move(sub), consumer);
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  getOrCreateMockState(secondSession)->subscribeHandles.push_back(pending.handle());

  ASSERT_TRUE(driveUntil([&] { return fillEnded.load(); })) << "the fill did not end";
  auto [standalone, joining] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{4, 0}));

  removeSession(publisherSession);
  removeSession(firstSession);
  removeSession(secondSession);
  driveIfMultiThread();
}

// A fill requested by REQUEST_UPDATE opens under the update's request ID.
TEST_P(MoQRelayTest, RequestUpdateFillFetchesUpstream) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession(kVersionDraft22);
  doPublishNamespace(publisherSession, kTestNamespace);
  answerUpstreamSubscribe(*publisherSession, AbsoluteLocation{5, 0});
  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession, upstreamFetch);

  auto consumer = createMockConsumer();
  auto handle = subscribeToTrack(subSession, kTestTrackName, consumer, RequestID(1));
  ASSERT_NE(handle, nullptr);

  std::atomic<bool> fillEnded{false};
  acceptFill(*consumer, RequestID(3), fillEnded);
  RequestUpdate update;
  update.requestID = RequestID(3);
  update.existingRequestID = RequestID(1);
  update.fill = fillFrom({2, 0});
  withSessionContext(subSession, [&]() {
    auto res = folly::coro::blockingWait(handle->requestUpdate(std::move(update)), exec_.get());
    EXPECT_TRUE(res.hasValue());
  });

  ASSERT_TRUE(driveUntil([&] { return fillEnded.load(); })) << "the fill did not end";
  auto [standalone, joining] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{2, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 1}));

  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

// A REQUEST_UPDATE fill on a track that the relay PUBLISHed to the subscriber. MoQSession
// dispatches the update in a request context that carries only the session.
TEST_P(MoQRelayTest, RequestUpdateFillOnARelayPublishFetchesUpstream) {
  auto publisherSession = createMockSession();
  auto subSession = createMockSession(kVersionDraft22);
  auto consumer = createMockConsumer();
  std::shared_ptr<Publisher::SubscriptionHandle> peer;
  RequestID publishID;
  ON_CALL(*subSession, publish(_, _))
      .WillByDefault([&](PublishRequest pub, std::shared_ptr<Publisher::SubscriptionHandle> h) {
        peer = std::move(h);
        publishID = pub.requestID;
        PublishOk ok{
            pub.requestID,
            /*forward=*/true,
            /*priority=*/128,
            std::nullopt,
            LocationFilter::nextObject()
        };
        return Subscriber::PublishResult(Subscriber::PublishConsumerAndReplyTask{
            consumer,
            folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok))
        });
      });
  doPublishNamespace(publisherSession, kTestNamespace);
  doSubscribeNamespace(subSession, kTestNamespace);
  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession, upstreamFetch);
  withSessionContext(publisherSession, [&] {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    pub.largest = AbsoluteLocation{5, 0};
    auto res = subscriberInterface()->publish(std::move(pub), makePublishHandle());
    ASSERT_TRUE(res.hasValue());
    getOrCreateMockState(publisherSession)->publishConsumers.push_back(res->consumer);
    co_withExecutor(static_cast<folly::DrivableExecutor*>(exec_.get()), std::move(res->reply))
        .start();
  });
  ASSERT_TRUE(driveUntil([&] { return peer != nullptr; })) << "the relay did not PUBLISH";

  std::atomic<bool> fillEnded{false};
  acceptFill(*consumer, RequestID(3), fillEnded);
  RequestUpdate update;
  update.requestID = RequestID(3);
  update.existingRequestID = publishID;
  update.fill = fillFrom({0, 0});
  {
    folly::RequestContextScopeGuard guard;
    folly::RequestContext::get()->setContextData(
        sessionRequestToken(),
        std::make_unique<MoQSession::MoQSessionRequestData>(subSession)
    );
    auto res = folly::coro::blockingWait(peer->requestUpdate(std::move(update)), exec_.get());
    EXPECT_TRUE(res.hasValue());
  }

  ASSERT_TRUE(driveUntil([&] { return fillEnded.load(); })) << "the fill did not end";
  auto [standalone, joining] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{0, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 1}));

  peer.reset();
  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
}

} // namespace openmoq::moqx::test
