/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/AuthFilters.h"

#include "MoqxRelay.h"
#include "UpstreamProvider.h"
#include "peering/MoqtRelayBackend.h"

#include "auth/AuthTokenIssuer.h"
#include "auth/Keys.h"

#include <folly/ScopeGuard.h>
#include <folly/coro/BlockingWait.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/test/Mocks.h>

#include <future>
#include <thread>

using testing::_;
using testing::NiceMock;
using namespace moxygen;
using namespace openmoq::moqx;
using namespace openmoq::moqx::auth;

namespace {

config::AuthConfig makeVerifierConfig() {
  return config::AuthConfig{
      .enabled = true,
      .tokenType = 77,
      .hmacKeys = {config::AuthConfig::HmacKey{.id = "k1", .secret = "secret"}},
      .requireSetupToken = true,
      .allowRequestTokenOverride = true,
      .maxTokensPerMessage = 4,
  };
}

std::vector<uint64_t> actionCodes(const std::vector<Action>& actions) {
  std::vector<uint64_t> codes;
  for (auto action : actions) {
    codes.push_back(static_cast<uint64_t>(action));
  }
  return codes;
}

Grants makeGrants(std::vector<Action> actions) {
  Grants grants;
  grants.expiresAt = std::chrono::system_clock::now() + std::chrono::hours(1);
  grants.scopes.addScope(actionCodes(actions));
  return grants;
}

// Grants `actions` on the track `track` of the namespace exactly {"live"}.
Grants makeTrackGrants(std::vector<Action> actions, std::string_view track) {
  Grants grants;
  grants.expiresAt = std::chrono::system_clock::now() + std::chrono::hours(1);
  grants.scopes.addScope(
      actionCodes(actions),
      catapult::MoqtNamespaceMatch::exactly({"live"}),
      catapult::MoqtBinaryMatch::exact(track)
  );
  return grants;
}

AuthToken makeSignedToken(std::vector<Action> actions) {
  return AuthToken{
      .tokenType = 77,
      .tokenValue = signGrants("k1", "secret", makeGrants(std::move(actions))),
      .alias = AuthToken::DontRegister,
  };
}

Parameters withAuthToken(FrameType frameType, AuthToken token) {
  Parameters params(frameType);
  auto ok = params.insertParam(
      Parameter(static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN), std::move(token))
  );
  EXPECT_TRUE(ok.hasValue());
  return params;
}

class AuthFiltersTest : public ::testing::Test {
protected:
  void SetUp() override {
    verifier_ = std::make_shared<const AuthTokenVerifier>(makeVerifierConfig());
    publisherInner_ = std::make_shared<NiceMock<MockPublisher>>();
    subscriberInner_ = std::make_shared<NiceMock<MockSubscriber>>();
  }

  std::shared_ptr<AuthPublisherFilter>
  makePublisherFilter(std::vector<Grants> sessionGrants, uint64_t draftVersion = kVersionDraft18) {
    return std::make_shared<AuthPublisherFilter>(
        publisherInner_,
        verifier_,
        std::make_shared<const std::vector<Grants>>(std::move(sessionGrants)),
        /*peering=*/nullptr,
        &exec_,
        draftVersion
    );
  }

  std::shared_ptr<AuthSubscriberFilter> makeSubscriberFilter(std::vector<Grants> sessionGrants) {
    return std::make_shared<AuthSubscriberFilter>(
        subscriberInner_,
        verifier_,
        std::make_shared<const std::vector<Grants>>(std::move(sessionGrants)),
        &exec_
    );
  }

  std::shared_ptr<const AuthTokenVerifier> verifier_;
  std::shared_ptr<NiceMock<MockPublisher>> publisherInner_;
  std::shared_ptr<NiceMock<MockSubscriber>> subscriberInner_;
  // The session's thread: filter calls and revalidation timers run here.
  folly::ScopedEventBaseThread eventBase_;
  MoQFollyExecutorImpl exec_{eventBase_.getEventBase()};
};

} // namespace

// A peer relay's relay token skips the grant checks, so an empty grant list does not block it.
TEST_F(AuthFiltersTest, PeerRelaySkipsGrantChecks) {
  auto relay = std::make_shared<MoqxRelay>(MoqxRelay::Config{}, "sg-sin-2-1");
  MoqtRelayBackend backend(relay, config::ServiceConfig{}, /*hopID=*/std::nullopt);
  AuthPublisherFilter filter(
      publisherInner_,
      verifier_,
      std::make_shared<const std::vector<Grants>>(),
      backend.reciprocalMoqtPeerHandler(),
      &exec_
  );
  auto unsupported = [](RequestID id) {
    return folly::makeUnexpected(RequestError{id, RequestErrorCode::NOT_SUPPORTED, "inner"});
  };
  EXPECT_CALL(*publisherInner_, subscribeNamespace(_, _)).WillOnce([&](SubscribeNamespace s, auto) {
    return folly::coro::makeTask<Publisher::SubscribeNamespaceResult>(unsupported(s.requestID));
  });
  EXPECT_CALL(*publisherInner_, subscribeTracks(_, _)).WillOnce([&](SubscribeTracks s, auto) {
    return folly::coro::makeTask<Publisher::SubscribeTracksResult>(unsupported(s.requestID));
  });

  auto peerSubNs =
      folly::coro::blockingWait(filter.subscribeNamespace(makePeerSubNs("jp-osa-1"), nullptr));
  EXPECT_EQ(peerSubNs.error().errorCode, RequestErrorCode::NOT_SUPPORTED);
  auto peerSubTracks =
      folly::coro::blockingWait(filter.subscribeTracks(makePeerSubTracks("jp-osa-1"), nullptr));
  EXPECT_EQ(peerSubTracks.error().errorCode, RequestErrorCode::NOT_SUPPORTED);
  auto plainSubNs = folly::coro::blockingWait(filter.subscribeNamespace(makePeerSubNs(), nullptr));
  EXPECT_EQ(plainSubNs.error().errorCode, RequestErrorCode::UNAUTHORIZED);
}

// A relay that does not have a relay ID does not accept peers, so a relay token alone is not
// enough.
TEST_F(AuthFiltersTest, RelayWithoutAnIdChecksGrantsForRelayTokens) {
  auto relay = std::make_shared<MoqxRelay>(MoqxRelay::Config{}, /*relayID=*/"");
  MoqtRelayBackend backend(relay, config::ServiceConfig{}, /*hopID=*/std::nullopt);
  AuthPublisherFilter filter(
      publisherInner_,
      verifier_,
      std::make_shared<const std::vector<Grants>>(),
      backend.reciprocalMoqtPeerHandler(),
      &exec_
  );
  EXPECT_CALL(*publisherInner_, subscribeNamespace(_, _)).Times(0);
  EXPECT_CALL(*publisherInner_, subscribeTracks(_, _)).Times(0);

  auto subNs =
      folly::coro::blockingWait(filter.subscribeNamespace(makePeerSubNs("jp-osa-1"), nullptr));
  EXPECT_EQ(subNs.error().errorCode, RequestErrorCode::UNAUTHORIZED);
  auto subTracks =
      folly::coro::blockingWait(filter.subscribeTracks(makePeerSubTracks("jp-osa-1"), nullptr));
  EXPECT_EQ(subTracks.error().errorCode, RequestErrorCode::UNAUTHORIZED);
}

// Two session-grants entries where only the second covers Subscribe: the
// filter must permit it (any pool element satisfying is enough).
// SUBSCRIBE_TRACKS delivers every track under the prefix, so a token limited to one track must
// not open it: the other tracks would be published to the subscriber unchecked.
TEST_F(AuthFiltersTest, C4mSubscribeTracksIsRefusedUnderATrackRestrictedScope) {
  SubscribeTracks request;
  request.requestID = RequestID(4);
  request.trackNamespacePrefix = TrackNamespace{{"live"}};
  Grants grants;
  grants.expiresAt = std::chrono::system_clock::now() + std::chrono::hours(1);
  grants.scopes.addScope(
      actionCodes({Action::SubscribeTracks}),
      catapult::MoqtNamespaceMatch::startingWith({"live"}),
      catapult::MoqtBinaryMatch::exact("public")
  );
  EXPECT_CALL(*publisherInner_, subscribeTracks(_, _)).Times(0);
  auto denied = folly::coro::blockingWait(makePublisherFilter({grants})->subscribeTracks(request));
  ASSERT_TRUE(denied.hasError());
  EXPECT_EQ(denied.error().errorCode, RequestErrorCode::UNAUTHORIZED);
}

TEST_F(AuthFiltersTest, C4mSubscribeTracksNeedsItsOwnAction) {
  SubscribeTracks request;
  request.requestID = RequestID(3);
  request.trackNamespacePrefix = TrackNamespace{{"live"}};
  EXPECT_CALL(*publisherInner_, subscribeTracks(_, _)).WillOnce([](SubscribeTracks s, auto) {
    return folly::coro::makeTask<Publisher::SubscribeTracksResult>(folly::makeUnexpected(
        SubscribeTracksError{s.requestID, RequestErrorCode::NOT_SUPPORTED, "inner"}
    ));
  });
  auto denied = folly::coro::blockingWait(
      makePublisherFilter({makeGrants({Action::SubscribeNamespace})})->subscribeTracks(request)
  );
  ASSERT_TRUE(denied.hasError());
  EXPECT_EQ(denied.error().errorCode, RequestErrorCode::UNAUTHORIZED);
  auto forwarded = folly::coro::blockingWait(
      makePublisherFilter({makeGrants({Action::SubscribeTracks})})->subscribeTracks(request)
  );
  ASSERT_TRUE(forwarded.hasError());
  EXPECT_EQ(forwarded.error().errorCode, RequestErrorCode::NOT_SUPPORTED);
}

TEST_F(AuthFiltersTest, C4mRequestUpdateNeedsIndependentGrantAndForwardsCancellation) {
  auto filter = makePublisherFilter({makeGrants({Action::Subscribe})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto subscribed = folly::coro::blockingWait(filter->subscribe(request, nullptr));
  ASSERT_TRUE(subscribed.hasValue());
  EXPECT_CALL(*inner, requestUpdateCalled(_)).Times(0);
  RequestUpdate update;
  update.requestID = RequestID(2);
  auto denied = folly::coro::blockingWait(subscribed.value()->requestUpdate(update));
  ASSERT_TRUE(denied.hasError());
  EXPECT_EQ(denied.error().errorCode, RequestErrorCode::UNAUTHORIZED);
  EXPECT_EQ(denied.error().requestID, update.requestID);
  EXPECT_EQ(subscribed.value()->subscribeOk().requestID, ok.requestID);
  EXPECT_CALL(*inner, unsubscribe(_)).Times(1);
  subscribed.value()->unsubscribe();
}

TEST_F(AuthFiltersTest, C4mRequestUpdateAcceptsRequestTokenForOriginalTrack) {
  auto filter = makePublisherFilter({makeGrants({Action::Subscribe})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto subscribed = folly::coro::blockingWait(filter->subscribe(request, nullptr));
  ASSERT_TRUE(subscribed.hasValue());
  filter.reset(); // The returned handle owns its verifier and target context.
  EXPECT_CALL(*inner, requestUpdateCalled(_)).Times(1);
  EXPECT_CALL(*inner, requestUpdateResult()).WillOnce([] {
    return folly::Expected<RequestOk, RequestError>(RequestOk{RequestID(2)});
  });
  RequestUpdate update;
  update.requestID = RequestID(2);
  auto grants = makeTrackGrants({Action::RequestUpdate}, "other-video");
  auto scopedToken = [&] {
    return AuthToken{
        .tokenType = 77,
        .tokenValue = signGrants("k1", "secret", grants),
        .alias = AuthToken::DontRegister
    };
  };
  update.params = withAuthToken(FrameType::REQUEST_UPDATE, scopedToken());
  auto wrongTrack = folly::coro::blockingWait(subscribed.value()->requestUpdate(update));
  ASSERT_TRUE(wrongTrack.hasError());
  EXPECT_EQ(wrongTrack.error().errorCode, RequestErrorCode::UNAUTHORIZED);

  grants = makeTrackGrants({Action::RequestUpdate}, "video");
  update.params = withAuthToken(FrameType::REQUEST_UPDATE, scopedToken());
  auto forwarded = folly::coro::blockingWait(subscribed.value()->requestUpdate(update));
  ASSERT_TRUE(forwarded.hasValue());
  EXPECT_EQ(forwarded.value().requestID, update.requestID);

  update.params.setMajorVersion(22);
  ASSERT_TRUE(update.params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::TRACK_NAMESPACE_PREFIX),
                      std::string("new-prefix")
                  ))
                  .hasValue());
  auto changedNamespace = folly::coro::blockingWait(subscribed.value()->requestUpdate(update));
  ASSERT_TRUE(changedNamespace.hasError());
  // The token is not the problem: the relay cannot check both the old and new targets.
  EXPECT_EQ(changedNamespace.error().errorCode, RequestErrorCode::NOT_SUPPORTED);
}

// A fill needs no authorization of its own: its REQUEST_UPDATE is checked like any other.
TEST_F(AuthFiltersTest, C4mRequestUpdateAuthorizesFillsLikeAnyUpdate) {
  auto filter = makePublisherFilter({makeGrants({Action::Subscribe})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto subscribed = folly::coro::blockingWait(filter->subscribe(request, nullptr));
  ASSERT_TRUE(subscribed.hasValue());

  EXPECT_CALL(*inner, requestUpdateCalled(_)).Times(1);
  EXPECT_CALL(*inner, requestUpdateResult()).WillOnce([] {
    return folly::Expected<RequestOk, RequestError>(RequestOk{RequestID(2)});
  });
  RequestUpdate update;
  update.requestID = RequestID(2);
  update.fill = FillParameters{};
  update.params = withAuthToken(
      FrameType::REQUEST_UPDATE,
      AuthToken{
          .tokenType = 77,
          .tokenValue = signGrants("k1", "secret", makeGrants({Action::RequestUpdate})),
          .alias = AuthToken::DontRegister
      }
  );
  EXPECT_TRUE(folly::coro::blockingWait(subscribed.value()->requestUpdate(update)).hasValue());

  // Without a token, this session's grants (subscribe only) decide.
  update.requestID = RequestID(3);
  update.params = Parameters(FrameType::REQUEST_UPDATE);
  auto noToken = folly::coro::blockingWait(subscribed.value()->requestUpdate(update));
  ASSERT_TRUE(noToken.hasError());
  EXPECT_EQ(noToken.error().errorCode, RequestErrorCode::UNAUTHORIZED);
}

TEST_F(AuthFiltersTest, C4mAllReturnedHandleKindsGateRequestUpdates) {
  auto filter = makePublisherFilter(
      {makeGrants({Action::Fetch, Action::SubscribeNamespace, Action::SubscribeTracks})}
  );
  auto checkUpdates = [](auto handle, auto inner) {
    RequestUpdate update;
    update.requestID = RequestID(99);
    auto result = folly::coro::blockingWait(handle->requestUpdate(update));
    ASSERT_TRUE(result.hasError());
    EXPECT_EQ(result.error().errorCode, RequestErrorCode::UNAUTHORIZED);
    EXPECT_EQ(result.error().requestID, update.requestID);
    EXPECT_CALL(*inner, requestUpdateCalled(_)).Times(1);
    EXPECT_CALL(*inner, requestUpdateResult()).WillOnce([] {
      return folly::Expected<RequestOk, RequestError>(RequestOk{RequestID(99)});
    });
    update.params =
        withAuthToken(FrameType::REQUEST_UPDATE, makeSignedToken({Action::RequestUpdate}));
    auto forwarded = folly::coro::blockingWait(handle->requestUpdate(update));
    ASSERT_TRUE(forwarded.hasValue());
    EXPECT_EQ(forwarded.value().requestID, update.requestID);
  };

  auto fetchHandle = std::make_shared<NiceMock<MockFetchHandle>>(FetchOk{});
  EXPECT_CALL(*fetchHandle, requestUpdateCalled(_)).Times(0);
  EXPECT_CALL(*publisherInner_, fetch(_, _)).WillOnce([fetchHandle](auto, auto) {
    return folly::coro::makeTask<Publisher::FetchResult>(
        std::shared_ptr<Publisher::FetchHandle>(fetchHandle)
    );
  });
  Fetch fetch;
  fetch.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto fetched = folly::coro::blockingWait(filter->fetch(fetch, nullptr));
  ASSERT_TRUE(fetched.hasValue());
  EXPECT_EQ(fetched.value()->fetchOk().requestID, fetchHandle->fetchOk().requestID);
  checkUpdates(fetched.value(), fetchHandle);
  EXPECT_CALL(*fetchHandle, fetchCancel(_)).Times(1);
  fetched.value()->fetchCancel();

  auto nsHandle = std::make_shared<NiceMock<MockSubscribeNamespaceHandle>>(SubscribeNamespaceOk{});
  EXPECT_CALL(*nsHandle, requestUpdateCalled(_)).Times(0);
  EXPECT_CALL(*publisherInner_, subscribeNamespace(_, _)).WillOnce([nsHandle](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeNamespaceResult>(
        std::shared_ptr<Publisher::SubscribeNamespaceHandle>(nsHandle)
    );
  });
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = TrackNamespace{{"live"}};
  auto namespaces = folly::coro::blockingWait(filter->subscribeNamespace(subNs, nullptr));
  ASSERT_TRUE(namespaces.hasValue());
  EXPECT_EQ(
      namespaces.value()->subscribeNamespaceOk().requestID,
      nsHandle->subscribeNamespaceOk().requestID
  );
  checkUpdates(namespaces.value(), nsHandle);
  EXPECT_CALL(*nsHandle, unsubscribeNamespace(_)).Times(1);
  namespaces.value()->unsubscribeNamespace();

  auto tracksHandle = std::make_shared<NiceMock<MockSubscribeTracksHandle>>(SubscribeTracksOk{});
  EXPECT_CALL(*tracksHandle, requestUpdateCalled(_)).Times(0);
  EXPECT_CALL(*publisherInner_, subscribeTracks(_, _)).WillOnce([tracksHandle](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeTracksResult>(
        std::shared_ptr<Publisher::SubscribeTracksHandle>(tracksHandle)
    );
  });
  SubscribeTracks subTracks;
  subTracks.trackNamespacePrefix = TrackNamespace{{"live"}};
  auto tracks = folly::coro::blockingWait(filter->subscribeTracks(subTracks));
  ASSERT_TRUE(tracks.hasValue());
  EXPECT_EQ(
      tracks.value()->subscribeTracksOk().requestID,
      tracksHandle->subscribeTracksOk().requestID
  );
  checkUpdates(tracks.value(), tracksHandle);
  EXPECT_CALL(*tracksHandle, unsubscribeTracks(_)).Times(1);
  tracks.value()->unsubscribeTracks();

  auto subscriber = makeSubscriberFilter({makeGrants({Action::PublishNamespace})});
  auto pubHandle = std::make_shared<NiceMock<MockPublishNamespaceHandle>>(PublishNamespaceOk{});
  EXPECT_CALL(*pubHandle, requestUpdateCalled(_)).Times(0);
  EXPECT_CALL(*subscriberInner_, publishNamespace(_, _)).WillOnce([pubHandle](auto, auto) {
    return folly::coro::makeTask<Subscriber::PublishNamespaceResult>(
        std::shared_ptr<Subscriber::PublishNamespaceHandle>(pubHandle)
    );
  });
  PublishNamespace publish;
  publish.trackNamespace = TrackNamespace{{"live"}};
  auto published = folly::coro::blockingWait(subscriber->publishNamespace(publish, nullptr));
  ASSERT_TRUE(published.hasValue());
  EXPECT_EQ(
      published.value()->publishNamespaceOk().requestID,
      pubHandle->publishNamespaceOk().requestID
  );
  checkUpdates(published.value(), pubHandle);
  EXPECT_CALL(*pubHandle, publishNamespaceDone(_)).Times(1);
  published.value()->publishNamespaceDone();
}

TEST_F(AuthFiltersTest, SubscribeSucceedsWhenAnySessionGrantCoversIt) {
  auto filter =
      makePublisherFilter({makeGrants({Action::Publish}), makeGrants({Action::Subscribe})});

  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*publisherInner_, subscribe(_, _))
      .WillOnce(
          [handle](SubscribeRequest, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return folly::makeExpected<SubscribeError>(std::shared_ptr<SubscriptionHandle>(handle
            ));
          }
      );

  SubscribeRequest sub;
  sub.requestID = RequestID(1);
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto result = folly::coro::blockingWait(filter->subscribe(std::move(sub), nullptr));
  EXPECT_TRUE(result.hasValue());
}

TEST_F(AuthFiltersTest, SubscribeFailsWhenNoSessionGrantCoversIt) {
  auto filter = makePublisherFilter({makeGrants({Action::Publish})});

  SubscribeRequest sub;
  sub.requestID = RequestID(2);
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto result = folly::coro::blockingWait(filter->subscribe(std::move(sub), nullptr));
  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(result.error().errorCode, SubscribeErrorCode::UNAUTHORIZED);
}

// A malformed per-request token must be dropped as a non-viable candidate,
// not block a still-valid session grant from permitting the request.
TEST_F(AuthFiltersTest, SubscribeGarbageRequestTokenDoesNotBlockSessionGrant) {
  auto filter = makePublisherFilter({makeGrants({Action::Subscribe})});

  SubscribeOk ok;
  ok.requestID = RequestID(3);
  auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*publisherInner_, subscribe(_, _))
      .WillOnce(
          [handle](SubscribeRequest, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return folly::makeExpected<SubscribeError>(std::shared_ptr<SubscriptionHandle>(handle
            ));
          }
      );

  SubscribeRequest sub;
  sub.requestID = RequestID(3);
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  sub.params = withAuthToken(
      FrameType::SUBSCRIBE,
      AuthToken{
          .tokenType = 77,
          .tokenValue = std::string("\xde\xad\xbe\xef", 4),
          .alias = AuthToken::DontRegister
      }
  );
  auto result = folly::coro::blockingWait(filter->subscribe(std::move(sub), nullptr));
  EXPECT_TRUE(result.hasValue());
}

TEST_F(AuthFiltersTest, PublishRejectedWhenNoSessionGrantCoversIt) {
  auto filter = makeSubscriberFilter({makeGrants({Action::Subscribe})});

  PublishRequest pub;
  pub.requestID = RequestID(4);
  pub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto result = filter->publish(std::move(pub), nullptr);
  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(result.error().errorCode, PublishErrorCode::UNAUTHORIZED);
}

// A per-request token additively unlocks Publish even though the session
// grants alone (Subscribe only) don't cover it.
TEST_F(AuthFiltersTest, PublishSucceedsWithRequestTokenWhenSessionGrantsDoNotCoverIt) {
  auto filter = makeSubscriberFilter({makeGrants({Action::Subscribe})});

  EXPECT_CALL(*subscriberInner_, publish(_, _))
      .WillOnce(
          [](PublishRequest pub, std::shared_ptr<SubscriptionHandle>) -> Subscriber::PublishResult {
            PublishOk ok;
            ok.requestID = pub.requestID;
            return Subscriber::PublishConsumerAndReplyTask{
                .consumer = nullptr,
                .reply =
                    folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok)),
            };
          }
      );

  PublishRequest pub;
  pub.requestID = RequestID(5);
  pub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  pub.params = withAuthToken(FrameType::PUBLISH, makeSignedToken({Action::Publish}));
  auto result = filter->publish(std::move(pub), nullptr);
  EXPECT_TRUE(result.hasValue());
}

// --- Anonymous claim: end-to-end through the auth filters ---

// A service-wide floor lets anyone subscribe/fetch without a token, while
// publish still requires one -- even with sessionGrants empty (as if
// require_setup_token: false and no setup token was ever presented).
TEST(
    AuthFiltersAnonymousClaimTest,
    SubscribeAndFetchAllowedAnonymouslyWhilePublishStillNeedsToken
) {
  auto config = makeVerifierConfig();
  config.anonymousClaim = {
      config::AuthConfig::AnonymousScope{.actions = {Action::Subscribe, Action::Fetch}},
  };
  auto verifier = std::make_shared<const AuthTokenVerifier>(config);
  auto publisherInner = std::make_shared<NiceMock<MockPublisher>>();
  auto subscriberInner = std::make_shared<NiceMock<MockSubscriber>>();
  auto emptySessionGrants = std::make_shared<const std::vector<Grants>>();

  folly::ScopedEventBaseThread eventBase;
  MoQFollyExecutorImpl exec(eventBase.getEventBase());
  AuthPublisherFilter pubFilter(
      publisherInner,
      verifier,
      emptySessionGrants,
      /*peering=*/nullptr,
      &exec
  );
  AuthSubscriberFilter subFilter(subscriberInner, verifier, emptySessionGrants, &exec);

  // Subscribe: anonymous claim covers it.
  SubscribeOk subOk;
  subOk.requestID = RequestID(1);
  auto subHandle = std::make_shared<NiceMock<MockSubscriptionHandle>>(subOk);
  EXPECT_CALL(*publisherInner, subscribe(_, _))
      .WillOnce(
          [subHandle](SubscribeRequest, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return folly::makeExpected<SubscribeError>(
                std::shared_ptr<SubscriptionHandle>(subHandle)
            );
          }
      );
  SubscribeRequest sub;
  sub.requestID = RequestID(1);
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  EXPECT_TRUE(folly::coro::blockingWait(pubFilter.subscribe(std::move(sub), nullptr)).hasValue());

  // Fetch: anonymous claim covers it.
  EXPECT_CALL(*publisherInner, fetch(_, _))
      .WillOnce(
          [](Fetch f, std::shared_ptr<FetchConsumer>) -> folly::coro::Task<Publisher::FetchResult> {
            auto handle =
                std::make_shared<NiceMock<MockFetchHandle>>(FetchOk{.requestID = f.requestID});
            co_return folly::makeExpected<FetchError>(std::shared_ptr<Publisher::FetchHandle>(handle
            ));
          }
      );
  Fetch fetch(
      RequestID(2),
      FullTrackName{TrackNamespace{{"live"}}, "video"},
      AbsoluteLocation{0, 0},
      AbsoluteLocation{1, 0}
  );
  EXPECT_TRUE(folly::coro::blockingWait(pubFilter.fetch(std::move(fetch), nullptr)).hasValue());

  // Publish: the anonymous claim doesn't cover it -- rejected without a token.
  PublishRequest pubNoToken;
  pubNoToken.requestID = RequestID(3);
  pubNoToken.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto noTokenResult = subFilter.publish(std::move(pubNoToken), nullptr);
  ASSERT_FALSE(noTokenResult.hasValue());
  EXPECT_EQ(noTokenResult.error().errorCode, PublishErrorCode::UNAUTHORIZED);

  // Publish: a per-request token additively unlocks it.
  EXPECT_CALL(*subscriberInner, publish(_, _))
      .WillOnce(
          [](PublishRequest p, std::shared_ptr<SubscriptionHandle>) -> Subscriber::PublishResult {
            PublishOk ok;
            ok.requestID = p.requestID;
            return Subscriber::PublishConsumerAndReplyTask{
                .consumer = nullptr,
                .reply =
                    folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok)),
            };
          }
      );
  PublishRequest pubWithToken;
  pubWithToken.requestID = RequestID(4);
  pubWithToken.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  pubWithToken.params = withAuthToken(FrameType::PUBLISH, makeSignedToken({Action::Publish}));
  EXPECT_TRUE(subFilter.publish(std::move(pubWithToken), nullptr).hasValue());
}

// ---- moqt-reval: an expiring token ends only the action it authorized ----

namespace {
Grants revalidatedGrants(std::vector<Action> actions) {
  auto grants = makeGrants(std::move(actions));
  grants.expiresAt = std::chrono::system_clock::now() + std::chrono::seconds(2);
  grants.revalidateEvery = std::chrono::seconds(1);
  return grants;
}

constexpr auto kRevalWait = std::chrono::seconds(8);

// The params advertise the time left on revalidatedGrants.
void expectAdvertisedExpiry(const auto& params) {
  const auto expires = getFirstIntParam(params, TrackRequestParamKey::EXPIRES);
  ASSERT_TRUE(expires.has_value());
  EXPECT_GT(*expires, 0);
  EXPECT_LE(*expires, 2000);
}

// Copies share one promise, so a callback that captured it by value can still run after a failed
// wait has ended the test.
class Signal {
public:
  void set() const { promise_->set_value(); }
  bool waited() const { return future_.wait_for(kRevalWait) == std::future_status::ready; }
  bool isSet() const {
    return future_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  }

private:
  std::shared_ptr<std::promise<void>> promise_{std::make_shared<std::promise<void>>()};
  std::shared_future<void> future_{promise_->get_future().share()};
};

// Releases a test's handle on the event base, where its revalidation timer runs, however the test
// exits.
template <typename Held> auto releaseOnEventBase(folly::EventBase* evb, Held& held) {
  return folly::makeGuard([evb, &held] { evb->runInEventBaseThreadAndWait([&] { held = Held(); }); }
  );
}
} // namespace

// A setup can wait for a publisher past the token's deadline. The late success is not passed on.
TEST_F(AuthFiltersTest, RevalidationRefusesASubscribeThatCompletesAfterTheDeadline) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Subscribe})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::co_invoke([inner]() -> folly::coro::Task<Publisher::SubscribeResult> {
      std::this_thread::sleep_for(std::chrono::seconds(3)); // past the token expiry
      co_return inner;
    });
  });
  EXPECT_CALL(*inner, unsubscribe(_)).Times(1);
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);

  SubscribeRequest sub;
  sub.requestID = RequestID(1);
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto subscribed = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase_.getEventBase(), filter->subscribe(sub, consumer))
  );
  ASSERT_TRUE(subscribed.hasError());
  EXPECT_EQ(subscribed.error().errorCode, RequestErrorCode::EXPIRED_AUTH_TOKEN);
}

TEST_F(AuthFiltersTest, RevalidationEndsTheExpiredSubscriptionOnly) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Subscribe})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  Signal unsubscribed;
  Signal publishDone;
  EXPECT_CALL(*inner, unsubscribe(_)).Times(1).WillOnce([unsubscribed] { unsubscribed.set(); });
  EXPECT_CALL(*consumer, publishDone(_)).WillOnce([publishDone](PublishDone done) {
    EXPECT_EQ(done.statusCode, PublishDoneStatusCode::EXPIRED);
    EXPECT_EQ(done.requestID, RequestID(1));
    publishDone.set();
    return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
  });

  auto& eventBase = eventBase_;
  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto subscribed = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase.getEventBase(), filter->subscribe(request, consumer))
  );
  auto releaseSubscribed = releaseOnEventBase(eventBase_.getEventBase(), subscribed);
  ASSERT_TRUE(subscribed.hasValue());
  EXPECT_GT(subscribed.value()->subscribeOk().expires, std::chrono::milliseconds(0));
  EXPECT_LE(subscribed.value()->subscribeOk().expires, std::chrono::seconds(2));
  ASSERT_TRUE(publishDone.waited());
  ASSERT_TRUE(unsubscribed.waited());
  // The session's own cleanup afterwards must not tear the subscription down a second time. It
  // runs on the event base, where the revalidation timer also runs.
  eventBase.getEventBase()->runInEventBaseThreadAndWait([&] { subscribed.value()->unsubscribe(); });
}

TEST_F(AuthFiltersTest, RevalidationStopsWhenTheSubscriptionEndsFirst) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Subscribe})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  EXPECT_CALL(*inner, unsubscribe(_)).Times(1);
  EXPECT_CALL(*consumer, publishDone(_)).Times(0);

  auto& eventBase = eventBase_;
  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto subscribed = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase.getEventBase(), filter->subscribe(request, consumer))
  );
  ASSERT_TRUE(subscribed.hasValue());
  // Ends normally, before the token expires, on the event base like the revalidation timer.
  eventBase.getEventBase()->runInEventBaseThreadAndWait([&] { subscribed.value()->unsubscribe(); });
  std::this_thread::sleep_for(std::chrono::seconds(4)); // past the token expiry
}

TEST_F(AuthFiltersTest, RevalidationEndsTheExpiredNamespacePublication) {
  auto subscriber = makeSubscriberFilter({revalidatedGrants({Action::PublishNamespace})});
  auto pubHandle = std::make_shared<NiceMock<MockPublishNamespaceHandle>>(PublishNamespaceOk{});
  auto callback = std::make_shared<NiceMock<MockPublishNamespaceCallback>>();
  EXPECT_CALL(*subscriberInner_, publishNamespace(_, _)).WillOnce([pubHandle](auto, auto) {
    return folly::coro::makeTask<Subscriber::PublishNamespaceResult>(
        std::shared_ptr<Subscriber::PublishNamespaceHandle>(pubHandle)
    );
  });
  Signal cancelled;
  Signal done;
  // The route is dropped before the publisher is told: cancelling makes the session discard its
  // handle, after which the relay's route could no longer be removed.
  testing::InSequence order;
  EXPECT_CALL(*pubHandle, publishNamespaceDone(_)).Times(1).WillOnce([done] { done.set(); });
  EXPECT_CALL(
      *callback,
      publishNamespaceCancel(
          std::optional<ResetStreamErrorCode>(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN)
      )
  )
      .WillOnce([cancelled] { cancelled.set(); });

  auto& eventBase = eventBase_;
  PublishNamespace publish;
  publish.requestID = RequestID(5);
  publish.trackNamespace = TrackNamespace{{"live"}};
  auto published = folly::coro::blockingWait(folly::coro::co_withExecutor(
      eventBase.getEventBase(),
      subscriber->publishNamespace(publish, callback)
  ));
  auto releasePublished = releaseOnEventBase(eventBase_.getEventBase(), published);
  ASSERT_TRUE(published.hasValue());
  expectAdvertisedExpiry(published.value()->publishNamespaceOk().requestSpecificParams);
  ASSERT_TRUE(cancelled.waited());
  ASSERT_TRUE(done.waited());
  // Not repeated; run on the event base where the revalidation timer runs.
  eventBase.getEventBase()->runInEventBaseThreadAndWait([&] {
    published.value()->publishNamespaceDone();
  });
}

TEST_F(AuthFiltersTest, RevalidationRefusesAFetchThatCompletesAfterTheDeadline) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Fetch})});
  FetchOk ok;
  ok.requestID = RequestID(2);
  auto inner = std::make_shared<NiceMock<MockFetchHandle>>(ok);
  auto consumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*publisherInner_, fetch(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::co_invoke([inner]() -> folly::coro::Task<Publisher::FetchResult> {
      std::this_thread::sleep_for(std::chrono::seconds(3)); // past the token expiry
      co_return std::shared_ptr<Publisher::FetchHandle>(inner);
    });
  });
  EXPECT_CALL(*inner, fetchCancel(_)).Times(1);

  Fetch fetch;
  fetch.requestID = RequestID(2);
  fetch.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto fetched = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase_.getEventBase(), filter->fetch(fetch, consumer))
  );
  ASSERT_TRUE(fetched.hasError());
  EXPECT_EQ(fetched.error().errorCode, FetchErrorCode::EXPIRED_AUTH_TOKEN);
}

TEST_F(AuthFiltersTest, RevalidationEndsTheExpiredFetch) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Fetch})});
  FetchOk ok;
  ok.requestID = RequestID(2);
  auto inner = std::make_shared<NiceMock<MockFetchHandle>>(ok);
  auto consumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*publisherInner_, fetch(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::FetchResult>(
        std::shared_ptr<Publisher::FetchHandle>(inner)
    );
  });
  Signal cancelled;
  Signal reset;
  EXPECT_CALL(*inner, fetchCancel(_)).Times(1).WillOnce([cancelled] { cancelled.set(); });
  EXPECT_CALL(*consumer, reset(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN)).WillOnce([reset](auto) {
    reset.set();
  });

  auto& eventBase = eventBase_;
  Fetch fetch;
  fetch.requestID = RequestID(2);
  fetch.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto fetched = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase.getEventBase(), filter->fetch(fetch, consumer))
  );
  auto releaseFetched = releaseOnEventBase(eventBase_.getEventBase(), fetched);
  ASSERT_TRUE(fetched.hasValue());
  expectAdvertisedExpiry(fetched.value()->fetchOk().params);
  EXPECT_TRUE(cancelled.waited());
  EXPECT_TRUE(reset.waited());
}

// Draft 16 has no reset code for an expired token, and would carry it as INTERNAL_ERROR.
TEST_F(AuthFiltersTest, RevalidationResetsAnExpiredDraft16FetchAsCancelled) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Fetch})}, kVersionDraft16);
  FetchOk ok;
  ok.requestID = RequestID(2);
  auto inner = std::make_shared<NiceMock<MockFetchHandle>>(ok);
  auto consumer = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*publisherInner_, fetch(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::FetchResult>(
        std::shared_ptr<Publisher::FetchHandle>(inner)
    );
  });
  Signal cancelled;
  Signal reset;
  EXPECT_CALL(*inner, fetchCancel(_)).Times(1).WillOnce([cancelled] { cancelled.set(); });
  EXPECT_CALL(*consumer, reset(ResetStreamErrorCode::CANCELLED)).WillOnce([reset](auto) {
    reset.set();
  });

  auto& eventBase = eventBase_;
  Fetch fetch;
  fetch.requestID = RequestID(2);
  fetch.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto fetched = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase.getEventBase(), filter->fetch(fetch, consumer))
  );
  auto releaseFetched = releaseOnEventBase(eventBase_.getEventBase(), fetched);
  ASSERT_TRUE(fetched.hasValue());
  EXPECT_TRUE(cancelled.waited());
  EXPECT_TRUE(reset.waited());
}

TEST_F(AuthFiltersTest, RevalidationEndsTheExpiredNamespaceSubscription) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::SubscribeNamespace})});
  auto inner = std::make_shared<NiceMock<MockSubscribeNamespaceHandle>>(SubscribeNamespaceOk{});
  auto subscriber = std::make_shared<NiceMock<MockNamespacePublishHandle>>();
  EXPECT_CALL(*publisherInner_, subscribeNamespace(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeNamespaceResult>(
        std::shared_ptr<Publisher::SubscribeNamespaceHandle>(inner)
    );
  });
  Signal unsubscribed;
  Signal ended;
  EXPECT_CALL(*inner, unsubscribeNamespace(_)).Times(1).WillOnce([unsubscribed] {
    unsubscribed.set();
  });
  EXPECT_CALL(
      *subscriber,
      subscribeNamespaceDone(std::optional(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN))
  )
      .WillOnce([ended](auto) { ended.set(); });

  auto& eventBase = eventBase_;
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = TrackNamespace{{"live"}};
  auto namespaces = folly::coro::blockingWait(folly::coro::co_withExecutor(
      eventBase.getEventBase(),
      filter->subscribeNamespace(subNs, std::move(subscriber))
  ));
  auto releaseNamespaces = releaseOnEventBase(eventBase_.getEventBase(), namespaces);
  ASSERT_TRUE(namespaces.hasValue());
  expectAdvertisedExpiry(namespaces.value()->subscribeNamespaceOk().requestSpecificParams);
  EXPECT_TRUE(unsubscribed.waited());
  EXPECT_TRUE(ended.waited());
}

namespace {
class MockTracksPublishHandle : public Publisher::TracksPublishHandle {
public:
  MOCK_METHOD(void, publishBlocked, (const TrackNamespace&, const std::string&), (override));
  MOCK_METHOD(void, subscribeTracksDone, (std::optional<ResetStreamErrorCode>), (override));
};
} // namespace

TEST_F(AuthFiltersTest, RevalidationEndsTheExpiredTracksSubscription) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::SubscribeTracks})});
  auto inner = std::make_shared<NiceMock<MockSubscribeTracksHandle>>(SubscribeTracksOk{});
  auto subscriber = std::make_shared<NiceMock<MockTracksPublishHandle>>();
  EXPECT_CALL(*publisherInner_, subscribeTracks(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeTracksResult>(
        std::shared_ptr<Publisher::SubscribeTracksHandle>(inner)
    );
  });
  Signal unsubscribed;
  Signal ended;
  EXPECT_CALL(*inner, unsubscribeTracks(_)).Times(1).WillOnce([unsubscribed] {
    unsubscribed.set();
  });
  EXPECT_CALL(
      *subscriber,
      subscribeTracksDone(std::optional(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN))
  )
      .WillOnce([ended](auto) { ended.set(); });

  auto& eventBase = eventBase_;
  SubscribeTracks subTracks;
  subTracks.trackNamespacePrefix = TrackNamespace{{"live"}};
  auto tracks = folly::coro::blockingWait(folly::coro::co_withExecutor(
      eventBase.getEventBase(),
      // Handed over: only the filter can keep the subscriber's handle alive until expiry.
      filter->subscribeTracks(subTracks, std::move(subscriber))
  ));
  auto releaseTracks = releaseOnEventBase(eventBase_.getEventBase(), tracks);
  ASSERT_TRUE(tracks.hasValue());
  expectAdvertisedExpiry(tracks.value()->subscribeTracksOk().requestSpecificParams);
  EXPECT_TRUE(unsubscribed.waited());
  EXPECT_TRUE(ended.waited());
}

// A session that closes during a call drops its filter before the call returns. Each inner call
// below drops the filter and then succeeds, so a read of the filter afterwards is a use-after-free.
namespace {
template <typename Result, typename Filter, typename Handle>
folly::coro::Task<Result> dropFilterThenSucceed(Filter& filter, Handle handle) {
  EXPECT_EQ(filter.use_count(), 1);
  filter.reset();
  co_return handle;
}

template <typename Result> Result runOn(folly::EventBase* evb, folly::coro::Task<Result> call) {
  return folly::coro::blockingWait(folly::coro::co_withExecutor(evb, std::move(call)));
}
} // namespace

TEST_F(AuthFiltersTest, SessionCloseDuringSubscribe) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Subscribe})});
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(SubscribeOk{});
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([&](auto, auto) {
    return dropFilterThenSucceed<Publisher::SubscribeResult>(filter, inner);
  });
  SubscribeRequest sub;
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto result = runOn(eventBase_.getEventBase(), filter->subscribe(sub, nullptr));
  auto release = releaseOnEventBase(eventBase_.getEventBase(), result);
  EXPECT_TRUE(result.hasValue());
}

TEST_F(AuthFiltersTest, SessionCloseDuringFetch) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Fetch})});
  auto inner = std::make_shared<NiceMock<MockFetchHandle>>(FetchOk{});
  EXPECT_CALL(*publisherInner_, fetch(_, _)).WillOnce([&](auto, auto) {
    return dropFilterThenSucceed<Publisher::FetchResult>(filter, inner);
  });
  Fetch fetch(
      RequestID(1),
      FullTrackName{TrackNamespace{{"live"}}, "video"},
      AbsoluteLocation{0, 0},
      AbsoluteLocation{1, 0}
  );
  auto result = runOn(eventBase_.getEventBase(), filter->fetch(std::move(fetch), nullptr));
  auto release = releaseOnEventBase(eventBase_.getEventBase(), result);
  EXPECT_TRUE(result.hasValue());
}

TEST_F(AuthFiltersTest, SessionCloseDuringSubscribeNamespace) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::SubscribeNamespace})});
  auto inner = std::make_shared<NiceMock<MockSubscribeNamespaceHandle>>(SubscribeNamespaceOk{});
  EXPECT_CALL(*publisherInner_, subscribeNamespace(_, _)).WillOnce([&](auto, auto) {
    return dropFilterThenSucceed<Publisher::SubscribeNamespaceResult>(filter, inner);
  });
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = TrackNamespace{{"live"}};
  auto result = runOn(eventBase_.getEventBase(), filter->subscribeNamespace(subNs, nullptr));
  auto release = releaseOnEventBase(eventBase_.getEventBase(), result);
  EXPECT_TRUE(result.hasValue());
}

TEST_F(AuthFiltersTest, SessionCloseDuringSubscribeTracks) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::SubscribeTracks})});
  auto inner = std::make_shared<NiceMock<MockSubscribeTracksHandle>>(SubscribeTracksOk{});
  EXPECT_CALL(*publisherInner_, subscribeTracks(_, _)).WillOnce([&](auto, auto) {
    return dropFilterThenSucceed<Publisher::SubscribeTracksResult>(filter, inner);
  });
  SubscribeTracks subTracks;
  subTracks.trackNamespacePrefix = TrackNamespace{{"live"}};
  auto result = runOn(eventBase_.getEventBase(), filter->subscribeTracks(subTracks, nullptr));
  auto release = releaseOnEventBase(eventBase_.getEventBase(), result);
  EXPECT_TRUE(result.hasValue());
}

TEST_F(AuthFiltersTest, SessionCloseDuringPublishNamespace) {
  auto filter = makeSubscriberFilter({revalidatedGrants({Action::PublishNamespace})});
  auto inner = std::make_shared<NiceMock<MockPublishNamespaceHandle>>(PublishNamespaceOk{});
  EXPECT_CALL(*subscriberInner_, publishNamespace(_, _)).WillOnce([&](auto, auto) {
    return dropFilterThenSucceed<Subscriber::PublishNamespaceResult>(filter, inner);
  });
  PublishNamespace pubNs;
  pubNs.trackNamespace = TrackNamespace{{"live"}};
  auto result = runOn(eventBase_.getEventBase(), filter->publishNamespace(pubNs, nullptr));
  auto release = releaseOnEventBase(eventBase_.getEventBase(), result);
  EXPECT_TRUE(result.hasValue());
}

TEST_F(AuthFiltersTest, RevalidationEndsTheExpiredPublish) {
  auto subscriber = makeSubscriberFilter({revalidatedGrants({Action::Publish})});
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  SubscribeOk subscribeOk;
  auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(subscribeOk);
  std::shared_ptr<SubscriptionHandle> relayHeld; // the relay keeps the handle while it publishes
  EXPECT_CALL(*subscriberInner_, publish(_, _))
      .WillOnce([consumer, &relayHeld](PublishRequest pub, auto held) -> Subscriber::PublishResult {
        relayHeld = std::move(held);
        PublishOk ok;
        ok.requestID = pub.requestID;
        return Subscriber::PublishConsumerAndReplyTask{
            .consumer = consumer,
            .reply = folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok)),
            .consumerReady = true,
        };
      });
  Signal unsubscribed;
  EXPECT_CALL(*handle, unsubscribe(_)).Times(1).WillOnce([unsubscribed] { unsubscribed.set(); });
  // unsubscribe() silences the publisher, so the relay has to be told the track ended.
  Signal ended;
  EXPECT_CALL(*consumer, publishDone(_)).WillOnce([ended](PublishDone done) {
    EXPECT_EQ(done.statusCode, PublishDoneStatusCode::INTERNAL_ERROR);
    ended.set();
    return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
  });

  PublishRequest pub;
  pub.requestID = RequestID(9);
  pub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto result = subscriber->publish(pub, handle);
  ASSERT_TRUE(result.hasValue());
  auto& eventBase = eventBase_;
  // The session awaits the reply on its executor, which starts the revalidation timer.
  auto reply = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase.getEventBase(), std::move(result.value().reply))
  );
  ASSERT_TRUE(reply.hasValue());
  expectAdvertisedExpiry(reply.value().params);
  EXPECT_TRUE(unsubscribed.waited());
  EXPECT_TRUE(ended.waited());
}

namespace {
Publisher::SubscribeResult subscribeWithUpstreamExpires(
    const std::shared_ptr<AuthPublisherFilter>& filter,
    const std::shared_ptr<NiceMock<MockPublisher>>& publisher,
    folly::EventBase* evb,
    std::chrono::milliseconds upstreamExpires
) {
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  ok.expires = upstreamExpires;
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*publisher, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  return folly::coro::blockingWait(folly::coro::co_withExecutor(
      evb,
      filter->subscribe(request, std::make_shared<NiceMock<MockTrackConsumer>>())
  ));
}
} // namespace

TEST_F(AuthFiltersTest, SubscribeOkKeepsASoonerUpstreamExpiry) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Subscribe})});
  auto* evb = eventBase_.getEventBase();
  auto subscribed =
      subscribeWithUpstreamExpires(filter, publisherInner_, evb, std::chrono::milliseconds(500));
  auto release = releaseOnEventBase(evb, subscribed);
  ASSERT_TRUE(subscribed.hasValue());
  EXPECT_EQ(subscribed.value()->subscribeOk().expires, std::chrono::milliseconds(500));
}

TEST_F(AuthFiltersTest, SubscribeOkPassesUpstreamExpiryWithoutRevalidation) {
  auto filter = makePublisherFilter({makeGrants({Action::Subscribe})});
  auto* evb = eventBase_.getEventBase();
  auto subscribed =
      subscribeWithUpstreamExpires(filter, publisherInner_, evb, std::chrono::milliseconds(500));
  auto release = releaseOnEventBase(evb, subscribed);
  ASSERT_TRUE(subscribed.hasValue());
  EXPECT_EQ(subscribed.value()->subscribeOk().expires, std::chrono::milliseconds(500));
}

TEST_F(AuthFiltersTest, RevalidationIgnoresARefusedPublish) {
  auto subscriber = makeSubscriberFilter({revalidatedGrants({Action::Publish})});
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  SubscribeOk subscribeOk;
  auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(subscribeOk);
  // Kept, so that only the refusal can stop the expiry from reaching the handle.
  std::shared_ptr<SubscriptionHandle> relayHeld;
  EXPECT_CALL(*subscriberInner_, publish(_, _))
      .WillOnce([consumer, &relayHeld](PublishRequest pub, auto held) -> Subscriber::PublishResult {
        relayHeld = std::move(held);
        return Subscriber::PublishConsumerAndReplyTask{
            .consumer = consumer,
            .reply = folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(
                folly::makeUnexpected(
                    PublishError{pub.requestID, PublishErrorCode::UNAUTHORIZED, "refused"}
                )
            ),
        };
      });
  EXPECT_CALL(*handle, unsubscribe(_)).Times(0);

  PublishRequest pub;
  pub.requestID = RequestID(9);
  pub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto result = subscriber->publish(pub, handle);
  ASSERT_TRUE(result.hasValue());
  auto& eventBase = eventBase_;
  auto reply = folly::coro::blockingWait(
      folly::coro::co_withExecutor(eventBase.getEventBase(), std::move(result.value().reply))
  );
  ASSERT_TRUE(reply.hasError());
  std::this_thread::sleep_for(std::chrono::seconds(4)); // past the token expiry
}

// ---- error codes for denied requests ----

namespace {
AuthToken makeExpiredToken(std::vector<Action> actions) {
  auto grants = makeGrants(std::move(actions));
  grants.expiresAt = std::chrono::system_clock::now() - std::chrono::seconds(30);
  return AuthToken{
      .tokenType = 77,
      .tokenValue = signGrants("k1", "secret", grants),
      .alias = AuthToken::DontRegister,
  };
}

AuthToken makeBadSignatureToken(std::vector<Action> actions) {
  return AuthToken{
      .tokenType = 77,
      .tokenValue = signGrants("k1", "another-secret", makeGrants(std::move(actions))),
      .alias = AuthToken::DontRegister,
  };
}
} // namespace

// An expired token is reported as EXPIRED_AUTH_TOKEN on every request type; any other
// failure to authorize stays UNAUTHORIZED. Request error codes are not converted per draft.
TEST_F(AuthFiltersTest, ExpiredRequestTokenIsReportedAsExpiredAuthToken) {
  auto publisher = makePublisherFilter({});
  auto subscriber = makeSubscriberFilter({});
  const auto track = FullTrackName{TrackNamespace{{"live"}}, "video"};
  const auto expired = [](FrameType frame, Action action) {
    return withAuthToken(frame, makeExpiredToken({action}));
  };
  const auto badSignature = [](FrameType frame, Action action) {
    return withAuthToken(frame, makeBadSignatureToken({action}));
  };

  SubscribeRequest sub;
  sub.requestID = RequestID(1);
  sub.fullTrackName = track;
  sub.params = expired(FrameType::SUBSCRIBE, Action::Subscribe);
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribe(sub, nullptr)).error().errorCode,
      RequestErrorCode::EXPIRED_AUTH_TOKEN
  );
  sub.params = badSignature(FrameType::SUBSCRIBE, Action::Subscribe);
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribe(sub, nullptr)).error().errorCode,
      RequestErrorCode::UNAUTHORIZED
  );
  sub.params = Parameters(FrameType::SUBSCRIBE); // no token at all
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribe(sub, nullptr)).error().errorCode,
      RequestErrorCode::UNAUTHORIZED
  );

  Fetch fetch;
  fetch.requestID = RequestID(2);
  fetch.fullTrackName = track;
  fetch.params = expired(FrameType::FETCH, Action::Fetch);
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->fetch(fetch, nullptr)).error().errorCode,
      RequestErrorCode::EXPIRED_AUTH_TOKEN
  );

  SubscribeNamespace subNs;
  subNs.requestID = RequestID(3);
  subNs.trackNamespacePrefix = TrackNamespace{{"live"}};
  subNs.params = expired(FrameType::SUBSCRIBE_NAMESPACE, Action::SubscribeNamespace);
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribeNamespace(subNs, nullptr)).error().errorCode,
      RequestErrorCode::EXPIRED_AUTH_TOKEN
  );

  SubscribeTracks subTracks;
  subTracks.requestID = RequestID(4);
  subTracks.trackNamespacePrefix = TrackNamespace{{"live"}};
  subTracks.params = expired(FrameType::SUBSCRIBE_TRACKS, Action::SubscribeTracks);
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribeTracks(subTracks)).error().errorCode,
      RequestErrorCode::EXPIRED_AUTH_TOKEN
  );

  TrackStatus status;
  status.requestID = RequestID(5);
  status.fullTrackName = track;
  status.params = expired(FrameType::TRACK_STATUS, Action::TrackStatus);
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->trackStatus(status)).error().errorCode,
      RequestErrorCode::EXPIRED_AUTH_TOKEN
  );

  PublishRequest pub;
  pub.requestID = RequestID(6);
  pub.fullTrackName = track;
  pub.params = expired(FrameType::PUBLISH, Action::Publish);
  EXPECT_EQ(
      subscriber->publish(pub, nullptr).error().errorCode,
      RequestErrorCode::EXPIRED_AUTH_TOKEN
  );

  PublishNamespace pubNs;
  pubNs.requestID = RequestID(7);
  pubNs.trackNamespace = TrackNamespace{{"live"}};
  pubNs.params = expired(FrameType::PUBLISH_NAMESPACE, Action::PublishNamespace);
  EXPECT_EQ(
      folly::coro::blockingWait(subscriber->publishNamespace(pubNs, nullptr)).error().errorCode,
      RequestErrorCode::EXPIRED_AUTH_TOKEN
  );
}

// A token that cannot be decoded is MALFORMED_AUTH_TOKEN; one that decodes but is wrongly signed
// or carries a restriction the relay does not support is still UNAUTHORIZED.
TEST_F(AuthFiltersTest, UndecodableRequestTokenIsReportedAsMalformedAuthToken) {
  auto publisher = makePublisherFilter({});
  SubscribeRequest sub;
  sub.requestID = RequestID(1);
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  sub.params = withAuthToken(
      FrameType::SUBSCRIBE,
      AuthToken{.tokenType = 77, .tokenValue = "not a cose token", .alias = AuthToken::DontRegister}
  );
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribe(sub, nullptr)).error().errorCode,
      RequestErrorCode::MALFORMED_AUTH_TOKEN
  );
  sub.params = withAuthToken(FrameType::SUBSCRIBE, makeBadSignatureToken({Action::Subscribe}));
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribe(sub, nullptr)).error().errorCode,
      RequestErrorCode::UNAUTHORIZED
  );
  // aud with no configured audience is an unsupported restriction, not a serialization error.
  catapult::CatToken claims;
  claims.core.aud = std::vector<std::string>{"somewhere"};
  claims.extended.getMoqtClaims().addScope(actionCodes({Action::Subscribe}));
  sub.params = withAuthToken(
      FrameType::SUBSCRIBE,
      AuthToken{
          .tokenType = 77,
          .tokenValue = signClaims("k1", *hmacKey("secret"), claims),
          .alias = AuthToken::DontRegister
      }
  );
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribe(sub, nullptr)).error().errorCode,
      RequestErrorCode::UNAUTHORIZED
  );
}

// Grants that came from a setup token and have since expired are not "a token in the message",
// so a request relying on them is a plain UNAUTHORIZED.
TEST_F(AuthFiltersTest, ExpiredSessionGrantsAreAPlainUnauthorized) {
  auto grants = makeGrants({Action::Subscribe});
  grants.expiresAt = std::chrono::system_clock::now() - std::chrono::seconds(30);
  auto publisher = makePublisherFilter({grants});
  SubscribeRequest sub;
  sub.requestID = RequestID(1);
  sub.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  EXPECT_EQ(
      folly::coro::blockingWait(publisher->subscribe(sub, nullptr)).error().errorCode,
      RequestErrorCode::UNAUTHORIZED
  );
}

namespace {
class MarkerData : public folly::RequestData {
public:
  bool hasCallback() noexcept override { return false; }
};
constexpr auto kMarker = "moqx-revalidation-test";
} // namespace

// moxygen finds the session that owns a handle through the request context of the message being
// handled, so ending an action from a timer has to run inside the context that started it.
TEST_F(AuthFiltersTest, RevalidationEndsTheActionInsideTheRequestContextThatStartedIt) {
  auto filter = makePublisherFilter({revalidatedGrants({Action::Subscribe})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  auto sawMarker = std::make_shared<std::promise<bool>>();
  EXPECT_CALL(*inner, unsubscribe(_)).WillOnce([sawMarker] {
    auto* context = folly::RequestContext::try_get();
    sawMarker->set_value(context != nullptr && context->hasContextData(kMarker));
  });

  auto& eventBase = eventBase_;
  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  auto context = std::make_shared<folly::RequestContext>();
  context->setContextData(kMarker, std::make_unique<MarkerData>());
  folly::Try<Publisher::SubscribeResult> subscribed;
  {
    folly::RequestContextScopeGuard guard(context);
    subscribed = folly::coro::blockingWait(folly::coro::co_awaitTry(
        folly::coro::co_withExecutor(eventBase.getEventBase(), filter->subscribe(request, consumer))
    ));
  }
  auto releaseSubscribed = releaseOnEventBase(eventBase_.getEventBase(), subscribed);
  ASSERT_TRUE(subscribed.hasValue());
  auto future = sawMarker->get_future();
  ASSERT_EQ(future.wait_for(kRevalWait), std::future_status::ready);
  EXPECT_TRUE(future.get());
}

// The relay's SUBSCRIBE under a lapsed publish_namespace ends before the namespace is withdrawn.
TEST_F(AuthFiltersTest, RevalidationEndsTheSubscribesUnderARevokedNamespace) {
  auto depTracker = std::make_shared<DependentRequestTracker>();
  auto subscriber = std::make_shared<AuthSubscriberFilter>(
      subscriberInner_,
      verifier_,
      std::make_shared<const std::vector<Grants>>(
          std::vector<Grants>{revalidatedGrants({Action::PublishNamespace})}
      ),
      &exec_,
      depTracker
  );
  auto pubHandle = std::make_shared<NiceMock<MockPublishNamespaceHandle>>(PublishNamespaceOk{});
  auto callback = std::make_shared<NiceMock<MockPublishNamespaceCallback>>();
  EXPECT_CALL(*subscriberInner_, publishNamespace(_, _)).WillOnce([pubHandle](auto, auto) {
    return folly::coro::makeTask<Subscriber::PublishNamespaceResult>(
        std::shared_ptr<Subscriber::PublishNamespaceHandle>(pubHandle)
    );
  });
  SubscribeOk ok;
  ok.requestID = RequestID(9);
  auto childHandle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  auto childConsumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  Signal cancelled;
  {
    testing::InSequence order;
    EXPECT_CALL(*childHandle, unsubscribe(_));
    EXPECT_CALL(
        *childConsumer,
        publishDone(testing::Field(&PublishDone::statusCode, PublishDoneStatusCode::INTERNAL_ERROR))
    )
        .WillOnce(testing::Return(folly::unit));
    EXPECT_CALL(*pubHandle, publishNamespaceDone(_));
    EXPECT_CALL(
        *callback,
        publishNamespaceCancel(
            std::optional<ResetStreamErrorCode>(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN)
        )
    )
        .WillOnce([cancelled] { cancelled.set(); });
  }

  auto* evb = eventBase_.getEventBase();
  PublishNamespace publish;
  publish.requestID = RequestID(5);
  publish.trackNamespace = TrackNamespace{{"live"}};
  auto published = folly::coro::blockingWait(
      folly::coro::co_withExecutor(evb, subscriber->publishNamespace(publish, callback))
  );
  auto releasePublished = releaseOnEventBase(eventBase_.getEventBase(), published);
  ASSERT_TRUE(published.hasValue());
  auto child = folly::coro::blockingWait(folly::coro::co_withExecutor(
      evb,
      depTracker->sendSubscribe(
          FullTrackName{TrackNamespace{{"live"}}, "video"},
          childConsumer,
          folly::coro::makeTask<Publisher::SubscribeResult>(
              std::shared_ptr<Publisher::SubscriptionHandle>(childHandle)
          )
      )
  ));
  ASSERT_TRUE(child.hasValue());
  EXPECT_TRUE(cancelled.waited());
}

// ---- moqt-reval: a token in REQUEST_UPDATE replaces the one that authorized the action ----

namespace {

struct TokenSpec {
  std::vector<Action> actions;
  std::chrono::seconds lifetime;
  bool revalidated{true};
};

constexpr auto kShort = std::chrono::seconds(2);
constexpr auto kLong = std::chrono::hours(1);

AuthToken signSpec(const TokenSpec& spec) {
  auto grants = makeGrants(spec.actions);
  grants.expiresAt = std::chrono::system_clock::now() + spec.lifetime;
  if (spec.revalidated) {
    grants.revalidateEvery = std::chrono::seconds(10); // the configured minimum
  }
  return AuthToken{
      .tokenType = 77,
      .tokenValue = signGrants("k1", "secret", grants),
      .alias = AuthToken::DontRegister,
  };
}

class AuthFiltersUpdateTest : public AuthFiltersTest {
protected:
  // Subscribes with `original`, sends a REQUEST_UPDATE carrying `replacement`, and reports whether
  // the relay ended the subscription within a few seconds of the short lifetime. The session itself
  // is granted request_update and nothing else.
  bool endsAfterUpdate(
      const TokenSpec& original,
      const std::optional<TokenSpec>& replacement,
      bool acceptUpdate = true
  ) {
    auto filter = makePublisherFilter({makeGrants({Action::RequestUpdate})});
    SubscribeOk ok;
    ok.requestID = RequestID(1);
    auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
    auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
    EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
      return folly::coro::makeTask<Publisher::SubscribeResult>(
          std::shared_ptr<SubscriptionHandle>(inner)
      );
    });
    EXPECT_CALL(*inner, requestUpdateCalled(_)).Times(1);
    EXPECT_CALL(*inner, requestUpdateResult())
        .WillOnce([acceptUpdate]() -> folly::Expected<RequestOk, RequestError> {
          if (acceptUpdate) {
            return RequestOk{RequestID(2)};
          }
          return folly::makeUnexpected(
              RequestError{RequestID(2), RequestErrorCode::INTERNAL_ERROR, "refused"}
          );
        });
    auto ended = std::make_shared<std::promise<void>>();
    ON_CALL(*consumer, publishDone(_)).WillByDefault([ended](PublishDone) {
      ended->set_value();
      return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
    });

    SubscribeRequest request;
    request.requestID = RequestID(1);
    request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
    request.params = withAuthToken(FrameType::SUBSCRIBE, signSpec(original));
    auto* evb = eventBase_.getEventBase();
    auto subscribed = folly::coro::blockingWait(
        folly::coro::co_withExecutor(evb, filter->subscribe(request, consumer))
    );
    EXPECT_TRUE(subscribed.hasValue());
    if (!subscribed.hasValue()) {
      return false;
    }

    RequestUpdate update;
    update.requestID = RequestID(2);
    if (replacement) {
      update.params = withAuthToken(FrameType::REQUEST_UPDATE, signSpec(*replacement));
    }
    auto updated = folly::coro::blockingWait(
        folly::coro::co_withExecutor(evb, subscribed.value()->requestUpdate(update))
    );
    EXPECT_EQ(updated.hasValue(), acceptUpdate);

    const bool didEnd =
        ended->get_future().wait_for(std::chrono::seconds(4)) == std::future_status::ready;
    evb->runInEventBaseThreadAndWait([&] { subscribed.value()->unsubscribe(); });
    return didEnd;
  }
};

} // namespace

TEST_F(AuthFiltersUpdateTest, RefreshedTokenKeepsTheSubscriptionAlive) {
  EXPECT_FALSE(endsAfterUpdate({{Action::Subscribe}, kShort}, TokenSpec{{Action::Subscribe}, kLong})
  );
}

TEST_F(AuthFiltersUpdateTest, ShorterReplacementEndsTheSubscriptionSooner) {
  EXPECT_TRUE(endsAfterUpdate({{Action::Subscribe}, kLong}, TokenSpec{{Action::Subscribe}, kShort})
  );
}

TEST_F(AuthFiltersUpdateTest, ReplacementWithoutRevalidationStopsTheTimer) {
  EXPECT_FALSE(endsAfterUpdate(
      {{Action::Subscribe}, kShort},
      TokenSpec{{Action::Subscribe}, kLong, /*revalidated=*/false}
  ));
}

TEST_F(AuthFiltersUpdateTest, ExpiringReplacementStartsATimer) {
  EXPECT_TRUE(endsAfterUpdate(
      {{Action::Subscribe}, kLong, /*revalidated=*/false},
      TokenSpec{{Action::Subscribe}, kShort}
  ));
}

// A token, or a session grant, that only permits the update says nothing about the subscription.
TEST_F(AuthFiltersUpdateTest, TokenThatDoesNotCoverTheSubscriptionLeavesItsDeadline) {
  EXPECT_TRUE(endsAfterUpdate(
      {{Action::Subscribe}, kShort},
      TokenSpec{{Action::RequestUpdate}, kLong, /*revalidated=*/false}
  ));
}

TEST_F(AuthFiltersUpdateTest, UpdateWithoutATokenLeavesTheDeadline) {
  EXPECT_TRUE(endsAfterUpdate({{Action::Subscribe}, kShort}, std::nullopt));
}

TEST_F(AuthFiltersUpdateTest, RefusedUpdateLeavesTheDeadline) {
  EXPECT_TRUE(endsAfterUpdate(
      {{Action::Subscribe}, kShort},
      TokenSpec{{Action::Subscribe}, kLong},
      /*acceptUpdate=*/false
  ));
}

TEST_F(AuthFiltersTest, RequestUpdateOkAdvertisesTheRenewedExpiry) {
  auto filter = makePublisherFilter({makeGrants({Action::RequestUpdate})});
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto inner = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*publisherInner_, subscribe(_, _)).WillOnce([inner](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(inner)
    );
  });
  EXPECT_CALL(*inner, requestUpdateResult()).WillOnce([] {
    return folly::Expected<RequestOk, RequestError>(RequestOk{RequestID(2)});
  });

  SubscribeRequest request;
  request.requestID = RequestID(1);
  request.fullTrackName = FullTrackName{TrackNamespace{{"live"}}, "video"};
  request.params = withAuthToken(FrameType::SUBSCRIBE, signSpec({{Action::Subscribe}, kShort}));
  auto* evb = eventBase_.getEventBase();
  auto subscribed = folly::coro::blockingWait(folly::coro::co_withExecutor(
      evb,
      filter->subscribe(request, std::make_shared<NiceMock<MockTrackConsumer>>())
  ));
  auto release = releaseOnEventBase(evb, subscribed);
  ASSERT_TRUE(subscribed.hasValue());

  RequestUpdate update;
  update.requestID = RequestID(2);
  update.params = withAuthToken(FrameType::REQUEST_UPDATE, signSpec({{Action::Subscribe}, kLong}));
  auto updated = folly::coro::blockingWait(
      folly::coro::co_withExecutor(evb, subscribed.value()->requestUpdate(update))
  );
  ASSERT_TRUE(updated.hasValue());
  const auto expires =
      getFirstIntParam(updated.value().requestSpecificParams, TrackRequestParamKey::EXPIRES);
  ASSERT_TRUE(expires.has_value());
  EXPECT_GT(*expires, std::chrono::milliseconds(kShort).count());
  EXPECT_LE(*expires, std::chrono::milliseconds(kLong).count());
}

// A repeated PUBLISH_NAMESPACE replaces the first: the second's token bounds the SUBSCRIBEs still
// open under the first.
TEST_F(AuthFiltersTest, RepeatedPublishNamespaceTokenEndsTheFirstsSubscribes) {
  auto depTracker = std::make_shared<DependentRequestTracker>();
  auto subscriber = std::make_shared<AuthSubscriberFilter>(
      subscriberInner_,
      verifier_,
      std::make_shared<const std::vector<Grants>>(std::vector<Grants>{makeGrants({Action::Subscribe}
      )}),
      &exec_,
      depTracker
  );
  auto firstHandle = std::make_shared<NiceMock<MockPublishNamespaceHandle>>(PublishNamespaceOk{});
  auto secondHandle = std::make_shared<NiceMock<MockPublishNamespaceHandle>>(PublishNamespaceOk{});
  EXPECT_CALL(*subscriberInner_, publishNamespace(_, _))
      .WillOnce([firstHandle](auto, auto) {
        return folly::coro::makeTask<Subscriber::PublishNamespaceResult>(
            std::shared_ptr<Subscriber::PublishNamespaceHandle>(firstHandle)
        );
      })
      .WillOnce([secondHandle](auto, auto) {
        return folly::coro::makeTask<Subscriber::PublishNamespaceResult>(
            std::shared_ptr<Subscriber::PublishNamespaceHandle>(secondHandle)
        );
      });
  SubscribeOk ok;
  ok.requestID = RequestID(9);
  auto childHandle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  auto childConsumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  Signal ended;
  EXPECT_CALL(*childHandle, unsubscribe(_));
  EXPECT_CALL(
      *childConsumer,
      publishDone(testing::Field(&PublishDone::statusCode, PublishDoneStatusCode::INTERNAL_ERROR))
  )
      .WillOnce([ended](PublishDone) {
        ended.set();
        return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
      });

  auto* evb = eventBase_.getEventBase();
  const TrackNamespace live{{"live"}};
  PublishNamespace first;
  first.requestID = RequestID(5);
  first.trackNamespace = live;
  first.params =
      withAuthToken(FrameType::PUBLISH_NAMESPACE, signSpec({{Action::PublishNamespace}, kLong}));
  auto firstPublished = folly::coro::blockingWait(folly::coro::co_withExecutor(
      evb,
      subscriber
          ->publishNamespace(first, std::make_shared<NiceMock<MockPublishNamespaceCallback>>())
  ));
  auto releaseFirst = releaseOnEventBase(evb, firstPublished);
  ASSERT_TRUE(firstPublished.hasValue());
  auto child = folly::coro::blockingWait(folly::coro::co_withExecutor(
      evb,
      depTracker->sendSubscribe(
          FullTrackName{live, "video"},
          childConsumer,
          folly::coro::makeTask<Publisher::SubscribeResult>(
              std::shared_ptr<Publisher::SubscriptionHandle>(childHandle)
          )
      )
  ));
  ASSERT_TRUE(child.hasValue());

  PublishNamespace second;
  second.requestID = RequestID(7);
  second.trackNamespace = live;
  second.params =
      withAuthToken(FrameType::PUBLISH_NAMESPACE, signSpec({{Action::PublishNamespace}, kShort}));
  auto secondPublished = folly::coro::blockingWait(folly::coro::co_withExecutor(
      evb,
      subscriber
          ->publishNamespace(second, std::make_shared<NiceMock<MockPublishNamespaceCallback>>())
  ));
  auto releaseSecond = releaseOnEventBase(evb, secondPublished);
  ASSERT_TRUE(secondPublished.hasValue());
  // The relay cancels the first, and the session drops its handle.
  evb->runInEventBaseThreadAndWait([&] { firstPublished = decltype(firstPublished)(); });

  EXPECT_FALSE(ended.isSet());
  EXPECT_TRUE(ended.waited());
}
