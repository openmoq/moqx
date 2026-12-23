/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/AuthFilters.h"

#include "peering/PeeringBackend.h"

#include <moxygen/MoQConsumers.h>

#include <folly/Function.h>
#include <folly/coro/Task.h>
#include <folly/io/async/Request.h>
#include <quic/common/events/QuicEventBase.h>

#include <algorithm>

using namespace moxygen;

namespace openmoq::moqx {
namespace {

// Expired and undecodable tokens have their own codes; every other refusal is UNAUTHORIZED. The
// codes go on the wire unchanged in every draft version.
RequestErrorCode requestErrorFor(auth::AuthError error) {
  switch (error) {
  case auth::AuthError::Expired:
    return RequestErrorCode::EXPIRED_AUTH_TOKEN;
  case auth::AuthError::Malformed:
    return RequestErrorCode::MALFORMED_AUTH_TOKEN;
  default:
    return RequestErrorCode::UNAUTHORIZED;
  }
}

// The core authorizes a fixed target. A prefix-changing update needs checks on both the old and
// new targets before it can be supported.
bool changesNamespacePrefix(const RequestUpdate& update) {
  return std::any_of(update.params.begin(), update.params.end(), [](const auto& param) {
    return param.key == static_cast<uint64_t>(TrackRequestParamKey::TRACK_NAMESPACE_PREFIX);
  });
}

// The EXPIRES to advertise for an action that ends at `revalidation`'s deadline: the time left, or
// `current` if that is sooner. 0 means the action does not expire.
std::chrono::milliseconds expiresIn(
    std::chrono::milliseconds current,
    const std::optional<auth::Revalidation>& revalidation
) {
  if (!revalidation) {
    return current;
  }
  // At least 1ms: 0 would advertise an action that does not expire.
  const auto left = std::max(
      std::chrono::milliseconds(1),
      std::chrono::floor<std::chrono::milliseconds>(
          revalidation->deadline - std::chrono::system_clock::now()
      )
  );
  return current.count() == 0 ? left : std::min(current, left);
}

constexpr auto kExpiresKey = folly::to_underlying(TrackRequestParamKey::EXPIRES);

std::chrono::milliseconds currentExpires(const auto& params) {
  return std::chrono::milliseconds(
      getFirstIntParam(params, TrackRequestParamKey::EXPIRES).value_or(0)
  );
}

void advertiseExpires(
    TrackRequestParameters& params,
    const std::optional<auth::Revalidation>& revalidation
) {
  const auto expires = expiresIn(currentExpires(params), revalidation);
  params.eraseAllParamsOfType(kExpiresKey);
  if (expires.count() != 0) {
    (void)params.insertParam(Parameter(kExpiresKey, static_cast<uint64_t>(expires.count())));
  }
}

void advertiseExpires(
    std::vector<Parameter>& params,
    const std::optional<auth::Revalidation>& revalidation
) {
  const auto expires = expiresIn(currentExpires(params), revalidation);
  std::erase_if(params, [](const Parameter& param) { return param.key == kExpiresKey; });
  if (expires.count() != 0) {
    params.emplace_back(kExpiresKey, static_cast<uint64_t>(expires.count()));
  }
}

struct UpdateAuthorization {
  std::shared_ptr<const auth::AuthTokenVerifier> verifier;
  std::shared_ptr<const std::vector<auth::Grants>> grants;
  TrackNamespace trackNamespace;
  std::optional<std::string> trackName;
  // The ongoing action the handle stands for.
  auth::Action action{auth::Action::Subscribe};

  folly::Expected<auth::AuthDecision, auth::AuthError> check(const RequestUpdate& update) const {
    return auth::authorize(
        *verifier,
        auth::Action::RequestUpdate,
        update.params,
        trackNamespace,
        *grants,
        trackName ? std::optional<std::string_view>(*trackName) : std::nullopt,
        action
    );
  }
};

// Without an authorization, updates pass through unchecked: a PUBLISH handle carries the relay's
// updates to the publisher, which are not the publisher's to authorize.
template <typename Handle>
class AuthUpdateHandle : public Handle,
                         public std::enable_shared_from_this<AuthUpdateHandle<Handle>>,
                         private quic::QuicTimerCallback {
public:
  AuthUpdateHandle(std::shared_ptr<Handle> inner, std::optional<UpdateAuthorization> authorization)
      : inner_(std::move(inner)), authorization_(std::move(authorization)) {}

  void setParentRequest(std::unique_ptr<DependentRequestTracker::ParentRequest> parent) {
    parentRequest_ = std::move(parent);
  }

  folly::coro::Task<typename Handle::RequestUpdateResult> requestUpdate(RequestUpdate update
  ) override {
    if (authorization_) {
      if (authorization_->verifier->enabled() && changesNamespacePrefix(update)) {
        return notSupported(
            update,
            "changing the namespace prefix is not supported with authorization"
        );
      }
      const auto authorized = authorization_->check(update);
      if (authorized.hasError()) {
        return folly::coro::makeTask<typename Handle::RequestUpdateResult>(
            folly::makeUnexpected(RequestError{
                update.requestID,
                requestErrorFor(authorized.error()),
                auth::toString(authorized.error())
            })
        );
      }
      if (authorized.value().renewsHeldAction) {
        return forwardAndRearm(
            this->shared_from_this(),
            std::move(update),
            authorized.value().revalidation
        );
      }
    }
    return inner_->requestUpdate(std::move(update));
  }

  // Ends the action through endAction at the token's deadline, unless the peer ends it first.
  // Without a deadline this only records how to end it, for a later REQUEST_UPDATE that brings
  // one. Call on exec. The timer restores the request context current here, through which moxygen
  // finds the session that owns a handle (MoQSession::getRequestSession); without it the relay
  // ignores the call.
  void expireAt(
      MoQExecutor* exec,
      const char* action,
      const std::optional<auth::Revalidation>& revalidation,
      folly::Function<void(Handle&)> endAction
  ) {
    exec_ = exec;
    action_ = action;
    endAction_ = std::move(endAction);
    requestContext_ = folly::RequestContext::saveContext();
    schedule(revalidation);
  }

protected:
  // The peer ended the action. True when revalidation ended it first.
  bool endAndCheckExpired() {
    ended_ = true;
    cancelTimerCallback();
    if (parentRequest_) {
      // Past the deadline the children lost their authorization even if the timer has yet to run.
      if (deadline_ && std::chrono::system_clock::now() >= *deadline_) {
        parentRequest_->revoke();
      } else {
        parentRequest_->done();
      }
    }
    return expired_;
  }

  std::shared_ptr<Handle> inner_;

private:
  static folly::coro::Task<typename Handle::RequestUpdateResult>
  notSupported(const RequestUpdate& update, const char* reason) {
    return folly::coro::makeTask<typename Handle::RequestUpdateResult>(folly::makeUnexpected(
        RequestError{update.requestID, RequestErrorCode::NOT_SUPPORTED, reason}
    ));
  }

  // Moves the deadline once the update is accepted; a refused one changes nothing.
  static folly::coro::Task<typename Handle::RequestUpdateResult> forwardAndRearm(
      std::shared_ptr<AuthUpdateHandle> self,
      RequestUpdate update,
      std::optional<auth::Revalidation> revalidation
  ) {
    auto result = co_await self->inner_->requestUpdate(std::move(update));
    if (result.hasValue() && !self->ended_ && !self->expired_) {
      self->schedule(revalidation);
      advertiseExpires(result.value().requestSpecificParams, revalidation);
    }
    co_return result;
  }

  void schedule(const std::optional<auth::Revalidation>& revalidation) {
    cancelTimerCallback();
    deadline_.reset();
    if (!revalidation) {
      return;
    }
    deadline_ = revalidation->deadline;
    folly::RequestContextScopeGuard guard(requestContext_);
    exec_->scheduleTimeout(
        this,
        std::max(
            std::chrono::milliseconds(0),
            std::chrono::ceil<std::chrono::milliseconds>(
                revalidation->deadline - std::chrono::system_clock::now()
            )
        )
    );
  }

  void timeoutExpired() noexcept override {
    expired_ = true;
    // endAction can destroy this handle (a PUBLISH_NAMESPACE cancel does), so run it from locals.
    auto inner = inner_;
    auto endAction = std::exchange(endAction_, nullptr);
    XLOG(INFO) << "revalidation: the token authorizing a " << action_
               << " is no longer acceptable; ending it";
    try {
      // Revoked before the withdrawal, so the tracker refuses a child sent while it is in flight.
      if (parentRequest_) {
        parentRequest_->revoke();
      }
      endAction(*inner);
    } catch (const std::exception& e) {
      XLOG(WARN) << "revalidation: ending the action failed: " << e.what();
    }
  }
  // The default runs timeoutExpired, which would end the action when the timer is torn down.
  void callbackCanceled() noexcept override {}

  std::optional<UpdateAuthorization> authorization_;
  std::unique_ptr<DependentRequestTracker::ParentRequest> parentRequest_;
  const char* action_{""};
  folly::Function<void(Handle&)> endAction_;
  MoQExecutor* exec_{nullptr};
  std::shared_ptr<folly::RequestContext> requestContext_;
  std::optional<std::chrono::system_clock::time_point> deadline_;
  bool expired_{false};
  // The peer ended the action; a pending update must not start the timer again.
  bool ended_{false};
};

class AuthSubscriptionHandle final : public AuthUpdateHandle<SubscriptionHandle> {
public:
  AuthSubscriptionHandle(
      std::shared_ptr<SubscriptionHandle> inner,
      std::optional<UpdateAuthorization> authorization
  )
      : AuthUpdateHandle(std::move(inner), std::move(authorization)) {
    if (inner_->hasSubscribeOk()) {
      setSubscribeOk(inner_->subscribeOk());
    }
  }
  void unsubscribe(ResetStreamErrorCode code) override {
    if (!endAndCheckExpired()) {
      inner_->unsubscribe(code);
    }
  }
  void cancelFill(RequestID id, ResetStreamErrorCode code) override {
    inner_->cancelFill(id, code);
  }
  void advertiseExpiry(const std::optional<auth::Revalidation>& revalidation) {
    subscribeOk_->expires = expiresIn(subscribeOk_->expires, revalidation);
  }
};

class AuthFetchHandle final : public AuthUpdateHandle<Publisher::FetchHandle> {
public:
  AuthFetchHandle(
      std::shared_ptr<Publisher::FetchHandle> inner,
      std::optional<UpdateAuthorization> authorization
  )
      : AuthUpdateHandle(std::move(inner), std::move(authorization)) {
    setFetchOk(inner_->fetchOk());
  }
  void fetchCancel(ResetStreamErrorCode code) override {
    if (!endAndCheckExpired()) {
      inner_->fetchCancel(code);
    }
  }
  void advertiseExpiry(const std::optional<auth::Revalidation>& revalidation) {
    advertiseExpires(fetchOk_->params, revalidation);
  }
};

class AuthSubscribeNamespaceHandle final
    : public AuthUpdateHandle<Publisher::SubscribeNamespaceHandle> {
public:
  AuthSubscribeNamespaceHandle(
      std::shared_ptr<Publisher::SubscribeNamespaceHandle> inner,
      std::optional<UpdateAuthorization> authorization
  )
      : AuthUpdateHandle(std::move(inner), std::move(authorization)) {
    setSubscribeNamespaceOk(inner_->subscribeNamespaceOk());
  }
  void unsubscribeNamespace(ResetStreamErrorCode code) override {
    if (!endAndCheckExpired()) {
      inner_->unsubscribeNamespace(code);
    }
  }
  void advertiseExpiry(const std::optional<auth::Revalidation>& revalidation) {
    advertiseExpires(subscribeNamespaceOk_->requestSpecificParams, revalidation);
  }
};

class AuthSubscribeTracksHandle final : public AuthUpdateHandle<Publisher::SubscribeTracksHandle> {
public:
  AuthSubscribeTracksHandle(
      std::shared_ptr<Publisher::SubscribeTracksHandle> inner,
      std::optional<UpdateAuthorization> authorization
  )
      : AuthUpdateHandle(std::move(inner), std::move(authorization)) {
    setSubscribeTracksOk(inner_->subscribeTracksOk());
  }
  void unsubscribeTracks(ResetStreamErrorCode code) override {
    if (!endAndCheckExpired()) {
      inner_->unsubscribeTracks(code);
    }
  }
  void advertiseExpiry(const std::optional<auth::Revalidation>& revalidation) {
    advertiseExpires(subscribeTracksOk_->requestSpecificParams, revalidation);
  }
};

class AuthPublishNamespaceHandle final
    : public AuthUpdateHandle<Subscriber::PublishNamespaceHandle> {
public:
  AuthPublishNamespaceHandle(
      std::shared_ptr<Subscriber::PublishNamespaceHandle> inner,
      std::optional<UpdateAuthorization> authorization
  )
      : AuthUpdateHandle(std::move(inner), std::move(authorization)) {
    setPublishNamespaceOk(inner_->publishNamespaceOk());
  }
  void publishNamespaceDone(ResetStreamErrorCode code) override {
    if (!endAndCheckExpired()) {
      inner_->publishNamespaceDone(code);
    }
  }
  void advertiseExpiry(const std::optional<auth::Revalidation>& revalidation) {
    advertiseExpires(publishNamespaceOk_->requestSpecificParams, revalidation);
  }
};

std::unique_ptr<DependentRequestTracker::ParentRequest> addParentRequest(
    const std::shared_ptr<DependentRequestTracker>& depTracker,
    ChildRequest::Type childType,
    const TrackNamespace& prefix
) {
  return depTracker ? depTracker->addParent(childType, prefix) : nullptr;
}

using PublishReply = folly::coro::Task<folly::Expected<PublishOk, PublishError>>;

// PUBLISH is synchronous and may hand its handle to the relay's executor, which drops it there
// when it refuses the PUBLISH. The timer starts only after PUBLISH_OK, in the reply the session
// awaits on exec; by then the relay holds the handle bound to exec.
PublishReply expireAfterPublishOk(
    PublishReply reply,
    MoQExecutor* exec,
    std::weak_ptr<AuthSubscriptionHandle> weakHandle,
    std::weak_ptr<TrackConsumer> weakConsumer,
    auth::Revalidation revalidation
) {
  auto result = co_await std::move(reply);
  if (result.hasValue()) {
    if (auto handle = weakHandle.lock()) {
      advertiseExpires(result.value().params, revalidation);
      handle->expireAt(
          exec,
          "publish",
          revalidation,
          [weakConsumer = std::move(weakConsumer)](SubscriptionHandle& inner) {
            // The session holds the consumer until the unsubscribe, which also silences it, so
            // the track has to be ended here. Other actions are untouched.
            auto consumer = weakConsumer.lock();
            inner.unsubscribe();
            if (consumer) {
              // The track's subscribers are still authorized, so they get INTERNAL_ERROR.
              consumer->publishDone(PublishDone{
                  RequestID(0),
                  PublishDoneStatusCode::INTERNAL_ERROR,
                  0, // filled in by session
                  "publisher authorization ended"
              });
            }
          }
      );
    }
  }
  co_return result;
}

} // namespace

folly::coro::Task<Publisher::SubscribeResult>
AuthPublisherFilter::subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) {
  auto authResult = auth::authorize(
      *verifier_,
      auth::Action::Subscribe,
      sub.params,
      sub.fullTrackName.trackNamespace,
      *grants_,
      sub.fullTrackName.trackName
  );
  if (authResult.hasError()) {
    co_return folly::makeUnexpected(SubscribeError{
        sub.requestID,
        requestErrorFor(authResult.error()),
        auth::toString(authResult.error())
    });
  }
  UpdateAuthorization target{
      verifier_,
      grants_,
      sub.fullTrackName.trackNamespace,
      sub.fullTrackName.trackName,
      auth::Action::Subscribe
  };
  const auto requestID = sub.requestID;
  std::weak_ptr<TrackConsumer> weakConsumer = consumer;
  auto* exec = exec_;
  auto result = co_await downstream_->subscribe(std::move(sub), std::move(consumer));
  const auto& revalidation = authResult.value().revalidation;
  if (result.hasValue() && revalidation &&
      revalidation->deadline <= std::chrono::system_clock::now()) {
    // The token expired while the subscription was being set up, so it never starts.
    result.value()->unsubscribe();
    co_return folly::makeUnexpected(SubscribeError{
        requestID,
        RequestErrorCode::EXPIRED_AUTH_TOKEN,
        "authorization token expired during setup"
    });
  }
  if (result.hasValue()) {
    auto handle =
        std::make_shared<AuthSubscriptionHandle>(std::move(result.value()), std::move(target));
    handle->advertiseExpiry(revalidation);
    handle->expireAt(
        exec,
        "subscription",
        authResult.value().revalidation,
        [weakConsumer, requestID](SubscriptionHandle& inner) {
          // Only this subscription ends; the session and its other actions are untouched.
          auto consumer = weakConsumer.lock();
          inner.unsubscribe();
          if (consumer) {
            (void)consumer->publishDone(PublishDone{
                requestID,
                PublishDoneStatusCode::EXPIRED,
                0,
                "authorization token expired"
            });
          }
        }
    );
    result.value() = std::move(handle);
  }
  co_return result;
}

folly::coro::Task<Publisher::FetchResult>
AuthPublisherFilter::fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) {
  auto authResult = auth::authorize(
      *verifier_,
      auth::Action::Fetch,
      fetch.params,
      fetch.fullTrackName.trackNamespace,
      *grants_,
      fetch.fullTrackName.trackName
  );
  if (authResult.hasError()) {
    co_return folly::makeUnexpected(FetchError{
        fetch.requestID,
        requestErrorFor(authResult.error()),
        auth::toString(authResult.error())
    });
  }
  UpdateAuthorization target{
      verifier_,
      grants_,
      fetch.fullTrackName.trackNamespace,
      fetch.fullTrackName.trackName,
      auth::Action::Fetch
  };
  const auto requestID = fetch.requestID;
  std::weak_ptr<FetchConsumer> weakConsumer = consumer;
  auto* exec = exec_;
  const auto draftVersion = draftVersion_;
  auto result = co_await downstream_->fetch(std::move(fetch), std::move(consumer));
  const auto& revalidation = authResult.value().revalidation;
  if (result.hasValue() && revalidation &&
      revalidation->deadline <= std::chrono::system_clock::now()) {
    // As for a subscribe. The session resets any stream the fetch already wrote to.
    result.value()->fetchCancel();
    co_return folly::makeUnexpected(FetchError{
        requestID,
        FetchErrorCode::EXPIRED_AUTH_TOKEN,
        "authorization token expired during setup"
    });
  }
  if (result.hasValue()) {
    auto handle = std::make_shared<AuthFetchHandle>(std::move(result.value()), std::move(target));
    handle->advertiseExpiry(revalidation);
    handle->expireAt(
        exec,
        "fetch",
        authResult.value().revalidation,
        // Before draft 18 there is no reset code for an expired token.
        [weakConsumer,
         code = getDraftMajorVersion(draftVersion) >= 18
                    ? ResetStreamErrorCode::EXPIRED_AUTH_TOKEN
                    : ResetStreamErrorCode::CANCELLED](Publisher::FetchHandle& inner) {
          auto consumer = weakConsumer.lock();
          inner.fetchCancel();
          if (consumer) {
            consumer->reset(code);
          }
        }
    );
    result.value() = std::move(handle);
  }
  co_return result;
}

folly::coro::Task<Publisher::SubscribeNamespaceResult> AuthPublisherFilter::subscribeNamespace(
    SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> handle
) {
  // Peer relays authenticate via their relay token, validated downstream;
  // only non-peer subscribers go through grant-based auth here.
  bool isPeer = reciprocal_ && reciprocal_->authorizePeer(subNs.params).has_value();
  if (isPeer && depTracker_) {
    depTracker_->exemptPeerSession();
  }
  std::optional<auth::Revalidation> revalidation;
  if (!isPeer) {
    auto authResult = auth::authorize(
        *verifier_,
        auth::Action::SubscribeNamespace,
        subNs.params,
        subNs.trackNamespacePrefix,
        *grants_
    );
    if (authResult.hasError()) {
      co_return folly::makeUnexpected(SubscribeNamespaceError{
          subNs.requestID,
          requestErrorFor(authResult.error()),
          auth::toString(authResult.error())
      });
    }
    revalidation = authResult.value().revalidation;
  }
  UpdateAuthorization target{
      verifier_,
      grants_,
      subNs.trackNamespacePrefix,
      std::nullopt,
      auth::Action::SubscribeNamespace
  };
  std::unique_ptr<DependentRequestTracker::ParentRequest> parent;
  if (!isPeer && (subNs.options == SubscribeNamespaceOptions::PUBLISH ||
                  subNs.options == SubscribeNamespaceOptions::BOTH)) {
    parent = addParentRequest(depTracker_, ChildRequest::Type::Publish, subNs.trackNamespacePrefix);
  }
  auto subscriber = handle;
  auto* exec = exec_;
  auto result = co_await downstream_->subscribeNamespace(std::move(subNs), std::move(handle));
  if (result.hasValue() && !isPeer) {
    auto wrapped = std::make_shared<AuthSubscribeNamespaceHandle>(
        std::move(result.value()),
        std::move(target)
    );
    wrapped->setParentRequest(std::move(parent));
    wrapped->advertiseExpiry(revalidation);
    wrapped->expireAt(
        exec,
        "subscribe_namespace",
        revalidation,
        [subscriber = std::move(subscriber)](Publisher::SubscribeNamespaceHandle& inner) {
          inner.unsubscribeNamespace();
          if (subscriber) {
            subscriber->subscribeNamespaceDone(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN);
          }
        }
    );
    result.value() = std::move(wrapped);
  }
  co_return result;
}

folly::coro::Task<Publisher::SubscribeTracksResult> AuthPublisherFilter::subscribeTracks(
    SubscribeTracks subTracks,
    std::shared_ptr<TracksPublishHandle> tracksPublishHandle
) {
  // C4M gives SUBSCRIBE_TRACKS its own action, distinct from SUBSCRIBE_NAMESPACE.
  // Peer relays use their separate relay-token policy.
  if (reciprocal_ && reciprocal_->authorizePeer(subTracks.params).has_value()) {
    if (depTracker_) {
      depTracker_->exemptPeerSession();
    }
    co_return co_await downstream_->subscribeTracks(
        std::move(subTracks),
        std::move(tracksPublishHandle)
    );
  }
  auto authResult = auth::authorize(
      *verifier_,
      auth::Action::SubscribeTracks,
      subTracks.params,
      subTracks.trackNamespacePrefix,
      *grants_
  );
  if (authResult.hasError()) {
    co_return folly::makeUnexpected(SubscribeTracksError{
        subTracks.requestID,
        requestErrorFor(authResult.error()),
        auth::toString(authResult.error())
    });
  }
  UpdateAuthorization target{
      verifier_,
      grants_,
      subTracks.trackNamespacePrefix,
      std::nullopt,
      auth::Action::SubscribeTracks
  };
  // Added before the call, since the relay can send PUBLISHes under it before replying.
  auto parent =
      addParentRequest(depTracker_, ChildRequest::Type::Publish, subTracks.trackNamespacePrefix);
  // Held here: neither the relay nor the session keeps it after SUBSCRIBE_TRACKS_OK.
  auto subscriber = tracksPublishHandle;
  auto* exec = exec_;
  auto result =
      co_await downstream_->subscribeTracks(std::move(subTracks), std::move(tracksPublishHandle));
  if (result.hasValue()) {
    auto wrapped =
        std::make_shared<AuthSubscribeTracksHandle>(std::move(result.value()), std::move(target));
    wrapped->setParentRequest(std::move(parent));
    wrapped->advertiseExpiry(authResult.value().revalidation);
    wrapped->expireAt(
        exec,
        "subscribe_tracks",
        authResult.value().revalidation,
        [subscriber = std::move(subscriber)](Publisher::SubscribeTracksHandle& inner) {
          inner.unsubscribeTracks();
          if (subscriber) {
            subscriber->subscribeTracksDone(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN);
          }
        }
    );
    result.value() = std::move(wrapped);
  }
  co_return result;
}

folly::coro::Task<Publisher::TrackStatusResult>
AuthPublisherFilter::trackStatus(const TrackStatus req) {
  auto authResult = auth::authorize(
      *verifier_,
      auth::Action::TrackStatus,
      req.params,
      req.fullTrackName.trackNamespace,
      *grants_,
      req.fullTrackName.trackName
  );
  if (authResult.hasError()) {
    return folly::coro::makeTask<Publisher::TrackStatusResult>(
        folly::makeUnexpected(TrackStatusError{
            req.requestID,
            requestErrorFor(authResult.error()),
            auth::toString(authResult.error())
        })
    );
  }
  return downstream_->trackStatus(req);
}

void AuthPublisherFilter::goaway(Goaway g) {
  downstream_->goaway(std::move(g));
}

Subscriber::PublishResult
AuthSubscriberFilter::publish(PublishRequest pub, std::shared_ptr<SubscriptionHandle> handle) {
  auto authResult = auth::authorize(
      *verifier_,
      auth::Action::Publish,
      pub.params,
      pub.fullTrackName.trackNamespace,
      *grants_,
      pub.fullTrackName.trackName
  );
  if (authResult.hasError()) {
    return folly::makeUnexpected(PublishError{
        pub.requestID,
        requestErrorFor(authResult.error()),
        auth::toString(authResult.error())
    });
  }
  if (!authResult.value().revalidation) {
    return downstream_->publish(std::move(pub), std::move(handle));
  }
  auto wrapped = std::make_shared<AuthSubscriptionHandle>(std::move(handle), std::nullopt);
  std::weak_ptr<AuthSubscriptionHandle> weakWrapped = wrapped;
  auto result = downstream_->publish(std::move(pub), std::move(wrapped));
  if (result.hasValue()) {
    result.value().reply = expireAfterPublishOk(
        std::move(result.value().reply),
        exec_,
        std::move(weakWrapped),
        result.value().consumer,
        *authResult.value().revalidation
    );
  }
  return result;
}

folly::coro::Task<Subscriber::PublishNamespaceResult> AuthSubscriberFilter::publishNamespace(
    PublishNamespace pubNs,
    std::shared_ptr<PublishNamespaceCallback> callback
) {
  auto authResult = auth::authorize(
      *verifier_,
      auth::Action::PublishNamespace,
      pubNs.params,
      pubNs.trackNamespace,
      *grants_
  );
  if (authResult.hasError()) {
    co_return folly::makeUnexpected(PublishNamespaceError{
        pubNs.requestID,
        requestErrorFor(authResult.error()),
        auth::toString(authResult.error())
    });
  }
  UpdateAuthorization target{
      verifier_,
      grants_,
      pubNs.trackNamespace,
      std::nullopt,
      auth::Action::PublishNamespace
  };
  std::weak_ptr<PublishNamespaceCallback> weakCallback = callback;
  // Added before the call, since the relay can send SUBSCRIBEs under it before replying.
  auto parent = addParentRequest(depTracker_, ChildRequest::Type::Subscribe, pubNs.trackNamespace);
  auto* exec = exec_;
  auto result = co_await downstream_->publishNamespace(std::move(pubNs), std::move(callback));
  if (result.hasValue()) {
    auto wrapped =
        std::make_shared<AuthPublishNamespaceHandle>(std::move(result.value()), std::move(target));
    wrapped->setParentRequest(std::move(parent));
    wrapped->advertiseExpiry(authResult.value().revalidation);
    wrapped->expireAt(
        exec,
        "publish_namespace",
        authResult.value().revalidation,
        [weakCallback](Subscriber::PublishNamespaceHandle& inner) {
          // Drop the route first: publishNamespaceCancel makes the session erase its entry for
          // this namespace, which destroys the handle and would leave the relay's route behind.
          // Then tell the publisher its namespace was withdrawn.
          auto callback = weakCallback.lock();
          inner.publishNamespaceDone();
          if (callback) {
            callback->publishNamespaceCancel(ResetStreamErrorCode::EXPIRED_AUTH_TOKEN);
          }
        }
    );
    result.value() = std::move(wrapped);
  }
  co_return result;
}

void AuthSubscriberFilter::goaway(Goaway g) {
  downstream_->goaway(std::move(g));
}

} // namespace openmoq::moqx
