/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "peering/MoqPeeringRuntime.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <thread>
#include <tuple>
#include <utility>

#include <moq/fabric/peer_manager.h>

#if defined(__APPLE__)
#include <pthread.h>
#endif

namespace openmoq::moqx::peering {
namespace {

std::atomic<PeeringLogFn> gLogger{nullptr};

bool supportedMoqtEncoding(uint8_t encoding) {
  return encoding == 16 || encoding == 18 || encoding == 22;
}

void emitLog(PeeringLogLevel level, std::string message) {
  if (message.size() > 512) {
    message.resize(512);
  }
  for (char& c : message) {
    if (c == '\n' || c == '\r') {
      c = ' ';
    }
  }
  if (PeeringLogFn fn = gLogger.load(std::memory_order_acquire)) {
    fn(level, message.c_str());
  }
}

// Matches the default written into resolved config when node_metric is omitted.
static_assert(
    moq::fabric::kDefaultNodeMetric == 100,
    "MoqPeeringConfig::nodeMetric default must match moq-fabric"
);

moq::fabric::NodeType toLibrary(config::MoqPeeringNodeType type) {
  switch (type) {
  case config::MoqPeeringNodeType::Via:
    return moq::fabric::NodeType::kVia;
  case config::MoqPeeringNodeType::Edge:
    return moq::fabric::NodeType::kEdge;
  case config::MoqPeeringNodeType::Stub:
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

const char* nodeTypeName(config::MoqPeeringNodeType type) {
  return nodeTypeName(toLibrary(type));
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

PeerInfo toPeerInfo(const moq::fabric::PeerSnapshot& peer) {
  PeerInfo info;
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

PeerCommandResult toCommand(const moq::fabric::PeerAdminResult& result) {
  PeerCommandResult out;
  out.ok = result.ok;
  out.host = result.host;
  out.port = result.port;
  out.metric = result.metric;
  out.action = result.action;
  out.message = result.message;
  return out;
}

// A peer name that is larger than this is dropped rather than copied into relay state.
constexpr size_t kMaxNameElements = 64;
constexpr size_t kMaxNameBytes = 4096;
// Version-1 object header is 32 bytes. The payload cap is 1MiB.
constexpr size_t kMaxObjectBytes = (1u << 20) + 4096;
// Object closures wait here while a sequence-file write runs. Control commands
// are not counted and are never dropped.
constexpr size_t kMaxQueuedObjectBytes = 8u << 20;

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

std::optional<moq::fabric::TrackName>
trackFromStrings(const std::vector<std::string>& nameSpace, const std::string& track) {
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

} // namespace

struct RuntimeState;

class RelayDelegate : public moq::fabric::Delegate {
public:
  explicit RelayDelegate(RuntimeState* state) : state_(state) {}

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
  RuntimeState* state_;
};

struct RuntimeState {
  config::MoqPeeringConfig config;
  std::atomic<PeeringEvents*> events{nullptr};
  RelayDelegate delegate;
  std::unique_ptr<moq::fabric::PeerManager> manager;
  mutable std::mutex mu;
  // Subscribe and unsubscribe write a sequence file. That work stays off the
  // relay executor, and object sends use the same queue so they are not stuck
  // behind the write on the relay thread. One thread keeps each track in order.
  struct Call {
    std::function<void(moq::fabric::PeerManager&)> fn;
    size_t bytes{0};
  };
  struct SubgroupKey {
    uint64_t hash{0};
    uint64_t group{0};
    uint64_t subgroup{0};
    bool operator<(const SubgroupKey& other) const {
      return std::tie(hash, group, subgroup) < std::tie(other.hash, other.group, other.subgroup);
    }
  };
  std::mutex callMu;
  std::condition_variable callCv;
  std::queue<Call> callQueue;
  size_t queuedBytes{0};
  // A dropped object leaves the subgroup reset until the next header.
  std::set<SubgroupKey> resetSubgroups;
  bool callStop{false};
  std::thread calls;

  explicit RuntimeState(config::MoqPeeringConfig cfg) : config(std::move(cfg)), delegate(this) {
    calls = std::thread([this] { runCalls(); });
  }

  void enqueue(std::function<void(moq::fabric::PeerManager&)> fn, size_t bytes = 0) {
    {
      std::lock_guard<std::mutex> lock(callMu);
      if (callStop) {
        return;
      }
      queuedBytes += bytes;
      callQueue.push(Call{std::move(fn), bytes});
    }
    callCv.notify_one();
  }

  // Caller does not hold callMu. A full queue drops this object. A stream drop
  // resets that subgroup once; later objects wait for a new header.
  void enqueueSend(
      std::function<void(moq::fabric::PeerManager&)> send,
      std::function<void(moq::fabric::PeerManager&)> reset,
      size_t bytes,
      bool header,
      bool datagram,
      SubgroupKey key
  ) {
    {
      std::lock_guard<std::mutex> lock(callMu);
      if (callStop) {
        return;
      }
      if (!datagram && !header && resetSubgroups.contains(key)) {
        return;
      }
      if (!datagram && header) {
        resetSubgroups.erase(key);
      }
      if (queuedBytes + bytes > kMaxQueuedObjectBytes) {
        if (!datagram && resetSubgroups.insert(key).second) {
          callQueue.push(Call{std::move(reset), 0});
          callCv.notify_one();
        }
        return;
      }
      queuedBytes += bytes;
      callQueue.push(Call{std::move(send), bytes});
    }
    callCv.notify_one();
  }

  void drainCalls() {
    {
      std::lock_guard<std::mutex> lock(callMu);
      callStop = true;
    }
    callCv.notify_one();
    if (calls.joinable()) {
      calls.join();
    }
  }

  void runCalls() {
#if defined(__APPLE__)
    pthread_setname_np("moqx-fabric-api");
#endif
    for (;;) {
      std::function<void(moq::fabric::PeerManager&)> fn;
      {
        std::unique_lock<std::mutex> lock(callMu);
        callCv.wait(lock, [&] { return callStop || !callQueue.empty(); });
        if (callQueue.empty()) {
          return;
        }
        auto call = std::move(callQueue.front());
        callQueue.pop();
        queuedBytes -= call.bytes;
        fn = std::move(call.fn);
      }
      std::lock_guard<std::mutex> lock(mu);
      if (manager && fn) {
        fn(*manager);
      }
    }
  }
};

void RelayDelegate::OnPeerUp(std::uint64_t sessionId) {
  emitLog(PeeringLogLevel::Info, "moq-fabric session up id=" + std::to_string(sessionId));
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onPeerUp(sessionId);
  }
}

void RelayDelegate::OnPeerDown(std::uint64_t sessionId) {
  emitLog(PeeringLogLevel::Info, "moq-fabric session down id=" + std::to_string(sessionId));
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onPeerDown(sessionId);
  }
}

void RelayDelegate::OnPeerNamespace(
    const std::vector<std::vector<uint8_t>>& nameSpace,
    moq::fabric::Encoding encoding,
    bool withdrawn
) {
  auto parsed = namespaceFromBytes(nameSpace);
  if (!parsed) {
    emitLog(PeeringLogLevel::Warning, "moq-fabric dropped a namespace that exceeds name limits");
    return;
  }
  if (!supportedMoqtEncoding(static_cast<uint8_t>(encoding))) {
    emitLog(
        PeeringLogLevel::Warning,
        "moq-fabric ignored a namespace announce with an unsupported draft"
    );
    return;
  }
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onNamespace(std::move(*parsed), static_cast<uint8_t>(encoding), withdrawn);
  }
}

void RelayDelegate::OnPeerTrack(
    const moq::fabric::TrackName& name,
    moq::fabric::Encoding encoding,
    bool withdrawn
) {
  auto parsed = namespaceFromBytes(name.name_space);
  if (!parsed || name.name.size() > kMaxNameBytes) {
    emitLog(PeeringLogLevel::Warning, "moq-fabric dropped a track that exceeds name limits");
    return;
  }
  if (!supportedMoqtEncoding(static_cast<uint8_t>(encoding))) {
    emitLog(
        PeeringLogLevel::Warning,
        "moq-fabric ignored a track announce with an unsupported draft"
    );
    return;
  }
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onTrack(
        std::move(*parsed),
        std::string(reinterpret_cast<const char*>(name.name.data()), name.name.size()),
        static_cast<uint8_t>(encoding),
        withdrawn
    );
  }
}

void RelayDelegate::OnPeerSubscribe(
    const moq::fabric::TrackName& name,
    std::uint64_t trackHash,
    const moq::fabric::SubscribeParams& params
) {
  auto parsed = namespaceFromBytes(name.name_space);
  if (!parsed || name.name.size() > kMaxNameBytes) {
    emitLog(PeeringLogLevel::Warning, "moq-fabric dropped a subscribe that exceeds name limits");
    return;
  }
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onSubscribe(
        std::move(*parsed),
        std::string(reinterpret_cast<const char*>(name.name.data()), name.name.size()),
        trackHash,
        params.priority,
        params.forward
    );
  }
}

void RelayDelegate::OnPeerUnsubscribe(std::uint64_t trackHash, bool subscribersRemain) {
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onUnsubscribe(trackHash, subscribersRemain);
  }
}

void RelayDelegate::OnPeerData(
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
    emitLog(PeeringLogLevel::Warning, "moq-fabric dropped an object that exceeds the size limit");
    return;
  }
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onData(
        sessionId,
        trackHash,
        isNewStream,
        streamId,
        std::vector<uint8_t>(data->begin(), data->end())
    );
  }
}

void RelayDelegate::OnPeerStreamClosed(
    std::uint64_t sessionId,
    std::uint64_t trackHash,
    std::uint64_t streamId,
    bool reset
) {
  if (PeeringEvents* events = state_->events.load(std::memory_order_acquire)) {
    events->onStreamClosed(sessionId, trackHash, streamId, reset);
  }
}

void announce(
    RuntimeState& state,
    const std::vector<std::string>& nameSpace,
    const std::string& track,
    moq::fabric::Announcement kind,
    moq::fabric::Encoding encoding,
    bool withdraw
) {
  auto name = trackFromStrings(nameSpace, track);
  if (!name) {
    emitLog(PeeringLogLevel::Warning, "moq-fabric dropped a local name that exceeds name limits");
    return;
  }
  if (!supportedMoqtEncoding(static_cast<uint8_t>(encoding))) {
    emitLog(PeeringLogLevel::Warning, "moq-fabric dropped an announce with an unsupported draft");
    return;
  }
  // The delegate must not call back into the runtime. It only schedules relay work.
  state.enqueue(
      [name = std::move(*name), kind, encoding, withdraw](moq::fabric::PeerManager& manager) {
        if (withdraw) {
          manager.Withdraw(name, kind);
        } else {
          manager.Announce(name, kind, encoding);
        }
      }
  );
}

struct MoqPeeringRuntime::Impl {
  RuntimeState state;

  explicit Impl(config::MoqPeeringConfig cfg) : state(std::move(cfg)) {}

  ~Impl() {
    state.events.store(nullptr, std::memory_order_release);
    // Finish subscribe and object calls before the manager is destroyed.
    state.drainCalls();
    std::lock_guard<std::mutex> lock(state.mu);
    if (state.manager) {
      // In-flight callbacks may still finish. The manager joins its threads
      // before the delegate, which is a member destroyed after this body.
      state.manager->SetDelegate(nullptr);
      state.manager.reset();
    }
  }
};

void MoqPeeringRuntime::setLogger(PeeringLogFn fn) {
  gLogger.store(fn, std::memory_order_release);
}

MoqPeeringRuntime::MoqPeeringRuntime(const config::MoqPeeringConfig& config)
    : impl_(std::make_unique<Impl>(config)) {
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

  impl_->state.manager = std::make_unique<moq::fabric::PeerManager>(library);
  impl_->state.manager->SetDelegate(&impl_->state.delegate);

  for (const auto& peer : config.peers) {
    if (!peer.metric) {
      continue;
    }
    auto result = impl_->state.manager->SetPeerMetric(peer.host, peer.port, *peer.metric);
    if (!result.ok) {
      emitLog(
          PeeringLogLevel::Warning,
          "moq-fabric failed to set metric for " + peer.host + ":" + std::to_string(peer.port) +
              ": " + result.message
      );
    }
  }

  emitLog(
      PeeringLogLevel::Info,
      "moq-fabric listening on UDP " + std::to_string(config.listenPort) +
          " contact=" + config.nodeId +
          " node_id=" + moq::fabric::FormatNodeId(impl_->state.manager->LocalNodeId()) +
          " type=" + nodeTypeName(config.nodeType)
  );
}

MoqPeeringRuntime::~MoqPeeringRuntime() = default;

void MoqPeeringRuntime::setEvents(PeeringEvents* events) {
  impl_->state.events.store(events, std::memory_order_release);
}

void MoqPeeringRuntime::announceNamespace(
    const std::vector<std::string>& nameSpace,
    uint8_t encoding
) {
  announce(
      impl_->state,
      nameSpace,
      "",
      moq::fabric::Announcement::kNamespace,
      static_cast<moq::fabric::Encoding>(encoding),
      false
  );
}

void MoqPeeringRuntime::withdrawNamespace(const std::vector<std::string>& nameSpace) {
  announce(
      impl_->state,
      nameSpace,
      "",
      moq::fabric::Announcement::kNamespace,
      moq::fabric::Encoding::kMoqt18,
      true
  );
}

void MoqPeeringRuntime::announceTrack(
    const std::vector<std::string>& nameSpace,
    const std::string& track,
    uint8_t encoding
) {
  announce(
      impl_->state,
      nameSpace,
      track,
      moq::fabric::Announcement::kTrack,
      static_cast<moq::fabric::Encoding>(encoding),
      false
  );
}

void MoqPeeringRuntime::withdrawTrack(
    const std::vector<std::string>& nameSpace,
    const std::string& track
) {
  announce(
      impl_->state,
      nameSpace,
      track,
      moq::fabric::Announcement::kTrack,
      moq::fabric::Encoding::kMoqt18,
      true
  );
}

void MoqPeeringRuntime::subscribe(
    const std::vector<std::string>& nameSpace,
    const std::string& track,
    uint8_t priority,
    bool forward
) {
  auto name = trackFromStrings(nameSpace, track);
  if (!name) {
    emitLog(PeeringLogLevel::Warning, "moq-fabric dropped a subscribe that exceeds name limits");
    return;
  }
  moq::fabric::SubscribeParams params;
  params.priority = priority;
  params.forward = forward ? 1 : 0;
  params.delivery_timeout_ms = impl_->state.config.objectTtlMs;
  params.expires_ms = impl_->state.config.objectTtlMs;
  impl_->state.enqueue([name = std::move(*name), params](moq::fabric::PeerManager& manager) {
    manager.Subscribe(name, params);
  });
}

void MoqPeeringRuntime::unsubscribe(
    const std::vector<std::string>& nameSpace,
    const std::string& track
) {
  auto name = trackFromStrings(nameSpace, track);
  if (!name) {
    return;
  }
  auto hash = moq::fabric::PeerManager::HashTrack(*name);
  impl_->state.enqueue([hash](moq::fabric::PeerManager& manager) { manager.Unsubscribe(hash); });
}

void MoqPeeringRuntime::sendData(
    const std::vector<std::string>& nameSpace,
    const std::string& track,
    uint8_t priority,
    WireKind kind,
    uint64_t group,
    uint64_t subgroup,
    std::shared_ptr<const std::vector<uint8_t>> bytes
) {
  if (!bytes || bytes->empty()) {
    return;
  }
  if (bytes->size() > kMaxObjectBytes) {
    emitLog(
        PeeringLogLevel::Warning,
        "moq-fabric dropped an outbound object that exceeds the size limit"
    );
    return;
  }
  auto name = trackFromStrings(nameSpace, track);
  if (!name) {
    emitLog(
        PeeringLogLevel::Warning,
        "moq-fabric dropped an object whose name exceeds name limits"
    );
    return;
  }
  auto hash = moq::fabric::PeerManager::HashTrack(*name);
  moq::fabric::DataType type = moq::fabric::DataType::kExistingStream;
  if (kind == WireKind::Datagram) {
    type = moq::fabric::DataType::kDatagram;
  } else if (kind == WireKind::NewStream) {
    type = moq::fabric::DataType::kNewStream;
  }
  const auto ttl = impl_->state.config.objectTtlMs;
  const bool datagram = type == moq::fabric::DataType::kDatagram;
  const bool header = datagram || type == moq::fabric::DataType::kNewStream;
  const size_t size = bytes->size();
  impl_->state.enqueueSend(
      [hash, priority, ttl, type, group, subgroup, bytes = std::move(bytes)](
          moq::fabric::PeerManager& manager
      ) { manager.SendData(hash, priority, ttl, type, group, subgroup, bytes); },
      [hash, group, subgroup](moq::fabric::PeerManager& manager) {
        manager.EndSubgroup(hash, group, subgroup, true);
      },
      size,
      header,
      datagram,
      RuntimeState::SubgroupKey{hash, group, subgroup}
  );
}

void MoqPeeringRuntime::endSubgroup(
    const std::vector<std::string>& nameSpace,
    const std::string& track,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  auto name = trackFromStrings(nameSpace, track);
  if (!name) {
    return;
  }
  auto hash = moq::fabric::PeerManager::HashTrack(*name);
  impl_->state.enqueue([hash, group, subgroup, reset](moq::fabric::PeerManager& manager) {
    manager.EndSubgroup(hash, group, subgroup, reset);
  });
}

std::optional<uint64_t> MoqPeeringRuntime::hashTrack(
    const std::vector<std::string>& nameSpace,
    const std::string& track
) const {
  auto name = trackFromStrings(nameSpace, track);
  if (!name) {
    return std::nullopt;
  }
  return moq::fabric::PeerManager::HashTrack(*name);
}

PeeringStatus MoqPeeringRuntime::status() const {
  std::lock_guard<std::mutex> lock(impl_->state.mu);
  PeeringStatus out;
  out.contact = impl_->state.config.nodeId;
  out.nodeType = nodeTypeName(impl_->state.config.nodeType);
  out.nodeMetric = impl_->state.config.nodeMetric;
  out.listenPort = impl_->state.config.listenPort;
  if (!impl_->state.manager) {
    return out;
  }
  out.nodeId = moq::fabric::FormatNodeId(impl_->state.manager->LocalNodeId());
  auto peers = impl_->state.manager->Peers();
  out.peers.reserve(peers.size());
  for (const auto& peer : peers) {
    out.peers.push_back(toPeerInfo(peer));
  }
  return out;
}

PeerCommandResult
MoqPeeringRuntime::addPeer(const std::string& host, uint16_t port, std::optional<uint64_t> metric) {
  std::lock_guard<std::mutex> lock(impl_->state.mu);
  if (!impl_->state.manager) {
    return PeerCommandResult{.ok = false, .message = "moq-fabric is not running"};
  }
  return toCommand(impl_->state.manager->AddPeer(host, port, metric));
}

PeerCommandResult MoqPeeringRuntime::removePeer(const std::string& host, uint16_t port) {
  std::lock_guard<std::mutex> lock(impl_->state.mu);
  if (!impl_->state.manager) {
    return PeerCommandResult{.ok = false, .message = "moq-fabric is not running"};
  }
  return toCommand(impl_->state.manager->RemovePeer(host, port));
}

PeerCommandResult MoqPeeringRuntime::restartPeer(const std::string& host, uint16_t port) {
  std::lock_guard<std::mutex> lock(impl_->state.mu);
  if (!impl_->state.manager) {
    return PeerCommandResult{.ok = false, .message = "moq-fabric is not running"};
  }
  return toCommand(impl_->state.manager->RestartPeer(host, port));
}

PeerCommandResult
MoqPeeringRuntime::setPeerMetric(const std::string& host, uint16_t port, uint64_t metric) {
  std::lock_guard<std::mutex> lock(impl_->state.mu);
  if (!impl_->state.manager) {
    return PeerCommandResult{.ok = false, .message = "moq-fabric is not running"};
  }
  return toCommand(impl_->state.manager->SetPeerMetric(host, port, metric));
}

} // namespace openmoq::moqx::peering
