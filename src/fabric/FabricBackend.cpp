/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricBackend.h"

#include "MoqxRelay.h"
#include "config/PeerEndpoint.h"
#include "relay/PlainRouteCodec.h"

#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/logging/xlog.h>
#include <folly/synchronization/Baton.h>

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace openmoq::moqx {
namespace {

constexpr size_t kMaxPeerTokenBytes = 300;
// A peer name that is larger than this is dropped rather than copied into relay state.
constexpr size_t kMaxNameElements = 64;
constexpr size_t kMaxNameBytes = 4096;
// Version-1 object header is 32 bytes. The payload cap is 1MiB.
constexpr size_t kMaxObjectBytes = (1u << 20) + 4096;
// Objects wait in the call queue while a sequence-file write runs. Control
// calls are not counted and are never dropped.
constexpr size_t kMaxQueuedObjectBytes = 8u << 20;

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
  return library;
}

std::optional<std::vector<std::string>>
namespaceFromBytes(const std::vector<std::vector<uint8_t>>& raw) {
  if (raw.size() > kMaxNameElements) {
    return std::nullopt;
  }
  std::vector<std::string> out;
  out.reserve(raw.size());
  for (const auto& part : raw) {
    if (part.size() > kMaxNameBytes) {
      return std::nullopt;
    }
    out.emplace_back(reinterpret_cast<const char*>(part.data()), part.size());
  }
  return out;
}

// Empty when the name exceeds the peering limits.
std::optional<moq::fabric::TrackName>
fabricName(const std::vector<std::string>& nameSpace, const std::string& track) {
  if (nameSpace.size() > kMaxNameElements || track.size() > kMaxNameBytes) {
    return std::nullopt;
  }
  moq::fabric::TrackName name;
  name.name_space.reserve(nameSpace.size());
  for (const auto& part : nameSpace) {
    if (part.size() > kMaxNameBytes) {
      return std::nullopt;
    }
    name.name_space.emplace_back(part.begin(), part.end());
  }
  name.name.assign(track.begin(), track.end());
  return name;
}

std::optional<moq::fabric::TrackName> fabricName(const moxygen::FullTrackName& ftn) {
  return fabricName(ftn.trackNamespace.trackNamespace, ftn.trackName);
}

std::optional<uint64_t> hashTrack(const moxygen::FullTrackName& ftn) {
  auto name = fabricName(ftn);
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
                       )),
      manager_(std::make_unique<moq::fabric::PeerManager>(libraryConfig(config))) {
  for (const auto& peer : config.peers) {
    if (!peer.metric) {
      continue;
    }
    auto result = manager_->SetPeerMetric(peer.host, peer.port, *peer.metric);
    if (!result.ok) {
      XLOG(WARNING) << "moq-fabric failed to set metric for " << peer.host << ":" << peer.port
                    << ": " << result.message;
    }
  }
  XLOG(INFO) << "moq-fabric listening on UDP " << config.listenPort << " contact=" << config.nodeId
             << " node_id=" << moq::fabric::FormatNodeId(manager_->LocalNodeId())
             << " type=" << nodeTypeName(toLibrary(config.nodeType));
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
}

bool FabricCore::post(Call call) const {
  auto calls = calls_.wlock();
  if (calls->stopped || !manager_) {
    return false;
  }
  callExec_->add([this, call = std::move(call)]() mutable { call(*manager_); });
  return true;
}

bool FabricCore::runAndWait(Call call) const {
  folly::Baton<> done;
  if (!post([&](moq::fabric::PeerManager& manager) {
        call(manager);
        done.post();
      })) {
    return false;
  }
  // shutdown() runs queued calls before it stops, so this is posted.
  done.wait();
  return true;
}

void FabricCore::postSend(
    uint64_t hash,
    uint8_t priority,
    moq::fabric::DataType type,
    uint64_t group,
    uint64_t subgroup,
    std::shared_ptr<const std::vector<uint8_t>> bytes
) {
  const bool datagram = type == moq::fabric::DataType::kDatagram;
  const bool header = datagram || type == moq::fabric::DataType::kNewStream;
  const StreamKey key{hash, group, subgroup};
  const size_t size = bytes->size();
  auto calls = calls_.wlock();
  if (calls->stopped || !manager_) {
    return;
  }
  if (!datagram && !header && calls->resetSubgroups.contains(key)) {
    return;
  }
  if (!datagram && header) {
    calls->resetSubgroups.erase(key);
  }
  if (calls->queuedBytes + size > kMaxQueuedObjectBytes) {
    if (!datagram && calls->resetSubgroups.insert(key).second) {
      callExec_->add([this, hash, group, subgroup] {
        manager_->EndSubgroup(hash, group, subgroup, true);
      });
    }
    return;
  }
  calls->queuedBytes += size;
  const auto ttl = config_.objectTtlMs;
  callExec_->add(
      [this, hash, priority, ttl, type, group, subgroup, size, bytes = std::move(bytes)] {
        calls_.wlock()->queuedBytes -= size;
        manager_->SendData(hash, priority, ttl, type, group, subgroup, bytes);
      }
  );
}

void FabricCore::postEndSubgroup(uint64_t hash, uint64_t group, uint64_t subgroup, bool reset) {
  post([hash, group, subgroup, reset](moq::fabric::PeerManager& manager) {
    manager.EndSubgroup(hash, group, subgroup, reset);
  });
}

std::unordered_set<uint64_t> FabricCore::connectedSessions() const {
  std::unordered_set<uint64_t> sessions;
  runAndWait([&](moq::fabric::PeerManager& manager) {
    for (const auto& peer : manager.Peers()) {
      if (peer.status == moq::fabric::PeerLinkStatus::kConnected && peer.session_id != 0) {
        sessions.insert(peer.session_id);
      }
    }
  });
  return sessions;
}

uint32_t encodingHolders(const std::map<uint8_t, uint32_t>& counts) {
  uint32_t total = 0;
  for (const auto& [encoding, count] : counts) {
    (void)encoding;
    total += count;
  }
  return total;
}

void retainEncoding(std::map<uint8_t, uint32_t>& counts, uint8_t encoding) {
  if (!knownEncoding(encoding)) {
    return;
  }
  ++counts[encoding];
}

bool releaseEncoding(std::map<uint8_t, uint32_t>& counts, uint8_t encoding) {
  auto it = counts.find(encoding);
  if (it == counts.end()) {
    return counts.empty();
  }
  if (--it->second == 0) {
    counts.erase(it);
  }
  return counts.empty();
}

void FabricCore::replayPeerState(
    const std::shared_ptr<MoqxRelay>& relay,
    const std::shared_ptr<FabricParticipant>& participant,
    PeerReplay replay
) {
  if (!relay ||
      (replay.namespaces.empty() && replay.tracks.empty() && replay.subscriptions.empty())) {
    return;
  }
  relay->deferOnRelay([participant, replay = std::move(replay)] {
    for (const auto& ns : replay.namespaces) {
      participant->onNamespace(ns, false);
    }
    for (const auto& ftn : replay.tracks) {
      participant->onTrack(ftn, false);
    }
    for (const auto& ftn : replay.subscriptions) {
      participant->onSubscribe(ftn);
    }
  });
}

FabricCore::PeerReplay FabricCore::peerReplay() const {
  PeerReplay replay;
  for (const auto& ns : activePeerNamespaces_) {
    auto held = peerNamespaceEncodings_.find(ns);
    const uint32_t count =
        held == peerNamespaceEncodings_.end() ? 0 : encodingHolders(held->second.counts);
    for (uint32_t i = 0; i < count; ++i) {
      replay.namespaces.push_back(ns);
    }
  }
  for (const auto& [ftn, hold] : peerTrackEncodings_) {
    const uint32_t count = encodingHolders(hold.counts);
    for (uint32_t i = 0; i < count; ++i) {
      replay.tracks.push_back(ftn);
    }
  }
  for (const auto& [hash, ftn] : peerSubs_) {
    (void)hash;
    replay.subscriptions.push_back(ftn);
  }
  return replay;
}

void FabricCore::addRelay(const std::shared_ptr<MoqxRelay>& relay) {
  if (!relay) {
    return;
  }
  auto participant = std::make_shared<FabricParticipant>(shared_from_this(), relay);
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      participants_.push_back(participant);
      return;
    }
  }
  // arm() attaches the relays it already has and then returns. A service added
  // later, such as by config reload, has to attach itself. attach() is queued
  // before the replay so the participant's executor exists when the namespaces
  // are published.
  participant->attach();
  if (!relay->runsRelayWorkInline()) {
    std::lock_guard<std::mutex> lock(mu_);
    // The replay is on the relay executor before this participant is visible,
    // so a live dispatch cannot queue ahead of it.
    replayPeerState(relay, participant, peerReplay());
    participants_.push_back(participant);
    return;
  }
  // No relay executor: delivery runs inline. Stay invisible until every
  // namespace, track, and peer subscribe still in force has been applied,
  // including one that arrives while an earlier batch is being applied.
  std::map<moxygen::TrackNamespace, uint32_t> appliedNamespaces;
  std::map<moxygen::FullTrackName, uint32_t> appliedTracks;
  std::vector<moxygen::FullTrackName> appliedSubscriptions;
  for (;;) {
    PeerReplay batch;
    {
      std::lock_guard<std::mutex> lock(mu_);
      PeerReplay pending = peerReplay();
      auto take = [](const auto& names, auto& applied, auto& out) {
        std::map<std::decay_t<decltype(names[0])>, uint32_t> want;
        for (const auto& name : names) {
          ++want[name];
        }
        for (const auto& [name, count] : want) {
          for (uint32_t have = applied[name]; have < count; ++have) {
            out.push_back(name);
            ++applied[name];
          }
        }
      };
      take(pending.namespaces, appliedNamespaces, batch.namespaces);
      take(pending.tracks, appliedTracks, batch.tracks);
      for (const auto& ftn : pending.subscriptions) {
        if (std::find(appliedSubscriptions.begin(), appliedSubscriptions.end(), ftn) ==
            appliedSubscriptions.end()) {
          batch.subscriptions.push_back(ftn);
          appliedSubscriptions.push_back(ftn);
        }
      }
      if (batch.namespaces.empty() && batch.tracks.empty() && batch.subscriptions.empty()) {
        participants_.push_back(participant);
        return;
      }
    }
    for (const auto& ns : batch.namespaces) {
      participant->onNamespace(ns, false);
    }
    for (const auto& ftn : batch.tracks) {
      participant->onTrack(ftn, false);
    }
    for (const auto& ftn : batch.subscriptions) {
      participant->onSubscribe(ftn);
    }
  }
}

void FabricCore::arm() {
  bool first = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      armed_ = true;
      first = true;
    }
  }
  if (!first) {
    return;
  }
  // Queue attach before callbacks can run. onTrack spawns publishPeerTrack, and
  // spawn drops the task while executor_ is still null. There is no replay.
  std::vector<std::shared_ptr<FabricParticipant>> participants;
  {
    std::lock_guard<std::mutex> lock(mu_);
    participants = participants_;
  }
  for (const auto& participant : participants) {
    participant->attach();
  }
  if (post([this](moq::fabric::PeerManager& manager) { manager.SetDelegate(this); })) {
    // A session that connected before SetDelegate() raised no OnPeerUp. With
    // peerSessions_ empty, every object is written as the start of a subgroup.
    const auto found = connectedSessions();
    for (const auto sessionId : found) {
      OnPeerUp(sessionId);
    }
    // One that closed before it was added has already raised its OnPeerDown.
    const auto open = connectedSessions();
    for (const auto sessionId : found) {
      if (!open.contains(sessionId)) {
        OnPeerDown(sessionId);
      }
    }
  }
}

void FabricCore::detach(MoqxRelay& relay) {
  std::shared_ptr<FabricParticipant> gone;
  bool last = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    std::erase_if(participants_, [&](const std::shared_ptr<FabricParticipant>& participant) {
      auto held = participant->relay();
      if (held && held.get() == &relay) {
        gone = participant;
        return true;
      }
      return !held;
    });
    last = participants_.empty();
    if (last) {
      armed_ = false;
      writers_.clear();
      readers_.clear();
      peerSubs_.clear();
      pulls_.clear();
      peerSessions_.clear();
      restartStreams_ = false;
    }
  }
  if (gone) {
    gone->detach();
  }
  if (last) {
    post([](moq::fabric::PeerManager& manager) { manager.SetDelegate(nullptr); });
  }
}

void FabricCore::disarm() {
  std::vector<std::shared_ptr<FabricParticipant>> participants;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_ && participants_.empty()) {
      return;
    }
    armed_ = false;
    participants = std::move(participants_);
    writers_.clear();
    readers_.clear();
    peerSubs_.clear();
    pulls_.clear();
    peerSessions_.clear();
    restartStreams_ = false;
  }
  post([](moq::fabric::PeerManager& manager) { manager.SetDelegate(nullptr); });
  for (const auto& participant : participants) {
    participant->detach();
  }
}

std::optional<fabric::FabricStatus> FabricCore::status() const {
  fabric::FabricStatus out;
  out.contact = config_.nodeId;
  out.nodeType = nodeTypeName(toLibrary(config_.nodeType));
  out.nodeMetric = config_.nodeMetric;
  out.listenPort = config_.listenPort;
  if (!runAndWait([&](moq::fabric::PeerManager& manager) {
        out.nodeId = moq::fabric::FormatNodeId(manager.LocalNodeId());
        for (const auto& peer : manager.Peers()) {
          out.peers.push_back(toPeerInfo(peer));
        }
      })) {
    return std::nullopt;
  }
  return out;
}

PeerAdminResult FabricCore::execute(PeerAdminOp op) {
  auto parsed = parsePeerToken(op.peer);
  if (!parsed) {
    return PeerAdminResult{
        .error = PeerAdminResult::Error::Invalid,
        .peer = std::move(op.peer),
        .metric = op.metric,
        .message = "peer must be host:port: " + parsed.error()
    };
  }
  if (op.kind == PeerAdminOp::Kind::SetMetric && !op.metric) {
    return PeerAdminResult{
        .error = PeerAdminResult::Error::Invalid,
        .peer = std::move(op.peer),
        .message = "metric is required"
    };
  }
  fabric::PeerCommandResult result;
  const bool ran = runAndWait([&](moq::fabric::PeerManager& manager) {
    const auto& [host, port] = *parsed;
    switch (op.kind) {
    case PeerAdminOp::Kind::Add:
      result = toCommand(manager.AddPeer(host, port, op.metric));
      break;
    case PeerAdminOp::Kind::Remove:
      result = toCommand(manager.RemovePeer(host, port));
      break;
    case PeerAdminOp::Kind::Restart:
      result = toCommand(manager.RestartPeer(host, port));
      break;
    case PeerAdminOp::Kind::SetMetric:
      result = toCommand(manager.SetPeerMetric(host, port, *op.metric));
      break;
    }
  });
  if (!ran) {
    return PeerAdminResult{
        .error = PeerAdminResult::Error::Invalid,
        .peer = std::move(op.peer),
        .metric = op.metric,
        .message = "moq-fabric is not running"
    };
  }
  const auto& host = result.host.empty() ? parsed->host : result.host;
  const auto port = result.port == 0 ? parsed->port : result.port;
  return PeerAdminResult{
      .error = errorFor(result),
      .peer = moqPeerToken(host, port),
      .metric = result.metric ? result.metric : op.metric,
      .message = std::move(result.message),
      .action = std::move(result.action)
  };
}

std::vector<PeerLink> FabricCore::links() const {
  auto current = status();
  if (!current) {
    return {};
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
  return out;
}

std::optional<uint8_t> FabricCore::encodingFor(
    const moxygen::FullTrackName& ftn,
    const std::map<moxygen::FullTrackName, uint8_t>& tracks,
    const std::map<moxygen::TrackNamespace, uint8_t>& namespaces
) const {
  if (auto it = tracks.find(ftn); it != tracks.end()) {
    return it->second;
  }
  std::optional<uint8_t> found;
  size_t best = 0;
  for (const auto& [ns, encoding] : namespaces) {
    if (ftn.trackNamespace.startsWith(ns) && ns.trackNamespace.size() >= best) {
      best = ns.trackNamespace.size();
      found = encoding;
    }
  }
  return found;
}

std::optional<uint8_t> FabricCore::encodingForPeer(const moxygen::FullTrackName& ftn) const {
  if (auto it = peerTrackEncodings_.find(ftn); it != peerTrackEncodings_.end()) {
    if (it->second.counts.size() == 1) {
      return it->second.counts.begin()->first;
    }
    if (!it->second.counts.empty()) {
      return std::nullopt;
    }
  }
  std::optional<uint8_t> found;
  size_t best = 0;
  for (const auto& [ns, hold] : peerNamespaceEncodings_) {
    if (hold.counts.size() != 1 || !ftn.trackNamespace.startsWith(ns) ||
        ns.trackNamespace.size() < best) {
      continue;
    }
    best = ns.trackNamespace.size();
    found = hold.counts.begin()->first;
  }
  return found;
}

void FabricCore::announceNamespace(const moxygen::TrackNamespace& ns, uint8_t encoding) {
  if (!knownEncoding(encoding)) {
    XLOG(WARNING) << "moq-fabric dropped a namespace announce with an unknown encoding";
    return;
  }
  std::lock_guard<std::mutex> lock(mu_);
  auto& publications = localNamespacePublications_[ns];
  const bool first = publications == 0;
  ++publications;
  if (!first) {
    return;
  }
  localNamespaces_.emplace(ns, encoding);
  if (auto name = fabricName(ns.trackNamespace, "")) {
    post([name = std::move(*name), encoding](moq::fabric::PeerManager& manager) {
      manager.Announce(
          name,
          moq::fabric::Announcement::kNamespace,
          static_cast<moq::fabric::Encoding>(encoding)
      );
    });
  }
}

void FabricCore::withdrawNamespace(const moxygen::TrackNamespace& ns) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = localNamespacePublications_.find(ns);
  if (it == localNamespacePublications_.end() || it->second == 0) {
    return;
  }
  if (--it->second > 0) {
    return;
  }
  localNamespacePublications_.erase(it);
  localNamespaces_.erase(ns);
  if (auto name = fabricName(ns.trackNamespace, "")) {
    post([name = std::move(*name)](moq::fabric::PeerManager& manager) {
      manager.Withdraw(name, moq::fabric::Announcement::kNamespace);
    });
  }
}

void FabricCore::announceTrack(const moxygen::FullTrackName& ftn, uint8_t encoding) {
  if (!knownEncoding(encoding)) {
    XLOG(WARNING) << "moq-fabric dropped a track announce with an unknown encoding";
    return;
  }
  std::lock_guard<std::mutex> lock(mu_);
  auto& publications = localTrackPublications_[ftn];
  const bool first = publications == 0;
  ++publications;
  if (first) {
    localTracks_.emplace(ftn, encoding);
  }
  // A second service publishing the same name keeps the announcement already sent.
  // The command is queued before the lock is released, so a withdraw cannot pass it.
  auto name = first ? fabricName(ftn) : std::nullopt;
  if (name) {
    post([name = std::move(*name), encoding](moq::fabric::PeerManager& manager) {
      manager.Announce(
          name,
          moq::fabric::Announcement::kTrack,
          static_cast<moq::fabric::Encoding>(encoding)
      );
    });
  }
}

void FabricCore::withdrawTrack(const moxygen::FullTrackName& ftn) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = localTrackPublications_.find(ftn);
  if (it == localTrackPublications_.end()) {
    return;
  }
  if (it->second > 1) {
    --it->second;
    // Another publication is still using the announcement and its open streams.
    return;
  }
  localTrackPublications_.erase(it);
  localTracks_.erase(ftn);
  // The replacement publish can reuse this group before the old subgroup
  // closes. Drop the writer so the next object is a new stream, then withdraw.
  // Both commands are queued before the lock is released.
  auto name = fabricName(ftn);
  if (!name) {
    return;
  }
  const auto hash = moq::fabric::PeerManager::HashTrack(*name);
  for (auto writer = writers_.begin(); writer != writers_.end();) {
    if (writer->first.hash != hash) {
      ++writer;
      continue;
    }
    postEndSubgroup(hash, writer->first.group, writer->first.subgroup, true);
    writer = writers_.erase(writer);
  }
  post([name = std::move(*name)](moq::fabric::PeerManager& manager) {
    manager.Withdraw(name, moq::fabric::Announcement::kTrack);
  });
}

void FabricCore::sendObject(const moxygen::FullTrackName& ftn, FabricObject object) {
  auto hash = hashTrack(ftn);
  if (!hash) {
    return;
  }
  std::optional<std::vector<uint8_t>> encoded;
  auto kind = moq::fabric::DataType::kDatagram;
  bool finish = false;
  bool resetStream = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      return;
    }
    const auto encoding = encodingFor(ftn, localTracks_, localNamespaces_);
    const auto version = encoding ? moqtVersion(*encoding) : std::nullopt;
    if (!version) {
      XLOG(WARNING) << "moq-fabric dropped an object with no publish encoding";
      return;
    }
    if (object.datagram) {
      encoded = encodeFabricDatagram(moqtTrackAlias(*hash, *version), object, *version);
    } else {
      StreamKey key{*hash, object.group, object.subgroup};
      // No live session owns the previous stream. Keep encoding this subgroup
      // as a new stream until one is actually open again.
      if (restartStreams_ || peerSessions_.empty()) {
        writers_.erase(key);
      }
      auto it = writers_.find(key);
      const bool start = it == writers_.end();
      if (start) {
        it = writers_
                 .emplace(
                     key,
                     std::make_unique<FabricSubgroupWriter>(
                         moqtTrackAlias(*hash, *version),
                         *version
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
        if (start && peerSessions_.empty()) {
          writers_.erase(key);
        } else if (start) {
          restartStreams_ = false;
        }
        if (object.lastInGroup) {
          writers_.erase(key);
          finish = true;
        }
      }
    }
  }
  if (resetStream) {
    XLOG(WARNING) << "moq-fabric reset a subgroup after an object failed to encode";
    postEndSubgroup(*hash, object.group, object.subgroup, true);
    return;
  }
  if (!encoded || encoded->empty()) {
    XLOG(WARNING) << "moq-fabric dropped an object that could not be encoded";
    return;
  }
  if (encoded->size() > kMaxObjectBytes) {
    XLOG(WARNING) << "moq-fabric dropped an outbound object that exceeds the size limit";
    return;
  }
  postSend(
      *hash,
      object.priority,
      kind,
      object.group,
      object.subgroup,
      std::make_shared<const std::vector<uint8_t>>(std::move(*encoded))
  );
  if (finish) {
    postEndSubgroup(*hash, object.group, object.subgroup, false);
  }
}

void FabricCore::endSubgroup(
    const moxygen::FullTrackName& ftn,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  auto hash = hashTrack(ftn);
  if (!hash) {
    return;
  }
  bool open = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    open = writers_.erase(StreamKey{*hash, group, subgroup}) > 0;
  }
  if (!open) {
    return;
  }
  postEndSubgroup(*hash, group, subgroup, reset);
}

void FabricCore::subscribeTrack(const moxygen::FullTrackName& ftn) {
  auto name = fabricName(ftn);
  if (!name) {
    XLOG(WARNING) << "moq-fabric dropped a subscribe that exceeds name limits";
    return;
  }
  const auto hash = moq::fabric::PeerManager::HashTrack(*name);
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      return;
    }
    auto& pull = pulls_[hash];
    const bool first = pull.holders == 0;
    if (first) {
      pull.ftn = ftn;
      pull.generation = ++nextPullGeneration_;
    }
    ++pull.holders;
    if (!first) {
      return;
    }
    // Queued before the lock is released, so a later unsubscribe cannot run first.
    moq::fabric::SubscribeParams params;
    params.priority = moxygen::kDefaultPriority;
    params.forward = 1;
    params.delivery_timeout_ms = config_.objectTtlMs;
    params.expires_ms = config_.objectTtlMs;
    post([name = std::move(*name), params](moq::fabric::PeerManager& manager) {
      manager.Subscribe(name, params);
    });
  }
}

void FabricCore::unsubscribeTrack(const moxygen::FullTrackName& ftn) {
  auto hash = hashTrack(ftn);
  if (!hash) {
    return;
  }
  struct ResetStream {
    uint64_t sessionId{0};
    uint64_t streamId{0};
    uint64_t pullGeneration{0};
  };
  std::vector<ResetStream> reset;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = pulls_.find(*hash);
    if (it == pulls_.end() || it->second.holders == 0) {
      return;
    }
    if (--it->second.holders > 0) {
      return;
    }
    // The peer may still close the stream. Drop the reader now, and reset the
    // subgroup that header already opened. A later pull uses a new generation.
    for (auto reader = readers_.begin(); reader != readers_.end();) {
      if (reader->first.hash != *hash) {
        ++reader;
        continue;
      }
      reset.push_back(ResetStream{
          reader->first.sessionId,
          reader->first.streamId,
          reader->second.pullGeneration
      });
      reader = readers_.erase(reader);
    }
    pulls_.erase(it);
    post([hash = *hash](moq::fabric::PeerManager& manager) { manager.Unsubscribe(hash); });
  }
  for (const auto& stream : reset) {
    dispatch(
        [ftn, stream](FabricParticipant& participant) {
          participant.finishIngress(
              ftn,
              stream.sessionId,
              stream.streamId,
              true,
              stream.pullGeneration,
              true
          );
        },
        true
    );
  }
}

void FabricCore::OnPeerUp(std::uint64_t sessionId) {
  XLOG(INFO) << "moq-fabric session up id=" << sessionId;
  if (sessionId == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(mu_);
  peerSessions_.insert(sessionId);
}

void FabricCore::OnPeerDown(std::uint64_t sessionId) {
  XLOG(INFO) << "moq-fabric session down id=" << sessionId;
  struct OpenStream {
    moxygen::FullTrackName ftn;
    uint64_t sessionId{0};
    uint64_t streamId{0};
    uint64_t pullGeneration{0};
  };
  std::vector<OpenStream> open;
  bool last = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (sessionId == 0) {
      // The dialer drops the connection before the id can be read. With one
      // session, that was the only peer. With several, the other sessions are
      // still named and keep their streams.
      if (peerSessions_.size() <= 1) {
        peerSessions_.clear();
      }
    } else {
      peerSessions_.erase(sessionId);
    }
    last = peerSessions_.empty();
    if (last) {
      // Every remaining subgroup belonged to a session that is gone. The next
      // object on each one has to carry the subgroup header on a new stream.
      restartStreams_ = true;
      writers_.clear();
    }
    for (auto it = readers_.begin(); it != readers_.end();) {
      // A named session closes only its own streams. Stream ids are reused by
      // the sessions that are still up. Session id 0 cannot be matched, so
      // those streams stay until this node has no session left.
      const bool drop = last || (sessionId != 0 && it->first.sessionId == sessionId);
      if (!drop) {
        ++it;
        continue;
      }
      auto pull = pulls_.find(it->first.hash);
      if (pull != pulls_.end()) {
        open.push_back(OpenStream{
            pull->second.ftn,
            it->first.sessionId,
            it->first.streamId,
            it->second.pullGeneration
        });
      }
      it = readers_.erase(it);
    }
  }
  if (!open.empty()) {
    XLOG(INFO) << "moq-fabric closed " << open.size()
               << (last ? " ingress streams after the last peer session"
                        : " ingress streams from a closed peer session");
  }
  for (const auto& stream : open) {
    dispatch(
        [stream](FabricParticipant& participant) {
          participant.finishIngress(
              stream.ftn,
              stream.sessionId,
              stream.streamId,
              true,
              stream.pullGeneration
          );
        },
        true
    );
  }
}

void FabricCore::OnPeerNamespace(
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
  onNamespace(std::move(*parsed), static_cast<uint8_t>(encoding), withdrawn);
}

void FabricCore::OnPeerTrack(
    const moq::fabric::TrackName& name,
    moq::fabric::Encoding encoding,
    bool withdrawn
) {
  auto parsed = namespaceFromBytes(name.name_space);
  if (!parsed || name.name.size() > kMaxNameBytes) {
    XLOG(WARNING) << "moq-fabric dropped a track that exceeds name limits";
    return;
  }
  if (!knownEncoding(static_cast<uint8_t>(encoding))) {
    XLOG(WARNING) << "moq-fabric ignored a track announce with an unsupported draft";
    return;
  }
  onTrack(
      std::move(*parsed),
      std::string(name.name.begin(), name.name.end()),
      static_cast<uint8_t>(encoding),
      withdrawn
  );
}

void FabricCore::OnPeerSubscribe(
    const moq::fabric::TrackName& name,
    std::uint64_t trackHash,
    const moq::fabric::SubscribeParams& /*params*/
) {
  auto parsed = namespaceFromBytes(name.name_space);
  if (!parsed || name.name.size() > kMaxNameBytes) {
    XLOG(WARNING) << "moq-fabric dropped a subscribe that exceeds name limits";
    return;
  }
  onSubscribe(std::move(*parsed), std::string(name.name.begin(), name.name.end()), trackHash);
}

void FabricCore::onNamespace(std::vector<std::string> nameSpace, uint8_t encoding, bool withdrawn) {
  moxygen::TrackNamespace ns{std::move(nameSpace)};
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (withdrawn) {
      auto held = peerNamespaceEncodings_.find(ns);
      const bool gone =
          held == peerNamespaceEncodings_.end() || releaseEncoding(held->second.counts, encoding);
      if (held != peerNamespaceEncodings_.end() && gone) {
        peerNamespaceEncodings_.erase(held);
      }
      if (gone) {
        std::erase(activePeerNamespaces_, ns);
      }
    } else {
      retainEncoding(peerNamespaceEncodings_[ns].counts, encoding);
      if (std::find(activePeerNamespaces_.begin(), activePeerNamespaces_.end(), ns) ==
          activePeerNamespaces_.end()) {
        activePeerNamespaces_.push_back(ns);
      }
    }
  }
  dispatch([ns = std::move(ns), withdrawn](FabricParticipant& participant) {
    participant.onNamespace(ns, withdrawn);
  });
}

void FabricCore::onTrack(
    std::vector<std::string> nameSpace,
    std::string track,
    uint8_t encoding,
    bool withdrawn
) {
  moxygen::FullTrackName ftn{moxygen::TrackNamespace{std::move(nameSpace)}, std::move(track)};
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (withdrawn) {
      auto held = peerTrackEncodings_.find(ftn);
      if (held != peerTrackEncodings_.end() && releaseEncoding(held->second.counts, encoding)) {
        peerTrackEncodings_.erase(held);
      }
    } else {
      retainEncoding(peerTrackEncodings_[ftn].counts, encoding);
    }
  }
  dispatch([ftn = std::move(ftn), withdrawn](FabricParticipant& participant) {
    participant.onTrack(ftn, withdrawn);
  });
}

void FabricCore::onSubscribe(
    std::vector<std::string> nameSpace,
    std::string track,
    uint64_t trackHash
) {
  // forward=0 is still a subscriber. LAPS resumes a paused publisher for every
  // peer subscribe. Dropping forward=0 left PUBLISH_OK forward=false in place,
  // so the publisher never wrote the objects the peering session would send.
  moxygen::FullTrackName ftn{moxygen::TrackNamespace{std::move(nameSpace)}, std::move(track)};
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      return;
    }
    peerSubs_[trackHash] = ftn;
  }
  dispatch([ftn](FabricParticipant& participant) { participant.onSubscribe(ftn); });
}

void FabricCore::OnPeerUnsubscribe(std::uint64_t trackHash, bool subscribersRemain) {
  if (subscribersRemain) {
    return;
  }
  moxygen::FullTrackName ftn;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = peerSubs_.find(trackHash);
    if (it == peerSubs_.end()) {
      return;
    }
    ftn = it->second;
    peerSubs_.erase(it);
  }
  dispatch([ftn](FabricParticipant& participant) { participant.onUnsubscribe(ftn); });
}

void FabricCore::OnPeerData(
    std::uint64_t sessionId,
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
  const auto& bytes = *data;
  moxygen::FullTrackName ftn;
  std::optional<FabricObject> datagram;
  std::vector<FabricStreamReader::Event> events;
  bool broken = false;
  uint64_t pullGeneration = 0;
  std::optional<uint64_t> replacedGeneration;
  std::optional<uint64_t> brokenGeneration;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      return;
    }
    auto it = pulls_.find(trackHash);
    if (it == pulls_.end()) {
      return;
    }
    ftn = it->second.ftn;
    pullGeneration = it->second.generation;
    const auto encoding = encodingForPeer(ftn);
    const auto version = encoding ? moqtVersion(*encoding) : std::nullopt;
    if (!version) {
      XLOG(WARNING) << "moq-fabric dropped peer data with no announce encoding";
      return;
    }
    if (!streamId) {
      datagram = decodeFabricDatagram(bytes.data(), bytes.size(), *version);
      if (!datagram) {
        XLOG(WARNING) << "moq-fabric dropped a datagram that could not be decoded";
        return;
      }
    } else {
      const ReaderKey key{sessionId, trackHash, *streamId};
      if (isNewStream) {
        auto existing = readers_.find(key);
        if (existing != readers_.end()) {
          replacedGeneration = existing->second.pullGeneration;
        }
        readers_[key] =
            IngressReader{std::make_unique<FabricStreamReader>(*version), pullGeneration, ftn};
      }
      auto reader = readers_.find(key);
      if (reader == readers_.end()) {
        XLOG(WARNING) << "moq-fabric dropped stream bytes with no open stream";
        return;
      }
      if (!reader->second.parser->ingest(data, false)) {
        brokenGeneration = reader->second.pullGeneration;
        readers_.erase(reader);
        broken = true;
        XLOG(WARNING) << "moq-fabric dropped a stream that could not be decoded";
      } else {
        events = reader->second.parser->take();
      }
    }
  }
  if (streamId && replacedGeneration) {
    const uint64_t id = *streamId;
    const uint64_t generation = *replacedGeneration;
    dispatch(
        [ftn, sessionId, id, generation](FabricParticipant& participant) {
          participant.finishIngress(ftn, sessionId, id, true, generation);
        },
        true
    );
  }
  if (streamId && brokenGeneration && brokenGeneration != replacedGeneration) {
    const uint64_t id = *streamId;
    const uint64_t generation = *brokenGeneration;
    dispatch(
        [ftn, sessionId, id, generation](FabricParticipant& participant) {
          participant.finishIngress(ftn, sessionId, id, true, generation);
        },
        true
    );
  }
  if (broken) {
    return;
  }
  if (datagram) {
    dispatch(
        [ftn, object = std::move(*datagram)](FabricParticipant& participant) {
          participant.deliverObject(ftn, object);
        },
        true
    );
  }
  if (!streamId) {
    return;
  }
  const uint64_t id = *streamId;
  for (auto& event : events) {
    dispatch(
        [ftn, sessionId, id, pullGeneration, event = std::move(event)](
            FabricParticipant& participant
        ) { participant.acceptEvent(ftn, sessionId, id, event, pullGeneration); },
        true
    );
  }
}

void FabricCore::OnPeerStreamClosed(
    std::uint64_t sessionId,
    std::uint64_t trackHash,
    std::uint64_t streamId,
    bool reset
) {
  moxygen::FullTrackName ftn;
  std::vector<FabricStreamReader::Event> events;
  uint64_t pullGeneration = 0;
  bool known = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      return;
    }
    auto reader = readers_.find(ReaderKey{sessionId, trackHash, streamId});
    if (reader == readers_.end()) {
      return;
    }
    pullGeneration = reader->second.pullGeneration;
    ftn = reader->second.ftn;
    auto it = pulls_.find(trackHash);
    // The last pull already ended. Drop the reader and do not deliver the
    // tail into a pull that was acquired later. Still reset this generation.
    if (it == pulls_.end()) {
      readers_.erase(reader);
      reset = true;
      known = true;
    } else {
      known = true;
      const bool parsed = !reset && reader->second.parser->ingest(nullptr, 0, true);
      if (parsed) {
        events = reader->second.parser->take();
      } else if (!reset) {
        reset = true;
      }
      readers_.erase(reader);
    }
  }
  if (!known) {
    return;
  }
  if (reset) {
    dispatch(
        [ftn, sessionId, streamId, pullGeneration](FabricParticipant& participant) {
          participant.finishIngress(ftn, sessionId, streamId, true, pullGeneration);
        },
        true
    );
    return;
  }
  for (auto& event : events) {
    dispatch(
        [ftn, sessionId, streamId, pullGeneration, event = std::move(event)](
            FabricParticipant& participant
        ) { participant.acceptEvent(ftn, sessionId, streamId, event, pullGeneration); },
        true
    );
  }
  dispatch(
      [ftn, sessionId, streamId, pullGeneration](FabricParticipant& participant) {
        participant.finishIngress(ftn, sessionId, streamId, false, pullGeneration);
      },
      true
  );
}

void FabricCore::dispatch(std::function<void(FabricParticipant&)> fn, bool delivery) {
  // One shared callback so an object payload is not copied once per service.
  auto shared = std::make_shared<std::function<void(FabricParticipant&)>>(std::move(fn));
  std::vector<std::shared_ptr<FabricParticipant>> participants;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!armed_) {
      return;
    }
    participants = participants_;
  }
  for (const auto& participant : participants) {
    auto relay = participant->relay();
    if (!relay) {
      continue;
    }
    // Local-forwarder ingress is owned by the publisher executor. Control
    // events stay on relayExec_.
    if (delivery &&
        participant->postPublisher([participant, shared] { (*shared)(*participant); })) {
      continue;
    }
    relay->deferOnRelay([participant, shared] { (*shared)(*participant); });
  }
}

FabricBackend::FabricBackend(std::shared_ptr<MoqxRelay> relay, std::shared_ptr<FabricCore> core)
    : relay_(std::move(relay)), core_(std::move(core)) {}

void FabricBackend::start(folly::EventBase* /*evb*/) {
  core_->arm();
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
  for (const auto& link : core_->links()) {
    visitor.onPeer(link);
  }
  co_return;
}

folly::coro::Task<PeerAdminResult> FabricBackend::executePeerAdminOp(PeerAdminOp op) {
  co_return core_->execute(std::move(op));
}

} // namespace openmoq::moqx
