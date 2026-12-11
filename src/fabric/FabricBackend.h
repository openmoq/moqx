/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/FabricConfig.h"
#include "fabric/FabricAnnouncer.h"
#include "fabric/FabricParticipant.h"
#include "fabric/FabricStatus.h"
#include "peering/PeeringBackend.h"

#include <folly/Function.h>
#include <folly/Synchronized.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <moq/fabric/peer_manager.h>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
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

// The process's moq-fabric node. Each service relay gets one
// FabricParticipant. Peer announcements, subscribes, and objects are
// delivered to those participants. moq-fabric does not open a MoQT session,
// so this is not a MoqtRelayBackend.
class FabricCore : public FabricAnnouncer,
                   public moq::fabric::Delegate,
                   public std::enable_shared_from_this<FabricCore> {
public:
  // Without moq-fabric: nothing is sent, and peer events come only from the caller.
  FabricCore();
  // Starts moq-fabric: binds the listen port and dials the configured peers.
  // Throws when the node cannot start.
  explicit FabricCore(const config::FabricConfig& config);
  ~FabricCore() override;

  // Finishes queued library calls and stops moq-fabric. Later calls are dropped. Idempotent.
  void shutdown();

  FabricCore(const FabricCore&) = delete;
  FabricCore& operator=(const FabricCore&) = delete;

  // The core and its participants run on worker. Set it before arm(). The first
  // one set is kept. These lifecycle calls queue their work there.
  void setWorker(std::shared_ptr<folly::Executor> worker);
  void addRelay(const std::shared_ptr<MoqxRelay>& relay);
  // Accepts peer callbacks. Relays must already be added.
  void arm();
  void detach(MoqxRelay& relay);
  // Drops every relay and clears the moq-fabric delegate. Idempotent.
  void disarm();

  std::optional<fabric::FabricStatus> status() const;
  PeerAdminResult execute(PeerAdminOp op);
  std::vector<PeerLink> links() const;

  void announceNamespace(const moxygen::TrackNamespace& ns, uint8_t encoding) override;
  void withdrawNamespace(const moxygen::TrackNamespace& ns) override;
  void announceTrack(const moxygen::FullTrackName& ftn, uint8_t encoding) override;
  void withdrawTrack(const moxygen::FullTrackName& ftn) override;
  void sendObject(const moxygen::FullTrackName& ftn, FabricObject object) override;
  void endSubgroup(const moxygen::FullTrackName& ftn, uint64_t group, uint64_t subgroup, bool reset)
      override;
  void subscribeTrack(const moxygen::FullTrackName& ftn) override;
  void unsubscribeTrack(const moxygen::FullTrackName& ftn) override;
  moxygen::SessionId sessionId() const override { return sessionId_; }

  // Peer events with names already checked against the peering limits. Run on the
  // worker. encoding is the publisher draft: 16, 18, or 22.
  void onNamespace(std::vector<std::string> nameSpace, uint8_t encoding, bool withdrawn);
  void
  onTrack(std::vector<std::string> nameSpace, std::string track, uint8_t encoding, bool withdrawn);
  void onSubscribe(std::vector<std::string> nameSpace, std::string track, uint64_t trackHash);

  // moq::fabric::Delegate. These run on peering threads and queue the event on the worker.
  void OnPeerUp(std::uint64_t sessionId) override;
  void OnPeerDown(std::uint64_t sessionId) override;
  void OnPeerNamespace(
      const std::vector<std::vector<uint8_t>>& nameSpace,
      moq::fabric::Encoding encoding,
      bool withdrawn
  ) override;
  void
  OnPeerTrack(const moq::fabric::TrackName& name, moq::fabric::Encoding encoding, bool withdrawn)
      override;
  void OnPeerSubscribe(
      const moq::fabric::TrackName& name,
      std::uint64_t trackHash,
      const moq::fabric::SubscribeParams& params
  ) override;
  void OnPeerUnsubscribe(std::uint64_t trackHash, bool subscribersRemain) override;
  void OnPeerData(
      std::uint64_t sessionId,
      std::uint64_t trackHash,
      bool isNewStream,
      std::optional<std::uint64_t> streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  ) override;
  void OnPeerStreamClosed(
      std::uint64_t sessionId,
      std::uint64_t trackHash,
      std::uint64_t streamId,
      bool reset
  ) override;

private:
  using Call = folly::Function<void(moq::fabric::PeerManager&)>;
  // Every library call runs on callExec_, in order. Subscribe writes moq-fabric's
  // sequence file, so it and everything queued behind it stay off relay threads.
  // False when moq-fabric is not running.
  bool post(Call call) const;
  // Runs call on callExec_ and waits for it. Not from callExec_ or a peering thread.
  bool runAndWait(Call call) const;
  // An object waits in the queue only up to the byte budget. A drop resets that
  // subgroup once; later objects wait for a new header.
  void postSend(
      uint64_t hash,
      uint8_t priority,
      moq::fabric::DataType type,
      uint64_t group,
      uint64_t subgroup,
      std::shared_ptr<const std::vector<uint8_t>> bytes
  );
  void postEndSubgroup(uint64_t hash, uint64_t group, uint64_t subgroup, bool reset);

  // Where a track's events run. Every track maps to the one worker today.
  folly::Executor* executorFor(uint64_t trackHash) const;
  // Where namespace, session, and lifecycle events run.
  folly::Executor* controlExecutor() const;
  // Queues fn on exec with the core held, so the task can outlive its caller.
  void onWorker(folly::Executor* exec, folly::Function<void(FabricCore&)> fn);
  void armOnWorker();
  void detachOnWorker(const MoqxRelay* relay);
  void resetPeerState();
  void handlePeerUp(std::uint64_t sessionId);
  void handlePeerDown(std::uint64_t sessionId);
  void handlePeerUnsubscribe(std::uint64_t trackHash);
  void handlePeerData(
      std::uint64_t sessionId,
      std::uint64_t trackHash,
      bool isNewStream,
      std::optional<std::uint64_t> streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  );
  void handlePeerStreamClosed(
      std::uint64_t sessionId,
      std::uint64_t trackHash,
      std::uint64_t streamId,
      bool reset
  );

  // Runs fn for every participant. The participants share the core's worker.
  void dispatch(folly::FunctionRef<void(FabricParticipant&)> fn);
  struct PeerReplay {
    std::vector<moxygen::TrackNamespace> namespaces;
    std::vector<moxygen::FullTrackName> tracks;
    std::vector<moxygen::FullTrackName> subscriptions;
  };
  // Applies the snapshot to a participant before it sees any live event.
  void replayPeerState(const std::shared_ptr<FabricParticipant>& participant, PeerReplay replay);
  std::shared_ptr<FabricParticipant> makeParticipant(const std::shared_ptr<MoqxRelay>& relay);
  // One onNamespace/onTrack per source still announced.
  PeerReplay peerReplay() const;
  // The longest matching namespace is used when the track has none.
  // encoding is the publisher draft: 16, 18, or 22. moqt-23 is not supported yet.
  std::optional<uint8_t> encodingFor(
      const moxygen::FullTrackName& ftn,
      const std::map<moxygen::FullTrackName, uint8_t>& tracks,
      const std::map<moxygen::TrackNamespace, uint8_t>& namespaces
  ) const;
  // One draft is returned. Several remaining drafts cannot be
  // chosen: peer data does not carry the source.
  std::optional<uint8_t> encodingForPeer(const moxygen::FullTrackName& ftn) const;

  config::FabricConfig config_;
  struct StreamKey {
    uint64_t hash{0};
    uint64_t group{0};
    uint64_t subgroup{0};
    bool operator<(const StreamKey& other) const {
      return std::tie(hash, group, subgroup) < std::tie(other.hash, other.group, other.subgroup);
    }
  };
  struct CallQueue {
    bool stopped{false};
    size_t queuedBytes{0};
    std::set<StreamKey> resetSubgroups;
  };
  mutable folly::Synchronized<CallQueue> calls_;
  std::unique_ptr<folly::CPUThreadPoolExecutor> callExec_;
  // Outside the constructor and shutdown(), used only on callExec_.
  std::unique_ptr<moq::fabric::PeerManager> manager_;
  moxygen::SessionId sessionId_{makeSessionId()};
  std::shared_ptr<folly::Executor> worker_;
  // Set by shutdown(), on the thread that drives the lifecycle calls.
  bool workerGone_{false};
  // Relays added before arm(). Their participants are made once the worker is known.
  std::vector<std::weak_ptr<MoqxRelay>> pendingRelays_;
  std::vector<std::shared_ptr<FabricParticipant>> participants_;
  std::map<uint64_t, moxygen::FullTrackName> peerSubs_;
  // One fabric subscribe for a track, shared by every service that pulls it.
  // holders is the number of services that still want objects.
  struct TrackPull {
    moxygen::FullTrackName ftn;
    uint32_t holders{0};
  };
  std::map<uint64_t, TrackPull> pulls_;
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
  std::map<StreamKey, std::unique_ptr<FabricSubgroupWriter>> writers_;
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
    std::unique_ptr<FabricStreamReader> parser;
    moxygen::FullTrackName ftn;
  };
  std::map<ReaderKey, IngressReader> readers_;
  // Parses data on an open stream and passes its events to the participants.
  void ingestStream(
      std::map<ReaderKey, IngressReader>::iterator reader,
      uint64_t sessionId,
      uint64_t streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  );
  bool armed_{false};
  // Session ids that have reached connected. Empty means the next subgroup
  // object has to open a new stream: the previous one died with the session.
  std::unordered_set<uint64_t> peerSessions_;
  bool restartStreams_{false};
};

// The PeeringBackend installed for each service when the process selected moq-fabric.
// The services share one FabricCore.
class FabricBackend : public PeeringBackend {
public:
  FabricBackend(std::shared_ptr<MoqxRelay> relay, std::shared_ptr<FabricCore> core);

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
  std::shared_ptr<FabricCore> core_;
};

} // namespace openmoq::moqx
