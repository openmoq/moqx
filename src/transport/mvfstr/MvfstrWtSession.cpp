/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "transport/mvfstr/MvfstrWtSession.h"

#include <algorithm>
#include <chrono>
#include <utility>
#include <variant>

#include <folly/logging/xlog.h>

#include "moqx_mvfstr.h"
#include "transport/mvfstr/MvfstrWorker.h"

namespace openmoq::moqx::mvfstr {

namespace {

using proxygen::detail::kMaxVarint;
using ErrorCode = proxygen::WebTransport::ErrorCode;

void freeSegment(void* /*buf*/, void* token) {
  moqx_mvfstr_bytes_release(reinterpret_cast<uintptr_t>(token));
}

// An ingress segment as an IOBuf that frees the crate's token when the last reference goes. The
// bytes are Rust's and read only, so the buffer counts as shared.
std::unique_ptr<folly::IOBuf> wrapSegment(const moqx_mvfstr_segment& segment) {
  auto buf = folly::IOBuf::takeOwnership(
      const_cast<uint8_t*>(segment.data),
      segment.len,
      segment.len,
      freeSegment,
      reinterpret_cast<void*>(static_cast<uintptr_t>(segment.token))
  );
  buf->markExternallySharedOne();
  return buf;
}

// The OPEN and SET_ORDER fields of a priority.
struct Order {
  uint8_t urgency;
  uint32_t order;
  uint8_t flags;
};

Order orderOf(const quic::PriorityQueue::Priority& priority) {
  const quic::HTTPPriorityQueue::Priority http(priority);
  const auto& fields = http.getFields();
  return Order{
      static_cast<uint8_t>(fields.urgency),
      static_cast<uint32_t>(fields.order),
      static_cast<uint8_t>(fields.incremental ? MOQX_MVFSTR_OP_FLAG_INCREMENTAL : 0),
  };
}

void applyOrder(moqx_mvfstr_op& op, const Order& order) {
  op.urgency = order.urgency;
  op.order = order.order;
  op.flags = static_cast<uint8_t>((op.flags & ~MOQX_MVFSTR_OP_FLAG_INCREMENTAL) | order.flags);
}

} // namespace

namespace detail {

void ByteEventFifo::pop() {
  if (++head_ == items_.size()) {
    items_.clear();
    head_ = 0;
  } else if (head_ >= kCompactAt && 2 * head_ >= items_.size()) {
    items_.erase(items_.begin(), items_.begin() + static_cast<std::ptrdiff_t>(head_));
    head_ = 0;
  }
}

void ByteEventFifo::takeFrom(uint64_t from, std::vector<ByteEvent>& out) {
  auto first = std::find_if(
      items_.begin() + static_cast<std::ptrdiff_t>(head_),
      items_.end(),
      [&](const ByteEvent& event) { return event.offset >= from; }
  );
  out.insert(out.end(), first, items_.end());
  items_.erase(first, items_.end());
  if (head_ == items_.size()) {
    items_.clear();
    head_ = 0;
  }
}

} // namespace detail

MvfstrWtSession::MvfstrWtSession(
    MvfstrWorker& worker,
    moqx_mvfstr_conn_key key,
    const moqx_mvfstr_conn_shared* shared,
    const WtStreamManager::WtConfig& config,
    folly::SocketAddress local,
    folly::SocketAddress peer
)
    : WtSessionBase(&worker.host_.eventBase(), sm_), worker_(&worker), key_(key), shared_(shared),
      alpnIndex_(shared->alpn_index), local_(std::move(local)), peer_(std::move(peer)),
      sm_(proxygen::detail::WtDir::Server, config, callbacks_, callbacks_, priorityQueue_) {
  uni_.limit = shared->peer_max_streams_uni;
  bidi_.limit = shared->peer_max_streams_bidi;
}

MvfstrWtSession::~MvfstrWtSession() {
  worker_ = nullptr;
  handler_ = nullptr;
  closed_ = true;
  // WtStreamManager must be shut down before it goes; after a close this does nothing.
  sm_.shutdown(WtStreamManager::CloseSession{0, "session destroyed"});
}

void MvfstrWtSession::setHandler(proxygen::WebTransportHandler* handler) noexcept {
  if (closed_) {
    return;
  }
  if (handler == nullptr) {
    closeSession(folly::none);
    return;
  }
  handler_ = handler;
}

// --- Stream creation and the stream-count mirror ---

folly::Expected<proxygen::WebTransport::StreamWriteHandle*, ErrorCode>
MvfstrWtSession::createUniStream() noexcept {
  auto handle = openStream(/*bidi=*/false);
  if (handle.hasError()) {
    return folly::makeUnexpected(handle.error());
  }
  return handle->writeHandle;
}

folly::Expected<proxygen::WebTransport::BidiStreamHandle, ErrorCode>
MvfstrWtSession::createBidiStream() noexcept {
  return openStream(/*bidi=*/true);
}

folly::Expected<proxygen::detail::WtStreamManager::BidiStreamHandle, ErrorCode>
MvfstrWtSession::openStream(bool bidi) noexcept {
  Mirror& mirror = bidi ? bidi_ : uni_;
  if (!attached() || mirror.opened >= mirror.limit) {
    return folly::makeUnexpected(ErrorCode::STREAM_CREATION_ERROR);
  }
  // Server-initiated IDs: bidi 1, 5, 9, ...; uni 3, 7, 11, ...
  const uint64_t id = (bidi ? 1 : 3) + 4 * mirror.opened;
  auto handle = sm_.getOrCreateBidiHandle(id);
  if (handle.writeHandle == nullptr || (bidi && handle.readHandle == nullptr)) {
    return folly::makeUnexpected(ErrorCode::STREAM_CREATION_ERROR);
  }
  ++mirror.opened;
  const size_t index = worker_->stageOp(
      MOQX_MVFSTR_OP_OPEN,
      key_,
      id,
      0,
      static_cast<uint8_t>(bidi ? MOQX_MVFSTR_OP_FLAG_BIDI : 0)
  );
  applyOrder(worker_->stagedOp(index), orderOf(handle.writeHandle->getPriority()));
  auto& stream = streams_[id];
  stream.openEpoch = worker_->batchEpoch();
  stream.openIndex = index;
  if (handle.readHandle != nullptr) {
    sm_.setReadCb(*handle.readHandle, &callbacks_);
  }
  armIfNoCredit(*handle.writeHandle);
  sm_.setWriteCb(*handle.writeHandle, &callbacks_);
  return handle;
}

folly::SemiFuture<folly::Unit> MvfstrWtSession::awaitUniStreamCredit() noexcept {
  return awaitCredit(uni_, /*bidi=*/false);
}

folly::SemiFuture<folly::Unit> MvfstrWtSession::awaitBidiStreamCredit() noexcept {
  return awaitCredit(bidi_, /*bidi=*/true);
}

folly::SemiFuture<folly::Unit> MvfstrWtSession::awaitCredit(Mirror& mirror, bool bidi) noexcept {
  if (!attached()) {
    return folly::makeSemiFuture<folly::Unit>(
        folly::make_exception_wrapper<WebTransport::Exception>(0, "session closed")
    );
  }
  if (mirror.opened < mirror.limit) {
    return folly::makeSemiFuture();
  }
  if (!mirror.wait) {
    mirror.wait.emplace();
    worker_->stageOp(
        MOQX_MVFSTR_OP_ARM_STREAMS,
        key_,
        0,
        mirror.limit,
        static_cast<uint8_t>(bidi ? MOQX_MVFSTR_OP_FLAG_BIDI : 0)
    );
  }
  return mirror.wait->getSemiFuture();
}

void MvfstrWtSession::onStreamsAvailable(uint64_t dir, uint64_t limit) noexcept {
  const bool bidi = dir == MOQX_MVFSTR_DIR_BIDI;
  Mirror& mirror = bidi ? bidi_ : uni_;
  mirror.limit = std::max(mirror.limit, limit);
  if (!mirror.wait || !attached()) {
    return;
  }
  if (mirror.opened < mirror.limit) {
    auto wait = std::move(*mirror.wait);
    mirror.wait.reset();
    wait.setValue();
    return;
  }
  worker_->stageOp(
      MOQX_MVFSTR_OP_ARM_STREAMS,
      key_,
      0,
      mirror.limit,
      static_cast<uint8_t>(bidi ? MOQX_MVFSTR_OP_FLAG_BIDI : 0)
  );
}

// --- Egress ---

void MvfstrWtSession::writeReady(WtStreamManager::WtWriteHandle& wh) noexcept {
  if (inWriteReady_) {
    deferredWrites_.push_back(wh.getID());
    return;
  }
  inWriteReady_ = true;
  writeLoop(wh);
  while (!deferredWrites_.empty()) {
    auto ids = std::move(deferredWrites_);
    deferredWrites_.clear();
    for (const uint64_t id : ids) {
      auto it = streams_.find(id);
      auto* next = sm_.getEgressHandle(id);
      if (next != nullptr && it != streams_.end() && !it->second.writeDone && !it->second.blocked) {
        writeLoop(*next);
      }
    }
  }
  inWriteReady_ = false;
}

void MvfstrWtSession::writeLoop(WtStreamManager::WtWriteHandle& wh) noexcept {
  const uint64_t id = wh.getID();
  if (!attached() || streams_.find(id) == streams_.end()) {
    return;
  }
  while (true) {
    auto result = sm_.dequeue(wh, kMaxVarint);
    const uint64_t len = result.data ? result.data->computeChainDataLength() : 0;
    if (len == 0 && !result.fin) {
      if (result.deliveryCallback == nullptr) {
        break;
      }
      // A callback on an empty write without FIN marks no byte: it is cancelled.
      result.deliveryCallback->onByteEventCanceled(id, result.lastByteStreamOffset);
      if (!attached() || streams_.find(id) == streams_.end()) {
        return;
      }
      continue;
    }
    auto& stream = streams_[id];
    stream.written += len;
    const uint8_t flags = static_cast<uint8_t>(
        (result.fin ? MOQX_MVFSTR_OP_FLAG_FIN : 0) |
        (result.deliveryCallback != nullptr ? MOQX_MVFSTR_OP_FLAG_TRACK : 0)
    );
    if (result.deliveryCallback != nullptr) {
      // mvfst's offset: the write's last byte, or the final size for its FIN.
      stream.fifo.push(
          ByteEvent{id, stream.written + (result.fin ? 1 : 0) - 1, result.deliveryCallback}
      );
    }
    worker_->stageParts(MOQX_MVFSTR_OP_WRITE, flags, key_, id, std::move(result.data));
    if (result.fin) {
      // The handle may be gone now.
      stream.writeDone = true;
      break;
    }
    const auto fc = sm_.getFlowControlInfo(wh);
    if (fc.currentOffset == fc.maxOffset) {
      worker_->stageOp(MOQX_MVFSTR_OP_ARM_CREDIT, key_, id, fc.maxOffset);
      stream.blocked = true;
      sm_.setWriteCb(wh, nullptr);
      break;
    }
  }
}

// A stream the peer gives no credit at all never reaches writeReady while it has data
// (WtStreamManager calls it only when it can send), so the only place that arms ARM_CREDIT would
// never run: arm it when the stream is attached, so the peer's first MAX_STREAM_DATA comes back as
// STREAM_CREDIT. The write callback stays installed, so a FIN-only write still goes out, and the
// first STREAM_CREDIT runs writeReady from inside onMaxData.
void MvfstrWtSession::armIfNoCredit(WtStreamManager::WtWriteHandle& wh) noexcept {
  if (sm_.getFlowControlInfo(wh).maxOffset == 0) {
    worker_->stageOp(MOQX_MVFSTR_OP_ARM_CREDIT, key_, wh.getID(), 0);
  }
}

void MvfstrWtSession::onStreamCredit(uint64_t id, uint64_t limit) noexcept {
  auto it = streams_.find(id);
  if (closed_ || it == streams_.end() || it->second.writeDone ||
      sm_.getEgressHandle(id) == nullptr) {
    return;
  }
  it->second.blocked = false;
  // With the write callback installed (a stream armed at a zero window), onMaxData runs writeReady
  // itself, which can finish the stream and free its handle, or block it again: neither `it` nor
  // the handle may be used after it without a fresh lookup.
  sm_.onMaxData(WtStreamManager::MaxStreamData{{limit}, id});
  it = streams_.find(id);
  auto* wh = sm_.getEgressHandle(id);
  if (closed_ || wh == nullptr || it == streams_.end() || it->second.writeDone ||
      it->second.blocked) {
    return;
  }
  // onMaxData alone does not resume a stream whose callback was cleared; installing it does.
  sm_.setWriteCb(*wh, &callbacks_);
}

void MvfstrWtSession::eventsAvailable() noexcept {
  if (eventsAvailable_++ > 0) {
    return;
  }
  do {
    auto events = sm_.moveEvents();
    for (auto& event : events) {
      if (auto* reset = std::get_if<WtStreamManager::ResetStream>(&event)) {
        onLocalReset(reset->streamId, reset->err);
      } else if (auto* stop = std::get_if<WtStreamManager::StopSending>(&event)) {
        if (attached()) {
          worker_->stageOp(MOQX_MVFSTR_OP_STOP_SENDING, key_, stop->streamId, stop->err);
        }
      } else if (auto* priority = std::get_if<WtStreamManager::EgressPriority>(&event)) {
        onEgressPriority(priority->streamId, priority->priority);
      }
      // Flow-control raises, stream counts and the session's close have no op: mvfstr keeps
      // the windows and counts itself, and closeSession stages the one CLOSE.
    }
  } while (--eventsAvailable_ > 0);
}

void MvfstrWtSession::onLocalReset(uint64_t id, uint64_t error) noexcept {
  if (attached()) {
    worker_->stageOp(MOQX_MVFSTR_OP_RESET, key_, id, error);
  }
  auto it = streams_.find(id);
  if (it == streams_.end()) {
    return;
  }
  it->second.writeDone = true;
  it->second.blocked = false;
  cancelByteEvents(id, 0);
}

void MvfstrWtSession::onEgressPriority(
    uint64_t id,
    const quic::PriorityQueue::Priority& priority
) noexcept {
  if (!attached()) {
    return;
  }
  const Order order = orderOf(priority);
  auto it = streams_.find(id);
  if (it != streams_.end() && it->second.openEpoch == worker_->batchEpoch()) {
    moqx_mvfstr_op& open = worker_->stagedOp(it->second.openIndex);
    if (open.kind == MOQX_MVFSTR_OP_OPEN && open.stream == id && open.worker == worker_->tag_) {
      applyOrder(open, order);
      return;
    }
  }
  const size_t index = worker_->stageOp(MOQX_MVFSTR_OP_SET_ORDER, key_, id, 0);
  applyOrder(worker_->stagedOp(index), order);
}

void MvfstrWtSession::onBytesAcked(uint64_t id, uint64_t through) noexcept {
  while (true) {
    auto it = streams_.find(id);
    if (it == streams_.end() || it->second.fifo.empty() ||
        it->second.fifo.front().offset > through) {
      break;
    }
    const ByteEvent event = it->second.fifo.front();
    it->second.fifo.pop();
    event.callback->onByteEvent(id, event.offset);
  }
  eraseIfDone(id);
}

void MvfstrWtSession::onWriteCanceled(uint64_t id, uint64_t from) noexcept {
  cancelByteEvents(id, from);
}

void MvfstrWtSession::cancelByteEvents(uint64_t id, uint64_t from) noexcept {
  auto it = streams_.find(id);
  if (it == streams_.end()) {
    return;
  }
  std::vector<ByteEvent> canceled;
  it->second.fifo.takeFrom(from, canceled);
  eraseIfDone(id);
  for (const auto& event : canceled) {
    event.callback->onByteEventCanceled(event.stream, event.offset);
  }
}

void MvfstrWtSession::cancelAllByteEvents() noexcept {
  std::vector<ByteEvent> canceled;
  for (auto& [id, stream] : streams_) {
    stream.fifo.takeFrom(0, canceled);
  }
  streams_.clear();
  for (const auto& event : canceled) {
    event.callback->onByteEventCanceled(event.stream, event.offset);
  }
}

void MvfstrWtSession::onStreamClosed(uint64_t id) noexcept {
  auto it = streams_.find(id);
  if (it == streams_.end()) {
    return;
  }
  it->second.rustClosed = true;
  eraseIfDone(id);
}

void MvfstrWtSession::eraseIfDone(uint64_t id) noexcept {
  auto it = streams_.find(id);
  if (it != streams_.end() && it->second.rustClosed && it->second.fifo.empty()) {
    streams_.erase(it);
  }
}

folly::Expected<folly::Unit, ErrorCode>
MvfstrWtSession::sendDatagram(std::unique_ptr<folly::IOBuf> datagram) noexcept {
  if (!attached() || !datagram || shared_ == nullptr) {
    return folly::makeUnexpected(ErrorCode::GENERIC_ERROR);
  }
  if (datagram->computeChainDataLength() > shared_->max_datagram_size) {
    return folly::makeUnexpected(ErrorCode::GENERIC_ERROR);
  }
  worker_->stageParts(MOQX_MVFSTR_OP_DATAGRAM, 0, key_, 0, std::move(datagram));
  return folly::unit;
}

// --- Ingress ---

void MvfstrWtSession::readReady(WtStreamManager::WtReadHandle& rh, uint64_t bytesRead) noexcept {
  // Credit returns when the application reads.
  if (bytesRead > 0 && attached()) {
    worker_->stageOp(MOQX_MVFSTR_OP_CONSUME, key_, rh.getID(), bytesRead);
  }
}

void MvfstrWtSession::onStreamOpened(uint64_t id) noexcept {
  if (!attached() || (id & 1) != 0) {
    return;
  }
  auto handle = sm_.getOrCreateBidiHandle(id);
  if (handle.readHandle == nullptr) {
    return;
  }
  sm_.setReadCb(*handle.readHandle, &callbacks_);
  if (handle.writeHandle != nullptr) {
    streams_[id];
    armIfNoCredit(*handle.writeHandle);
    sm_.setWriteCb(*handle.writeHandle, &callbacks_);
    if (handler_ != nullptr) {
      handler_->onNewBidiStream(handle);
    }
  } else if (handler_ != nullptr) {
    handler_->onNewUniStream(handle.readHandle);
  }
}

void MvfstrWtSession::onStreamData(
    uint64_t id,
    const moqx_mvfstr_segment* segments,
    uint64_t count,
    bool fin
) noexcept {
  std::unique_ptr<folly::IOBuf> chain;
  for (uint64_t i = 0; i < count; ++i) {
    const moqx_mvfstr_segment& segment = segments[i];
    if (segment.len == 0) {
      moqx_mvfstr_bytes_release(segment.token);
      continue;
    }
    auto buf = wrapSegment(segment);
    if (chain) {
      chain->appendToChain(std::move(buf));
    } else {
      chain = std::move(buf);
    }
  }
  auto* rh = closed_ ? nullptr : sm_.getIngressHandle(id);
  if (rh == nullptr) {
    return; // the chain's tokens go back with it
  }
  if (sm_.enqueue(*rh, WtStreamManager::StreamData{std::move(chain), fin}) != WtStreamManager::Ok) {
    // mvfstr enforces the flow-control limits it advertised, so only a broken invariant gets here.
    XLOG_EVERY_MS(ERR, 60'000) << "mvfstr: stream " << id << " overflowed its receive window";
  }
}

void MvfstrWtSession::onStreamReset(uint64_t id, uint64_t code) noexcept {
  if (closed_) {
    return;
  }
  sm_.onResetStream(WtStreamManager::ResetStream{id, code, 0});
}

void MvfstrWtSession::onStreamStopped(uint64_t id, uint64_t code) noexcept {
  if (closed_) {
    return;
  }
  // The application sees the code first, and may reset from its cancel callback.
  sm_.onStopSending(WtStreamManager::StopSending{id, code});
  cancelByteEvents(id, 0);
  auto it = streams_.find(id);
  if (it == streams_.end() || it->second.writeDone) {
    return;
  }
  // mvfstr has already reset the send half with the peer's code; this closes the handle.
  if (auto* wh = sm_.getEgressHandle(id)) {
    wh->resetStream(static_cast<uint32_t>(code));
  }
}

bool MvfstrWtSession::onDatagram(const moqx_mvfstr_segment& segment) noexcept {
  if (closed_) {
    moqx_mvfstr_bytes_release(segment.token);
    return false;
  }
  if (segment.len == 0) {
    // An empty DATAGRAM is valid: the handler gets an empty buffer, and the token has no bytes to
    // keep.
    moqx_mvfstr_bytes_release(segment.token);
    datagrams_.push_back(folly::IOBuf::create(0));
  } else {
    datagrams_.push_back(wrapSegment(segment));
  }
  return datagrams_.size() == 1;
}

void MvfstrWtSession::flushDatagrams() noexcept {
  auto datagrams = std::move(datagrams_);
  datagrams_.clear();
  if (!closed_ && handler_ != nullptr && !datagrams.empty()) {
    handler_->onDatagrams(std::move(datagrams));
  }
}

void MvfstrWtSession::onPathMigrated(const folly::SocketAddress& peer) noexcept {
  peer_ = peer;
}

const folly::SocketAddress& MvfstrWtSession::getLocalAddress() const {
  return local_;
}

const folly::SocketAddress& MvfstrWtSession::getPeerAddress() const {
  return peer_;
}

quic::TransportInfo MvfstrWtSession::getTransportInfo() const noexcept {
  const moqx_mvfstr_conn_shared& s = shared_ != nullptr ? *shared_ : final_;
  quic::TransportInfo info;
  info.srtt = std::chrono::microseconds(s.srtt_us);
  info.rttvar = std::chrono::microseconds(s.rttvar_us);
  info.lrtt = std::chrono::microseconds(s.latest_rtt_us);
  info.congestionWindow = s.cwnd_bytes;
  info.bytesInFlight = s.bytes_in_flight;
  info.bytesSent = s.bytes_sent;
  info.bytesRecvd = s.bytes_received;
  info.totalPacketsSent = static_cast<uint32_t>(s.packets_sent);
  info.totalPacketsMarkedLost = static_cast<uint32_t>(s.packets_lost);
  return info;
}

// --- Session end ---

folly::Expected<folly::Unit, ErrorCode>
MvfstrWtSession::closeSession(folly::Optional<uint32_t> error) noexcept {
  if (!closed_) {
    endSession(error, /*stageClose=*/true);
  }
  return folly::unit;
}

void MvfstrWtSession::endSession(folly::Optional<uint32_t> error, bool stageClose) noexcept {
  const bool stage = stageClose && worker_ != nullptr;
  closed_ = true;
  sm_.shutdown(WtStreamManager::CloseSession{error.value_or(0), "closeSession"});
  cancelAllByteEvents();
  for (Mirror* mirror : {&uni_, &bidi_}) {
    if (mirror->wait) {
      auto wait = std::move(*mirror->wait);
      mirror->wait.reset();
      wait.setException(WebTransport::Exception(error.value_or(0), "session closed"));
    }
  }
  datagrams_.clear();
  if (stage) {
    worker_->stageOp(MOQX_MVFSTR_OP_CLOSE, key_, 0, error.value_or(0));
  }
  if (auto* handler = std::exchange(handler_, nullptr)) {
    handler->onSessionEnd(error);
  }
}

void MvfstrWtSession::onConnClosed(folly::Optional<uint32_t> error) noexcept {
  if (!closed_) {
    endSession(error, /*stageClose=*/false);
  }
}

void MvfstrWtSession::release(folly::Optional<uint32_t> error) noexcept {
  if (shared_ != nullptr) {
    final_ = *shared_;
    shared_ = nullptr;
  }
  if (!closed_) {
    endSession(error, /*stageClose=*/false);
  }
}

} // namespace openmoq::moqx::mvfstr
