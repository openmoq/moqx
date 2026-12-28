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
#include <folly/futures/Promise.h>

#include <deque>
#include <mutex>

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
    awaitPublishReply(std::move(res->reply));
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

// A FETCH that reaches an object still arriving from the publisher is served from
// the cache when the object completes.
TEST_P(MoQRelayTest, FetchWaitsForArrivingObject) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisher = createMockSession();
  auto fetchSession = createMockSession();

  auto consumer = doPublish(publisher, kTestTrackName, /*addToState=*/false);
  auto sg = consumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE(sg.value()->beginObject(1, 6, folly::IOBuf::copyBuffer("def")).hasValue());
  driveIfMultiThread();

  EXPECT_CALL(*publisher, fetch(_, _)).Times(0);
  std::atomic<bool> servedArriving{false};
  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{0, 2});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, object(0, _, 0, _, _, _, _))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_CALL(*fetchConsumer, object(0, _, 1, _, _, _, _))
      .WillOnce([&servedArriving](auto, auto, auto, const auto& payload, const auto&, auto, auto) {
        EXPECT_EQ(payload->computeChainDataLength(), 6);
        servedArriving.store(true);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      });
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue());
  });
  driveIfMultiThread();
  EXPECT_FALSE(servedArriving.load());

  EXPECT_TRUE(sg.value()->objectPayload(folly::IOBuf::copyBuffer("ghi"), false).hasValue());
  ASSERT_TRUE(driveUntil([&] { return servedArriving.load(); }))
      << "fetch did not get the object once it completed";

  EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  consumer->publishDone(
      {RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "publisher ended"}
  );
  driveIfMultiThread();

  removeSession(publisher);
  removeSession(fetchSession);
  driveIfMultiThread();
}

// The FETCH uses the cache when it resumes, so it must not outlast the relay.
TEST_P(MoQRelayTest, CancelledFetchFinishesWhileObjectIsStillArriving) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisher = createMockSession();
  auto fetchSession = createMockSession();

  auto consumer = doPublish(publisher, kTestTrackName, /*addToState=*/false);
  auto sg = consumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->beginObject(0, 6, folly::IOBuf::copyBuffer("abc")).hasValue());
  driveIfMultiThread();

  EXPECT_CALL(*publisher, fetch(_, _)).Times(0);
  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{0, 0}, AbsoluteLocation{0, 1});
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchConsumer, object(_, _, _, _, _, _, _)).Times(0);
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  std::shared_ptr<Publisher::FetchHandle> handle;
  withSessionContext(fetchSession, [&]() {
    auto task = publisherInterface()->fetch(std::move(fetch), fetchConsumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    ASSERT_TRUE(res.hasValue());
    handle = std::move(res.value());
  });
  std::weak_ptr<MockFetchConsumer> fetchRunning = fetchConsumer;
  fetchConsumer.reset();
  drainExecs();
  ASSERT_FALSE(fetchRunning.expired()) << "the fetch did not wait for the object";

  handle->fetchCancel();
  handle.reset();
  EXPECT_TRUE(driveUntil([&] { return fetchRunning.expired(); }))
      << "the cancelled fetch still runs";

  sg.value()->reset(ResetStreamErrorCode::SESSION_CLOSED);
  consumer->publishDone(
      {RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "publisher ended"}
  );
  driveIfMultiThread();
  removeSession(publisher);
  removeSession(fetchSession);
  driveIfMultiThread();
}

// A subscriber resumes the paused PUBLISH, first with SUBSCRIBE and then with
// REQUEST_UPDATE after a pause. Each OK reports the Largest from the publisher's
// REQUEST_UPDATE_OK, and a FETCH for the gap goes upstream.
TEST_P(MoQRelayTest, ResumeReportsUpstreamLargest) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  auto publisherSession = createMockSession();
  auto subscriberSession = createMockSession();
  auto fetchSession = createMockSession();

  // The publisher reports upstreamLargest in each REQUEST_UPDATE_OK.
  auto upstreamLargest = std::make_shared<AbsoluteLocation>(AbsoluteLocation{3, 0});
  auto mockHandle = makePublishHandle();
  ON_CALL(*mockHandle, requestUpdateResult()).WillByDefault([upstreamLargest] {
    RequestOk ok;
    ok.requestSpecificParams.emplace_back(
        folly::to_underlying(TrackRequestParamKey::LARGEST_OBJECT),
        *upstreamLargest
    );
    return folly::makeExpected<RequestError>(std::move(ok));
  });
  auto publishConsumer = doPublishWithHandle(publisherSession, kTestTrackName, mockHandle);
  auto sg = publishConsumer->beginSubgroup(0, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->object(0, folly::IOBuf::copyBuffer("abc")).hasValue());
  EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  driveIfMultiThread();

  auto handle =
      subscribeToTrack(subscriberSession, kTestTrackName, createMockConsumer(), RequestID(1));
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(handle->subscribeOk().largest, (AbsoluteLocation{3, 0}));
  auto forwardUpdate = [&](RequestID requestID, bool forward) {
    RequestUpdate update;
    update.requestID = requestID;
    update.existingRequestID = RequestID(1);
    update.forward = forward;
    return folly::coro::blockingWait(handle->requestUpdate(std::move(update)), exec_.get());
  };
  ASSERT_TRUE(forwardUpdate(RequestID(2), false).hasValue());
  driveIfMultiThread();

  // The publisher produced through {5, 0} while paused.
  *upstreamLargest = AbsoluteLocation{5, 0};
  auto ok = forwardUpdate(RequestID(3), true);
  ASSERT_TRUE(ok.hasValue());
  ASSERT_EQ(ok->requestSpecificParams.size(), 1);
  EXPECT_EQ(ok->requestSpecificParams[0].largestObject, (AbsoluteLocation{5, 0}));

  std::atomic<bool> upstreamFetched{false};
  auto capturedFetch = std::make_shared<Fetch>();
  EXPECT_CALL(*publisherSession, fetch(_, _))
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

  handle->unsubscribe();
  removeSession(subscriberSession);
  removeSession(fetchSession);
  removeSession(publisherSession);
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

// The subscriber's session closes while its joining FETCH waits for the SUBSCRIBE's setup. The
// close cancels the FETCH and releases the session's publish handler.
TEST_P(MoQRelayTest, SessionCloseWhileJoiningFetchWaitsForSetup) {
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
  std::atomic<bool> upstreamFetched{false};
  failUpstreamFetches(*publisherSession, upstreamFetched);

  auto subscribe = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(0)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return upstreamSubscribeCalled.load(); }))
      << "subscribe should wait in the gated upstream SUBSCRIBE";

  folly::CancellationSource sessionClosed;
  auto fetchResult = std::make_shared<std::optional<Publisher::FetchResult>>();
  std::atomic<bool> fetchDone{false};
  withSessionContext(subSession, [&]() {
    Fetch joining(RequestID(2), RequestID(0), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
    joining.fullTrackName = kTestTrackName;
    auto fetchTask = publisherInterface()->fetch(
        std::move(joining),
        std::make_shared<NiceMock<MockFetchConsumer>>()
    );
    co_withExecutor(
        sessionExec(),
        folly::coro::co_invoke(
            [t = std::move(fetchTask), token = sessionClosed.getToken(), fetchResult, &fetchDone](
            ) mutable -> folly::coro::Task<void> {
              *fetchResult =
                  co_await folly::coro::co_withCancellation(std::move(token), std::move(t));
              fetchDone.store(true);
            }
        )
    ).start();
  });
  exec_->driveFor(10);
  ASSERT_FALSE(fetchDone.load()) << "the joining fetch should wait for its subscribe";

  sessionClosed.requestCancellation();
  ASSERT_EQ(publisherInterface_.use_count(), 1) << "the test should hold the only reference";
  publisherInterface_.reset();

  releaseGate.dismiss();
  upstreamGate.post();
  ASSERT_TRUE(driveUntil([&] { return subscribe.ready() && fetchDone.load(); }));
  ASSERT_TRUE(fetchResult->value().hasError());
  EXPECT_EQ(fetchResult->value().error().errorCode, FetchErrorCode::CANCELLED);
  EXPECT_FALSE(upstreamFetched.load()) << "a cancelled joining fetch went upstream";

  if (auto handle = subscribe.handle()) {
    handle->unsubscribe();
  }
  removeSession(publisherSession);
  removeSession(subSession);
  driveIfMultiThread();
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

namespace {
// Holds each forward=1 or filter REQUEST_UPDATE until the test answers it, and answers the
// rest at once.
class HeldResumeHandle : public Publisher::SubscriptionHandle {
public:
  explicit HeldResumeHandle(std::optional<AbsoluteLocation> largest = std::nullopt)
      : SubscriptionHandle(makeOk(largest)) {}

  void unsubscribe(ResetStreamErrorCode) override {}

  folly::coro::Task<folly::Expected<RequestOk, RequestError>> requestUpdate(RequestUpdate update
  ) override {
    if (!update.forward.value_or(false) && !update.filter) {
      co_return emptyOk();
    }
    auto [promise, future] = folly::makePromiseContract<folly::Expected<RequestOk, RequestError>>();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      held_.push_back(std::move(promise));
      if (update.filter) {
        filters_.push_back(*update.filter);
      }
    }
    co_return co_await std::move(future);
  }

  size_t held() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return held_.size();
  }

  std::vector<LocationFilter> filters() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return filters_;
  }

  // Answers the oldest held resume with `largest` as its Largest Object.
  void replyLargest(AbsoluteLocation largest) {
    auto ok = emptyOk();
    ok.requestSpecificParams.emplace_back(
        folly::to_underlying(TrackRequestParamKey::LARGEST_OBJECT),
        largest
    );
    reply(std::move(ok));
  }

  void replyError() {
    reply(folly::makeUnexpected(
        RequestError(RequestID(0), RequestErrorCode::INTERNAL_ERROR, "resume failed")
    ));
  }

  void failAll() {
    while (held() > 0) {
      replyError();
    }
  }

private:
  static SubscribeOk makeOk(std::optional<AbsoluteLocation> largest) {
    SubscribeOk ok;
    ok.requestID = RequestID(0);
    ok.trackAlias = TrackAlias(0);
    ok.expires = std::chrono::milliseconds(0);
    ok.groupOrder = GroupOrder::OldestFirst;
    ok.largest = largest;
    return ok;
  }

  static RequestOk emptyOk() {
    return RequestOk{.requestID = RequestID(0), .requestSpecificParams = {}, .trackProperties = {}};
  }

  void reply(folly::Expected<RequestOk, RequestError> result) {
    folly::Promise<folly::Expected<RequestOk, RequestError>> promise;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (held_.empty()) {
        ADD_FAILURE() << "no resume is held";
        return;
      }
      promise = std::move(held_.front());
      held_.pop_front();
    }
    promise.setValue(std::move(result));
  }

  mutable std::mutex mutex_;
  std::deque<folly::Promise<folly::Expected<RequestOk, RequestError>>> held_;
  std::vector<LocationFilter> filters_;
};

std::optional<AbsoluteLocation> okLargest(const RequestOk& ok) {
  for (const auto& param : ok.requestSpecificParams) {
    if (param.key == folly::to_underlying(TrackRequestParamKey::LARGEST_OBJECT)) {
      return param.largestObject;
    }
  }
  return std::nullopt;
}
} // namespace

// A PUBLISH whose handle holds each resume, so a test sees what waits on the publisher's
// REQUEST_UPDATE_OK.
class MoqxRelayResumeTest : public MoQRelayTest {
protected:
  void SetUp() override {
    MoQRelayTest::SetUp();
    resetRelay(config::CacheConfig{.maxCachedTracks = 10});
    relay_->setAllowedNamespacePrefix(kAllowedPrefix);
    publisherSession_ = createMockSession();
    publishConsumer_ = doPublishWithHandle(publisherSession_, kTestTrackName, upstream_);
  }

  void TearDown() override {
    upstream_->failAll();
    // Released before the relay thread, which the filter posts its delete to.
    publishConsumer_.reset();
    MoQRelayTest::TearDown();
  }

  // Subscribes, and answers the resume that the SUBSCRIBE starts with `largest`.
  std::shared_ptr<SubscriptionHandle> subscribe(
      const std::shared_ptr<MoQSession>& session,
      std::shared_ptr<TrackConsumer> consumer,
      AbsoluteLocation largest
  ) {
    auto pending = startSubscribe(
        sessionExec(),
        session,
        makeSubscribeRequest(RequestID(1)),
        std::move(consumer)
    );
    if (!driveUntil([&] { return upstream_->held() == 1; })) {
      ADD_FAILURE() << "the SUBSCRIBE did not resume the publisher";
      return nullptr;
    }
    upstream_->replyLargest(largest);
    if (!driveUntil([&] { return pending.ready(); })) {
      ADD_FAILURE() << "the SUBSCRIBE did not finish";
      return nullptr;
    }
    return pending.handle();
  }

  // Starts a REQUEST_UPDATE on `exec` without waiting for its OK.
  folly::SemiFuture<folly::Expected<RequestOk, RequestError>> startUpdate(
      const std::shared_ptr<MoQSession>& session,
      const std::shared_ptr<SubscriptionHandle>& handle,
      RequestUpdate update,
      folly::Executor* exec = nullptr
  ) {
    return withSessionContext(session, [&]() {
      return co_withExecutor(
                 folly::getKeepAliveToken(exec ? exec : sessionExec()),
                 handle->requestUpdate(std::move(update))
      )
          .start();
    });
  }

  static RequestUpdate forwardUpdate(RequestID requestID, bool forward) {
    RequestUpdate update;
    update.requestID = requestID;
    update.existingRequestID = RequestID(1);
    update.forward = forward;
    return update;
  }

  // Pauses the subscription, which pauses the publisher.
  void pause(
      const std::shared_ptr<MoQSession>& session,
      const std::shared_ptr<SubscriptionHandle>& handle,
      folly::Executor* exec = nullptr
  ) {
    auto ok = startUpdate(session, handle, forwardUpdate(RequestID(2), false), exec);
    ASSERT_TRUE(driveUntil([&] { return ok.isReady(); })) << "the pause did not finish";
    ASSERT_TRUE(std::move(ok).get().hasValue());
  }

  std::shared_ptr<HeldResumeHandle> upstream_ = std::make_shared<HeldResumeHandle>();
  std::shared_ptr<MockMoQSession> publisherSession_;
  std::shared_ptr<TrackConsumer> publishConsumer_;
};

// A SUBSCRIBE that resumes the paused publisher waits for its REQUEST_UPDATE_OK, and its
// SUBSCRIBE_OK reports that Largest Object.
TEST_P(MoqxRelayResumeTest, SubscribeWaitsForPublisherReply) {
  auto subSession = createMockSession();
  auto pending = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  EXPECT_FALSE(pending.ready()) << "SUBSCRIBE_OK did not wait for the publisher";

  upstream_->replyLargest({3, 0});
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(handle->subscribeOk().largest, (AbsoluteLocation{3, 0}));

  handle->unsubscribe();
  removeSession(subSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// Below draft 22, a bounded SUBSCRIBE that passed the range check still succeeds when the
// publisher's reply moves Largest past its end group. The subscriber can update its range.
TEST_P(MoqxRelayResumeTest, SubscribeEndBehindPublisherLargestIsAccepted) {
  auto subSession = createMockSession(kVersionDraft16);
  auto sub = makeSubscribeRequest(RequestID(1));
  sub.filter = LocationFilter::range(kLocationMin, uint64_t(2));
  auto pending = startSubscribe(sessionExec(), subSession, std::move(sub), createMockConsumer());
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));

  upstream_->replyLargest({5, 0});
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(handle->subscribeOk().largest, (AbsoluteLocation{5, 0}));

  handle->unsubscribe();
  removeSession(subSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// A resume's REQUEST_UPDATE_OK waits for the publisher's, and reports its Largest Object.
TEST_P(MoqxRelayResumeTest, ResumeOkWaitsForPublisherReply) {
  auto subSession = createMockSession();
  auto handle = subscribe(subSession, createMockConsumer(), {3, 0});
  ASSERT_NE(handle, nullptr);
  pause(subSession, handle);

  auto ok = startUpdate(subSession, handle, forwardUpdate(RequestID(3), true));
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  EXPECT_FALSE(ok.isReady()) << "REQUEST_UPDATE_OK did not wait for the publisher";

  upstream_->replyLargest({5, 2});
  ASSERT_TRUE(driveUntil([&] { return ok.isReady(); }));
  auto res = std::move(ok).get();
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(okLargest(*res), (AbsoluteLocation{5, 2}));

  handle->unsubscribe();
  removeSession(subSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// The resume's OK completes only after the cache learns the publisher's Largest, so a
// joining FETCH that follows it finds the cache up to date. relayExec is parked so the
// cache update cannot run before the check.
TEST_P(MoqxRelayResumeTest, ResumeOkWaitsForCacheLargest) {
  if (GetParam() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only LF runs the waiter off relayExec";
  }
  auto subSession = createMockSession();
  auto handle = subscribe(subSession, createMockConsumer(), {3, 0});
  ASSERT_NE(handle, nullptr);
  pause(subSession, handle);

  auto ok = startUpdate(subSession, handle, forwardUpdate(RequestID(3), true));
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  auto gate = parkRelayExec();
  upstream_->replyLargest({5, 2});
  for (int i = 0; i < 20 && !ok.isReady(); ++i) {
    exec_->driveSessionExecOnly();
  }
  EXPECT_FALSE(ok.isReady()) << "the OK completed before the cache update";

  gate.release();
  ASSERT_TRUE(driveUntil([&] { return ok.isReady(); }));
  auto res = std::move(ok).get();
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(okLargest(*res), (AbsoluteLocation{5, 2}));

  handle->unsubscribe();
  removeSession(subSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// The subscriber receives an object that arrives before the publisher's REQUEST_UPDATE_OK,
// so the downstream OK reports the publisher's Largest Object, not the object.
TEST_P(MoqxRelayResumeTest, PublisherReplyWinsOverEarlierObject) {
  auto subSession = createMockSession();
  auto consumer = createMockConsumer();
  std::atomic<bool> gotObject{false};
  ON_CALL(*consumer, beginSubgroup(_, _, _, _))
      .WillByDefault([this, &gotObject](auto, auto, auto, auto) {
        auto sg = createMockSubgroupConsumer();
        ON_CALL(*sg, object(_, _, _, _)).WillByDefault([&gotObject](auto, auto, auto, auto) {
          gotObject.store(true);
          return folly::makeExpected<MoQPublishError>(folly::unit);
        });
        return folly::makeExpected<MoQPublishError>(std::shared_ptr<SubgroupConsumer>(sg));
      });
  auto handle = subscribe(subSession, consumer, {3, 0});
  ASSERT_NE(handle, nullptr);
  pause(subSession, handle);

  auto ok = startUpdate(subSession, handle, forwardUpdate(RequestID(3), true));
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  auto sg = publishConsumer_->beginSubgroup(5, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->object(3, folly::IOBuf::copyBuffer("abc")).hasValue());
  ASSERT_TRUE(driveUntil([&] { return gotObject.load(); }));

  upstream_->replyLargest({5, 2});
  ASSERT_TRUE(driveUntil([&] { return ok.isReady(); }));
  auto res = std::move(ok).get();
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(okLargest(*res), (AbsoluteLocation{5, 2}));

  EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  handle->unsubscribe();
  removeSession(subSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// A SUBSCRIBE that waits on a resume receives an object that arrives before the publisher's
// REQUEST_UPDATE_OK, so its SUBSCRIBE_OK reports the publisher's Largest Object, not the
// object. The subscriber is on its own thread, so LocalForwarder sets up its local forwarder.
TEST_P(MoqxRelayResumeTest, SubscribeOkTakesPublisherReplyOverEarlierObject) {
  if (relayMode() == RelayMode::SingleThread) {
    GTEST_SKIP() << "SingleThread runs every session on one thread";
  }
  auto& subAux = makeAuxExec("resume-sub");
  auto subSession = createMockSessionOn(subAux.exec);
  auto consumer = createMockConsumer();
  std::atomic<bool> gotObject{false};
  ON_CALL(*consumer, beginSubgroup(_, _, _, _))
      .WillByDefault([this, &gotObject](auto, auto, auto, auto) {
        auto sg = createMockSubgroupConsumer();
        ON_CALL(*sg, object(_, _, _, _)).WillByDefault([&gotObject](auto, auto, auto, auto) {
          gotObject.store(true);
          return folly::makeExpected<MoQPublishError>(folly::unit);
        });
        return folly::makeExpected<MoQPublishError>(std::shared_ptr<SubgroupConsumer>(sg));
      });
  auto pending =
      launchSubscribeOn(subAux.evb, subSession, makeSubscribeRequest(RequestID(1)), consumer);
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  auto sg = publishConsumer_->beginSubgroup(5, 0, 0);
  ASSERT_TRUE(sg.hasValue()) << sg.error().describe();
  EXPECT_TRUE(sg.value()->object(3, folly::IOBuf::copyBuffer("abc")).hasValue());
  ASSERT_TRUE(driveUntil([&] { return gotObject.load(); }));

  upstream_->replyLargest({5, 2});
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(handle->subscribeOk().largest, (AbsoluteLocation{5, 2}));

  EXPECT_TRUE(sg.value()->endOfSubgroup().hasValue());
  getOrCreateMockState(subSession)->subscribeHandles.push_back(handle);
  removeSession(publisherSession_);
  // The handle unsubscribes from a forwarder that the subscriber's thread owns.
  subAux.evb->runInEventBaseThreadAndWait([&] { removeSession(subSession); });
  driveIfMultiThread();
  subAux.evb->runInEventBaseThreadAndWait([] {});
}

// A failed resume upstream releases the downstream OK with the Largest Object from before
// the pause.
TEST_P(MoqxRelayResumeTest, PublisherErrorReleasesWithOldLargest) {
  auto subSession = createMockSession();
  auto handle = subscribe(subSession, createMockConsumer(), {3, 0});
  ASSERT_NE(handle, nullptr);
  pause(subSession, handle);

  auto ok = startUpdate(subSession, handle, forwardUpdate(RequestID(3), true));
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  upstream_->replyError();
  ASSERT_TRUE(driveUntil([&] { return ok.isReady(); }));
  auto res = std::move(ok).get();
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(okLargest(*res), (AbsoluteLocation{3, 0}));

  handle->unsubscribe();
  removeSession(subSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// A fill in the resume ends at the publisher's Largest Object, not the one from before
// the pause.
TEST_P(MoqxRelayResumeTest, FillInResumeEndsAtPublisherLargest) {
  auto subSession = createMockSession(kVersionDraft22);
  auto consumer = createMockConsumer();
  auto handle = subscribe(subSession, consumer, {3, 0});
  ASSERT_NE(handle, nullptr);
  pause(subSession, handle);

  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession_, upstreamFetch);
  std::atomic<bool> fillEnded{false};
  acceptFill(*consumer, RequestID(3), fillEnded);
  auto update = forwardUpdate(RequestID(3), true);
  update.fill = fillFrom({1, 0});
  auto ok = startUpdate(subSession, handle, std::move(update));
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  upstream_->replyLargest({5, 2});

  ASSERT_TRUE(driveUntil([&] { return ok.isReady() && fillEnded.load(); }))
      << "the resume or its fill did not finish";
  auto [standalone, joining] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{1, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 3}));

  handle->unsubscribe();
  removeSession(subSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// A fill in a SUBSCRIBE that resumes the publisher ends at the publisher's Largest Object,
// not the one from before the pause.
TEST_P(MoqxRelayResumeTest, FillInResumingSubscribeEndsAtPublisherLargest) {
  auto firstSession = createMockSession();
  auto first = subscribe(firstSession, createMockConsumer(), {3, 0});
  ASSERT_NE(first, nullptr);
  pause(firstSession, first);

  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession_, upstreamFetch);
  auto subSession = createMockSession(kVersionDraft22);
  auto consumer = createMockConsumer();
  std::atomic<bool> fillEnded{false};
  acceptFill(*consumer, RequestID(1), fillEnded);
  auto sub = makeSubscribeRequest(RequestID(1));
  sub.fill = fillFrom({1, 0});
  auto pending = startSubscribe(sessionExec(), subSession, std::move(sub), consumer);
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  upstream_->replyLargest({5, 2});

  ASSERT_TRUE(driveUntil([&] { return pending.ready() && fillEnded.load(); }))
      << "the SUBSCRIBE or its fill did not finish";
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  auto [standalone, joining] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{1, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 3}));

  handle->unsubscribe();
  first->unsubscribe();
  removeSession(subSession);
  removeSession(firstSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// A joining FETCH that arrives while its SUBSCRIBE waits on a resume ends at the publisher's
// Largest, not the one from before the pause.
TEST_P(MoqxRelayResumeTest, JoiningFetchDuringResumeEndsAtPublisherLargest) {
  auto firstSession = createMockSession();
  auto first = subscribe(firstSession, createMockConsumer(), {3, 0});
  ASSERT_NE(first, nullptr);
  pause(firstSession, first);

  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession_, upstreamFetch);
  auto subSession = createMockSession();
  auto pending = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));

  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  std::atomic<bool> fetchEnded{false};
  EXPECT_CALL(*fetchConsumer, endOfFetch()).WillOnce([&fetchEnded]() {
    fetchEnded.store(true);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  auto fetchResult = std::make_shared<std::optional<Publisher::FetchResult>>();
  withSessionContext(subSession, [&]() {
    Fetch joining(RequestID(3), RequestID(1), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
    joining.fullTrackName = kTestTrackName;
    co_withExecutor(
        sessionExec(),
        folly::coro::co_invoke(
            [t = publisherInterface()->fetch(std::move(joining), fetchConsumer), fetchResult](
            ) mutable -> folly::coro::Task<void> { *fetchResult = co_await std::move(t); }
        )
    ).start();
  });
  // Non-blocking: SingleThread's drive() would wait on a timer while the FETCH waits.
  for (int i = 0; i < 4; ++i) {
    exec_->getBackingEventBase()->loopOnce(EVLOOP_NONBLOCK);
    if (relayEvb_) {
      relayEvb_->runInEventBaseThreadAndWait([] {});
    }
  }
  EXPECT_FALSE(fetchResult->has_value()) << "the joining FETCH did not wait for the resume";
  upstream_->replyLargest({5, 2});

  ASSERT_TRUE(driveUntil([&] {
    return pending.ready() && fetchResult->has_value() && fetchEnded.load();
  }));
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  ASSERT_TRUE(fetchResult->value().hasValue()) << fetchResult->value().error().reasonPhrase;
  auto [standalone, joiningArgs] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{4, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 3}));

  fetchResult->reset();
  handle->unsubscribe();
  first->unsubscribe();
  removeSession(subSession);
  removeSession(firstSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// With the subscribers on their own thread, a joining FETCH that arrives while its SUBSCRIBE
// waits on a resume ends at the publisher's Largest. The first subscriber leaves LocalForwarder
// a ready local forwarder on that thread, which the FETCH waits on.
TEST_P(MoqxRelayResumeTest, CrossThreadJoiningFetchDuringResumeEndsAtPublisherLargest) {
  if (relayMode() == RelayMode::SingleThread) {
    GTEST_SKIP() << "SingleThread runs every session on one thread";
  }
  auto& subAux = makeAuxExec("resume-sub");
  auto firstSession = createMockSessionOn(subAux.exec);
  auto firstPending = launchSubscribeOn(
      subAux.evb,
      firstSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  upstream_->replyLargest({3, 0});
  ASSERT_TRUE(driveUntil([&] { return firstPending.ready(); }));
  auto first = firstPending.handle();
  ASSERT_NE(first, nullptr);
  pause(firstSession, first, subAux.evb);

  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession_, upstreamFetch);
  auto subSession = createMockSessionOn(subAux.exec);
  auto pending = launchSubscribeOn(
      subAux.evb,
      subSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));

  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  std::atomic<bool> fetchEnded{false};
  EXPECT_CALL(*fetchConsumer, endOfFetch()).WillOnce([&fetchEnded]() {
    fetchEnded.store(true);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  auto fetchResult = std::make_shared<std::optional<Publisher::FetchResult>>();
  // Set on the aux thread after fetchResult is stored, so the test thread reads it only then.
  auto fetchDone = std::make_shared<std::atomic<bool>>(false);
  subAux.evb->runInEventBaseThreadAndWait([&] {
    withSessionContext(subSession, [&]() {
      Fetch joining(RequestID(3), RequestID(1), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
      joining.fullTrackName = kTestTrackName;
      co_withExecutor(
          subAux.evb,
          folly::coro::co_invoke(
              [t = publisherInterface()->fetch(std::move(joining), fetchConsumer),
               fetchResult,
               fetchDone]() mutable -> folly::coro::Task<void> {
                *fetchResult = co_await std::move(t);
                fetchDone->store(true);
              }
          )
      ).start();
    });
  });
  subAux.evb->runInEventBaseThreadAndWait([] {});
  EXPECT_FALSE(fetchDone->load()) << "the joining FETCH did not wait for the resume";
  upstream_->replyLargest({5, 2});

  ASSERT_TRUE(driveUntil([&] { return pending.ready() && fetchDone->load() && fetchEnded.load(); })
  );
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  ASSERT_TRUE(fetchResult->value().hasValue()) << fetchResult->value().error().reasonPhrase;
  auto [standalone, joiningArgs] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{4, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 3}));

  fetchResult->reset();
  getOrCreateMockState(subSession)->subscribeHandles.push_back(handle);
  getOrCreateMockState(firstSession)->subscribeHandles.push_back(first);
  removeSession(publisherSession_);
  // The handles unsubscribe from a forwarder that the subscribers' thread owns.
  subAux.evb->runInEventBaseThreadAndWait([&] {
    removeSession(subSession);
    removeSession(firstSession);
  });
  driveIfMultiThread();
  subAux.evb->runInEventBaseThreadAndWait([] {});
}

// A joining FETCH that runs after the publisher's reply but before its SUBSCRIBE resumes
// still ends at the Largest that the SUBSCRIBE_OK reports.
TEST_P(MoqxRelayResumeTest, JoiningFetchBeforeSubscribeResumesEndsAtPublisherLargest) {
  auto firstSession = createMockSession();
  auto first = subscribe(firstSession, createMockConsumer(), {3, 0});
  ASSERT_NE(first, nullptr);
  pause(firstSession, first);

  auto upstreamFetch = std::make_shared<Fetch>();
  answerUpstreamFetch(*publisherSession_, upstreamFetch);
  auto subSession = createMockSession();
  auto pending = startSubscribe(
      sessionExec(),
      subSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));

  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  std::atomic<bool> fetchEnded{false};
  EXPECT_CALL(*fetchConsumer, endOfFetch()).WillOnce([&fetchEnded]() {
    fetchEnded.store(true);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  auto fetchResult = std::make_shared<std::optional<Publisher::FetchResult>>();
  // Queued behind the reply, so it runs after the reply and before the SUBSCRIBE resumes.
  upstream_->replyLargest({5, 2});
  withSessionContext(subSession, [&]() {
    Fetch joining(RequestID(3), RequestID(1), /*joiningStart=*/1, FetchType::RELATIVE_JOINING);
    joining.fullTrackName = kTestTrackName;
    co_withExecutor(
        sessionExec(),
        folly::coro::co_invoke(
            [t = publisherInterface()->fetch(std::move(joining), fetchConsumer), fetchResult](
            ) mutable -> folly::coro::Task<void> { *fetchResult = co_await std::move(t); }
        )
    ).start();
  });

  ASSERT_TRUE(driveUntil([&] {
    return pending.ready() && fetchResult->has_value() && fetchEnded.load();
  }));
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(handle->subscribeOk().largest, (AbsoluteLocation{5, 2}));
  ASSERT_TRUE(fetchResult->value().hasValue()) << fetchResult->value().error().reasonPhrase;
  auto [standalone, joiningArgs] = fetchType(*upstreamFetch);
  ASSERT_NE(standalone, nullptr);
  EXPECT_EQ(standalone->start, (AbsoluteLocation{4, 0}));
  EXPECT_EQ(standalone->end, (AbsoluteLocation{5, 3}));

  fetchResult->reset();
  handle->unsubscribe();
  first->unsubscribe();
  removeSession(subSession);
  removeSession(firstSession);
  removeSession(publisherSession_);
  driveIfMultiThread();
}

// With the subscriber on its own thread, LocalForwarder resumes through the channel to the
// publisher's forwarder, and the OK still waits for the publisher.
TEST_P(MoqxRelayResumeTest, CrossThreadResumeWaitsForPublisherReply) {
  if (relayMode() == RelayMode::SingleThread) {
    GTEST_SKIP() << "SingleThread runs every session on one thread";
  }
  auto& subAux = makeAuxExec("resume-sub");
  auto subSession = createMockSessionOn(subAux.exec);
  auto pending = launchSubscribeOn(
      subAux.evb,
      subSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  upstream_->replyLargest({3, 0});
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(handle->subscribeOk().largest, (AbsoluteLocation{3, 0}));
  pause(subSession, handle, subAux.evb);

  auto ok = startUpdate(subSession, handle, forwardUpdate(RequestID(3), true), subAux.evb);
  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  EXPECT_FALSE(ok.isReady()) << "REQUEST_UPDATE_OK did not wait for the publisher";

  upstream_->replyLargest({5, 2});
  ASSERT_TRUE(driveUntil([&] { return ok.isReady(); }));
  auto res = std::move(ok).get();
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(okLargest(*res), (AbsoluteLocation{5, 2}));

  getOrCreateMockState(subSession)->subscribeHandles.push_back(handle);
  removeSession(publisherSession_);
  // The handle unsubscribes from a forwarder that the subscriber's thread owns.
  subAux.evb->runInEventBaseThreadAndWait([&] { removeSession(subSession); });
  driveIfMultiThread();
  subAux.evb->runInEventBaseThreadAndWait([] {});
}

// A subscriber pauses and resumes while the relay wires up its local forwarder for a
// PUBLISH, so the forward state ends where it started. The resume's REQUEST_UPDATE_OK
// does not wait for the subscriber's own PUBLISH_OK.
TEST_P(MoqxRelayResumeTest, ResumeDuringPublishSetupDoesNotWaitForPublishOk) {
  if (GetParam() != RelayMode::LocalForwarderMT) {
    GTEST_SKIP() << "only a local forwarder replays events from its setup";
  }
  auto& subAux = makeAuxExec("publish-sub");
  auto subSession = createMockSessionOn(subAux.exec);
  auto consumer = createMockConsumer();
  auto publishOkGate = std::make_shared<folly::coro::Baton>();
  auto updatesStarted = std::make_shared<std::atomic<bool>>(false);
  auto resumeDone = std::make_shared<std::atomic<bool>>(false);
  EXPECT_CALL(*subSession, publish(_, _))
      .WillOnce([&, updatesStarted, resumeDone](
                    PublishRequest pub,
                    std::shared_ptr<Publisher::SubscriptionHandle> handle
                ) {
        // Queued before the setup suspends, so it runs on this thread before setup resumes.
        subAux.evb->runInEventBaseThread([&, handle, updatesStarted, resumeDone, pub] {
          auto update = [&](RequestID requestID, bool forward) {
            RequestUpdate u;
            u.requestID = requestID;
            u.existingRequestID = pub.requestID;
            u.forward = forward;
            return co_withExecutor(
                folly::getKeepAliveToken(subAux.evb),
                handle->requestUpdate(std::move(u))
            );
          };
          withSessionContext(subSession, [&] {
            update(RequestID(2), false).startInlineUnsafe([](auto&&) {});
            update(RequestID(3), true).startInlineUnsafe([resumeDone](auto&&) {
              resumeDone->store(true);
            });
          });
          updatesStarted->store(true);
        });
        auto reply = [](std::shared_ptr<folly::coro::Baton> gate, RequestID requestID
                     ) -> folly::coro::Task<folly::Expected<PublishOk, PublishError>> {
          co_await *gate;
          co_return PublishOk{
              requestID,
              /*forward=*/true,
              0,
              GroupOrder::OldestFirst,
              LocationFilter::nextObject()
          };
        };
        return Subscriber::PublishResult(
            Subscriber::PublishConsumerAndReplyTask{consumer, reply(publishOkGate, pub.requestID)}
        );
      });
  doSubscribeNamespace(subSession, kTestNamespace);

  ASSERT_TRUE(driveUntil([&] { return updatesStarted->load(); }));
  EXPECT_TRUE(driveUntil([&] { return resumeDone->load(); }))
      << "REQUEST_UPDATE_OK waited for the PUBLISH_OK";

  publishOkGate->post();
  ASSERT_TRUE(driveUntil([&] { return resumeDone->load(); }));
  removeSession(publisherSession_);
  subAux.evb->runInEventBaseThreadAndWait([&] { removeSession(subSession); });
  driveIfMultiThread();
  subAux.evb->runInEventBaseThreadAndWait([] {});
}

INSTANTIATE_TEST_SUITE_P(
    AllModes,
    MoqxRelayResumeTest,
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

// A namespace whose track the relay pulls with an upstream SUBSCRIBE. Upstream's SUBSCRIBE_OK
// reports {7,3} and its handle holds each filter update until the test answers it.
class MoqxRelayNextGroupStartTest : public MoQRelayTest {
protected:
  void SetUp() override {
    MoQRelayTest::SetUp();
    resetRelay(config::CacheConfig{.maxCachedTracks = 10});
    relay_->setAllowedNamespacePrefix(kAllowedPrefix);
    publisherSession_ = createMockSession();
    doPublishNamespace(publisherSession_, kTestNamespace);
    // At most: a test that skips does not subscribe.
    EXPECT_CALL(*publisherSession_, subscribe(_, _))
        .Times(AtMost(1))
        .WillOnce([this](const SubscribeRequest& req, std::shared_ptr<TrackConsumer> consumer) {
          upstreamFilter_ = req.filter;
          upstreamConsumer_ = std::move(consumer);
          return folly::coro::makeTask<Publisher::SubscribeResult>(
              folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(upstream_)
          );
        });
  }

  void TearDown() override {
    upstream_->failAll();
    upstreamConsumer_.reset();
    MoQRelayTest::TearDown();
  }

  static SubscribeRequest nextGroupStart(RequestID requestID) {
    auto sub = makeSubscribeRequest(requestID);
    sub.filter = LocationFilter::relativeStart(0);
    return sub;
  }

  void publishGroup(uint64_t group) {
    auto subgroup = upstreamConsumer_->beginSubgroup(group, 0, 0);
    ASSERT_TRUE(subgroup.hasValue());
    EXPECT_TRUE(subgroup.value()->endOfSubgroup().hasValue());
  }

  void cleanup(const std::vector<std::shared_ptr<SubscriptionHandle>>& handles) {
    for (const auto& handle : handles) {
      handle->unsubscribe();
    }
    removeSession(publisherSession_);
    driveIfMultiThread();
  }

  std::shared_ptr<HeldResumeHandle> upstream_ =
      std::make_shared<HeldResumeHandle>(AbsoluteLocation{7, 3});
  std::shared_ptr<MockMoQSession> publisherSession_;
  std::optional<LocationFilter> upstreamFilter_;
  std::shared_ptr<TrackConsumer> upstreamConsumer_;
};

// The relay subscribes upstream with Next Group Start, so the rest of group 7 cannot reach the
// subscriber ahead of SUBSCRIBE_OK. It then widens upstream to start after the OK's Largest,
// and the subscriber still starts at group 8.
TEST_P(MoqxRelayNextGroupStartTest, SubscribesUpstreamWithNextGroupStartThenWidens) {
  auto subSession = createMockSession();
  auto consumer = createMockConsumer();
  EXPECT_CALL(*consumer, beginSubgroup(7, _, _, _)).Times(0);
  auto subgroup = createMockSubgroupConsumer();
  std::atomic<bool> gotGroup8{false};
  EXPECT_CALL(*consumer, beginSubgroup(8, _, _, _))
      .WillOnce([&](uint64_t, uint64_t, uint8_t, moxygen::BeginSubgroupOptions) {
        gotGroup8.store(true);
        return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(subgroup);
      });
  auto pending = startSubscribe(sessionExec(), subSession, nextGroupStart(RequestID(1)), consumer);
  ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
  auto handle = pending.handle();
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(handle->subscribeOk().largest, (AbsoluteLocation{7, 3}));
  EXPECT_EQ(upstreamFilter_, LocationFilter::relativeStart(0));

  ASSERT_TRUE(driveUntil([&] { return upstream_->held() == 1; }));
  EXPECT_EQ(
      upstream_->filters(),
      std::vector<LocationFilter>{LocationFilter::absoluteStart({7, 4})}
  );
  publishGroup(7);
  publishGroup(8);
  EXPECT_TRUE(driveUntil([&] { return gotGroup8.load(); }));

  upstream_->replyLargest({7, 5});
  cleanup({handle});
  removeSession(subSession);
}

// A subscriber that arrives during the widen waits for its OK, and reports its Largest.
TEST_P(MoqxRelayNextGroupStartTest, LaterSubscriberWaitsForWiden) {
  auto subSession = createMockSession();
  auto first =
      startSubscribe(sessionExec(), subSession, nextGroupStart(RequestID(1)), createMockConsumer());
  ASSERT_TRUE(driveUntil([&] { return first.ready() && upstream_->held() == 1; }));

  auto laterSession = createMockSession();
  auto later = startSubscribe(
      sessionExec(),
      laterSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  EXPECT_FALSE(driveUntil([&] { return later.ready(); }, 20))
      << "SUBSCRIBE_OK did not wait for the widen";

  upstream_->replyLargest({7, 5});
  ASSERT_TRUE(driveUntil([&] { return later.ready(); }));
  ASSERT_NE(later.handle(), nullptr);
  EXPECT_EQ(later.handle()->subscribeOk().largest, (AbsoluteLocation{7, 5}));

  cleanup({first.handle(), later.handle()});
  removeSession(subSession);
  removeSession(laterSession);
}

// With both subscribers on their own thread, the later one attaches to that thread's local
// forwarder and still waits for the widen.
TEST_P(MoqxRelayNextGroupStartTest, CrossThreadLaterSubscriberWaitsForWiden) {
  if (relayMode() == RelayMode::SingleThread) {
    GTEST_SKIP() << "SingleThread runs every session on one thread";
  }
  auto& subAux = makeAuxExec("ngs-sub");
  auto subSession = createMockSessionOn(subAux.exec);
  auto first =
      launchSubscribeOn(subAux.evb, subSession, nextGroupStart(RequestID(1)), createMockConsumer());
  ASSERT_TRUE(driveUntil([&] { return first.ready() && upstream_->held() == 1; }));
  ASSERT_NE(first.handle(), nullptr);

  auto laterSession = createMockSessionOn(subAux.exec);
  auto later = launchSubscribeOn(
      subAux.evb,
      laterSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );
  EXPECT_FALSE(driveUntil([&] { return later.ready(); }, 20))
      << "SUBSCRIBE_OK did not wait for the widen";

  upstream_->replyLargest({7, 5});
  ASSERT_TRUE(driveUntil([&] { return later.ready(); }));
  ASSERT_NE(later.handle(), nullptr);
  EXPECT_EQ(later.handle()->subscribeOk().largest, (AbsoluteLocation{7, 5}));

  getOrCreateMockState(subSession)->subscribeHandles.push_back(first.handle());
  getOrCreateMockState(laterSession)->subscribeHandles.push_back(later.handle());
  removeSession(publisherSession_);
  // The handles unsubscribe from a forwarder that the subscribers' thread owns.
  subAux.evb->runInEventBaseThreadAndWait([&] {
    removeSession(subSession);
    removeSession(laterSession);
  });
  driveIfMultiThread();
  subAux.evb->runInEventBaseThreadAndWait([] {});
}

// A downstream relay widens its own Next Group Start subscription while this relay's widen is
// still held upstream. Its REQUEST_UPDATE_OK waits for this relay's widen and reports the
// Largest from it, so the downstream relay starts where this one does.
TEST_P(MoqxRelayNextGroupStartTest, DownstreamWidenWaitsForUpstreamWiden) {
  auto relaySession = createMockSession();
  auto first = startSubscribe(
      sessionExec(),
      relaySession,
      nextGroupStart(RequestID(1)),
      createMockConsumer()
  );
  ASSERT_TRUE(driveUntil([&] { return first.ready() && upstream_->held() == 1; }));
  auto handle = first.handle();
  ASSERT_NE(handle, nullptr);

  RequestUpdate widen;
  widen.requestID = RequestID(2);
  widen.existingRequestID = RequestID(1);
  widen.filter = LocationFilter::absoluteStart({7, 4});
  auto ok = withSessionContext(relaySession, [&]() {
    return co_withExecutor(
               folly::getKeepAliveToken(sessionExec()),
               handle->requestUpdate(std::move(widen))
    )
        .start();
  });
  EXPECT_FALSE(driveUntil([&] { return ok.isReady(); }, 20))
      << "the downstream widen did not wait for this relay's widen";

  upstream_->replyLargest({7, 5});
  ASSERT_TRUE(driveUntil([&] { return ok.isReady(); }));
  auto res = std::move(ok).get();
  ASSERT_TRUE(res.hasValue());
  EXPECT_EQ(okLargest(*res), (AbsoluteLocation{7, 5}));

  cleanup({handle});
  removeSession(relaySession);
}

// A refused widen releases the waiting subscriber with the SUBSCRIBE_OK's Largest. The
// publisher ends its subscription with PUBLISH_DONE.
TEST_P(MoqxRelayNextGroupStartTest, RefusedWidenReleasesWaiters) {
  auto subSession = createMockSession();
  auto first =
      startSubscribe(sessionExec(), subSession, nextGroupStart(RequestID(1)), createMockConsumer());
  ASSERT_TRUE(driveUntil([&] { return first.ready() && upstream_->held() == 1; }));
  auto laterSession = createMockSession();
  auto later = startSubscribe(
      sessionExec(),
      laterSession,
      makeSubscribeRequest(RequestID(1)),
      createMockConsumer()
  );

  upstream_->replyError();
  ASSERT_TRUE(driveUntil([&] { return later.ready(); }));
  ASSERT_NE(later.handle(), nullptr);
  EXPECT_EQ(later.handle()->subscribeOk().largest, (AbsoluteLocation{7, 3}));

  cleanup({first.handle(), later.handle()});
  removeSession(subSession);
  removeSession(laterSession);
}

// The relay did not receive {7,4} and {7,5}: they were published while the widen was in
// flight. A FETCH over them goes upstream rather than ending at the cached {7,6}.
TEST_P(MoqxRelayNextGroupStartTest, FetchOverWidenGapGoesUpstream) {
  auto subSession = createMockSession();
  auto first =
      startSubscribe(sessionExec(), subSession, nextGroupStart(RequestID(1)), createMockConsumer());
  ASSERT_TRUE(driveUntil([&] { return first.ready() && upstream_->held() == 1; }));
  upstream_->replyLargest({7, 5});
  auto subgroup = upstreamConsumer_->beginSubgroup(7, 0, 0);
  ASSERT_TRUE(subgroup.hasValue());
  ASSERT_TRUE(subgroup.value()->object(6, folly::IOBuf::copyBuffer("x")).hasValue());
  ASSERT_TRUE(subgroup.value()->endOfSubgroup().hasValue());
  driveIfMultiThread();

  auto upstreamStart = std::make_shared<std::optional<AbsoluteLocation>>();
  auto fetched = std::make_shared<std::atomic<bool>>(false);
  EXPECT_CALL(*publisherSession_, fetch(_, _))
      .WillOnce([upstreamStart, fetched](Fetch f, std::shared_ptr<FetchConsumer> consumer) {
        if (auto* standalone = fetchType(f).first) {
          *upstreamStart = standalone->start;
        }
        fetched->store(true);
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{7, 6}, {}}
        ));
      });
  auto fetchSession = createMockSession();
  auto fetchConsumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  ON_CALL(*fetchConsumer, object(_, _, _, _, _, _, _))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*fetchConsumer, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  Fetch fetch(RequestID(0), kTestTrackName, AbsoluteLocation{7, 4}, AbsoluteLocation{7, 7});
  withSessionContext(fetchSession, [&]() {
    auto res = folly::coro::blockingWait(
        publisherInterface()->fetch(std::move(fetch), fetchConsumer),
        exec_.get()
    );
    ASSERT_TRUE(res.hasValue()) << res.error().reasonPhrase;
  });
  ASSERT_TRUE(driveUntil([&] { return fetched->load(); }))
      << "the FETCH over the widen gap did not go upstream";
  EXPECT_EQ(*upstreamStart, (AbsoluteLocation{7, 4}));

  cleanup({first.handle()});
  removeSession(subSession);
  removeSession(fetchSession);
}

// Without a Largest in upstream's SUBSCRIBE_OK, Next Group Start needs no widen.
TEST_P(MoqxRelayNextGroupStartTest, NoLargestSkipsWiden) {
  upstream_ = std::make_shared<HeldResumeHandle>();
  auto subSession = createMockSession();
  auto first =
      startSubscribe(sessionExec(), subSession, nextGroupStart(RequestID(1)), createMockConsumer());
  ASSERT_TRUE(driveUntil([&] { return first.ready(); }));
  ASSERT_NE(first.handle(), nullptr);
  driveIfMultiThread();
  EXPECT_EQ(upstream_->held(), 0);

  cleanup({first.handle()});
  removeSession(subSession);
}

INSTANTIATE_TEST_SUITE_P(
    AllModes,
    MoqxRelayNextGroupStartTest,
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
