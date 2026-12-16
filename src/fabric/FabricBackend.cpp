/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricBackend.h"

#include "MoqxRelay.h"
#include "config/PeerEndpoint.h"
#include "fabric/FabricLog.h"
#include "relay/PlainRouteCodec.h"

#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/lang/Assume.h>
#include <folly/logging/xlog.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>

namespace openmoq::moqx {
namespace {

constexpr size_t kMaxPeerTokenBytes = 300;
// A peer name that is larger than this is dropped rather than copied into relay state.
constexpr size_t kMaxNameElements = 64;
// MoQT's limit on the total length of a full track name: the namespace fields and the track name.
constexpr size_t kMaxNameBytes = 4096;
// Version-1 object header is 32 bytes. The payload cap is 1MiB.
constexpr size_t kMaxObjectBytes = (1u << 20) + 4096;
// Objects wait in the call queue while a sequence-file write runs. Control
// calls are not counted and are never dropped.
constexpr size_t kMaxQueuedObjectBytes = 8u << 20;
// FETCH responses on node channels stop writing while the call queue holds this much,
// objects included.
constexpr size_t kMaxQueuedChannelBytes = 1u << 20;

static_assert(
    moq::fabric::kDefaultNodeMetric == 100,
    "FabricConfig::nodeMetric default must match moq-fabric"
);

moq::fabric::NodeType toLibrary(config::FabricNodeType type) {
  switch (type) {
  case config::FabricNodeType::Via:
    return moq::fabric::NodeType::kVia;
  case config::FabricNodeType::Edge:
    return moq::fabric::NodeType::kEdge;
  case config::FabricNodeType::Stub:
    return moq::fabric::NodeType::kStub;
  }
  return moq::fabric::NodeType::kEdge;
}

const char* nodeTypeName(moq::fabric::NodeType type) {
  switch (type) {
  case moq::fabric::NodeType::kVia:
    return "via";
  case moq::fabric::NodeType::kEdge:
    return "edge";
  case moq::fabric::NodeType::kStub:
    return "stub";
  }
  return "edge";
}

const char* originName(moq::fabric::PeerOrigin origin) {
  switch (origin) {
  case moq::fabric::PeerOrigin::kAccepted:
    return "accepted";
  case moq::fabric::PeerOrigin::kDialed:
    return "dialed";
  }
  return "accepted";
}

const char* statusName(moq::fabric::PeerLinkStatus status) {
  switch (status) {
  case moq::fabric::PeerLinkStatus::kConnecting:
    return "connecting";
  case moq::fabric::PeerLinkStatus::kConnected:
    return "connected";
  case moq::fabric::PeerLinkStatus::kDisconnected:
    return "disconnected";
  }
  return "connecting";
}

fabric::PeerInfo toPeerInfo(const moq::fabric::PeerSnapshot& peer) {
  fabric::PeerInfo info;
  info.sessionId = peer.session_id;
  info.origin = originName(peer.origin);
  info.status = statusName(peer.status);
  info.host = peer.host;
  info.port = peer.port;
  info.identified = peer.identified;
  if (peer.identified) {
    info.nodeId = moq::fabric::FormatNodeId(peer.node_id);
  }
  info.contact = peer.contact;
  info.nodeType = nodeTypeName(peer.node_type);
  info.srttUs = peer.srtt_us;
  info.metric = peer.metric;
  info.nodeMetric = peer.node_metric;
  info.connectTimeUs = peer.connect_time_us;
  info.subscribeTracks = peer.subscribe_tracks;
  info.publishes = peer.publishes;
  info.activeStreams = peer.active_streams;
  return info;
}

fabric::PeerCommandResult toCommand(const moq::fabric::PeerAdminResult& result) {
  return fabric::PeerCommandResult{
      .ok = result.ok,
      .host = result.host,
      .port = result.port,
      .metric = result.metric,
      .action = result.action,
      .message = result.message
  };
}

moq::fabric::Config libraryConfig(const config::FabricConfig& config) {
  moq::fabric::Config library;
  library.node_id = config.nodeId;
  library.node_type = toLibrary(config.nodeType);
  library.node_metric = config.nodeMetric;
  library.listen_port = config.listenPort;
  library.peers.reserve(config.peers.size());
  for (const auto& peer : config.peers) {
    library.peers.emplace_back(peer.host, peer.port);
  }
  library.tls_cert_filename = config.tls.certFile;
  library.tls_key_filename = config.tls.keyFile;
  library.object_ttl_ms = config.objectTtlMs;
  library.check_interval_ms = config.checkIntervalMs;
  library.init_queue_size = config.initQueueSize;
  library.debug = config.debug;
  library.logger = makeFabricLibraryLogger();
  return library;
}

// trackBytes is the length of the track name that follows the namespace, or 0 for a namespace.
std::optional<std::vector<std::string>>
namespaceFromBytes(const std::vector<std::vector<uint8_t>>& raw, size_t trackBytes = 0) {
  if (raw.size() > kMaxNameElements) {
    return std::nullopt;
  }
  size_t total = trackBytes;
  for (const auto& part : raw) {
    total += part.size();
  }
  if (total > kMaxNameBytes) {
    return std::nullopt;
  }
  std::vector<std::string> out;
  out.reserve(raw.size());
  for (const auto& part : raw) {
    out.emplace_back(reinterpret_cast<const char*>(part.data()), part.size());
  }
  return out;
}

// Empty when the name exceeds the peering limits.
std::optional<moq::fabric::TrackName> fabricName(
    FabricAnnouncer::Scope scope,
    const std::vector<std::string>& nameSpace,
    const std::string& track
) {
  if (nameSpace.size() > kMaxNameElements) {
    return std::nullopt;
  }
  size_t total = track.size();
  for (const auto& part : nameSpace) {
    total += part.size();
  }
  if (total > kMaxNameBytes) {
    return std::nullopt;
  }
  moq::fabric::TrackName name;
  name.name_space.reserve(nameSpace.size());
  for (const auto& part : nameSpace) {
    name.name_space.emplace_back(part.begin(), part.end());
  }
  name.name.assign(track.begin(), track.end());
  name.scope_id = scope;
  return name;
}

std::optional<moq::fabric::TrackName>
fabricName(FabricAnnouncer::Scope scope, const moxygen::FullTrackName& ftn) {
  return fabricName(scope, ftn.trackNamespace.trackNamespace, ftn.trackName);
}

// The hash does not include the scope.
std::optional<uint64_t> hashTrack(const moxygen::FullTrackName& ftn) {
  auto name = fabricName({}, ftn);
  if (!name) {
    return std::nullopt;
  }
  return moq::fabric::PeerManager::HashTrack(*name);
}

bool knownEncoding(uint8_t encoding) {
  return encoding == 16 || encoding == 18 || encoding == 22;
}

std::optional<uint64_t> moqtVersion(uint8_t encoding) {
  switch (encoding) {
  case 16:
    return moxygen::kVersionDraft16;
  case 18:
    return moxygen::kVersionDraft18;
  case 22:
    return moxygen::kVersionDraft22;
  default:
    return std::nullopt;
  }
}

folly::Expected<config::PeerEndpoint, std::string> parsePeerToken(std::string_view peer) {
  if (peer.size() > kMaxPeerTokenBytes) {
    return folly::makeUnexpected(std::string("peer is too long"));
  }
  return config::parsePeerEndpoint(peer);
}

PeerAdminResult::Error errorFor(const fabric::PeerCommandResult& result) {
  if (result.ok) {
    return PeerAdminResult::Error::None;
  }
  if (result.message.find("does not exist") != std::string::npos) {
    return PeerAdminResult::Error::NotFound;
  }
  if (result.message.find("duplicate") != std::string::npos) {
    return PeerAdminResult::Error::Duplicate;
  }
  return PeerAdminResult::Error::Invalid;
}

PeerLink::State linkState(std::string_view status) {
  if (status == "connected") {
    return PeerLink::State::Connected;
  }
  if (status == "disconnected") {
    return PeerLink::State::Disconnected;
  }
  return PeerLink::State::Connecting;
}

} // namespace

std::string moqPeerToken(std::string_view host, uint16_t port) {
  std::string out;
  if (host.find(':') != std::string_view::npos) {
    out.reserve(host.size() + 8);
    out.push_back('[');
    out.append(host);
    out.push_back(']');
  } else {
    out.assign(host);
  }
  out.push_back(':');
  out.append(std::to_string(port));
  return out;
}

FabricCore::FabricCore() = default;

FabricCore::FabricCore(const config::FabricConfig& config)
    : config_(config), callExec_(std::make_unique<folly::CPUThreadPoolExecutor>(
                           1,
                           std::make_shared<folly::NamedThreadFactory>("moqx-fabric-api")
                       )) {}

void FabricCore::startManager() {
  {
    auto calls = calls_.wlock();
    try {
      manager_ = std::make_unique<moq::fabric::PeerManager>(libraryConfig(config_));
    } catch (const std::exception& ex) {
      throw std::runtime_error(std::string("failed to start moq-fabric: ") + ex.what());
    }
    // Set before a dialed session can finish its handshake and raise a callback.
    manager_->SetDelegate(this);
  }
  for (const auto& peer : config_.peers) {
    if (!peer.metric) {
      continue;
    }
    auto result = manager_->SetPeerMetric(peer.host, peer.port, *peer.metric);
    if (!result.ok) {
      XLOG(WARNING) << "moq-fabric failed to set metric for " << peer.host << ":" << peer.port
                    << ": " << result.message;
    }
  }
  XLOG(INFO) << "moq-fabric listening on UDP " << config_.listenPort
             << " contact=" << config_.nodeId
             << " node_id=" << moq::fabric::FormatNodeId(manager_->LocalNodeId())
             << " type=" << nodeTypeName(toLibrary(config_.nodeType));
}

FabricCore::~FabricCore() {
  shutdown();
}

void FabricCore::shutdown() {
  {
    auto calls = calls_.wlock();
    if (calls->stopped) {
      return;
    }
    calls->stopped = true;
  }
  if (callExec_) {
    callExec_->join();
  }
  if (manager_) {
    // Callbacks that already entered may still finish. The manager joins its
    // threads before it is gone, and this object outlives it.
    manager_->SetDelegate(nullptr);
    manager_.reset();
  }
  // The I/O threads stop after this, so later lifecycle calls do not post.
  workerGone_ = true;
}

bool FabricCore::post(Call call) const {
  auto calls = calls_.wlock();
  if (calls->stopped || !manager_) {
    return false;
  }
  callExec_->add([this, call = std::move(call)]() mutable { call(*manager_); });
  return true;
}

bool FabricCore::postSend(
    Scope scope,
    uint64_t hash,
    uint8_t priority,
    moq::fabric::DataType type,
    uint64_t group,
    uint64_t subgroup,
    std::shared_ptr<const std::vector<uint8_t>> bytes
) {
  const size_t size = bytes->size();
  auto calls = calls_.wlock();
  if (calls->stopped || !manager_) {
    return false;
  }
  if (calls->queuedBytes + size > kMaxQueuedObjectBytes) {
    if (type == moq::fabric::DataType::kExistingStream) {
      callExec_->add([this, scope, hash, group, subgroup] {
        manager_->EndSubgroup(scope, hash, group, subgroup, true);
      });
    }
    return false;
  }
  calls->queuedBytes += size;
  const auto ttl = config_.objectTtlMs;
  callExec_->add(
      [this, scope, hash, priority, ttl, type, group, subgroup, size, bytes = std::move(bytes)] {
        releaseQueued(size, 0);
        manager_->SendData(scope, hash, priority, ttl, type, group, subgroup, bytes);
      }
  );
  return true;
}

void FabricCore::releaseQueued(size_t objectBytes, size_t channelBytes) {
  bool drained = false;
  {
    auto calls = calls_.wlock();
    calls->queuedBytes -= objectBytes;
    calls->queuedChannelBytes -= channelBytes;
    if (calls->channelsBlocked &&
        calls->queuedBytes + calls->queuedChannelBytes < kMaxQueuedChannelBytes) {
      calls->channelsBlocked = false;
      drained = true;
    }
  }
  if (drained) {
    onWorker(controlExecutor(), [](FabricCore& core) {
      if (core.requests_) {
        core.requests_->onChannelsWritable();
      }
    });
  }
}

bool FabricCore::channelsWritable() {
  auto calls = calls_.wlock();
  if (calls->stopped || calls->queuedBytes + calls->queuedChannelBytes < kMaxQueuedChannelBytes) {
    return true;
  }
  calls->channelsBlocked = true;
  return false;
}

void FabricCore::postEndSubgroup(
    Scope scope,
    uint64_t hash,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  post([scope, hash, group, subgroup, reset](moq::fabric::PeerManager& manager) {
    manager.EndSubgroup(scope, hash, group, subgroup, reset);
  });
}

void FabricCore::replayPeerState(
    const std::shared_ptr<FabricParticipant>& participant,
    PeerReplay replay
) {
  if (replay.namespaces.empty() && replay.tracks.empty() && replay.subscriptions.empty()) {
    return;
  }
  for (const auto& ns : replay.namespaces) {
    participant->onNamespace(ns, false);
  }
  for (const auto& ftn : replay.tracks) {
    participant->onTrack(ftn, false);
  }
  for (const auto& ftn : replay.subscriptions) {
    participant->onSubscribe(ftn);
  }
}

FabricCore::PeerReplay FabricCore::peerReplay(Scope scope) const {
  PeerReplay replay;
  for (const auto& ns : activePeerNamespaces_) {
    if (ns.scope == scope) {
      replay.namespaces.insert(replay.namespaces.end(), peerNamespaces_.at(ns).count, ns.name);
    }
  }
  for (const auto& [track, source] : peerTracks_) {
    if (track.scope == scope) {
      replay.tracks.insert(replay.tracks.end(), source.count, track.name);
    }
  }
  for (const auto& [key, ftn] : peerSubs_) {
    if (key.scope == scope) {
      replay.subscriptions.push_back(ftn);
    }
  }
  return replay;
}

void FabricCore::setWorker(std::shared_ptr<folly::Executor> worker) {
  if (!worker_) {
    worker_ = std::move(worker);
  }
}

folly::Executor* FabricCore::executorFor(uint64_t /*trackHash*/) const {
  return worker_.get();
}

folly::Executor* FabricCore::controlExecutor() const {
  return worker_.get();
}

void FabricCore::onWorker(folly::Executor* exec, folly::Function<void(FabricCore&)> fn) {
  auto self = weak_from_this().lock();
  if (!self || !exec) {
    return;
  }
  // Holds the core, not this: a queued task can outlive the caller's reference.
  exec->add([self = std::move(self), fn = std::move(fn)]() mutable { fn(*self); });
}

std::shared_ptr<FabricParticipant>
FabricCore::makeParticipant(const std::shared_ptr<MoqxRelay>& relay, Scope scope) {
  return std::make_shared<FabricParticipant>(shared_from_this(), relay, worker_, scope);
}

void FabricCore::addRelay(const std::shared_ptr<MoqxRelay>& relay, Scope scope) {
  if (!relay || workerGone_) {
    return;
  }
  if (!worker_) {
    // Before start(): nothing runs on the worker yet.
    pendingRelays_.push_back(PendingRelay{relay, scope});
    return;
  }
  // A service added after arm(), such as by config reload.
  onWorker(controlExecutor(), [weak = std::weak_ptr<MoqxRelay>(relay), scope](FabricCore& core) {
    auto relay = weak.lock();
    if (!relay) {
      return;
    }
    if (!core.armed_) {
      core.pendingRelays_.push_back(PendingRelay{relay, scope});
      return;
    }
    auto participant = core.makeParticipant(relay, scope);
    participant->attach();
    core.replayPeerState(participant, core.peerReplay(scope));
    core.participants_.push_back(std::move(participant));
  });
}

void FabricCore::arm() {
  XCHECK(worker_) << "FabricCore armed without a worker executor";
  // Callbacks queue on the worker ahead of armOnWorker. It replays the announcements
  // they record, and its own calls find the manager.
  // A core built without a config does not start moq-fabric.
  if (callExec_ && !manager_) {
    startManager();
  }
  onWorker(controlExecutor(), [](FabricCore& core) { core.armOnWorker(); });
}

void FabricCore::armOnWorker() {
  if (armed_) {
    return;
  }
  armed_ = true;
  if (!requests_) {
    requests_ = std::make_shared<FabricRequests>(weak_from_this(), weak_from_this(), worker_);
  }
  for (const auto& pending : pendingRelays_) {
    if (auto relay = pending.relay.lock()) {
      participants_.push_back(makeParticipant(relay, pending.scope));
    }
  }
  pendingRelays_.clear();
  // Peer events recorded before this turn are replayed, as for a relay added later.
  auto participants = participants_;
  for (const auto& participant : participants) {
    participant->attach();
    replayPeerState(participant, peerReplay(participant->scope()));
  }
}

void FabricCore::detach(MoqxRelay& relay) {
  if (workerGone_) {
    return;
  }
  if (!worker_) {
    std::erase_if(pendingRelays_, [&](const PendingRelay& pending) {
      auto held = pending.relay.lock();
      return !held || held.get() == &relay;
    });
    return;
  }
  // The address is compared only, never dereferenced.
  onWorker(controlExecutor(), [gone = &relay](FabricCore& core) { core.detachOnWorker(gone); });
}

void FabricCore::detachOnWorker(const MoqxRelay* relay) {
  std::erase_if(pendingRelays_, [&](const PendingRelay& pending) {
    auto held = pending.relay.lock();
    return !held || held.get() == relay;
  });
  std::shared_ptr<FabricParticipant> gone;
  std::erase_if(participants_, [&](const std::shared_ptr<FabricParticipant>& participant) {
    auto held = participant->relay();
    if (held && held.get() == relay) {
      gone = participant;
      return true;
    }
    return !held;
  });
  if (gone) {
    gone->detach();
    if (requests_) {
      requests_->closeScope(gone->scope().value);
    }
  }
  if (participants_.empty() && armed_) {
    resetPeerState();
    post([](moq::fabric::PeerManager& manager) { manager.SetDelegate(nullptr); });
  }
}

void FabricCore::disarm() {
  if (workerGone_ || !worker_) {
    return;
  }
  onWorker(controlExecutor(), [](FabricCore& core) {
    auto participants = std::move(core.participants_);
    core.participants_.clear();
    // Detaching releases each participant's pulls, which needs them still in pulls_.
    for (const auto& participant : participants) {
      participant->detach();
    }
    if (core.armed_) {
      core.resetPeerState();
      core.post([](moq::fabric::PeerManager& manager) { manager.SetDelegate(nullptr); });
    }
  });
}

void FabricCore::resetPeerState() {
  armed_ = false;
  if (requests_) {
    requests_->closeAll();
  }
  writers_.clear();
  readers_.clear();
  peerSubs_.clear();
  pulls_.clear();
  sendHashes_.clear();
}

folly::coro::Task<std::optional<fabric::FabricStatus>> FabricCore::status() const {
  fabric::FabricStatus local;
  local.contact = config_.nodeId;
  local.nodeType = nodeTypeName(toLibrary(config_.nodeType));
  local.nodeMetric = config_.nodeMetric;
  local.listenPort = config_.listenPort;
  auto call = [out = std::move(local)](moq::fabric::PeerManager& manager) mutable {
    out.nodeId = moq::fabric::FormatNodeId(manager.LocalNodeId());
    for (const auto& peer : manager.Peers()) {
      out.peers.push_back(toPeerInfo(peer));
    }
    return std::move(out);
  };
  co_return co_await runAsync<fabric::FabricStatus>(std::move(call));
}

folly::coro::Task<PeerAdminResult> FabricCore::execute(PeerAdminOp op) {
  auto parsed = parsePeerToken(op.peer);
  if (!parsed) {
    co_return PeerAdminResult{
        .error = PeerAdminResult::Error::Invalid,
        .peer = std::move(op.peer),
        .metric = op.metric,
        .message = "peer must be host:port: " + parsed.error()
    };
  }
  if (op.kind == PeerAdminOp::Kind::SetMetric && !op.metric) {
    co_return PeerAdminResult{
        .error = PeerAdminResult::Error::Invalid,
        .peer = std::move(op.peer),
        .message = "metric is required"
    };
  }
  // GCC 12 frees a captured string twice when this lambda is a temporary in the co_await.
  auto call =
      [kind = op.kind, metric = op.metric, target = *parsed](moq::fabric::PeerManager& manager) {
        const auto& [host, port] = target;
        switch (kind) {
        case PeerAdminOp::Kind::Add:
          return toCommand(manager.AddPeer(host, port, metric));
        case PeerAdminOp::Kind::Remove:
          return toCommand(manager.RemovePeer(host, port));
        case PeerAdminOp::Kind::Restart:
          return toCommand(manager.RestartPeer(host, port));
        case PeerAdminOp::Kind::SetMetric:
          return toCommand(manager.SetPeerMetric(host, port, *metric));
        }
        folly::assume_unreachable();
      };
  auto ran = co_await runAsync<fabric::PeerCommandResult>(std::move(call));
  if (!ran) {
    co_return PeerAdminResult{
        .error = PeerAdminResult::Error::Invalid,
        .peer = std::move(op.peer),
        .metric = op.metric,
        .message = "moq-fabric is not running"
    };
  }
  auto& result = *ran;
  const auto& host = result.host.empty() ? parsed->host : result.host;
  const auto port = result.port == 0 ? parsed->port : result.port;
  co_return PeerAdminResult{
      .error = errorFor(result),
      .peer = moqPeerToken(host, port),
      .metric = result.metric ? result.metric : op.metric,
      .message = std::move(result.message),
      .action = std::move(result.action)
  };
}

folly::coro::Task<std::vector<PeerLink>> FabricCore::links() const {
  auto current = co_await status();
  if (!current) {
    co_return {};
  }
  std::vector<PeerLink> out;
  out.reserve(current->peers.size());
  for (const auto& peer : current->peers) {
    PeerLink link;
    link.direction =
        peer.origin == "dialed" ? PeerLink::Direction::Dialed : PeerLink::Direction::Accepted;
    link.state = linkState(peer.status);
    link.address = moqPeerToken(peer.host, peer.port);
    link.authority = peer.contact;
    link.relayID = peer.nodeId;
    link.metrics = PeerMetrics{
        .srttUs = peer.srttUs,
        .metric = peer.metric,
        .nodeMetric = peer.nodeMetric,
        .connectTimeUs = peer.connectTimeUs,
        .subscribeTracks = peer.subscribeTracks,
        .publishes = peer.publishes,
        .activeStreams = peer.activeStreams
    };
    out.push_back(std::move(link));
  }
  co_return out;
}

std::optional<uint8_t>
FabricCore::encodingForPeer(Scope scope, const moxygen::FullTrackName& ftn) const {
  if (auto it = peerTracks_.find(ScopedTrack{scope, ftn}); it != peerTracks_.end()) {
    return it->second.encoding;
  }
  for (ScopedNamespace ns{scope, ftn.trackNamespace};; ns.name.trackNamespace.pop_back()) {
    if (auto it = peerNamespaces_.find(ns); it != peerNamespaces_.end()) {
      return it->second.encoding;
    }
    if (ns.name.trackNamespace.empty()) {
      return std::nullopt;
    }
  }
}

std::optional<uint64_t> FabricCore::sendHash(const moxygen::FullTrackName& ftn) {
  if (auto it = sendHashes_.find(ftn); it != sendHashes_.end()) {
    return it->second;
  }
  auto hash = hashTrack(ftn);
  if (hash) {
    sendHashes_.emplace(ftn, *hash);
  }
  return hash;
}

void FabricCore::announceNamespace(Scope scope, const moxygen::TrackNamespace& ns) {
  if (auto name = fabricName(scope, ns.trackNamespace, "")) {
    post([name = std::move(*name)](moq::fabric::PeerManager& manager) {
      manager.Announce(
          name,
          moq::fabric::Announcement::kNamespace,
          static_cast<moq::fabric::Encoding>(kFabricEncoding)
      );
    });
  }
}

void FabricCore::withdrawNamespace(Scope scope, const moxygen::TrackNamespace& ns) {
  if (auto name = fabricName(scope, ns.trackNamespace, "")) {
    post([name = std::move(*name)](moq::fabric::PeerManager& manager) {
      manager.Withdraw(name, moq::fabric::Announcement::kNamespace);
    });
  }
}

void FabricCore::announceTrack(Scope scope, const moxygen::FullTrackName& ftn) {
  if (auto name = fabricName(scope, ftn)) {
    post([name = std::move(*name)](moq::fabric::PeerManager& manager) {
      manager.Announce(
          name,
          moq::fabric::Announcement::kTrack,
          static_cast<moq::fabric::Encoding>(kFabricEncoding)
      );
    });
  }
}

void FabricCore::withdrawTrack(Scope scope, const moxygen::FullTrackName& ftn) {
  sendHashes_.erase(ftn);
  auto name = fabricName(scope, ftn);
  if (!name) {
    return;
  }
  resetWriters(scope, moq::fabric::PeerManager::HashTrack(*name));
  post([name = std::move(*name)](moq::fabric::PeerManager& manager) {
    manager.Withdraw(name, moq::fabric::Announcement::kTrack);
  });
}

void FabricCore::resetSubgroups(Scope scope, const moxygen::FullTrackName& ftn) {
  if (auto hash = hashTrack(ftn)) {
    resetWriters(scope, *hash);
  }
}

void FabricCore::resetWriters(Scope scope, uint64_t hash) {
  for (auto writer = writers_.begin(); writer != writers_.end();) {
    if (writer->first.scope != scope || writer->first.hash != hash) {
      ++writer;
      continue;
    }
    postEndSubgroup(scope, hash, writer->first.group, writer->first.subgroup, true);
    writer = writers_.erase(writer);
  }
}

void FabricCore::sendObject(Scope scope, const moxygen::FullTrackName& ftn, FabricObject object) {
  auto hash = sendHash(ftn);
  if (!hash || !armed_) {
    return;
  }
  if (object.group == kFabricTrackEndGroup) {
    XLOG(WARNING) << "moq-fabric dropped an object in the group it reserves for track end";
    return;
  }
  std::optional<std::vector<uint8_t>> encoded;
  auto kind = moq::fabric::DataType::kDatagram;
  bool finish = false;
  bool resetStream = false;
  if (object.datagram) {
    encoded = encodeFabricDatagram(moqtTrackAlias(*hash, kFabricVersion), object, kFabricVersion);
  } else {
    StreamKey key{scope, *hash, object.group, object.subgroup};
    auto it = writers_.find(key);
    const bool start = it == writers_.end();
    if (start) {
      it = writers_
               .emplace(
                   key,
                   std::make_unique<FabricSubgroupWriter>(
                       moqtTrackAlias(*hash, kFabricVersion),
                       kFabricVersion
                   )
               )
               .first;
    }
    encoded = it->second->write(object, start);
    if (!encoded) {
      writers_.erase(it);
      resetStream = !start;
      if (!resetStream) {
        XLOG(WARNING) << "moq-fabric dropped an object that could not be encoded";
        return;
      }
    } else {
      kind = start ? moq::fabric::DataType::kNewStream : moq::fabric::DataType::kExistingStream;
      if (object.lastInGroup) {
        writers_.erase(key);
        finish = true;
      }
    }
  }
  if (resetStream) {
    XLOG(WARNING) << "moq-fabric reset a subgroup after an object failed to encode";
    postEndSubgroup(scope, *hash, object.group, object.subgroup, true);
    return;
  }
  if (!encoded || encoded->empty()) {
    XLOG(WARNING) << "moq-fabric dropped an object that could not be encoded";
    return;
  }
  const bool queued = postSend(
      scope,
      *hash,
      object.priority,
      kind,
      object.group,
      object.subgroup,
      std::make_shared<const std::vector<uint8_t>>(std::move(*encoded))
  );
  if (!queued) {
    // The next object opens a new stream. A datagram's subgroup 0 can be an open stream's.
    if (!object.datagram) {
      writers_.erase(StreamKey{scope, *hash, object.group, object.subgroup});
    }
    return;
  }
  if (finish) {
    postEndSubgroup(scope, *hash, object.group, object.subgroup, false);
  }
}

void FabricCore::endSubgroup(
    Scope scope,
    const moxygen::FullTrackName& ftn,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  auto hash = sendHash(ftn);
  if (!hash) {
    return;
  }
  if (writers_.erase(StreamKey{scope, *hash, group, subgroup}) > 0) {
    postEndSubgroup(scope, *hash, group, subgroup, reset);
  }
}

void FabricCore::endTrack(Scope scope, const moxygen::FullTrackName& ftn) {
  auto hash = sendHash(ftn);
  if (!hash || !armed_) {
    return;
  }
  FabricObject marker;
  marker.status = static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_TRACK);
  // The lowest priority, so peers mostly get it after the track's last subgroups.
  marker.priority = 255;
  marker.group = kFabricTrackEndGroup;
  marker.lastInGroup = true;
  FabricSubgroupWriter writer(moqtTrackAlias(*hash, kFabricVersion), kFabricVersion);
  auto encoded = writer.write(marker, true);
  if (!encoded || encoded->empty()) {
    XLOG(WARNING) << "moq-fabric could not encode a track end";
    return;
  }
  // Not counted against the object budget: dropping it would leave the subscribers waiting.
  post([scope,
        hash = *hash,
        priority = marker.priority,
        ttl = config_.objectTtlMs,
        bytes = std::make_shared<const std::vector<uint8_t>>(std::move(*encoded)
        )](moq::fabric::PeerManager& manager) {
    manager.SendData(
        scope,
        hash,
        priority,
        ttl,
        moq::fabric::DataType::kNewStream,
        kFabricTrackEndGroup,
        0,
        bytes
    );
    manager.EndSubgroup(scope, hash, kFabricTrackEndGroup, 0, false);
  });
}

void FabricCore::subscribeTrack(Scope scope, const moxygen::FullTrackName& ftn) {
  auto name = fabricName(scope, ftn);
  if (!name) {
    XLOG(WARNING) << "moq-fabric dropped a subscribe that exceeds name limits";
    return;
  }
  if (!armed_) {
    return;
  }
  pulls_.insert_or_assign(
      TrackKey{scope, moq::fabric::PeerManager::HashTrack(*name)},
      TrackPull{.ftn = ftn}
  );
  moq::fabric::SubscribeParams params;
  params.priority = moxygen::kDefaultPriority;
  params.forward = 1;
  params.delivery_timeout_ms = config_.objectTtlMs;
  params.expires_ms = config_.objectTtlMs;
  post([name = std::move(*name), params](moq::fabric::PeerManager& manager) {
    manager.Subscribe(name, params);
  });
}

void FabricCore::unsubscribeTrack(Scope scope, const moxygen::FullTrackName& ftn) {
  auto hash = hashTrack(ftn);
  if (!hash) {
    return;
  }
  if (pulls_.erase(TrackKey{scope, *hash}) == 0) {
    return;
  }
  // Peers stop opening streams for the track. A stream already arriving keeps its
  // reader until it ends, so forwarding that resumes can open its subgroup again.
  post([scope, hash = *hash](moq::fabric::PeerManager& manager) {
    manager.Unsubscribe(scope, hash);
  });
}

void FabricCore::OnPeerNamespace(
    Scope scope,
    const std::vector<std::vector<uint8_t>>& nameSpace,
    moq::fabric::Encoding encoding,
    bool withdrawn
) {
  auto parsed = namespaceFromBytes(nameSpace);
  if (!parsed) {
    XLOG(WARNING) << "moq-fabric dropped a namespace that exceeds name limits";
    return;
  }
  if (!knownEncoding(static_cast<uint8_t>(encoding))) {
    XLOG(WARNING) << "moq-fabric ignored a namespace announce with an unsupported draft";
    return;
  }
  onWorker(
      controlExecutor(),
      [scope, ns = std::move(*parsed), encoding, withdrawn](FabricCore& core) mutable {
        core.onNamespace(scope, std::move(ns), static_cast<uint8_t>(encoding), withdrawn);
      }
  );
}

void FabricCore::OnPeerTrack(
    const moq::fabric::TrackName& name,
    moq::fabric::Encoding encoding,
    bool withdrawn
) {
  auto parsed = namespaceFromBytes(name.name_space, name.name.size());
  if (!parsed) {
    XLOG(WARNING) << "moq-fabric dropped a track that exceeds name limits";
    return;
  }
  if (!knownEncoding(static_cast<uint8_t>(encoding))) {
    XLOG(WARNING) << "moq-fabric ignored a track announce with an unsupported draft";
    return;
  }
  onWorker(
      controlExecutor(),
      [scope = name.scope_id,
       ns = std::move(*parsed),
       track = std::string(name.name.begin(), name.name.end()),
       encoding,
       withdrawn](FabricCore& core) mutable {
        core.onTrack(
            scope,
            std::move(ns),
            std::move(track),
            static_cast<uint8_t>(encoding),
            withdrawn
        );
      }
  );
}

void FabricCore::OnPeerSubscribe(
    const moq::fabric::TrackName& name,
    std::uint64_t trackHash,
    const moq::fabric::SubscribeParams& /*params*/
) {
  auto parsed = namespaceFromBytes(name.name_space, name.name.size());
  if (!parsed) {
    XLOG(WARNING) << "moq-fabric dropped a subscribe that exceeds name limits";
    return;
  }
  onWorker(
      executorFor(trackHash),
      [scope = name.scope_id,
       ns = std::move(*parsed),
       track = std::string(name.name.begin(), name.name.end()),
       trackHash](FabricCore& core) mutable {
        core.onSubscribe(scope, std::move(ns), std::move(track), trackHash);
      }
  );
}

void FabricCore::onNamespace(
    Scope scope,
    std::vector<std::string> nameSpace,
    uint8_t encoding,
    bool withdrawn
) {
  ScopedNamespace key{scope, moxygen::TrackNamespace{std::move(nameSpace)}};
  if (withdrawn) {
    auto it = peerNamespaces_.find(key);
    if (it != peerNamespaces_.end() && --it->second.count == 0) {
      peerNamespaces_.erase(it);
      std::erase(activePeerNamespaces_, key);
    }
  } else {
    auto& source = peerNamespaces_[key];
    if (source.count++ == 0) {
      activePeerNamespaces_.push_back(key);
    }
    source.encoding = encoding;
  }
  for (auto& [_, pull] : pulls_) {
    pull.version.reset();
  }
  dispatch(scope, [&ns = key.name, withdrawn](FabricParticipant& participant) {
    participant.onNamespace(ns, withdrawn);
  });
}

void FabricCore::onTrack(
    Scope scope,
    std::vector<std::string> nameSpace,
    std::string track,
    uint8_t encoding,
    bool withdrawn
) {
  ScopedTrack key{
      scope,
      moxygen::FullTrackName{moxygen::TrackNamespace{std::move(nameSpace)}, std::move(track)}
  };
  if (withdrawn) {
    auto it = peerTracks_.find(key);
    if (it != peerTracks_.end() && --it->second.count == 0) {
      peerTracks_.erase(it);
    }
  } else {
    auto& source = peerTracks_[key];
    ++source.count;
    source.encoding = encoding;
  }
  for (auto& [_, pull] : pulls_) {
    pull.version.reset();
  }
  dispatch(scope, [&ftn = key.name, withdrawn](FabricParticipant& participant) {
    participant.onTrack(ftn, withdrawn);
  });
}

void FabricCore::onSubscribe(
    Scope scope,
    std::vector<std::string> nameSpace,
    std::string track,
    uint64_t trackHash
) {
  // forward=0 is still a subscriber. LAPS resumes a paused publisher for every
  // peer subscribe. Dropping forward=0 left PUBLISH_OK forward=false in place,
  // so the publisher never wrote the objects the peering session would send.
  moxygen::FullTrackName ftn{moxygen::TrackNamespace{std::move(nameSpace)}, std::move(track)};
  const TrackKey key{scope, trackHash};
  // A subgroup left open before the track's first peer subscribed has no stream at that
  // peer, so its next object starts a new one.
  if (!peerSubs_.contains(key)) {
    resetWriters(scope, trackHash);
  }
  peerSubs_[key] = ftn;
  dispatch(scope, [&ftn](FabricParticipant& participant) { participant.onSubscribe(ftn); });
}

void FabricCore::OnPeerUnsubscribe(Scope scope, std::uint64_t trackHash, bool subscribersRemain) {
  if (subscribersRemain) {
    return;
  }
  onWorker(executorFor(trackHash), [scope, trackHash](FabricCore& core) {
    core.handlePeerUnsubscribe(scope, trackHash);
  });
}

void FabricCore::handlePeerUnsubscribe(Scope scope, std::uint64_t trackHash) {
  auto it = peerSubs_.find(TrackKey{scope, trackHash});
  if (it == peerSubs_.end()) {
    return;
  }
  auto ftn = std::move(it->second);
  peerSubs_.erase(it);
  sendHashes_.erase(ftn);
  dispatch(scope, [&](FabricParticipant& participant) { participant.onUnsubscribe(ftn); });
}

void FabricCore::OnPeerData(
    Scope scope,
    std::uint64_t trackHash,
    bool isNewStream,
    std::optional<std::uint64_t> streamId,
    std::shared_ptr<const std::vector<uint8_t>> data
) {
  if (!data || data->empty()) {
    return;
  }
  if (data->size() > kMaxObjectBytes) {
    XLOG(WARNING) << "moq-fabric dropped an object that exceeds the size limit";
    return;
  }
  onWorker(
      executorFor(trackHash),
      [scope, trackHash, isNewStream, streamId, data = std::move(data)](FabricCore& core) mutable {
        core.handlePeerData(scope, trackHash, isNewStream, streamId, std::move(data));
      }
  );
}

void FabricCore::handlePeerData(
    Scope scope,
    std::uint64_t trackHash,
    bool isNewStream,
    std::optional<std::uint64_t> streamId,
    std::shared_ptr<const std::vector<uint8_t>> data
) {
  if (!armed_) {
    return;
  }
  // Bytes on a stream already open go to its reader, even after the pull ended.
  if (streamId && !isNewStream) {
    auto reader = readers_.find(ReaderKey{scope, trackHash, *streamId});
    if (reader == readers_.end()) {
      XLOG(DBG1) << "moq-fabric dropped stream bytes with no open stream";
      return;
    }
    ingestStream(reader, *streamId, std::move(data));
    return;
  }
  auto pull = pulls_.find(TrackKey{scope, trackHash});
  if (pull == pulls_.end()) {
    return;
  }
  auto& cached = pull->second.version;
  if (!cached) {
    const auto encoding = encodingForPeer(scope, pull->second.ftn);
    cached = encoding ? moqtVersion(*encoding) : std::nullopt;
  }
  const auto version = *cached;
  // A copy: a participant's handler can end the pull while this delivers.
  const auto ftn = pull->second.ftn;
  if (!version) {
    XLOG(WARNING) << "moq-fabric dropped peer data with no announce encoding";
    return;
  }
  if (!streamId) {
    auto datagram = decodeFabricDatagram(data->data(), data->size(), *version);
    if (!datagram) {
      XLOG(WARNING) << "moq-fabric dropped a datagram that could not be decoded";
      return;
    }
    dispatch(scope, [&](FabricParticipant& participant) {
      participant.deliverObject(ftn, *datagram);
    });
    return;
  }
  // The subgroup header on this new stream replaces any subgroup still open on its id.
  auto [reader, _] = readers_.insert_or_assign(
      ReaderKey{scope, trackHash, *streamId},
      IngressReader{std::make_unique<FabricStreamReader>(*version), ftn}
  );
  ingestStream(reader, *streamId, std::move(data));
}

void FabricCore::ingestStream(
    Readers::iterator reader,
    uint64_t streamId,
    std::shared_ptr<const std::vector<uint8_t>> data
) {
  const auto scope = reader->first.scope;
  if (!reader->second.parser->ingest(std::move(data), false)) {
    const auto ftn = std::move(reader->second.ftn);
    readers_.erase(reader);
    XLOG(WARNING) << "moq-fabric dropped a stream that could not be decoded";
    dispatch(scope, [&](FabricParticipant& participant) {
      participant.finishIngress(ftn, streamId, true);
    });
    return;
  }
  const auto& ftn = reader->second.ftn;
  for (const auto& event : reader->second.parser->take()) {
    dispatch(scope, [&](FabricParticipant& participant) {
      participant.acceptEvent(ftn, streamId, event);
    });
  }
}

void FabricCore::OnPeerStreamClosed(
    Scope scope,
    std::uint64_t trackHash,
    std::uint64_t streamId,
    bool reset
) {
  onWorker(executorFor(trackHash), [scope, trackHash, streamId, reset](FabricCore& core) {
    core.handlePeerStreamClosed(scope, trackHash, streamId, reset);
  });
}

void FabricCore::handlePeerStreamClosed(
    Scope scope,
    std::uint64_t trackHash,
    std::uint64_t streamId,
    bool reset
) {
  if (!armed_) {
    return;
  }
  auto reader = readers_.find(ReaderKey{scope, trackHash, streamId});
  if (reader == readers_.end()) {
    return;
  }
  const auto ftn = reader->second.ftn;
  std::vector<FabricStreamReader::Event> events;
  if (!reset && reader->second.parser->ingest(nullptr, 0, true)) {
    events = reader->second.parser->take();
  } else {
    reset = true;
  }
  readers_.erase(reader);
  for (const auto& event : events) {
    dispatch(scope, [&](FabricParticipant& participant) {
      participant.acceptEvent(ftn, streamId, event);
    });
  }
  dispatch(scope, [&](FabricParticipant& participant) {
    participant.finishIngress(ftn, streamId, reset);
  });
}

folly::coro::Task<folly::Expected<std::vector<uint64_t>, moxygen::RequestError>>
FabricCore::originNodes(Scope scope, moxygen::FullTrackName ftn, moxygen::RequestID requestID) {
  auto self = shared_from_this();
  auto refuse = [&](moxygen::RequestErrorCode code, std::string reason) {
    return folly::makeUnexpected(moxygen::RequestError{requestID, code, std::move(reason)});
  };
  if (!requests_) {
    co_return refuse(moxygen::RequestErrorCode::INTERNAL_ERROR, "moq-fabric is not running");
  }
  auto name = fabricName(scope, ftn);
  if (!name) {
    co_return refuse(
        moxygen::RequestErrorCode::DOES_NOT_EXIST,
        "track name exceeds peering limits"
    );
  }
  // GCC frees the captured name twice when this lambda is a temporary in the co_await.
  auto lookup = [track = std::move(*name)](moq::fabric::PeerManager& manager) {
    return manager.OriginNodes(track);
  };
  auto nodes = co_await runAsync<std::vector<uint64_t>>(std::move(lookup));
  if (!nodes || nodes->empty()) {
    co_return refuse(moxygen::RequestErrorCode::DOES_NOT_EXIST, "no moq-fabric node publishes it");
  }
  co_return std::move(*nodes);
}

folly::coro::Task<moxygen::Publisher::FetchResult> FabricCore::fetch(
    Scope scope,
    moxygen::Fetch fetch,
    std::shared_ptr<moxygen::FetchConsumer> consumer
) {
  auto self = shared_from_this();
  auto nodes = co_await originNodes(scope, fetch.fullTrackName, fetch.requestID);
  auto requests = requests_;
  if (nodes.hasError() || !requests) {
    co_return folly::makeUnexpected(
        nodes.hasError()
            ? std::move(nodes.error())
            : moxygen::
                  FetchError{fetch.requestID, moxygen::FetchErrorCode::INTERNAL_ERROR, "moq-fabric is not running"}
    );
  }
  // A FETCH that a node answered is not sent again: its objects may already be on the way.
  for (const auto node : nodes.value()) {
    // Named copies: GCC mishandles copies made inside a co_await expression.
    auto attempt = fetch;
    auto attemptConsumer = consumer;
    auto result =
        co_await requests->fetch(node, scope.value, std::move(attempt), std::move(attemptConsumer));
    if (result) {
      co_return std::move(*result);
    }
    XLOG(DBG1) << "moq-fabric node " << node << " did not take a FETCH; trying the next";
  }
  co_return folly::makeUnexpected(moxygen::FetchError{
      fetch.requestID,
      moxygen::FetchErrorCode::INTERNAL_ERROR,
      "no moq-fabric node took the FETCH"
  });
}

folly::coro::Task<moxygen::Publisher::TrackStatusResult>
FabricCore::trackStatus(Scope scope, moxygen::TrackStatus trackStatus) {
  auto self = shared_from_this();
  auto nodes = co_await originNodes(scope, trackStatus.fullTrackName, trackStatus.requestID);
  auto requests = requests_;
  if (nodes.hasError() || !requests) {
    co_return folly::makeUnexpected(
        nodes.hasError()
            ? std::move(nodes.error())
            : moxygen::
                  TrackStatusError{trackStatus.requestID, moxygen::TrackStatusErrorCode::INTERNAL_ERROR, "moq-fabric is not running"}
    );
  }
  for (const auto node : nodes.value()) {
    auto attempt = trackStatus;
    auto result = co_await requests->trackStatus(node, scope.value, std::move(attempt));
    if (result) {
      co_return std::move(*result);
    }
    XLOG(DBG1) << "moq-fabric node " << node << " did not take a TRACK_STATUS; trying the next";
  }
  co_return folly::makeUnexpected(moxygen::TrackStatusError{
      trackStatus.requestID,
      moxygen::TrackStatusErrorCode::INTERNAL_ERROR,
      "no moq-fabric node took the TRACK_STATUS"
  });
}

bool FabricCore::servesScope(uint64_t scope) const {
  return std::any_of(participants_.begin(), participants_.end(), [scope](const auto& participant) {
    return participant->scope().value == scope && !participant->released();
  });
}

folly::coro::Task<moxygen::Publisher::FetchResult> FabricCore::serveFetch(
    uint64_t scope,
    moxygen::Fetch fetch,
    std::shared_ptr<moxygen::FetchConsumer> consumer
) {
  auto self = shared_from_this();
  for (const auto& participant : participants_) {
    if (participant->scope().value == scope && !participant->released()) {
      auto served = participant;
      co_return co_await served->serveFetch(std::move(fetch), std::move(consumer));
    }
  }
  co_return folly::makeUnexpected(moxygen::FetchError{
      fetch.requestID,
      moxygen::FetchErrorCode::INTERNAL_ERROR,
      "moq-fabric scope has no service"
  });
}

folly::coro::Task<moxygen::Publisher::TrackStatusResult>
FabricCore::serveTrackStatus(uint64_t scope, moxygen::TrackStatus trackStatus) {
  auto self = shared_from_this();
  for (const auto& participant : participants_) {
    if (participant->scope().value == scope && !participant->released()) {
      auto served = participant;
      co_return co_await served->serveTrackStatus(std::move(trackStatus));
    }
  }
  co_return folly::makeUnexpected(moxygen::TrackStatusError{
      trackStatus.requestID,
      moxygen::TrackStatusErrorCode::INTERNAL_ERROR,
      "moq-fabric scope has no service"
  });
}

uint64_t FabricCore::openChannel(uint64_t node, moq::fabric::DataType type, uint8_t priority) {
  const auto handle = ++nextChannelHandle_;
  const bool queued = post([this, handle, node, type, priority](moq::fabric::PeerManager& manager) {
    // No TTL: a stalled channel ends its control channel or FETCH response, not a single send.
    const auto result = manager.CreateNodeChannel(node, type, priority, 0);
    if (result.status != moq::fabric::NodeChannelStatus::kOk) {
      XLOG(DBG1) << "moq-fabric could not open a channel to node " << node;
      outboundGone(node, handle);
      return;
    }
    outboundChannels_.emplace(handle, OutboundChannel{result.channel_id, node});
    channelHandles_.emplace(result.channel_id, handle);
  });
  if (!queued) {
    // The caller records the handle when this returns, so it learns of the failure later.
    onWorker(controlExecutor(), [node, handle](FabricCore& core) {
      if (core.requests_) {
        core.requests_->onOutboundClosed(node, handle);
      }
    });
  }
  return handle;
}

void FabricCore::outboundGone(uint64_t node, uint64_t handle) {
  onWorker(controlExecutor(), [node, handle](FabricCore& core) {
    if (core.requests_) {
      core.requests_->onOutboundClosed(node, handle);
    }
  });
}

void FabricCore::sendChannel(uint64_t handle, std::shared_ptr<const std::vector<uint8_t>> bytes) {
  const size_t size = bytes->size();
  auto calls = calls_.wlock();
  if (calls->stopped || !manager_) {
    return;
  }
  calls->queuedChannelBytes += size;
  callExec_->add([this, handle, size, bytes = std::move(bytes)] {
    releaseQueued(0, size);
    auto& manager = *manager_;
    auto it = outboundChannels_.find(handle);
    if (it == outboundChannels_.end()) {
      return;
    }
    if (manager.SendToNodeChannel(it->second.id, bytes) != moq::fabric::NodeChannelStatus::kOk) {
      const auto node = it->second.node;
      channelHandles_.erase(it->second.id);
      outboundChannels_.erase(it);
      outboundGone(node, handle);
    }
  });
}

void FabricCore::closeChannel(uint64_t handle, bool reset) {
  post([this, handle, reset](moq::fabric::PeerManager& manager) {
    auto it = outboundChannels_.find(handle);
    if (it == outboundChannels_.end()) {
      return;
    }
    manager.CloseNodeChannel(it->second.id, reset);
    channelHandles_.erase(it->second.id);
    outboundChannels_.erase(it);
  });
}

void FabricCore::stopInboundChannel(uint64_t channelId) {
  post([channelId](moq::fabric::PeerManager& manager) { manager.CloseNodeChannel(channelId); });
}

void FabricCore::OnPeerChannelData(
    std::uint64_t sourceNodeId,
    std::uint64_t channelId,
    moq::fabric::DataType type,
    bool isNewChannel,
    std::shared_ptr<const std::vector<uint8_t>> data
) {
  if (type != moq::fabric::DataType::kControlSignaling &&
      type != moq::fabric::DataType::kFetchNewStream) {
    if (isNewChannel) {
      XLOG(DBG1) << "moq-fabric stopped a channel of an unused type from node " << sourceNodeId;
      stopInboundChannel(channelId);
    }
    return;
  }
  onWorker(
      controlExecutor(),
      [sourceNodeId, channelId, isNewChannel, data = std::move(data)](FabricCore& core) mutable {
        if (core.requests_) {
          core.requests_->onChannelData(sourceNodeId, channelId, isNewChannel, std::move(data));
        } else if (isNewChannel) {
          core.stopInboundChannel(channelId);
        }
      }
  );
}

void FabricCore::OnPeerChannelClosed(std::uint64_t nodeId, std::uint64_t channelId, bool reset) {
  // Through callExec_, which knows the outbound ids. An inbound close reaches the worker
  // after the channel's data, which went there directly.
  post([this, nodeId, channelId, reset](moq::fabric::PeerManager&) {
    if (auto h = channelHandles_.find(channelId); h != channelHandles_.end()) {
      const auto handle = h->second;
      channelHandles_.erase(h);
      outboundChannels_.erase(handle);
      outboundGone(nodeId, handle);
      return;
    }
    onWorker(controlExecutor(), [channelId, reset](FabricCore& core) {
      if (core.requests_) {
        core.requests_->onInboundClosed(channelId, reset);
      }
    });
  });
}

void FabricCore::dispatch(Scope scope, folly::FunctionRef<void(FabricParticipant&)> fn) {
  if (!armed_) {
    return;
  }
  // Participants are added and removed only by queued tasks, never by a handler.
  for (size_t i = 0; i < participants_.size(); ++i) {
    if (participants_[i]->scope() == scope) {
      fn(*participants_[i]);
    }
  }
}

FabricBackend::FabricBackend(
    std::shared_ptr<MoqxRelay> relay,
    std::shared_ptr<FabricCore> core,
    FabricAnnouncer::Scope scope
)
    : relay_(std::move(relay)), core_(std::move(core)), scope_(scope) {}

void FabricBackend::start(folly::EventBase* /*evb*/) {
  // After staging, so a reload does not attach a service that is still staging.
  if (auto relay = relay_.lock()) {
    core_->addRelay(relay, scope_);
  }
}

void FabricBackend::stop() {
  if (auto relay = relay_.lock()) {
    core_->detach(*relay);
  }
}

folly::coro::Task<void> FabricBackend::waitForPeers(folly::Function<bool()> /*routed*/) {
  co_return;
}

ParticipantRouting FabricBackend::routingFor(const ParticipantInfo& info) const {
  return plainRouting(info.routing);
}

folly::coro::Task<void> FabricBackend::visitPeers(PeerVisitor& visitor) const {
  for (const auto& link : co_await core_->links()) {
    visitor.onPeer(link);
  }
}

folly::coro::Task<PeerAdminResult> FabricBackend::executePeerAdminOp(PeerAdminOp op) {
  co_return co_await core_->execute(std::move(op));
}

} // namespace openmoq::moqx
