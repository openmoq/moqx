/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "transport/mvfstr/MvfstrWorker.h"

#include <netinet/in.h>

#include <array>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

#include <folly/SocketAddress.h>
#include <folly/logging/xlog.h>
#include <folly/net/NetworkSocket.h>

#include "moqx_mvfstr.h"
#include "transport/mvfstr/MvfstrEvbHost.h"
#include "transport/mvfstr/MvfstrWtSession.h"

namespace openmoq::moqx::mvfstr {

namespace {

constexpr uint64_t kMaxPartLen = MOQX_MVFSTR_PART_LEN_MASK;

folly::SocketAddress toSocketAddress(const moqx_mvfstr_addr& addr) {
  folly::SocketAddress out;
  try {
    if (addr.family == 4) {
      sockaddr_in sin{};
      sin.sin_family = AF_INET;
      sin.sin_port = htons(addr.port);
      std::memcpy(&sin.sin_addr, addr.ip, 4);
      out.setFromSockaddr(&sin);
    } else if (addr.family == 6) {
      sockaddr_in6 sin6{};
      sin6.sin6_family = AF_INET6;
      sin6.sin6_port = htons(addr.port);
      sin6.sin6_scope_id = addr.scope_id;
      std::memcpy(&sin6.sin6_addr, addr.ip, 16);
      out.setFromSockaddr(&sin6);
    }
  } catch (const std::exception& ex) {
    XLOG(ERR) << "mvfstr listener: bad address from the mvfstr stack: " << ex.what();
  }
  return out;
}

// CONN_CLOSED's code as the mvfst reference (QuicWtSession) reports it in onSessionEnd: no code
// when mvfst calls onConnectionEnd() (a transport or application close without error, an idle
// timeout), the application code of any other application close, and 0 for a transport error.
folly::Optional<uint32_t> closeCode(uint64_t code, uint64_t initiator) {
  const uint64_t who = initiator & 0xff;
  const bool transport = (initiator & 0x100) != 0;
  if (who == 2) {
    return folly::none; // idle timeout
  }
  if (who >= 3) {
    return 0; // stateless reset, PTO limit, internal error
  }
  if (transport) {
    return code == 0 ? folly::Optional<uint32_t>() : folly::Optional<uint32_t>(0);
  }
  // mvfst counts an application close with code 0 (APP_NO_ERROR) as no error.
  return code == 0 ? folly::Optional<uint32_t>()
                   : folly::Optional<uint32_t>(static_cast<uint32_t>(code));
}

void releaseSegments(const moqx_mvfstr_event& event, const moqx_mvfstr_pump_out& out) {
  if (event.kind == MOQX_MVFSTR_EVENT_STREAM_DATA) {
    for (uint64_t i = event.a; i < event.a + event.b; ++i) {
      moqx_mvfstr_bytes_release(out.segments[i].token);
    }
  } else if (event.kind == MOQX_MVFSTR_EVENT_DATAGRAM) {
    moqx_mvfstr_bytes_release(out.segments[event.a].token);
  }
}

} // namespace

std::unique_ptr<MvfstrWorker> MvfstrWorker::create(
    MvfstrEvbHost& host,
    const moqx_mvfstr_worker_config& config,
    int udpFd,
    moqx_mvfstr_steering* steering,
    uint32_t index,
    uint32_t workers,
    NewSessionCallback onNewSession
) {
  host.eventBase().dcheckIsInEventBaseThread();
  if (host.rustHost() == nullptr) {
    throw std::runtime_error("mvfstr listener: the EventBase's mvfstr host did not start");
  }
  if (host.failed()) {
    throw std::runtime_error("mvfstr listener: the EventBase host has failed");
  }
  folly::SocketAddress listener;
  try {
    listener.setFromLocalAddress(folly::NetworkSocket::fromFd(udpFd));
  } catch (const std::exception&) {
    // Unnamed in the failure line; the crate refuses a socket that is not one.
  }
  std::array<char, 256> error{};
  moqx_mvfstr_worker* rustWorker = moqx_mvfstr_worker_new(
      host.rustHost(),
      &config,
      udpFd,
      steering,
      index,
      workers,
      error.data(),
      error.size()
  );
  if (rustWorker == nullptr) {
    throw std::runtime_error(std::string("mvfstr listener: worker start failed: ") + error.data());
  }
  std::unique_ptr<MvfstrWorker> worker(new MvfstrWorker(
      host,
      rustWorker,
      config,
      std::move(listener),
      index,
      workers,
      std::move(onNewSession)
  ));
  host.addClient(worker->tag_, worker.get());
  host.schedulePump();
  return worker;
}

MvfstrWorker::MvfstrWorker(
    MvfstrEvbHost& host,
    moqx_mvfstr_worker* rustWorker,
    const moqx_mvfstr_worker_config& config,
    folly::SocketAddress listener,
    uint32_t index,
    uint32_t workers,
    NewSessionCallback onNewSession
)
    : host_(host), rustWorker_(rustWorker), tag_(moqx_mvfstr_worker_tag(rustWorker)),
      listener_(std::move(listener)), index_(index), workers_(workers),
      selfBidiLocal_(config.initial_max_stream_data_bidi_local),
      selfBidiRemote_(config.initial_max_stream_data_bidi_remote),
      selfUni_(config.initial_max_stream_data_uni), inlineThreshold_(config.inline_copy_threshold),
      onNewSession_(std::move(onNewSession)) {}

MvfstrWorker::~MvfstrWorker() {
  shutdown();
  // The ops staged above that no pump has taken name a freed tag from here on.
  host_.removeClient(tag_);
  moqx_mvfstr_worker_free(std::exchange(rustWorker_, nullptr));
  // The worker's driver ends in a later pump.
  host_.schedulePump();
}

void MvfstrWorker::quiesce(std::chrono::milliseconds grace) {
  moqx_mvfstr_worker_quiesce(rustWorker_, static_cast<uint64_t>(grace.count()));
  host_.requestPump();
}

void MvfstrWorker::shutdown() {
  shutdown_ = true;
  std::vector<std::shared_ptr<MvfstrWtSession>> sessions;
  sessions.reserve(conns_.size());
  for (const auto& [id, session] : conns_) {
    sessions.push_back(session);
  }
  for (const auto& session : sessions) {
    releaseConn(session);
  }
}

void MvfstrWorker::forceRelease() {
  shutdown();
  // A NEW_CONN that one of these pumps dispatches is refused with ops of its own.
  constexpr int kMaxPumps = 4;
  for (int i = 0; i < kMaxPumps && stagedEpoch_ == host_.batchEpoch(); ++i) {
    if (!host_.pumpNow()) {
      break;
    }
  }
}

size_t MvfstrWorker::connectionCount() const {
  return conns_.size();
}

uint64_t MvfstrWorker::stagedOps(uint8_t kind) const {
  return kind < staged_.size() ? staged_[kind] : 0;
}

uint64_t MvfstrWorker::dispatchedEvents(uint8_t kind) const {
  return kind < dispatched_.size() ? dispatched_[kind] : 0;
}

const moqx_mvfstr_counters* MvfstrWorker::counters() const {
  return moqx_mvfstr_worker_counters(rustWorker_);
}

void MvfstrWorker::resetWaitingPeaks() {
  moqx_mvfstr_worker_reset_waiting_peaks(rustWorker_);
}

const moqx_mvfstr_worker_start_info* MvfstrWorker::startReport() const {
  return moqx_mvfstr_worker_start(rustWorker_);
}

void MvfstrWorker::forEachConnShared(folly::FunctionRef<void(const moqx_mvfstr_conn_shared&)> fn
) const {
  for (const auto& [id, session] : conns_) {
    if (session->shared_ != nullptr) {
      fn(*session->shared_);
    }
  }
}

void MvfstrWorker::dispatch(
    const moqx_mvfstr_event& event,
    const moqx_mvfstr_pump_out& out
) noexcept {
  if (event.kind == MOQX_MVFSTR_EVENT_NEW_CONN) {
    onNewConn(event, out);
    return;
  }
  const moqx_mvfstr_conn_key key{event.conn_index, event.conn_gen};
  auto it = conns_.find(connId(key));
  if (it == conns_.end()) {
    releaseSegments(event, out);
    return;
  }
  // Held for the call: a handler may drop its own reference from inside it.
  std::shared_ptr<MvfstrWtSession> session = it->second;
  if (event.kind < dispatched_.size()) {
    ++dispatched_[event.kind];
  }
  switch (event.kind) {
  case MOQX_MVFSTR_EVENT_STREAM_OPENED:
    session->onStreamOpened(event.stream);
    break;
  case MOQX_MVFSTR_EVENT_STREAM_DATA:
    session->onStreamData(
        event.stream,
        out.segments + event.a,
        event.b,
        (event.flags & MOQX_MVFSTR_EVENT_FLAG_FIN) != 0
    );
    break;
  case MOQX_MVFSTR_EVENT_STREAM_RESET:
    session->onStreamReset(event.stream, event.a);
    break;
  case MOQX_MVFSTR_EVENT_STREAM_STOPPED:
    session->onStreamStopped(event.stream, event.a);
    break;
  case MOQX_MVFSTR_EVENT_BYTES_ACKED:
    session->onBytesAcked(event.stream, event.a);
    break;
  case MOQX_MVFSTR_EVENT_WRITE_CANCELED:
    session->onWriteCanceled(event.stream, event.a);
    break;
  case MOQX_MVFSTR_EVENT_STREAM_CREDIT:
    session->onStreamCredit(event.stream, event.a);
    break;
  case MOQX_MVFSTR_EVENT_STREAM_CLOSED:
    session->onStreamClosed(event.stream);
    break;
  case MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE:
    session->onStreamsAvailable(event.a, event.b);
    break;
  case MOQX_MVFSTR_EVENT_DATAGRAM:
    if (session->onDatagram(out.segments[event.a])) {
      noteDatagrams(std::move(session));
    }
    break;
  case MOQX_MVFSTR_EVENT_PATH_MIGRATED:
    session->onPathMigrated(toSocketAddress(out.addrs[event.b]));
    break;
  case MOQX_MVFSTR_EVENT_CONN_CLOSED:
    session->onConnClosed(closeCode(event.a, event.b));
    break;
  case MOQX_MVFSTR_EVENT_CONN_DRAINED:
    releaseConn(session);
    break;
  default:
    break;
  }
}

void MvfstrWorker::hostFailed() noexcept {
  shutdown_ = true;
  datagramSessions_.clear();
  std::vector<std::shared_ptr<MvfstrWtSession>> sessions;
  sessions.reserve(conns_.size());
  for (const auto& [id, session] : conns_) {
    sessions.push_back(session);
  }
  for (const auto& session : sessions) {
    session->release(0);
    conns_.erase(connId(session->key_));
    session->detach();
  }
}

std::string MvfstrWorker::name() const {
  return "listener " + (listener_.isInitialized() ? listener_.describe() : std::string("?")) +
         " worker " + std::to_string(index_) + " of " + std::to_string(workers_);
}

void MvfstrWorker::endDispatch() noexcept {
  auto sessions = std::move(datagramSessions_);
  datagramSessions_.clear();
  for (const auto& session : sessions) {
    session->flushDatagrams();
  }
}

void MvfstrWorker::noteDatagrams(std::shared_ptr<MvfstrWtSession> session) {
  datagramSessions_.push_back(std::move(session));
}

void MvfstrWorker::onNewConn(
    const moqx_mvfstr_event& event,
    const moqx_mvfstr_pump_out& out
) noexcept {
  const moqx_mvfstr_conn_key key{event.conn_index, event.conn_gen};
  if (conns_.count(connId(key)) != 0) {
    // Rust's keys are generation-checked, so only a broken invariant of the crate gets here. The
    // key's ops belong to the live session: a CLOSE or RELEASE_CONN would end its connection and
    // free the snapshot it still reads.
    XLOG(ERR) << "mvfstr listener: NEW_CONN for the live connection " << key.index << "/" << key.gen
              << "; ignored";
    return;
  }
  const auto* shared =
      reinterpret_cast<const moqx_mvfstr_conn_shared*>(static_cast<uintptr_t>(event.a));
  if (shared == nullptr || shutdown_ || !onNewSession_) {
    stageOp(MOQX_MVFSTR_OP_CLOSE, key, 0, 0);
    stageOp(MOQX_MVFSTR_OP_RELEASE_CONN, key, 0, 0);
    return;
  }
  std::shared_ptr<MvfstrWtSession> session(new MvfstrWtSession(
      *this,
      key,
      shared,
      wtConfig(*shared),
      toSocketAddress(out.addrs[event.b]),
      toSocketAddress(out.addrs[event.b + 1])
  ));
  conns_.emplace(connId(key), session);
  try {
    onNewSession_(std::move(session));
  } catch (const std::exception& ex) {
    XLOG(ERR) << "mvfstr listener: the new-session callback threw: " << ex.what();
    auto it = conns_.find(connId(key));
    if (it != conns_.end()) {
      auto failed = it->second;
      failed->closeSession(0);
    }
  }
}

void MvfstrWorker::releaseConn(const std::shared_ptr<MvfstrWtSession>& session) noexcept {
  const moqx_mvfstr_conn_key key = session->key_;
  session->release();
  stageOp(MOQX_MVFSTR_OP_RELEASE_CONN, key, 0, 0);
  conns_.erase(connId(key));
  session->detach();
}

size_t MvfstrWorker::stageOp(
    uint8_t kind,
    moqx_mvfstr_conn_key key,
    uint64_t stream,
    uint64_t value,
    uint8_t flags
) {
  auto& ops = host_.batch().ops;
  moqx_mvfstr_op op{};
  op.kind = kind;
  op.flags = flags;
  op.worker = tag_;
  op.conn_index = key.index;
  op.conn_gen = key.gen;
  op.stream = stream;
  op.value = value;
  ops.push_back(op);
  stagedEpoch_ = host_.batchEpoch();
  if (kind < staged_.size()) {
    ++staged_[kind];
  }
  host_.requestPump();
  return ops.size() - 1;
}

void MvfstrWorker::stageParts(
    uint8_t kind,
    uint8_t flags,
    moqx_mvfstr_conn_key key,
    uint64_t stream,
    std::unique_ptr<folly::IOBuf> chain
) {
  if (cacheEpoch_ != host_.batchEpoch()) {
    cacheEpoch_ = host_.batchEpoch();
    cache_ = {};
    cacheNext_ = 0;
  }
  const size_t index = stageOp(kind, key, stream, 0, flags);
  auto& batch = host_.batch();
  batch.ops[index].parts_first = static_cast<uint32_t>(batch.parts.size());
  while (chain) {
    auto rest = chain->pop();
    stagePart(std::move(chain), batch.ops[index]);
    chain = std::move(rest);
  }
}

void MvfstrWorker::stagePart(std::unique_ptr<folly::IOBuf> segment, moqx_mvfstr_op& op) {
  auto& batch = host_.batch();
  // A part's length has 28 bits: a longer segment goes as several, each its own payload.
  while (segment->length() > kMaxPartLen) {
    auto piece = segment->cloneOne();
    piece->trimEnd(segment->length() - kMaxPartLen);
    segment->trimStart(kMaxPartLen);
    stagePart(std::move(piece), op);
  }
  const auto len = static_cast<uint32_t>(segment->length());
  if (len == 0) {
    return;
  }
  moqx_mvfstr_part part{};
  if (segment->isSharedOne()) {
    // A forwarder clone: one payload per unique segment per worker per pump.
    const CachedPayload* hit = nullptr;
    for (const auto& entry : cache_) {
      if (entry.buffer != nullptr && entry.buffer == segment->buffer() &&
          entry.data == segment->data() && entry.length == len) {
        hit = &entry;
        break;
      }
    }
    uint32_t payload = 0;
    if (hit != nullptr) {
      payload = hit->index;
    } else {
      const uint8_t* buffer = segment->buffer();
      const uint8_t* data = segment->data();
      payload = stagePayload(data, len, segment.release());
      cache_[cacheNext_] = CachedPayload{buffer, data, len, payload};
      cacheNext_ = (cacheNext_ + 1) % cache_.size();
    }
    part.kind_and_len = (MOQX_MVFSTR_PART_PAYLOAD << MOQX_MVFSTR_PART_KIND_SHIFT) | len;
    part.offset_or_index = payload;
  } else if (len < inlineThreshold_) {
    part.kind_and_len = (MOQX_MVFSTR_PART_INLINE << MOQX_MVFSTR_PART_KIND_SHIFT) | len;
    part.offset_or_index = static_cast<uint32_t>(batch.inlineBytes.size());
    batch.inlineBytes.insert(batch.inlineBytes.end(), segment->data(), segment->data() + len);
  } else {
    part.kind_and_len = (MOQX_MVFSTR_PART_PAYLOAD << MOQX_MVFSTR_PART_KIND_SHIFT) | len;
    const uint8_t* data = segment->data();
    part.offset_or_index = stagePayload(data, len, segment.release());
  }
  batch.parts.push_back(part);
  ++op.parts_count;
}

uint32_t MvfstrWorker::stagePayload(const uint8_t* data, uint32_t len, folly::IOBuf* owner) {
  auto& payloads = host_.batch().payloads;
  moqx_mvfstr_payload payload{};
  payload.data = data;
  payload.len = len;
  payload.owner = owner;
  payloads.push_back(payload);
  return static_cast<uint32_t>(payloads.size() - 1);
}

MvfstrWorker::WtConfig MvfstrWorker::wtConfig(const moqx_mvfstr_conn_shared& shared) const {
  using proxygen::detail::kMaxVarint;
  WtConfig config;
  config.selfMaxStreamsBidi = kMaxVarint;
  config.selfMaxStreamsUni = kMaxVarint;
  config.selfMaxConnData = kMaxVarint;
  config.selfMaxStreamDataBidiLocal = selfBidiLocal_;
  config.selfMaxStreamDataBidiRemote = selfBidiRemote_;
  config.selfMaxStreamDataUni = selfUni_;
  config.peerMaxStreamsBidi = kMaxVarint;
  config.peerMaxStreamsUni = kMaxVarint;
  config.peerMaxConnData = kMaxVarint;
  config.peerMaxStreamDataBidiLocal = shared.peer_initial_max_stream_data_bidi_local;
  config.peerMaxStreamDataBidiRemote = shared.peer_initial_max_stream_data_bidi_remote;
  config.peerMaxStreamDataUni = shared.peer_initial_max_stream_data_uni;
  config.trackClosedStreams = false;
  return config;
}

} // namespace openmoq::moqx::mvfstr
