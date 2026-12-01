/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "UpstreamProvider.h"
#include "config/Config.h"
#include "peering/PeeringBackend.h"
#include "relay/ExecBound.h"
#include "relay/Participant.h"
#include "relay/RouteCodec.h"

#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <memory>
#include <optional>
#include <vector>

namespace openmoq::moqx {

class MoqxRelay;

// Returns nullptr to use the system CAs. Throws if tls.ca_cert cannot be loaded.
std::shared_ptr<fizz::CertificateVerifier> makeUpstreamVerifier(const config::UpstreamTlsConfig& tls
);

// Relay peering over MoQT sessions: dials the service's configured upstream relays, and
// reciprocates a peer relay's SUBSCRIBE_NAMESPACE.
class MoqtRelayBackend : public PeeringBackend, public ReciprocalMoqtPeerHandler {
public:
  // Throws std::runtime_error naming the upstream by index (not URL) if its TLS settings cannot
  // be loaded.
  MoqtRelayBackend(
      std::shared_ptr<MoqxRelay> relay,
      const config::ServiceConfig& service,
      std::optional<uint64_t> hopID
  );
  ~MoqtRelayBackend() override;

  void start(folly::EventBase* workerEvb) override;
  void stop() override;
  void setAccessLog(std::shared_ptr<logging::AccessLog> log, std::string service) override {
    accessLog_ = std::move(log);
    accessLogService_ = std::move(service);
  }

  bool peersPending() const override { return connectedUpstreams_.size() < upstreams_.size(); }
  folly::coro::Task<void> waitForPeers(folly::Function<bool()> routed) override;
  bool holdsSessionHandles() const override;
  ReciprocalMoqtPeerHandler* reciprocalMoqtPeerHandler() override { return this; }
  ParticipantRouting routingFor(const ParticipantInfo& info) const override;

  folly::coro::Task<void> visitPeers(PeerVisitor& visitor) const override;
  folly::coro::Task<PeerAdminResult> executePeerAdminOp(PeerAdminOp op) override;

  std::optional<std::string> authorizePeer(const moxygen::TrackRequestParameters& params
  ) const override;
  folly::coro::Task<bool> onPeerConnected(Participant peer, std::string peerID) override;
  void onPeerDisconnected(moxygen::SessionId session) override;
  void onPeerClosed(moxygen::SessionId session) override;
  std::optional<std::string> peerIdOf(moxygen::SessionId session) const override;

  // Called by UpstreamProvider's onConnect hook after a new upstream session is
  // established. Issues the peer subNs handshake and saves the handle.
  folly::coro::Task<void> onUpstreamConnect(Participant upstream);

  // Called by UpstreamProvider's onDisconnect hook when an upstream session
  // closes. Releases that session's peering handles.
  void onUpstreamDisconnect(moxygen::SessionId upstream);

  // For tests that build their own provider. Call before the relay serves requests.
  void addUpstream(std::shared_ptr<UpstreamProvider> upstream) {
    upstreams_.push_back(std::move(upstream));
  }

private:
  void startUpstream(
      const config::UpstreamConfig& cfg,
      std::shared_ptr<fizz::CertificateVerifier> verifier,
      const std::shared_ptr<moxygen::MoQFollyExecutorImpl>& workerExec
  );

  // The relay points back at this backend, so the relay is destroyed first. stop() makes the
  // providers' filters drop their references to the relay.
  std::weak_ptr<MoqxRelay> relay_;
  folly::Executor* relayExec_;
  std::string relayID_;
  // MoQ Cluster's codec, set when this relay has a Hop ID.
  std::shared_ptr<const RouteCodec> clusterCodec_;
  std::vector<config::UpstreamConfig> configs_;
  // Parallel to configs_. A null element means "use the system CAs".
  std::vector<std::shared_ptr<fizz::CertificateVerifier>> verifiers_;
  std::optional<uint64_t> hopID_;
  uint64_t subscriptionBufferBytes_;
  std::shared_ptr<logging::AccessLog> accessLog_;
  std::string accessLogService_;
  folly::EventBase* workerEvb_{nullptr};
  // Filled by start(), before the servers accept requests.
  std::vector<std::shared_ptr<UpstreamProvider>> upstreams_;
  // Upstream sessions whose handshake has finished. On the relay executor.
  folly::F14FastSet<moxygen::SessionId, moxygen::SessionId::hash> connectedUpstreams_;
  bool stopped_{false};

  struct UpstreamHandles {
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscribeNamespaceHandle>> subNs;
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscribeTracksHandle>> tracks; // draft 18+
  };
  // Keeps each connected upstream session's peering subscriptions alive. On the relay executor.
  folly::F14FastMap<moxygen::SessionId, UpstreamHandles, moxygen::SessionId::hash> upstreamHandles_;

  struct PeerInfo {
    std::string relayID;
    std::string address;
    std::string authority;
    std::string listener;
    // The reciprocal subscriptions, until the peer's SUBSCRIBE_NAMESPACE ends.
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscribeNamespaceHandle>> subNs;
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscribeTracksHandle>> tracks; // draft 18+
    bool open{false}; // while the peer's SUBSCRIBE_NAMESPACE is open
  };
  // Each peer relay session, from onPeerConnected() until it closes. On the relay executor.
  folly::F14FastMap<moxygen::SessionId, PeerInfo, moxygen::SessionId::hash> peers_;
};

} // namespace openmoq::moqx
