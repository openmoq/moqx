/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricChannelTransport.h"

#include <folly/OperationCancelled.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQTypes.h>
#include <moxygen/MoQVersions.h>
#include <quic/priority/HTTPPriorityQueue.h>

#include <algorithm>
#include <limits>
#include <utility>

namespace openmoq::moqx {
namespace {

using ErrorCode = proxygen::WebTransport::ErrorCode;
using FrameType = FabricChannelTransport::FrameType;

// MoQT control messages go ahead of fetched objects on every hop.
constexpr uint8_t kControlPriority = 1;

constexpr uint64_t kMaxVarint = (uint64_t(1) << 62) - 1;
constexpr uint8_t kFlagFromClient = 1;
constexpr uint8_t kFlagControl = 2;
// Three varints.
constexpr size_t kMaxFrameHeader = 24;

void appendVarint(std::vector<uint8_t>& out, uint64_t value) {
  XCHECK_LE(value, kMaxVarint);
  size_t length = 8;
  uint8_t prefix = 0xc0;
  if (value < (uint64_t(1) << 6)) {
    length = 1;
    prefix = 0x00;
  } else if (value < (uint64_t(1) << 14)) {
    length = 2;
    prefix = 0x40;
  } else if (value < (uint64_t(1) << 30)) {
    length = 4;
    prefix = 0x80;
  }
  for (size_t i = 0; i < length; ++i) {
    out.push_back(static_cast<uint8_t>(value >> (8 * (length - 1 - i))));
  }
  out[out.size() - length] |= prefix;
}

// The number of bytes read, or 0 when more are needed.
size_t readVarint(const uint8_t* data, size_t size, uint64_t& value) {
  if (size == 0) {
    return 0;
  }
  const size_t length = size_t(1) << (data[0] >> 6);
  if (size < length) {
    return 0;
  }
  value = data[0] & 0x3f;
  for (size_t i = 1; i < length; ++i) {
    value = (value << 8) | data[i];
  }
  return length;
}

// The stream's MoQT subscriber priority, which moxygen encodes in the urgency and the top five
// bits of the order. Lower goes first, as for the priority of an object stream.
uint8_t channelPriority(const quic::PriorityQueue::Priority& priority) {
  if (!priority.isInitialized()) {
    return moxygen::kDefaultPriority;
  }
  const quic::HTTPPriorityQueue::Priority http(priority);
  return static_cast<uint8_t>((http->urgency << 5) | (http->order >> 27));
}

folly::exception_wrapper streamError(uint32_t code) {
  return folly::make_exception_wrapper<proxygen::WebTransport::Exception>(code);
}

std::shared_ptr<std::vector<uint8_t>> copyOut(const folly::IOBuf* data) {
  auto bytes = std::make_shared<std::vector<uint8_t>>();
  if (data) {
    bytes->reserve(data->computeChainDataLength());
    for (const auto range : *data) {
      bytes->insert(bytes->end(), range.begin(), range.end());
    }
  }
  return bytes;
}

} // namespace

std::vector<uint8_t> FabricChannelPreamble::encode() const {
  std::vector<uint8_t> out;
  out.reserve(kMaxBytes);
  out.push_back(kVersion);
  out.push_back((fromClient ? kFlagFromClient : 0) | (control ? kFlagControl : 0));
  appendVarint(out, scope);
  appendVarint(out, moqtVersion);
  if (!control) {
    appendVarint(out, streamId);
  }
  return out;
}

DecodedChannelPreamble decodeChannelPreamble(const uint8_t* data, size_t size) {
  using Status = DecodedChannelPreamble::Status;
  DecodedChannelPreamble out;
  if (size < 2) {
    if (size == 1 && data[0] != FabricChannelPreamble::kVersion) {
      out.status = Status::Invalid;
    }
    return out;
  }
  if (data[0] != FabricChannelPreamble::kVersion ||
      (data[1] & ~(kFlagFromClient | kFlagControl)) != 0) {
    out.status = Status::Invalid;
    return out;
  }
  out.preamble.fromClient = data[1] & kFlagFromClient;
  out.preamble.control = data[1] & kFlagControl;
  size_t offset = 2;
  for (uint64_t* field : {&out.preamble.scope, &out.preamble.moqtVersion}) {
    const auto bytes = readVarint(data + offset, size - offset, *field);
    if (bytes == 0) {
      return out;
    }
    offset += bytes;
  }
  if (!out.preamble.control) {
    const auto bytes = readVarint(data + offset, size - offset, out.preamble.streamId);
    if (bytes == 0) {
      return out;
    }
    offset += bytes;
  }
  out.length = offset;
  out.status = Status::Ok;
  return out;
}

class FabricChannelTransport::Stream : public proxygen::WebTransport::StreamReadHandle,
                                       public proxygen::WebTransport::StreamWriteHandle {
public:
  // A control stream travels in control frames. Any other stream has a channel of its own.
  Stream(FabricChannelTransport& transport, uint64_t id, bool readable, bool writable, bool control)
      : StreamReadHandle(id), StreamWriteHandle(id), transport_(transport), control_(control),
        readDone_(!readable), writeDone_(!writable) {}

  uint64_t id() const { return StreamReadHandle::getID(); }
  bool control() const { return control_; }
  bool done() const { return readDone_ && writeDone_; }

  void attachInbound(uint64_t channelId) { inbound_ = channelId; }

  folly::SemiFuture<StreamData> readStreamData() override {
    XCHECK(!promise_) << "one read at a time";
    if (!buf_.empty() || fin_) {
      StreamData data{buf_.move(), fin_};
      if (fin_) {
        finishRead();
      }
      return folly::makeSemiFuture(std::move(data));
    }
    if (readError_) {
      const auto code = *readError_;
      finishRead();
      return folly::makeSemiFuture<StreamData>(streamError(code));
    }
    if (cancelled_ || readDone_) {
      return folly::makeSemiFuture<StreamData>(
          folly::make_exception_wrapper<folly::OperationCancelled>()
      );
    }
    auto [promise, future] = folly::makePromiseContract<StreamData>();
    promise_ = std::move(promise);
    return std::move(future);
  }

  folly::Expected<folly::Unit, ErrorCode> stopSending(uint32_t error) override {
    if (readDone_) {
      return folly::unit;
    }
    if (control_) {
      transport_.sendFrame(id(), FrameType::kStopSending, error, nullptr);
    } else if (inbound_) {
      if (auto io = transport_.io_.lock()) {
        io->stopInboundChannel(*inbound_);
      }
    }
    buf_.move();
    finishRead();
    return folly::unit;
  }

  using StreamWriteHandle::writeStreamData;
  folly::Expected<FCState, ErrorCode> writeStreamData(
      std::unique_ptr<folly::IOBuf> data,
      bool fin,
      ByteEventCallback* deliveryCallback,
      bool checkpoint
  ) override {
    if (StreamWriteHandle::ex_) {
      return folly::makeUnexpected(ErrorCode::STOP_SENDING);
    }
    if (writeDone_) {
      return folly::makeUnexpected(ErrorCode::SEND_ERROR);
    }
    const size_t length = data ? data->computeChainDataLength() : 0;
    if (checkpoint && length == 0) {
      return folly::makeUnexpected(ErrorCode::GENERIC_ERROR);
    }
    if (control_) {
      if ((length > 0 || fin) &&
          !transport_
               .sendFrame(id(), fin ? FrameType::kFin : FrameType::kData, length, data.get())) {
        return folly::makeUnexpected(ErrorCode::SESSION_TERMINATED);
      }
    } else if (!writeChannel(data.get(), length, fin)) {
      return folly::makeUnexpected(ErrorCode::SESSION_TERMINATED);
    }
    written_ += length;
    if (fin) {
      finishWrite();
    }
    if (deliveryCallback) {
      deliveryCallback->onByteEvent(id(), written_);
    }
    return control_ || fin || transport_.writable() ? FCState::UNBLOCKED : FCState::BLOCKED;
  }

  folly::Expected<folly::Unit, ErrorCode> resetStream(uint32_t error, bool /*reliable*/) override {
    if (writeDone_) {
      return folly::unit;
    }
    if (control_) {
      transport_.sendFrame(id(), FrameType::kReset, error, nullptr);
    } else if (outbound_) {
      if (auto io = transport_.io_.lock()) {
        io->closeChannel(*outbound_, true);
      }
    }
    if (!StreamWriteHandle::ex_) {
      StreamWriteHandle::ex_ = streamError(error);
    }
    finishWrite();
    StreamWriteHandle::cs_.requestCancellation();
    return folly::unit;
  }

  folly::Expected<folly::SemiFuture<uint64_t>, ErrorCode> awaitWritable() override {
    if (writeDone_) {
      return folly::makeUnexpected(ErrorCode::SEND_ERROR);
    }
    // Control frames are small, and a stalled control stream would stall every request.
    if (control_ || transport_.writable()) {
      return folly::makeSemiFuture<uint64_t>(std::numeric_limits<uint32_t>::max());
    }
    if (writable_) {
      return folly::makeUnexpected(ErrorCode::GENERIC_ERROR);
    }
    auto [promise, future] = folly::makePromiseContract<uint64_t>();
    writable_ = std::move(promise);
    return std::move(future);
  }

  void wake() {
    if (writable_) {
      std::exchange(writable_, std::nullopt)->setValue(std::numeric_limits<uint32_t>::max());
    }
  }

  void deliver(std::unique_ptr<folly::IOBuf> data) {
    if (readDone_ || fin_ || readError_) {
      return;
    }
    buf_.append(std::move(data));
    if (promise_) {
      std::exchange(promise_, std::nullopt)->setValue(StreamData{buf_.move(), false});
    }
  }

  // The stream's inbound data ended: finished cleanly, or reset.
  void finishInbound(bool reset) {
    inbound_.reset();
    if (readDone_) {
      return;
    }
    if (reset) {
      readError_ = 0;
    } else {
      fin_ = true;
    }
    if (!promise_) {
      return;
    }
    auto promise = std::exchange(promise_, std::nullopt);
    if (reset) {
      finishRead();
      promise->setException(streamError(0));
    } else {
      StreamData data{buf_.move(), true};
      finishRead();
      promise->setValue(std::move(data));
    }
  }

  // The peer stopped the stream's writes, or its channel was lost.
  void stopped() {
    outbound_.reset();
    if (writeDone_) {
      return;
    }
    StreamWriteHandle::ex_ = streamError(0);
    finishWrite();
    StreamWriteHandle::cs_.requestCancellation();
  }

  // The session is closing. Releases the stream's channels; the handles stay valid until the
  // transport is destroyed.
  void abandon(FabricChannelIo* io) {
    if (io && outbound_ && !writeDone_) {
      io->closeChannel(*outbound_, true);
    }
    if (io && inbound_ && !readDone_) {
      io->stopInboundChannel(*inbound_);
    }
    outbound_.reset();
    inbound_.reset();
    cancelled_ = true;
    readDone_ = true;
    writeDone_ = true;
    if (promise_) {
      std::exchange(promise_, std::nullopt)
          ->setException(folly::make_exception_wrapper<folly::OperationCancelled>());
    }
    cancelWritable();
  }

private:
  bool writeChannel(const folly::IOBuf* data, size_t length, bool fin) {
    auto io = transport_.io_.lock();
    if (!io) {
      return false;
    }
    if (!outbound_) {
      // moxygen sets the priority before the stream's first write.
      outbound_ = io->openChannel(
          transport_.node_,
          moq::fabric::DataType::kFetchNewStream,
          channelPriority(StreamWriteHandle::getPriority())
      );
      transport_.outbound_.emplace(*outbound_, id());
      auto preamble = transport_.preamble();
      preamble.streamId = id();
      io->sendChannel(*outbound_, std::make_shared<const std::vector<uint8_t>>(preamble.encode()));
    }
    if (length > 0) {
      io->sendChannel(*outbound_, copyOut(data));
    }
    if (fin) {
      io->closeChannel(*outbound_, false);
    }
    return true;
  }

  void finishRead() {
    readDone_ = true;
    if (inbound_) {
      transport_.inbound_.erase(*inbound_);
      inbound_.reset();
    }
    if (done()) {
      transport_.retire(*this);
    }
  }

  void finishWrite() {
    writeDone_ = true;
    if (outbound_) {
      transport_.outbound_.erase(*outbound_);
      outbound_.reset();
    }
    cancelWritable();
    if (done()) {
      transport_.retire(*this);
    }
  }

  void cancelWritable() {
    if (writable_) {
      std::exchange(writable_, std::nullopt)
          ->setException(folly::make_exception_wrapper<folly::OperationCancelled>());
    }
  }

  FabricChannelTransport& transport_;
  const bool control_;
  std::optional<uint64_t> inbound_;
  std::optional<uint64_t> outbound_;
  folly::IOBufQueue buf_{folly::IOBufQueue::cacheChainLength()};
  bool fin_{false};
  std::optional<uint32_t> readError_;
  bool cancelled_{false};
  bool readDone_{false};
  bool writeDone_{false};
  std::optional<folly::Promise<StreamData>> promise_;
  std::optional<folly::Promise<uint64_t>> writable_;
  uint64_t written_{0};
};

FabricChannelTransport::FabricChannelTransport(
    std::weak_ptr<FabricChannelIo> io,
    folly::Executor* exec,
    uint64_t node,
    uint64_t scope,
    bool client,
    uint64_t moqtVersion
)
    : io_(std::move(io)), exec_(exec), node_(node), scope_(scope), client_(client),
      moqtVersion_(moqtVersion) {}

FabricChannelTransport::~FabricChannelTransport() {
  if (!closed_) {
    closed_ = true;
    onClose_ = nullptr;
    closeStreams(true);
  }
}

uint64_t FabricChannelTransport::nextStreamId(bool uni) {
  const uint64_t n = uni ? nextUni_++ : nextBidi_++;
  return (n << 2) | (client_ ? 0 : 1) | (uni ? 2 : 0);
}

bool FabricChannelTransport::isLocal(uint64_t streamId) const {
  return ((streamId & 1) == 0) == client_;
}

FabricChannelPreamble FabricChannelTransport::preamble() const {
  return FabricChannelPreamble{.fromClient = client_, .scope = scope_, .moqtVersion = moqtVersion_};
}

FabricChannelTransport::Stream*
FabricChannelTransport::addStream(uint64_t streamId, bool readable, bool writable, bool control) {
  auto stream = std::make_unique<Stream>(*this, streamId, readable, writable, control);
  auto* raw = stream.get();
  streams_.insert_or_assign(streamId, std::move(stream));
  return raw;
}

FabricChannelTransport::Stream* FabricChannelTransport::findStream(uint64_t streamId) {
  auto it = streams_.find(streamId);
  return it == streams_.end() ? nullptr : it->second.get();
}

void FabricChannelTransport::retire(Stream& stream) {
  exec_->add([weak = weak_from_this(), id = stream.id()] {
    auto self = weak.lock();
    if (!self || self->closed_) {
      return;
    }
    auto it = self->streams_.find(id);
    if (it != self->streams_.end() && it->second->done()) {
      self->streams_.erase(it);
    }
  });
}

void FabricChannelTransport::closeStreams(bool reset) {
  auto io = io_.lock();
  for (auto& [_, stream] : streams_) {
    stream->abandon(io.get());
  }
  inbound_.clear();
  outbound_.clear();
  if (io && controlOut_) {
    io->closeChannel(*controlOut_, reset);
  }
  if (io && controlIn_) {
    io->stopInboundChannel(*controlIn_);
  }
  controlOut_.reset();
  controlIn_.reset();
  controlBuf_.move();
  payload_.reset();
  if (onClose_) {
    exec_->add([onClose = std::move(onClose_)]() mutable { onClose(); });
  }
}

bool FabricChannelTransport::writable() const {
  auto io = io_.lock();
  return !io || io->channelsWritable();
}

void FabricChannelTransport::onWritable() {
  for (auto& [_, stream] : streams_) {
    stream->wake();
  }
}

bool FabricChannelTransport::sendFrame(
    uint64_t streamId,
    FrameType type,
    uint64_t value,
    const folly::IOBuf* payload
) {
  if (closed_) {
    return false;
  }
  auto io = io_.lock();
  if (!io) {
    return false;
  }
  if (!controlOut_) {
    controlOut_ =
        io->openChannel(node_, moq::fabric::DataType::kControlSignaling, kControlPriority);
    auto control = preamble();
    control.control = true;
    io->sendChannel(*controlOut_, std::make_shared<const std::vector<uint8_t>>(control.encode()));
  }
  std::vector<uint8_t> header;
  header.reserve(kMaxFrameHeader);
  appendVarint(header, streamId);
  appendVarint(header, folly::to_underlying(type));
  appendVarint(header, value);
  auto bytes = copyOut(payload);
  bytes->insert(bytes->begin(), header.begin(), header.end());
  io->sendChannel(*controlOut_, std::move(bytes));
  return true;
}

FabricChannelTransport::Stream* FabricChannelTransport::frameStream(uint64_t streamId, bool opens) {
  if (auto* stream = findStream(streamId)) {
    return stream->control() ? stream : nullptr;
  }
  if (isLocal(streamId) || !opens) {
    return nullptr;
  }
  const bool uni = (streamId & 2) != 0;
  auto& next = uni ? nextPeerUni_ : nextPeerBidi_;
  if ((streamId >> 2) < next) {
    return nullptr;
  }
  next = (streamId >> 2) + 1;
  auto handler = handler_.lock();
  if (!handler) {
    return nullptr;
  }
  auto* stream = addStream(streamId, true, !uni, true);
  if (uni) {
    handler->onNewUniStream(stream);
  } else {
    handler->onNewBidiStream(BidiStreamHandle{stream, stream});
  }
  return stream;
}

void FabricChannelTransport::onControlData(std::unique_ptr<folly::IOBuf> data) {
  controlBuf_.append(std::move(data));
  while (!closed_) {
    if (payload_) {
      const auto available = controlBuf_.chainLength();
      if (payload_->remaining > 0) {
        if (available == 0) {
          return;
        }
        const auto n = std::min<uint64_t>(payload_->remaining, available);
        auto chunk = controlBuf_.split(n);
        payload_->remaining -= n;
        if (auto* stream = frameStream(payload_->streamId, false)) {
          stream->deliver(std::move(chunk));
        }
        if (payload_->remaining > 0) {
          return;
        }
      }
      const auto done = *std::exchange(payload_, std::nullopt);
      if (done.fin) {
        if (auto* stream = frameStream(done.streamId, false)) {
          stream->finishInbound(false);
        }
      }
      continue;
    }
    const auto available = controlBuf_.chainLength();
    if (available == 0) {
      return;
    }
    controlBuf_.gather(std::min(available, kMaxFrameHeader));
    const auto* head = controlBuf_.front();
    const auto* bytes = head->data();
    const auto size = head->length();
    uint64_t fields[3];
    size_t offset = 0;
    for (auto& field : fields) {
      const auto n = readVarint(bytes + offset, size - offset, field);
      if (n == 0) {
        return;
      }
      offset += n;
    }
    const auto [streamId, type, value] = fields;
    if (type > folly::to_underlying(FrameType::kStopSending)) {
      XLOG(WARNING) << "moq-fabric closed the channel session with node " << node_
                    << " on an unknown control frame type " << type;
      fail(kSessionGone);
      return;
    }
    controlBuf_.trimStart(offset);
    switch (static_cast<FrameType>(type)) {
    case FrameType::kData:
    case FrameType::kFin:
      // Opens the stream now, so an empty kFin still reaches it.
      frameStream(streamId, true);
      payload_ = PendingPayload{streamId, value, type == folly::to_underlying(FrameType::kFin)};
      break;
    case FrameType::kReset:
      if (auto* stream = frameStream(streamId, false)) {
        stream->finishInbound(true);
      }
      break;
    case FrameType::kStopSending:
      if (auto* stream = frameStream(streamId, false)) {
        stream->stopped();
      }
      break;
    }
  }
}

bool FabricChannelTransport::onInboundChannel(
    uint64_t channelId,
    const FabricChannelPreamble& preamble
) {
  if (closed_ || inbound_.contains(channelId) || controlIn_ == channelId) {
    return false;
  }
  if (preamble.control) {
    if (controlIn_) {
      return false;
    }
    controlIn_ = channelId;
    return true;
  }
  // Only a peer's unidirectional stream has a channel of its own. Channels can arrive in any
  // order, so a lower stream id can still be new.
  const auto streamId = preamble.streamId;
  if ((streamId & 2) == 0 || isLocal(streamId) || streams_.contains(streamId)) {
    return false;
  }
  auto handler = handler_.lock();
  if (!handler) {
    return false;
  }
  auto* stream = addStream(streamId, true, false, false);
  stream->attachInbound(channelId);
  inbound_.emplace(channelId, streamId);
  handler->onNewUniStream(stream);
  return true;
}

void FabricChannelTransport::onInboundData(uint64_t channelId, std::unique_ptr<folly::IOBuf> data) {
  if (controlIn_ == channelId) {
    onControlData(std::move(data));
    return;
  }
  auto it = inbound_.find(channelId);
  if (it == inbound_.end()) {
    return;
  }
  if (auto* stream = findStream(it->second)) {
    stream->deliver(std::move(data));
  }
}

void FabricChannelTransport::onInboundClosed(uint64_t channelId, bool reset) {
  if (controlIn_ == channelId) {
    // The peer's session is over.
    controlIn_.reset();
    fail(kSessionGone);
    return;
  }
  auto it = inbound_.find(channelId);
  if (it == inbound_.end()) {
    return;
  }
  const auto streamId = it->second;
  inbound_.erase(it);
  if (auto* stream = findStream(streamId)) {
    stream->finishInbound(reset);
  }
}

void FabricChannelTransport::onOutboundClosed(uint64_t handle) {
  // Every request goes on the control channel. A peer that refused the session or lost it
  // stops it.
  if (controlOut_ == handle) {
    controlOut_.reset();
    fail(kSessionGone);
    return;
  }
  auto it = outbound_.find(handle);
  if (it == outbound_.end()) {
    return;
  }
  const auto streamId = it->second;
  outbound_.erase(it);
  if (auto* stream = findStream(streamId)) {
    stream->stopped();
  }
}

void FabricChannelTransport::fail(uint32_t error) {
  if (closed_) {
    return;
  }
  closed_ = true;
  auto handler = handler_.lock();
  closeStreams(true);
  if (handler) {
    handler->onSessionEnd(error);
  }
}

folly::Expected<proxygen::WebTransport::StreamWriteHandle*, ErrorCode>
FabricChannelTransport::createUniStream() {
  if (closed_) {
    return folly::makeUnexpected(ErrorCode::SESSION_TERMINATED);
  }
  // A session that has a unidirectional control stream opens it first, in start().
  const bool control = nextUni_ == 0 && moxygen::useUniControlStreams(moqtVersion_);
  return addStream(nextStreamId(true), false, true, control);
}

folly::Expected<proxygen::WebTransport::BidiStreamHandle, ErrorCode>
FabricChannelTransport::createBidiStream() {
  if (closed_) {
    return folly::makeUnexpected(ErrorCode::SESSION_TERMINATED);
  }
  auto* stream = addStream(nextStreamId(false), true, true, true);
  return BidiStreamHandle{stream, stream};
}

folly::SemiFuture<folly::Unit> FabricChannelTransport::awaitUniStreamCredit() {
  return folly::makeSemiFuture();
}

folly::SemiFuture<folly::Unit> FabricChannelTransport::awaitBidiStreamCredit() {
  return folly::makeSemiFuture();
}

folly::Expected<folly::SemiFuture<proxygen::WebTransport::StreamData>, ErrorCode>
FabricChannelTransport::readStreamData(uint64_t id) {
  auto* stream = findStream(id);
  if (!stream) {
    return folly::makeUnexpected(ErrorCode::INVALID_STREAM_ID);
  }
  return stream->readStreamData();
}

folly::Expected<proxygen::WebTransport::FCState, ErrorCode> FabricChannelTransport::writeStreamData(
    uint64_t id,
    std::unique_ptr<folly::IOBuf> data,
    bool fin,
    ByteEventCallback* deliveryCallback,
    bool checkpoint
) {
  auto* stream = findStream(id);
  if (!stream) {
    return folly::makeUnexpected(ErrorCode::INVALID_STREAM_ID);
  }
  return stream->writeStreamData(std::move(data), fin, deliveryCallback, checkpoint);
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::resetStream(uint64_t streamId, uint32_t error) {
  auto* stream = findStream(streamId);
  if (!stream) {
    return folly::makeUnexpected(ErrorCode::INVALID_STREAM_ID);
  }
  return stream->resetStream(error, false);
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::setPriority(uint64_t streamId, quic::PriorityQueue::Priority priority) {
  auto* stream = findStream(streamId);
  if (!stream) {
    return folly::makeUnexpected(ErrorCode::INVALID_STREAM_ID);
  }
  return stream->setPriority(priority);
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::setPriorityQueue(std::unique_ptr<quic::PriorityQueue> /*queue*/) noexcept {
  return folly::unit;
}

folly::Expected<folly::SemiFuture<uint64_t>, ErrorCode>
FabricChannelTransport::awaitWritable(uint64_t streamId) {
  auto* stream = findStream(streamId);
  if (!stream) {
    return folly::makeUnexpected(ErrorCode::INVALID_STREAM_ID);
  }
  return stream->awaitWritable();
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::stopSending(uint64_t streamId, uint32_t error) {
  auto* stream = findStream(streamId);
  if (!stream) {
    return folly::makeUnexpected(ErrorCode::INVALID_STREAM_ID);
  }
  return stream->stopSending(error);
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::sendDatagram(std::unique_ptr<folly::IOBuf> /*datagram*/) {
  return folly::makeUnexpected(ErrorCode::GENERIC_ERROR);
}

quic::TransportInfo FabricChannelTransport::getTransportInfo() const {
  return {};
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::closeSession(folly::Optional<uint32_t> /*error*/) {
  if (closed_) {
    return folly::unit;
  }
  closed_ = true;
  closeStreams(false);
  return folly::unit;
}

} // namespace openmoq::moqx
