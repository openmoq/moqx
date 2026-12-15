/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricChannelTransport.h"

#include <folly/OperationCancelled.h>
#include <folly/logging/xlog.h>

#include <limits>
#include <utility>

namespace openmoq::moqx {
namespace {

using ErrorCode = proxygen::WebTransport::ErrorCode;

// MoQT control messages go ahead of fetched objects on every hop.
constexpr uint8_t kControlPriority = 1;
constexpr uint8_t kDataPriority = 2;

constexpr uint64_t kMaxVarint = (uint64_t(1) << 62) - 1;
// The client's first bidirectional stream. Draft 16 sends the whole MoQT control flow on it.
constexpr uint64_t kControlStreamId = 0;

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

folly::exception_wrapper streamError(uint32_t code) {
  return folly::make_exception_wrapper<proxygen::WebTransport::Exception>(code);
}

} // namespace

std::vector<uint8_t> FabricChannelPreamble::encode() const {
  std::vector<uint8_t> out;
  out.reserve(kMaxBytes);
  out.push_back(kVersion);
  out.push_back(fromClient ? 1 : 0);
  appendVarint(out, scope);
  appendVarint(out, streamId);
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
  if (data[0] != FabricChannelPreamble::kVersion || (data[1] & ~uint8_t(1)) != 0) {
    out.status = Status::Invalid;
    return out;
  }
  out.preamble.fromClient = data[1] & 1;
  size_t offset = 2;
  const auto scopeBytes = readVarint(data + offset, size - offset, out.preamble.scope);
  if (scopeBytes == 0) {
    return out;
  }
  offset += scopeBytes;
  const auto streamBytes = readVarint(data + offset, size - offset, out.preamble.streamId);
  if (streamBytes == 0) {
    return out;
  }
  out.length = offset + streamBytes;
  out.status = Status::Ok;
  return out;
}

class FabricChannelTransport::Stream : public proxygen::WebTransport::StreamReadHandle,
                                       public proxygen::WebTransport::StreamWriteHandle {
public:
  Stream(FabricChannelTransport& transport, uint64_t id, bool readable, bool writable)
      : StreamReadHandle(id), StreamWriteHandle(id), transport_(transport), readDone_(!readable),
        writeDone_(!writable) {}

  uint64_t id() const { return StreamReadHandle::getID(); }
  bool done() const { return readDone_ && writeDone_; }
  bool readDone() const { return readDone_; }
  bool hasInbound() const { return inbound_.has_value(); }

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

  folly::Expected<folly::Unit, ErrorCode> stopSending(uint32_t /*error*/) override {
    if (readDone_) {
      return folly::unit;
    }
    if (inbound_) {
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
    auto io = transport_.io_.lock();
    if (!io) {
      return folly::makeUnexpected(ErrorCode::SESSION_TERMINATED);
    }
    if (!outbound_) {
      const bool uni = (id() & 2) != 0;
      outbound_ = io->openChannel(
          transport_.node_,
          uni ? moq::fabric::DataType::kFetchNewStream : moq::fabric::DataType::kControlSignaling,
          uni ? kDataPriority : kControlPriority
      );
      transport_.outbound_.emplace(*outbound_, id());
      const FabricChannelPreamble preamble{
          .fromClient = transport_.client_,
          .scope = transport_.scope_,
          .streamId = id()
      };
      io->sendChannel(*outbound_, std::make_shared<const std::vector<uint8_t>>(preamble.encode()));
    }
    if (length > 0) {
      auto bytes = std::make_shared<std::vector<uint8_t>>();
      bytes->reserve(length);
      for (const auto range : *data) {
        bytes->insert(bytes->end(), range.begin(), range.end());
      }
      written_ += length;
      io->sendChannel(*outbound_, std::move(bytes));
    }
    if (fin) {
      io->closeChannel(*outbound_, false);
      finishWrite();
    }
    if (deliveryCallback) {
      deliveryCallback->onByteEvent(id(), written_);
    }
    return FCState::UNBLOCKED;
  }

  folly::Expected<folly::Unit, ErrorCode> resetStream(uint32_t error, bool /*reliable*/) override {
    if (writeDone_) {
      return folly::unit;
    }
    if (outbound_) {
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
    return folly::makeSemiFuture<uint64_t>(std::numeric_limits<uint32_t>::max());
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

  // The inbound channel ended: finished cleanly, or reset.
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

  // The peer stopped the outbound channel, or it was lost.
  void stopped() {
    outbound_.reset();
    if (writeDone_) {
      return;
    }
    StreamWriteHandle::ex_ = streamError(0);
    finishWrite();
    StreamWriteHandle::cs_.requestCancellation();
  }

  // The session is closing. Releases both channels; the handles stay valid until the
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
  }

private:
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
    if (done()) {
      transport_.retire(*this);
    }
  }

  FabricChannelTransport& transport_;
  std::optional<uint64_t> inbound_;
  std::optional<uint64_t> outbound_;
  folly::IOBufQueue buf_{folly::IOBufQueue::cacheChainLength()};
  bool fin_{false};
  std::optional<uint32_t> readError_;
  bool cancelled_{false};
  bool readDone_{false};
  bool writeDone_{false};
  std::optional<folly::Promise<StreamData>> promise_;
  uint64_t written_{0};
};

FabricChannelTransport::FabricChannelTransport(
    std::weak_ptr<FabricChannelIo> io,
    folly::Executor* exec,
    uint64_t node,
    uint64_t scope,
    bool client
)
    : io_(std::move(io)), exec_(exec), node_(node), scope_(scope), client_(client) {}

FabricChannelTransport::~FabricChannelTransport() {
  if (!closed_) {
    closed_ = true;
    auto io = io_.lock();
    for (auto& [_, stream] : streams_) {
      stream->abandon(io.get());
    }
  }
}

uint64_t FabricChannelTransport::nextStreamId(bool uni) {
  const uint64_t n = uni ? nextUni_++ : nextBidi_++;
  return (n << 2) | (client_ ? 0 : 1) | (uni ? 2 : 0);
}

bool FabricChannelTransport::isLocal(uint64_t streamId) const {
  return ((streamId & 1) == 0) == client_;
}

FabricChannelTransport::Stream*
FabricChannelTransport::addStream(uint64_t streamId, bool readable, bool writable) {
  auto stream = std::make_unique<Stream>(*this, streamId, readable, writable);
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

void FabricChannelTransport::closeStreams() {
  auto io = io_.lock();
  for (auto& [_, stream] : streams_) {
    stream->abandon(io.get());
  }
  inbound_.clear();
  outbound_.clear();
  if (onClose_) {
    exec_->add([onClose = std::move(onClose_)]() mutable { onClose(); });
  }
}

bool FabricChannelTransport::onInboundChannel(uint64_t channelId, uint64_t streamId) {
  if (closed_ || inbound_.contains(channelId)) {
    return false;
  }
  const bool uni = (streamId & 2) != 0;
  if (isLocal(streamId)) {
    // Only the read half of a bidirectional stream this end opened arrives this way.
    auto* stream = uni ? nullptr : findStream(streamId);
    if (!stream || stream->readDone() || stream->hasInbound()) {
      return false;
    }
    stream->attachInbound(channelId);
    inbound_.emplace(channelId, streamId);
    return true;
  }
  auto handler = handler_.lock();
  if (!handler || streams_.contains(streamId)) {
    return false;
  }
  auto* stream = addStream(streamId, true, !uni);
  stream->attachInbound(channelId);
  inbound_.emplace(channelId, streamId);
  if (uni) {
    handler->onNewUniStream(stream);
  } else {
    handler->onNewBidiStream(BidiStreamHandle{stream, stream});
  }
  return true;
}

void FabricChannelTransport::onInboundData(uint64_t channelId, std::unique_ptr<folly::IOBuf> data) {
  auto it = inbound_.find(channelId);
  if (it == inbound_.end()) {
    return;
  }
  if (auto* stream = findStream(it->second)) {
    stream->deliver(std::move(data));
  }
}

void FabricChannelTransport::onInboundClosed(uint64_t channelId, bool reset) {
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
  auto it = outbound_.find(handle);
  if (it == outbound_.end()) {
    return;
  }
  const auto streamId = it->second;
  outbound_.erase(it);
  if (auto* stream = findStream(streamId)) {
    stream->stopped();
  }
  // The control stream carries every request. A peer that refused the session or lost it
  // stops this channel.
  if (streamId == kControlStreamId) {
    fail(kSessionGone);
  }
}

void FabricChannelTransport::fail(uint32_t error) {
  if (closed_) {
    return;
  }
  closed_ = true;
  auto handler = handler_.lock();
  closeStreams();
  if (handler) {
    handler->onSessionEnd(error);
  }
}

folly::Expected<proxygen::WebTransport::StreamWriteHandle*, ErrorCode>
FabricChannelTransport::createUniStream() {
  if (closed_) {
    return folly::makeUnexpected(ErrorCode::SESSION_TERMINATED);
  }
  return addStream(nextStreamId(true), false, true);
}

folly::Expected<proxygen::WebTransport::BidiStreamHandle, ErrorCode>
FabricChannelTransport::createBidiStream() {
  if (closed_) {
    return folly::makeUnexpected(ErrorCode::SESSION_TERMINATED);
  }
  auto* stream = addStream(nextStreamId(false), true, true);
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
  closeStreams();
  return folly::unit;
}

} // namespace openmoq::moqx
