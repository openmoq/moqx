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
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/coro/Promise.h>
#include <folly/coro/Task.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/hash/Hash.h>
#include <moq/fabric/peer_manager.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace openmoq::moqx {

class MoqxRelay;

// host:port, with an IPv6 host in brackets. The form executePeerAdminOp parses.
std::string moqPeerToken(std::string_view host, uint16_t port);

// Every service announces, subscribes, and sends in this scope.
inline constexpr moq::fabric::ScopeId kFabricScope{0};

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
  // moq-fabric starts on the first arm().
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
  // Accepts peer callbacks. Relays must already be added. The first call starts moq-fabric:
  // it binds the listen port and dials the configured peers, and throws when the node cannot
  // start.
  void arm();
  void detach(MoqxRelay& relay);
  // Drops every relay and clears the moq-fabric delegate. Idempotent.
  void disarm();

  // nullopt when moq-fabric is not running.
  folly::coro::Task<std::optional<fabric::FabricStatus>> status() const;
  folly::coro::Task<PeerAdminResult> execute(PeerAdminOp op);
  folly::coro::Task<std::vector<PeerLink>> links() const;
  // Queues call behind the library calls. False when moq-fabric is not running.
  bool postForTesting(folly::Function<void()> call) const {
    return post([call = std::move(call)](moq::fabric::PeerManager&) mutable { call(); });
  }

  void announceNamespace(const moxygen::TrackNamespace& ns) override;
  void withdrawNamespace(const moxygen::TrackNamespace& ns) override;
  void announceTrack(const moxygen::FullTrackName& ftn) override;
  void withdrawTrack(const moxygen::FullTrackName& ftn) override;
  void sendObject(const moxygen::FullTrackName& ftn, FabricObject object) override;
  void endSubgroup(const moxygen::FullTrackName& ftn, uint64_t group, uint64_t subgroup, bool reset)
      override;
  void resetSubgroups(const moxygen::FullTrackName& ftn) override;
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
  // Events from a scope other than kFabricScope are dropped.
  void OnPeerUp(std::uint64_t sessionId) override;
  void OnPeerDown(std::uint64_t sessionId) override;
  void OnPeerNamespace(
      moq::fabric::ScopeId scope,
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
  void
  OnPeerUnsubscribe(moq::fabric::ScopeId scope, std::uint64_t trackHash, bool subscribersRemain)
      override;
  void OnPeerData(
      std::uint64_t sessionId,
      moq::fabric::ScopeId scope,
      std::uint64_t trackHash,
      bool isNewStream,
      std::optional<std::uint64_t> streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  ) override;
  void OnPeerStreamClosed(
      std::uint64_t sessionId,
      moq::fabric::ScopeId scope,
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
  // Runs call on callExec_. The awaiter resumes on its own executor, so no thread
  // blocks behind queued calls. call must own what it uses: a cancelled awaiter
  // can be gone before it runs. nullopt when moq-fabric is not running or the
  // wait was cancelled.
  template <typename T>
  folly::coro::Task<std::optional<T>> runAsync(folly::Function<T(moq::fabric::PeerManager&)> call
  ) const {
    auto [promise, future] = folly::coro::makePromiseContract<T>();
    if (!post([call = std::move(call),
               promise = std::move(promise)](moq::fabric::PeerManager& manager) mutable {
          promise.setValue(call(manager));
        })) {
      co_return std::nullopt;
    }
    auto result = co_await folly::coro::co_awaitTry(std::move(future));
    if (result.hasException()) {
      co_return std::nullopt;
    }
    co_return std::move(*result);
  }
  // An object waits in the queue only up to the byte budget. Dropping a continuation
  // resets its stream. False when the object was dropped.
  bool postSend(
      uint64_t hash,
      uint8_t priority,
      moq::fabric::DataType type,
      uint64_t group,
      uint64_t subgroup,
      std::shared_ptr<const std::vector<uint8_t>> bytes
  );
  void postEndSubgroup(uint64_t hash, uint64_t group, uint64_t subgroup, bool reset);
  // Resets and drops every writer of the track, so its next object starts a new stream.
  void resetWriters(uint64_t hash);

  // Where a track's events run. Every track maps to the one worker today.
  folly::Executor* executorFor(uint64_t trackHash) const;
  // Where namespace, session, and lifecycle events run.
  folly::Executor* controlExecutor() const;
  // Queues fn on exec with the core held, so the task can outlive its caller.
  void onWorker(folly::Executor* exec, folly::Function<void(FabricCore&)> fn);
  void startManager();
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
  // The track's announced draft, or that of the longest announced namespace covering it.
  std::optional<uint8_t> encodingForPeer(const moxygen::FullTrackName& ftn) const;

  config::FabricConfig config_;
  struct StreamKey {
    uint64_t hash{0};
    uint64_t group{0};
    uint64_t subgroup{0};
    bool operator==(const StreamKey&) const = default;
    struct Hash {
      size_t operator()(const StreamKey& k) const {
        return folly::hash::hash_combine(k.hash, k.group, k.subgroup);
      }
    };
  };
  struct CallQueue {
    bool stopped{false};
    size_t queuedBytes{0};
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
  folly::F14FastMap<uint64_t, moxygen::FullTrackName> peerSubs_;
  // One fabric subscribe for a track, shared by every service that pulls it.
  // holders is the number of services that still want objects.
  struct TrackPull {
    moxygen::FullTrackName ftn;
    uint32_t holders{0};
    // The draft that peer data is read in. Unset until looked up, and reset when a peer
    // announces or withdraws a name.
    std::optional<std::optional<uint64_t>> version;
  };
  folly::F14FastMap<uint64_t, TrackPull> pulls_;
  // moq-fabric hashes of tracks this node sends, while they are published or subscribed.
  folly::F14FastMap<moxygen::FullTrackName, uint64_t, moxygen::FullTrackName::hash> sendHashes_;
  std::optional<uint64_t> sendHash(const moxygen::FullTrackName& ftn);
  // Local publications that have announced this track and not yet withdrawn it.
  // One service ending must not withdraw the track while another still publishes it.
  folly::F14FastMap<moxygen::FullTrackName, uint32_t, moxygen::FullTrackName::hash>
      localTrackPublications_;
  folly::F14FastMap<moxygen::TrackNamespace, uint32_t, moxygen::TrackNamespace::hash>
      localNamespacePublications_;
  // Peer announces of a name still in force, and the draft the latest one carried.
  struct PeerSource {
    uint32_t count{0};
    uint8_t encoding{0};
  };
  folly::F14FastMap<moxygen::FullTrackName, PeerSource, moxygen::FullTrackName::hash> peerTracks_;
  folly::F14FastMap<moxygen::TrackNamespace, PeerSource, moxygen::TrackNamespace::hash>
      peerNamespaces_;
  // Namespaces peers have announced and not withdrawn, in announce order.
  std::vector<moxygen::TrackNamespace> activePeerNamespaces_;
  folly::F14FastMap<StreamKey, std::unique_ptr<FabricSubgroupWriter>, StreamKey::Hash> writers_;
  // A QUIC stream id is unique only on the ingress session that carries it.
  struct ReaderKey {
    uint64_t sessionId{0};
    uint64_t hash{0};
    uint64_t streamId{0};
    bool operator==(const ReaderKey&) const = default;
    struct Hash {
      size_t operator()(const ReaderKey& k) const {
        return folly::hash::hash_combine(k.sessionId, k.hash, k.streamId);
      }
    };
  };
  struct IngressReader {
    std::unique_ptr<FabricStreamReader> parser;
    moxygen::FullTrackName ftn;
  };
  // Node map: ingestStream holds an iterator while it calls into the participants.
  using Readers = folly::F14NodeMap<ReaderKey, IngressReader, ReaderKey::Hash>;
  Readers readers_;
  // Parses data on an open stream and passes its events to the participants.
  void ingestStream(
      Readers::iterator reader,
      uint64_t sessionId,
      uint64_t streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  );
  bool armed_{false};
  // Session ids that have reached connected. Empty means the next subgroup
  // object has to open a new stream: the previous one died with the session.
  folly::F14FastSet<uint64_t> peerSessions_;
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
