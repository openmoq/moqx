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
#include <moxygen/MoQVersions.h>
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
        [sub = std::move(sub), consumer = std::move(consumer)](moxygen::MoQSession& session
        ) mutable { return session.subscribe(std::move(sub), std::move(consumer)); }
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
        [fetch = std::move(fetch), consumer = std::move(consumer)](moxygen::MoQSession& session
        ) mutable { return session.fetch(std::move(fetch), std::move(consumer)); }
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

std::optional<moxygen::RequestError> SessionParticipant::drainRefusal(moxygen::RequestID requestID
) {
  auto session = getSession();
  if (!session || !MoqxRelaySession::refusesNewRequests(*session)) {
    return std::nullopt;
  }
  // Draft 16 has no GOING_AWAY request error.
  const bool hasGoingAway = moxygen::getDraftMajorVersion(session->getNegotiatedVersion()) >= 18;
  return moxygen::RequestError{
      requestID,
      hasGoingAway ? moxygen::RequestErrorCode::GOING_AWAY
                   : moxygen::RequestErrorCode::INTERNAL_ERROR,
      "Service is draining"
  };
}

folly::coro::Task<moxygen::Publisher::TrackStatusResult>
SessionParticipant::trackStatus(moxygen::TrackStatus req) {
  if (auto refusal = drainRefusal(req.requestID)) {
    return folly::coro::makeTask<TrackStatusResult>(folly::makeUnexpected(std::move(*refusal)));
  }
  attachToRequest();
  return publisher_->trackStatus(std::move(req));
}

folly::coro::Task<moxygen::Publisher::SubscribeResult> SessionParticipant::subscribe(
    moxygen::SubscribeRequest sub,
    std::shared_ptr<moxygen::TrackConsumer> consumer
) {
  if (auto refusal = drainRefusal(sub.requestID)) {
    co_return folly::makeUnexpected(std::move(*refusal));
  }
  attachToRequest();
  // A copy: a SUBSCRIBE parked on a rendezvous can outlive this adapter.
  auto participant = *participant_;
  auto result = co_await publisher_->subscribe(std::move(sub), std::move(consumer));
  if (result.hasValue()) {
    result =
        std::make_shared<ParticipantSubscriptionHandle>(std::move(result.value()), participant);
  }
  co_return result;
}

folly::coro::Task<moxygen::Publisher::FetchResult>
SessionParticipant::fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) {
  if (auto refusal = drainRefusal(fetch.requestID)) {
    return folly::coro::makeTask<FetchResult>(folly::makeUnexpected(std::move(*refusal)));
  }
  attachToRequest();
  return publisher_->fetch(std::move(fetch), std::move(consumer));
}

folly::coro::Task<moxygen::Publisher::SubscribeNamespaceResult>
SessionParticipant::subscribeNamespace(
    moxygen::SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> handle
) {
  if (auto refusal = drainRefusal(subNs.requestID)) {
    return folly::coro::makeTask<SubscribeNamespaceResult>(folly::makeUnexpected(std::move(*refusal)
    ));
  }
  attachToRequest();
  return publisher_->subscribeNamespace(std::move(subNs), std::move(handle));
}

folly::coro::Task<moxygen::Publisher::SubscribeTracksResult> SessionParticipant::subscribeTracks(
    moxygen::SubscribeTracks subTracks,
    std::shared_ptr<TracksPublishHandle> tracksPublishHandle
) {
  if (auto refusal = drainRefusal(subTracks.requestID)) {
    return folly::coro::makeTask<SubscribeTracksResult>(folly::makeUnexpected(std::move(*refusal)));
  }
  attachToRequest();
  return publisher_->subscribeTracks(std::move(subTracks), std::move(tracksPublishHandle));
}

folly::coro::Task<moxygen::Subscriber::PublishNamespaceResult> SessionParticipant::publishNamespace(
    moxygen::PublishNamespace pubNs,
    std::shared_ptr<PublishNamespaceCallback> callback
) {
  if (auto refusal = drainRefusal(pubNs.requestID)) {
    return folly::coro::makeTask<PublishNamespaceResult>(folly::makeUnexpected(std::move(*refusal))
    );
  }
  attachToRequest();
  return subscriber_->publishNamespace(std::move(pubNs), std::move(callback));
}

moxygen::Subscriber::PublishResult SessionParticipant::publish(
    moxygen::PublishRequest pub,
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle
) {
  if (auto refusal = drainRefusal(pub.requestID)) {
    return folly::makeUnexpected(std::move(*refusal));
  }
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
