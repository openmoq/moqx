/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "peering/MoqPeeringParticipant.h"
#include "peering/MoqPeeringRuntime.h"
#include "peering/PeeringAnnouncer.h"
#include "peering/PeeringBackend.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace openmoq::moqx {

class MoqxRelay;

// host:port, with an IPv6 host in brackets. The form executePeerAdminOp parses.
std::string moqPeerToken(std::string_view host, uint16_t port);

// One moq-fabric runtime for the process. Each service relay gets one
// MoqPeeringParticipant. Peer announcements, subscribes, and objects are
// delivered to those participants. moq-fabric does not open a MoQT session,
// so this is not a MoqtRelayBackend.
class MoqPeeringCore : public PeeringAnnouncer,
                       public peering::PeeringEvents,
                       public std::enable_shared_from_this<MoqPeeringCore> {
public:
  explicit MoqPeeringCore(std::shared_ptr<peering::MoqPeeringRuntime> runtime);
  ~MoqPeeringCore() override;

  MoqPeeringCore(const MoqPeeringCore&) = delete;
  MoqPeeringCore& operator=(const MoqPeeringCore&) = delete;

  void addRelay(const std::shared_ptr<MoqxRelay>& relay);
  // Accepts peer callbacks. Relays must already be added.
  void arm();
  void detach(MoqxRelay& relay);
  // Drops every relay and clears the runtime callback. Idempotent.
  void disarm();

  std::optional<peering::PeeringStatus> status() const;
  PeerAdminResult execute(PeerAdminOp op);
  std::vector<PeerLink> links() const;

  void announceNamespace(const moxygen::TrackNamespace& ns, uint8_t encoding) override;
  void withdrawNamespace(const moxygen::TrackNamespace& ns) override;
  void announceTrack(const moxygen::FullTrackName& ftn, uint8_t encoding) override;
  void withdrawTrack(const moxygen::FullTrackName& ftn) override;
  void sendObject(const moxygen::FullTrackName& ftn, PeeringObject object) override;
  void endSubgroup(const moxygen::FullTrackName& ftn, uint64_t group, uint64_t subgroup, bool reset)
      override;
  void subscribeTrack(const moxygen::FullTrackName& ftn) override;
  void unsubscribeTrack(const moxygen::FullTrackName& ftn) override;
  moxygen::SessionId sessionId() const override { return sessionId_; }

  void onNamespace(std::vector<std::string> nameSpace, uint8_t encoding, bool withdrawn) override;
  void
  onTrack(std::vector<std::string> nameSpace, std::string track, uint8_t encoding, bool withdrawn)
      override;
  void onSubscribe(
      std::vector<std::string> nameSpace,
      std::string track,
      uint64_t trackHash,
      uint8_t priority,
      uint8_t forward
  ) override;
  void onUnsubscribe(uint64_t trackHash, bool subscribersRemain) override;
  void onData(
      uint64_t sessionId,
      uint64_t trackHash,
      bool isNewStream,
      std::optional<uint64_t> streamId,
      std::vector<uint8_t> bytes
  ) override;
  void
  onStreamClosed(uint64_t sessionId, uint64_t trackHash, uint64_t streamId, bool reset) override;
  void onPeerUp(uint64_t sessionId) override;
  void onPeerDown(uint64_t sessionId) override;

private:
  // delivery posts object writes to the publisher executor. Control stays on relayExec_.
  void dispatch(std::function<void(MoqPeeringParticipant&)> fn, bool delivery = false);
  struct PeerReplay {
    std::vector<moxygen::TrackNamespace> namespaces;
    std::vector<moxygen::FullTrackName> tracks;
    std::vector<moxygen::FullTrackName> subscriptions;
  };
  // Queues the snapshot on relay ahead of any later live event for participant.
  void replayPeerState(
      const std::shared_ptr<MoqxRelay>& relay,
      const std::shared_ptr<MoqPeeringParticipant>& participant,
      PeerReplay replay
  );
  // Caller holds mu_. One onNamespace/onTrack per source still announced.
  PeerReplay peerReplay() const;
  // Caller holds mu_. The longest matching namespace is used when the track has none.
  // encoding is the publisher draft: 16, 18, or 22. moqt-23 is not supported yet.
  std::optional<uint8_t> encodingFor(
      const moxygen::FullTrackName& ftn,
      const std::map<moxygen::FullTrackName, uint8_t>& tracks,
      const std::map<moxygen::TrackNamespace, uint8_t>& namespaces
  ) const;
  // Caller holds mu_. One draft is returned. Several remaining drafts cannot be
  // chosen: peer data does not carry the source.
  std::optional<uint8_t> encodingForPeer(const moxygen::FullTrackName& ftn) const;

  std::weak_ptr<peering::MoqPeeringRuntime> runtime_;
  moxygen::SessionId sessionId_{makeSessionId()};
  std::mutex mu_;
  std::vector<std::shared_ptr<MoqPeeringParticipant>> participants_;
  std::map<uint64_t, moxygen::FullTrackName> peerSubs_;
  // One fabric subscribe for a track, shared by every service that pulls it.
  // holders is the number of services that still want objects.
  struct TrackPull {
    moxygen::FullTrackName ftn;
    uint32_t holders{0};
    // Identifies this acquire. A reset for an older acquire must not close the next one.
    uint64_t generation{0};
  };
  std::map<uint64_t, TrackPull> pulls_;
  uint64_t nextPullGeneration_{0};
  // First encoding for a local publish. SendData uses it. A later announce does not replace it.
  std::map<moxygen::FullTrackName, uint8_t> localTracks_;
  // Local publications that have announced this track and not yet withdrawn it.
  // One service ending must not withdraw the track while another still publishes it.
  std::map<moxygen::FullTrackName, uint32_t> localTrackPublications_;
  std::map<moxygen::TrackNamespace, uint8_t> localNamespaces_;
  std::map<moxygen::TrackNamespace, uint32_t> localNamespacePublications_;
  // Drafts of peer sources that are still announced. A withdraw drops only that
  // source's draft. The name stays while another source remains.
  struct EncodingHold {
    std::map<uint8_t, uint32_t> counts;
  };
  std::map<moxygen::FullTrackName, EncodingHold> peerTrackEncodings_;
  std::map<moxygen::TrackNamespace, EncodingHold> peerNamespaceEncodings_;
  // Namespaces peers have announced and not withdrawn, in announce order.
  std::vector<moxygen::TrackNamespace> activePeerNamespaces_;
  struct StreamKey {
    uint64_t hash{0};
    uint64_t group{0};
    uint64_t subgroup{0};
    bool operator<(const StreamKey& other) const {
      return std::tie(hash, group, subgroup) < std::tie(other.hash, other.group, other.subgroup);
    }
  };
  std::map<StreamKey, std::unique_ptr<PeeringSubgroupWriter>> writers_;
  // A QUIC stream id is unique only on the ingress session that carries it.
  struct ReaderKey {
    uint64_t sessionId{0};
    uint64_t hash{0};
    uint64_t streamId{0};
    bool operator<(const ReaderKey& other) const {
      return std::tie(sessionId, hash, streamId) <
             std::tie(other.sessionId, other.hash, other.streamId);
    }
  };
  struct IngressReader {
    std::unique_ptr<PeeringStreamReader> parser;
    uint64_t pullGeneration{0};
    moxygen::FullTrackName ftn;
  };
  std::map<ReaderKey, IngressReader> readers_;
  bool armed_{false};
  // Session ids that have reached connected. Empty means the next subgroup
  // object has to open a new stream: the previous one died with the session.
  std::unordered_set<uint64_t> peerSessions_;
  bool restartStreams_{false};
};

// The PeeringBackend installed for each service when the process selected moq-fabric.
// The services share one MoqPeeringCore.
class MoqPeeringBackend : public PeeringBackend {
public:
  MoqPeeringBackend(std::shared_ptr<MoqxRelay> relay, std::shared_ptr<MoqPeeringCore> core);

  void start(folly::EventBase* evb) override;
  void stop() override;

  // Peer announcements are injected when they arrive. A subscribe does not wait
  // for the QUIC handshake, so this stays false.
  bool peersPending() const override { return false; }
  folly::coro::Task<void> waitForPeers(folly::Function<bool()> routed) override;
  bool holdsSessionHandles() const override { return false; }
  ParticipantRouting routingFor(const ParticipantInfo& info) const override;

  folly::coro::Task<void> visitPeers(PeerVisitor& visitor) const override;
  folly::coro::Task<PeerAdminResult> executePeerAdminOp(PeerAdminOp op) override;

private:
  std::weak_ptr<MoqxRelay> relay_;
  std::shared_ptr<MoqPeeringCore> core_;
};

} // namespace openmoq::moqx
