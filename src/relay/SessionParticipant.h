/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "relay/DependentRequestTracker.h"
#include "relay/Participant.h"

#include <moxygen/MoQSession.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>

#include <memory>
#include <optional>

namespace openmoq::moqx {

class PeeringBackend;

namespace logging {
class AccessLogSessionContext;
}

// The relay's publish and subscribe handler for one MoQ session. Attaches the session's Participant
// to each request.
class SessionParticipant : public moxygen::Publisher,
                           public moxygen::Subscriber,
                           public moxygen::SessionScoped {
public:
  // With an accessLogContext, the peer's requests are logged as rx.
  SessionParticipant(
      std::shared_ptr<moxygen::Publisher> publisher,
      std::shared_ptr<moxygen::Subscriber> subscriber,
      folly::Executor* relayExec,
      const PeeringBackend* peering = nullptr,
      std::shared_ptr<logging::AccessLogSessionContext> accessLogContext = nullptr,
      std::shared_ptr<DependentRequestTracker> depTracker = nullptr
  );

  // Must run on the session's executor, after SETUP. peering chooses the session's routing;
  // without one, the session gets plain routing.
  static ParticipantInfo
  snapshot(const moxygen::MoQSession& session, const PeeringBackend* peering = nullptr);
  // With a relayExec, calls from the relay hop to the session's executor. With an
  // accessLogContext, the relay's requests to the session are logged as tx. With depTracker,
  // the relay's SUBSCRIBEs and PUBLISHes go out only under an authorized parent request, unless
  // the session is an exempt relay peer.
  static Participant makeParticipant(
      const std::shared_ptr<moxygen::MoQSession>& session,
      folly::Executor* relayExec,
      const PeeringBackend* peering = nullptr,
      std::shared_ptr<logging::AccessLogSessionContext> accessLogContext = nullptr,
      std::shared_ptr<DependentRequestTracker> depTracker = nullptr
  );

  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus req) override;

  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  ) override;

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override;

  folly::coro::Task<SubscribeNamespaceResult> subscribeNamespace(
      moxygen::SubscribeNamespace subNs,
      std::shared_ptr<NamespacePublishHandle> handle
  ) override;

  folly::coro::Task<SubscribeTracksResult> subscribeTracks(
      moxygen::SubscribeTracks subTracks,
      std::shared_ptr<TracksPublishHandle> tracksPublishHandle = nullptr
  ) override;

  folly::coro::Task<PublishNamespaceResult> publishNamespace(
      moxygen::PublishNamespace pubNs,
      std::shared_ptr<PublishNamespaceCallback> callback
  ) override;

  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle
  ) override;

  void goaway(moxygen::Goaway goaway) override;

private:
  void attachToRequest();
  // The error for a new request while the session's service drains; nullopt otherwise.
  std::optional<moxygen::RequestError> drainRefusal(moxygen::RequestID requestID);

  std::shared_ptr<moxygen::Publisher> publisher_;
  std::shared_ptr<moxygen::Subscriber> subscriber_;
  folly::Executor* relayExec_;
  const PeeringBackend* peering_;
  std::shared_ptr<logging::AccessLogSessionContext> accessLogContext_;
  std::shared_ptr<DependentRequestTracker> depTracker_;
  // Built on the first request, after SETUP.
  std::optional<Participant> participant_;
  bool goawayForwarded_{false};
};

} // namespace openmoq::moqx
