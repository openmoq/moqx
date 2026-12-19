/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/SessionParticipant.h"

#include "MoqxRelaySession.h"
#include "logging/access/AccessLogFilters.h"
#include "peering/PeeringBackend.h"
#include "relay/ExecutorCheck.h"
#include "relay/PlainRouteCodec.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/SubscriberCrossExecFilter.h"

#include <folly/logging/xlog.h>
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>

#include <utility>

namespace openmoq::moqx {

namespace {

constexpr std::string_view kSessionClosed = "session closed";

// Must lock on the session's executor, so another thread never holds the last reference.
class WeakSession {
public:
  explicit WeakSession(const std::shared_ptr<moxygen::MoQSession>& session)
      : session_(session), exec_(session->getExecutor()) {}

  std::shared_ptr<moxygen::MoQSession> lock() const {
    XDCHECK(onExecutor(exec_)) << "session locked off its executor";
    return session_.lock();
  }

private:
  std::weak_ptr<moxygen::MoQSession> session_;
  folly::Executor* exec_;
};

// The relay passes a request's parameters on to the next publisher. That session treats an
// extension parameter that it did not negotiate as a PROTOCOL_VIOLATION.
void dropUnnegotiatedParams(
    moxygen::TrackRequestParameters& params,
    const moxygen::MoQSession& session
) {
  const auto major = moxygen::getDraftMajorVersion(session.getNegotiatedVersion());
  const auto& negotiated = session.getMessageParameterExtensions();
  std::vector<uint64_t> unknown;
  for (const auto& param : params) {
    if (!moxygen::Parameters::isKnownParamKey(param.key, major) &&
        !negotiated.contains(param.key)) {
      unknown.push_back(param.key);
    }
  }
  for (auto key : unknown) {
    params.eraseAllParamsOfType(key);
  }
}

// Runs the peering backend's release when the session's track request ends, whether by
// cancellation or by the session dropping the handle.
class WatchedTracksHandle : public moxygen::Publisher::SubscribeTracksHandle {
public:
  WatchedTracksHandle(
      std::shared_ptr<moxygen::Publisher::SubscribeTracksHandle> inner,
      folly::Function<void()> release
  )
      : SubscribeTracksHandle(inner->subscribeTracksOk()), inner_(std::move(inner)),
        release_(std::move(release)) {}
  ~WatchedTracksHandle() override { end(); }

  void unsubscribeTracks(moxygen::ResetStreamErrorCode code) override {
    inner_->unsubscribeTracks(code);
    end();
  }
  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    return inner_->requestUpdate(std::move(update));
  }

private:
  void end() {
    if (auto release = std::exchange(release_, nullptr)) {
      release();
    }
  }

  std::shared_ptr<moxygen::Publisher::SubscribeTracksHandle> inner_;
  folly::Function<void()> release_;
};

class WatchedNamespaceHandle : public moxygen::Publisher::SubscribeNamespaceHandle {
public:
  WatchedNamespaceHandle(
      std::shared_ptr<moxygen::Publisher::SubscribeNamespaceHandle> inner,
      folly::Function<void()> release
  )
      : SubscribeNamespaceHandle(inner->subscribeNamespaceOk()), inner_(std::move(inner)),
        release_(std::move(release)) {}
  ~WatchedNamespaceHandle() override { end(); }

  void unsubscribeNamespace(moxygen::ResetStreamErrorCode code) override {
    inner_->unsubscribeNamespace(code);
    end();
  }
  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    return inner_->requestUpdate(std::move(update));
  }

private:
  void end() {
    if (auto release = std::exchange(release_, nullptr)) {
      release();
    }
  }

  std::shared_ptr<moxygen::Publisher::SubscribeNamespaceHandle> inner_;
  folly::Function<void()> release_;
};

// Tells the peering backend about a track request once the relay accepts it. A free function,
// because the request can outlive the SessionParticipant that started it.
template <typename Watched, typename Result>
folly::coro::Task<Result> watchTracks(
    folly::coro::Task<Result> request,
    const PeeringBackend* peering,
    Participant participant,
    moxygen::TrackNamespace prefix,
    bool forward,
    std::shared_ptr<moxygen::Publisher::TracksPublishHandle> handle
) {
  auto result = co_await std::move(request);
  if (result.hasValue()) {
    if (auto release = peering->watchTracks(
            std::move(participant),
            std::move(prefix),
            forward,
            std::move(handle)
        )) {
      result = std::make_shared<Watched>(std::move(result.value()), std::move(release));
    }
  }
  co_return result;
}

// The task owns its WeakSession, so it does not need the proxy that started it.
template <typename Result, typename Error, typename Fn>
folly::coro::Task<Result> withSession(WeakSession weak, Error closed, Fn call) {
  auto session = weak.lock();
  if (!session) {
    co_return folly::makeUnexpected(std::move(closed));
  }
  co_return co_await call(*session);
}

// Calls into a session that the relay must not keep alive.
class WeakSessionPublisher : public moxygen::Publisher {
public:
  WeakSessionPublisher(WeakSession session, std::shared_ptr<DependentRequestTracker> depTracker)
      : session_(std::move(session)), depTracker_(std::move(depTracker)) {}

  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus req) override {
    moxygen::TrackStatusError closed{
        moxygen::MoQSession::failedLocalRequestID(),
        moxygen::TrackStatusErrorCode::INTERNAL_ERROR,
        std::string(kSessionClosed)
    };
    return withSession<TrackStatusResult>(
        session_,
        std::move(closed),
        [req = std::move(req)](moxygen::MoQSession& session) mutable {
          dropUnnegotiatedParams(req.params, session);
          return session.trackStatus(std::move(req));
        }
    );
  }

  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  ) override {
    moxygen::SubscribeError closed{
        moxygen::MoQSession::failedLocalRequestID(),
        moxygen::SubscribeErrorCode::INTERNAL_ERROR,
        std::string(kSessionClosed)
    };
    auto ftn = sub.fullTrackName;
    std::weak_ptr<moxygen::TrackConsumer> weakConsumer = consumer;
    auto send = withSession<SubscribeResult>(
        session_,
        std::move(closed),
        [sub = std::move(sub),
         consumer = std::move(consumer)](moxygen::MoQSession& session) mutable {
          dropUnnegotiatedParams(sub.params, session);
          return session.subscribe(std::move(sub), std::move(consumer));
        }
    );
    if (!depTracker_) {
      return send;
    }
    return depTracker_->sendSubscribe(ftn, std::move(weakConsumer), std::move(send));
  }

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    moxygen::FetchError closed{
        moxygen::MoQSession::failedLocalRequestID(),
        moxygen::FetchErrorCode::INTERNAL_ERROR,
        std::string(kSessionClosed)
    };
    return withSession<FetchResult>(
        session_,
        std::move(closed),
        [fetch = std::move(fetch),
         consumer = std::move(consumer)](moxygen::MoQSession& session) mutable {
          dropUnnegotiatedParams(fetch.params, session);
          return session.fetch(std::move(fetch), std::move(consumer));
        }
    );
  }

  folly::coro::Task<SubscribeNamespaceResult> subscribeNamespace(
      moxygen::SubscribeNamespace subNs,
      std::shared_ptr<NamespacePublishHandle> handle
  ) override {
    moxygen::SubscribeNamespaceError closed{
        moxygen::MoQSession::failedLocalRequestID(),
        moxygen::SubscribeNamespaceErrorCode::INTERNAL_ERROR,
        std::string(kSessionClosed)
    };
    return withSession<SubscribeNamespaceResult>(
        session_,
        std::move(closed),
        [subNs = std::move(subNs), handle = std::move(handle)](moxygen::MoQSession& session
        ) mutable { return session.subscribeNamespace(std::move(subNs), std::move(handle)); }
    );
  }

  folly::coro::Task<SubscribeTracksResult> subscribeTracks(
      moxygen::SubscribeTracks subTracks,
      std::shared_ptr<TracksPublishHandle> tracksPublishHandle
  ) override {
    moxygen::SubscribeTracksError closed{
        moxygen::MoQSession::failedLocalRequestID(),
        moxygen::SubscribeTracksErrorCode::INTERNAL_ERROR,
        std::string(kSessionClosed)
    };
    return withSession<SubscribeTracksResult>(
        session_,
        std::move(closed),
        [subTracks = std::move(subTracks),
         tracksPublishHandle =
             std::move(tracksPublishHandle)](moxygen::MoQSession& session) mutable {
          return session.subscribeTracks(std::move(subTracks), std::move(tracksPublishHandle));
        }
    );
  }

private:
  WeakSession session_;
  std::shared_ptr<DependentRequestTracker> depTracker_;
};

class WeakSessionSubscriber : public moxygen::Subscriber {
public:
  WeakSessionSubscriber(WeakSession session, std::shared_ptr<DependentRequestTracker> depTracker)
      : session_(std::move(session)), depTracker_(std::move(depTracker)) {}

  folly::coro::Task<PublishNamespaceResult> publishNamespace(
      moxygen::PublishNamespace pubNs,
      std::shared_ptr<PublishNamespaceCallback> callback
  ) override {
    moxygen::PublishNamespaceError closed{
        moxygen::MoQSession::failedLocalRequestID(),
        moxygen::PublishNamespaceErrorCode::INTERNAL_ERROR,
        std::string(kSessionClosed)
    };
    return withSession<PublishNamespaceResult>(
        session_,
        std::move(closed),
        [pubNs = std::move(pubNs), callback = std::move(callback)](moxygen::MoQSession& session
        ) mutable { return session.publishNamespace(std::move(pubNs), std::move(callback)); }
    );
  }

  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle
  ) override {
    auto session = session_.lock();
    if (!session) {
      return folly::makeUnexpected(moxygen::PublishError{
          moxygen::MoQSession::failedLocalRequestID(),
          moxygen::PublishErrorCode::INTERNAL_ERROR,
          std::string(kSessionClosed)
      });
    }
    if (!depTracker_) {
      return session->publish(std::move(pub), std::move(handle));
    }
    auto ftn = pub.fullTrackName;
    std::weak_ptr<moxygen::Publisher::SubscriptionHandle> weakHandle = handle;
    return depTracker_->sendPublish(ftn, std::move(weakHandle), [&] {
      return session->publish(std::move(pub), std::move(handle));
    });
  }

private:
  WeakSession session_;
  std::shared_ptr<DependentRequestTracker> depTracker_;
};

} // namespace

SessionParticipant::SessionParticipant(
    std::shared_ptr<moxygen::Publisher> publisher,
    std::shared_ptr<moxygen::Subscriber> subscriber,
    folly::Executor* relayExec,
    const PeeringBackend* peering,
    std::shared_ptr<logging::AccessLogSessionContext> accessLogContext,
    std::shared_ptr<DependentRequestTracker> depTracker
)
    : publisher_(
          logging::logPublisher(std::move(publisher), accessLogContext, logging::AccessLogDir::Rx)
      ),
      subscriber_(
          logging::logSubscriber(std::move(subscriber), accessLogContext, logging::AccessLogDir::Rx)
      ),
      relayExec_(relayExec), peering_(peering), accessLogContext_(std::move(accessLogContext)),
      depTracker_(std::move(depTracker)) {}

ParticipantInfo
SessionParticipant::snapshot(const moxygen::MoQSession& session, const PeeringBackend* peering) {
  ParticipantInfo info{
      .sessionId = session.sessionId(),
      .version = session.getNegotiatedVersion(),
      .executor = session.getExecutor(),
      .address = session.getPeerAddress().describe(),
      .authority = session.getAuthority(),
      .listener = std::string(MoqxRelaySession::listenerOf(session)),
      .routing =
          {
              .relayHops = moxygen::MoQClusterExtension::isNegotiated(session),
              .peerHopID = moxygen::MoQClusterExtension::peerHopID(session),
              .linkCost = moxygen::MoQClusterExtension::linkCost(session),
          },
  };
  info.routing = peering ? peering->routingFor(info) : plainRouting(info.routing);
  return info;
}

Participant SessionParticipant::makeParticipant(
    const std::shared_ptr<moxygen::MoQSession>& session,
    folly::Executor* relayExec,
    const PeeringBackend* peering,
    std::shared_ptr<logging::AccessLogSessionContext> accessLogContext,
    std::shared_ptr<DependentRequestTracker> depTracker
) {
  auto onExecutorPublisher = logging::logPublisher(
      std::make_shared<WeakSessionPublisher>(WeakSession(session), depTracker),
      accessLogContext,
      logging::AccessLogDir::Tx
  );
  auto onExecutorSubscriber = logging::logSubscriber(
      std::make_shared<WeakSessionSubscriber>(WeakSession(session), std::move(depTracker)),
      std::move(accessLogContext),
      logging::AccessLogDir::Tx
  );
  auto publisher = onExecutorPublisher;
  auto subscriber = onExecutorSubscriber;
  if (relayExec) {
    auto* exec = session->getExecutor();
    publisher = std::make_shared<PublisherCrossExecFilter>(exec, std::move(publisher));
    subscriber = std::make_shared<SubscriberCrossExecFilter>(exec, std::move(subscriber));
  }
  return Participant(
      std::make_shared<const ParticipantInfo>(snapshot(*session, peering)),
      std::move(publisher),
      std::move(subscriber),
      std::move(onExecutorPublisher),
      std::move(onExecutorSubscriber)
  );
}

void SessionParticipant::attachToRequest() {
  if (!participant_) {
    auto session = getSession();
    XCHECK(session) << "a session request outlived its session";
    XDCHECK(onExecutor(session->getExecutor())) << "session request off its executor";
    participant_ = makeParticipant(session, relayExec_, peering_, accessLogContext_, depTracker_);
  }
  attachParticipant(*participant_);
}

folly::coro::Task<moxygen::Publisher::TrackStatusResult>
SessionParticipant::trackStatus(moxygen::TrackStatus req) {
  attachToRequest();
  return publisher_->trackStatus(std::move(req));
}

folly::coro::Task<moxygen::Publisher::SubscribeResult> SessionParticipant::subscribe(
    moxygen::SubscribeRequest sub,
    std::shared_ptr<moxygen::TrackConsumer> consumer
) {
  attachToRequest();
  // A copy: a SUBSCRIBE parked on a rendezvous can outlive this adapter.
  auto participant = *participant_;
  if (peering_ && peering_->servesSessionTrack(sub.fullTrackName)) {
    co_return co_await peering_->subscribeSessionTrack(
        getSession(),
        std::move(participant),
        std::move(sub),
        std::move(consumer)
    );
  }
  auto result = co_await publisher_->subscribe(std::move(sub), std::move(consumer));
  if (result.hasValue()) {
    result =
        std::make_shared<ParticipantSubscriptionHandle>(std::move(result.value()), participant);
  }
  co_return result;
}

folly::coro::Task<moxygen::Publisher::FetchResult>
SessionParticipant::fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) {
  attachToRequest();
  return publisher_->fetch(std::move(fetch), std::move(consumer));
}

folly::coro::Task<moxygen::Publisher::SubscribeNamespaceResult>
SessionParticipant::subscribeNamespace(
    moxygen::SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> handle
) {
  attachToRequest();
  const bool wantsPublishes = subNs.options == moxygen::SubscribeNamespaceOptions::BOTH ||
                              subNs.options == moxygen::SubscribeNamespaceOptions::PUBLISH;
  if (!peering_ || !wantsPublishes) {
    return publisher_->subscribeNamespace(std::move(subNs), std::move(handle));
  }
  auto prefix = subNs.trackNamespacePrefix;
  const bool forward = subNs.forward;
  return watchTracks<WatchedNamespaceHandle>(
      publisher_->subscribeNamespace(std::move(subNs), std::move(handle)),
      peering_,
      *participant_,
      std::move(prefix),
      forward,
      nullptr
  );
}

folly::coro::Task<moxygen::Publisher::SubscribeTracksResult> SessionParticipant::subscribeTracks(
    moxygen::SubscribeTracks subTracks,
    std::shared_ptr<TracksPublishHandle> tracksPublishHandle
) {
  attachToRequest();
  if (!peering_) {
    return publisher_->subscribeTracks(std::move(subTracks), std::move(tracksPublishHandle));
  }
  auto prefix = subTracks.trackNamespacePrefix;
  const bool forward = subTracks.forward;
  return watchTracks<WatchedTracksHandle>(
      publisher_->subscribeTracks(std::move(subTracks), tracksPublishHandle),
      peering_,
      *participant_,
      std::move(prefix),
      forward,
      std::move(tracksPublishHandle)
  );
}

folly::coro::Task<moxygen::Subscriber::PublishNamespaceResult> SessionParticipant::publishNamespace(
    moxygen::PublishNamespace pubNs,
    std::shared_ptr<PublishNamespaceCallback> callback
) {
  attachToRequest();
  return subscriber_->publishNamespace(std::move(pubNs), std::move(callback));
}

moxygen::Subscriber::PublishResult SessionParticipant::publish(
    moxygen::PublishRequest pub,
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle
) {
  attachToRequest();
  return subscriber_->publish(std::move(pub), std::move(handle));
}

void SessionParticipant::goaway(moxygen::Goaway goaway) {
  // The session calls this once as its publish handler and again as its subscribe handler.
  if (std::exchange(goawayForwarded_, true)) {
    return;
  }
  publisher_->goaway(goaway);
  subscriber_->goaway(std::move(goaway));
}

} // namespace openmoq::moqx
