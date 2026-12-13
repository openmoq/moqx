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
  void addRelay(const std::shared_ptr<MoqxRelay>& relay, Scope scope);
  // Accepts peer callbacks. The first call starts moq-fabric: it binds the listen port and
  // dials the configured peers, and throws when the node cannot start.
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

  void announceNamespace(Scope scope, const moxygen::TrackNamespace& ns) override;
  void withdrawNamespace(Scope scope, const moxygen::TrackNamespace& ns) override;
  void announceTrack(Scope scope, const moxygen::FullTrackName& ftn) override;
  void withdrawTrack(Scope scope, const moxygen::FullTrackName& ftn) override;
  void sendObject(Scope scope, const moxygen::FullTrackName& ftn, FabricObject object) override;
  void endSubgroup(
      Scope scope,
      const moxygen::FullTrackName& ftn,
      uint64_t group,
      uint64_t subgroup,
      bool reset
  ) override;
  void resetSubgroups(Scope scope, const moxygen::FullTrackName& ftn) override;
  void subscribeTrack(Scope scope, const moxygen::FullTrackName& ftn) override;
  void unsubscribeTrack(Scope scope, const moxygen::FullTrackName& ftn) override;
  bool requestTrackStatus(
      Scope scope,
      const moxygen::FullTrackName& ftn,
      std::shared_ptr<FabricRequest> request
  ) override;
  std::optional<uint64_t> fetch(
      Scope scope,
      const moxygen::FullTrackName& ftn,
      const moq::fabric::FetchParams& params,
      std::shared_ptr<FabricRequest> request
  ) override;
  void cancelFetch(const std::shared_ptr<FabricRequest>& request) override;
  void answerTrackStatus(
      const moq::fabric::PeerRequest& request,
      const moq::fabric::TrackStatusOk& ok
  ) override;
  void rejectRequest(
      const moq::fabric::PeerRequest& request,
      const moq::fabric::RequestError& error
  ) override;
  void
  acceptFetch(const moq::fabric::PeerRequest& request, const moq::fabric::FetchOk& ok) override;
  void sendFetchData(
      const moq::fabric::PeerRequest& request,
      std::shared_ptr<const std::vector<uint8_t>> data
  ) override;
  void endFetch(const moq::fabric::PeerRequest& request, bool reset) override;
  moxygen::SessionId sessionId() const override { return sessionId_; }

  // Peer events with names already checked against the peering limits. Run on the
  // worker. encoding is the publisher draft: 16, 18, or 22.
  void
  onNamespace(Scope scope, std::vector<std::string> nameSpace, uint8_t encoding, bool withdrawn);
  void onTrack(
      Scope scope,
      std::vector<std::string> nameSpace,
      std::string track,
      uint8_t encoding,
      bool withdrawn
  );
  void onSubscribe(
      Scope scope,
      std::vector<std::string> nameSpace,
      std::string track,
      uint64_t trackHash
  );

  // moq::fabric::Delegate. These run on peering threads and queue the event on the worker.
  void OnPeerUp(std::uint64_t sessionId) override;
  void OnPeerDown(std::uint64_t sessionId) override;
  void OnPeerNamespace(
      Scope scope,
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
  void OnPeerUnsubscribe(Scope scope, std::uint64_t trackHash, bool subscribersRemain) override;
  void OnPeerData(
      std::uint64_t sessionId,
      Scope scope,
      std::uint64_t trackHash,
      bool isNewStream,
      std::optional<std::uint64_t> streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  ) override;
  void OnPeerStreamClosed(
      std::uint64_t sessionId,
      Scope scope,
      std::uint64_t trackHash,
      std::uint64_t streamId,
      bool reset
  ) override;
  void OnPeerTrackStatus(
      const moq::fabric::PeerRequest& request,
      const moq::fabric::TrackName& name
  ) override;
  void OnPeerTrackStatusOk(std::uint64_t requestId, const moq::fabric::TrackStatusOk& ok) override;
  void OnPeerRequestError(std::uint64_t requestId, const moq::fabric::RequestError& error) override;
  void OnPeerFetch(
      const moq::fabric::PeerRequest& request,
      const moq::fabric::TrackName& name,
      const moq::fabric::FetchParams& params
  ) override;
  void OnPeerFetchCancel(const moq::fabric::PeerRequest& request) override;
  void OnPeerFetchOk(
      std::uint64_t requestId,
      const moq::fabric::FetchOk& ok,
      moq::fabric::Encoding encoding
  ) override;
  void OnPeerFetchData(std::uint64_t requestId, std::shared_ptr<const std::vector<uint8_t>> data)
      override;
  void OnPeerFetchEnd(std::uint64_t requestId, bool reset) override;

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
      Scope scope,
      uint64_t hash,
      uint8_t priority,
      moq::fabric::DataType type,
      uint64_t group,
      uint64_t subgroup,
      std::shared_ptr<const std::vector<uint8_t>> bytes
  );
  void postEndSubgroup(Scope scope, uint64_t hash, uint64_t group, uint64_t subgroup, bool reset);
  // Resets and drops every writer of the track, so its next object starts a new stream.
  void resetWriters(Scope scope, uint64_t hash);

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
  // Clears the moq-fabric delegate and fails the requests this node sent.
  void clearDelegate();
  // On callExec_, or after it stopped.
  void failRequests();
  void handlePeerUp(std::uint64_t sessionId);
  void handlePeerDown(std::uint64_t sessionId);
  void handlePeerUnsubscribe(Scope scope, std::uint64_t trackHash);
  void handlePeerData(
      std::uint64_t sessionId,
      Scope scope,
      std::uint64_t trackHash,
      bool isNewStream,
      std::optional<std::uint64_t> streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  );
  void handlePeerStreamClosed(
      std::uint64_t sessionId,
      Scope scope,
      std::uint64_t trackHash,
      std::uint64_t streamId,
      bool reset
  );

  // Runs fn for every participant in scope. The participants share the core's worker.
  void dispatch(Scope scope, folly::FunctionRef<void(FabricParticipant&)> fn);

  struct SentRequest {
    std::shared_ptr<FabricRequest> request;
    bool answered{false};
    bool ended{false};
  };
  // Runs fn on callExec_ with the request that requestId names. fn returns true when the
  // request is finished.
  void withRequest(uint64_t requestId, folly::Function<bool(SentRequest&)> fn);
  // A peer's request for a name in scope, which the participant in that scope answers.
  void onPeerRequest(
      Scope scope,
      const moq::fabric::PeerRequest& request,
      folly::FunctionRef<void(FabricParticipant&)> fn
  );
  struct PeerReplay {
    std::vector<moxygen::TrackNamespace> namespaces;
    std::vector<moxygen::FullTrackName> tracks;
    std::vector<moxygen::FullTrackName> subscriptions;
  };
  // Applies the snapshot to a participant before it sees any live event.
  void replayPeerState(const std::shared_ptr<FabricParticipant>& participant, PeerReplay replay);
  std::shared_ptr<FabricParticipant>
  makeParticipant(const std::shared_ptr<MoqxRelay>& relay, Scope scope);
  // One onNamespace/onTrack per source in scope still announced.
  PeerReplay peerReplay(Scope scope) const;
  // The track's announced draft, or that of the longest announced namespace covering it.
  std::optional<uint8_t> encodingForPeer(Scope scope, const moxygen::FullTrackName& ftn) const;

  // A name or track hash qualified by its scope. Two scopes can use the same name.
  template <typename Name, typename NameHash> struct Scoped {
    Scope scope;
    Name name;
    bool operator==(const Scoped&) const = default;
    struct Hash {
      size_t operator()(const Scoped& k) const {
        return folly::hash::hash_combine(k.scope.value, NameHash()(k.name));
      }
    };
  };
  using ScopedTrack = Scoped<moxygen::FullTrackName, moxygen::FullTrackName::hash>;
  using ScopedNamespace = Scoped<moxygen::TrackNamespace, moxygen::TrackNamespace::hash>;
  using TrackKey = Scoped<uint64_t, std::hash<uint64_t>>;

  config::FabricConfig config_;
  struct StreamKey {
    Scope scope;
    uint64_t hash{0};
    uint64_t group{0};
    uint64_t subgroup{0};
    bool operator==(const StreamKey&) const = default;
    struct Hash {
      size_t operator()(const StreamKey& k) const {
        return folly::hash::hash_combine(k.scope.value, k.hash, k.group, k.subgroup);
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
  // By library request id. Used only on callExec_, where a callback's lookup queues behind the
  // call that returned the id. The answer can arrive before that call returns.
  folly::F14FastMap<uint64_t, SentRequest> requests_;
  moxygen::SessionId sessionId_{makeSessionId()};
  std::shared_ptr<folly::Executor> worker_;
  // Set by shutdown(), on the thread that drives the lifecycle calls.
  bool workerGone_{false};
  struct PendingRelay {
    std::weak_ptr<MoqxRelay> relay;
    Scope scope;
  };
  // Relays added before arm(). Their participants are made once the worker is known.
  std::vector<PendingRelay> pendingRelays_;
  std::vector<std::shared_ptr<FabricParticipant>> participants_;
  folly::F14FastMap<TrackKey, moxygen::FullTrackName, TrackKey::Hash> peerSubs_;
  // The fabric subscribe for a track that the scope's service pulls.
  struct TrackPull {
    moxygen::FullTrackName ftn;
    // The draft that peer data is read in. Unset until looked up, and reset when a peer
    // announces or withdraws a name.
    std::optional<std::optional<uint64_t>> version;
  };
  folly::F14FastMap<TrackKey, TrackPull, TrackKey::Hash> pulls_;
  // moq-fabric hashes of tracks this node sends, while they are published or subscribed.
  folly::F14FastMap<moxygen::FullTrackName, uint64_t, moxygen::FullTrackName::hash> sendHashes_;
  std::optional<uint64_t> sendHash(const moxygen::FullTrackName& ftn);
  // Peer announces of a name still in force, and the draft the latest one carried.
  struct PeerSource {
    uint32_t count{0};
    uint8_t encoding{0};
  };
  folly::F14FastMap<ScopedTrack, PeerSource, ScopedTrack::Hash> peerTracks_;
  folly::F14FastMap<ScopedNamespace, PeerSource, ScopedNamespace::Hash> peerNamespaces_;
  // Namespaces peers have announced and not withdrawn, in announce order.
  std::vector<ScopedNamespace> activePeerNamespaces_;
  folly::F14FastMap<StreamKey, std::unique_ptr<FabricSubgroupWriter>, StreamKey::Hash> writers_;
  // A QUIC stream id is unique only on the ingress session that carries it.
  struct ReaderKey {
    uint64_t sessionId{0};
    Scope scope;
    uint64_t hash{0};
    uint64_t streamId{0};
    bool operator==(const ReaderKey&) const = default;
    struct Hash {
      size_t operator()(const ReaderKey& k) const {
        return folly::hash::hash_combine(k.sessionId, k.scope.value, k.hash, k.streamId);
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
  // Parses data on an open stream and passes its events to the participants in its scope.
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
  FabricBackend(
      std::shared_ptr<MoqxRelay> relay,
      std::shared_ptr<FabricCore> core,
      FabricAnnouncer::Scope scope
  );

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
  FabricAnnouncer::Scope scope_;
};

} // namespace openmoq::moqx
