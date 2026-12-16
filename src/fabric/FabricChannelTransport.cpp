/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricChannelTransport.h"

#include <folly/logging/xlog.h>
#include <moxygen/MoQTypes.h>
#include <moxygen/MoQVersions.h>
#include <proxygen/lib/http/codec/webtransport/WebTransportFramer.h>
#include <proxygen/lib/transport/qmux/QmuxFramer.h>
#include <quic/codec/QuicInteger.h>
#include <quic/priority/HTTPPriorityQueue.h>

#include <utility>

namespace openmoq::moqx {
namespace {

using ErrorCode = proxygen::WebTransport::ErrorCode;

// MoQT control messages go ahead of fetched objects on every hop.
constexpr uint8_t kControlPriority = 1;

using proxygen::detail::kMaxVarint;
constexpr uint8_t kFlagFromClient = 1;
constexpr uint8_t kFlagControl = 2;
// The most bytes one stream writes to its channel per flush.
constexpr uint64_t kMaxWrite = 64 * 1024;
// Both ends parse with QmuxCodec's default record limit.
constexpr uint64_t kMaxRecord = proxygen::qmux::kDefaultMaxRecordSize;
// The most bytes a STREAM frame's type, stream id and length take.
constexpr uint64_t kStreamFrameOverhead = 17;

class Records {
public:
  void add(folly::IOBufQueue& frame) {
    if (record_.chainLength() + frame.chainLength() > kMaxRecord) {
      close();
    }
    record_.append(frame.move());
  }
  std::unique_ptr<folly::IOBuf> take() {
    close();
    return out_.move();
  }

private:
  void close() {
    if (!record_.empty()) {
      proxygen::qmux::writeRecord(out_, record_.move());
    }
  }
  folly::IOBufQueue record_{folly::IOBufQueue::cacheChainLength()};
  folly::IOBufQueue out_{folly::IOBufQueue::cacheChainLength()};
};

// The bytes a peer can send on one stream ahead of what this end has read.
constexpr uint64_t kStreamWindow = 4 * 1024 * 1024;

// Connection flow control is off because a reset channel drops the bytes in flight, which
// would leak connection credit. Send windows start at 0 until the peer's transport parameters
// arrive.
constexpr proxygen::detail::WtStreamManager::WtConfig kStreamConfig{
    .selfMaxStreamsBidi = kMaxVarint,
    .selfMaxStreamsUni = kMaxVarint,
    .selfMaxConnData = kMaxVarint,
    .selfMaxStreamDataBidiLocal = kStreamWindow,
    .selfMaxStreamDataBidiRemote = kStreamWindow,
    .selfMaxStreamDataUni = kStreamWindow,
    .peerMaxStreamsBidi = kMaxVarint,
    .peerMaxStreamsUni = kMaxVarint,
    .peerMaxConnData = kMaxVarint,
    .peerMaxStreamDataBidiLocal = 0,
    .peerMaxStreamDataBidiRemote = 0,
    .peerMaxStreamDataUni = 0,
};

void appendVarint(std::vector<uint8_t>& out, uint64_t value) {
  auto written = quic::encodeQuicInteger(value, [&out](auto piece) {
    for (auto shift = 8 * sizeof(piece); shift > 0;) {
      shift -= 8;
      out.push_back(static_cast<uint8_t>(piece >> shift));
    }
  });
  XCHECK(written.has_value());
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
  quic::ContiguousReadCursor cursor(data + 2, size - 2);
  for (uint64_t* field : {&out.preamble.scope, &out.preamble.moqtVersion}) {
    auto value = quic::decodeQuicInteger(cursor);
    if (!value) {
      return out;
    }
    *field = value->first;
  }
  if (!out.preamble.control) {
    auto value = quic::decodeQuicInteger(cursor);
    if (!value) {
      return out;
    }
    out.preamble.streamId = value->first;
  }
  out.length = 2 + cursor.getCurrentPosition();
  out.status = Status::Ok;
  return out;
}

FabricChannelStreams::FabricChannelStreams(bool client)
    : streams(
          client ? proxygen::detail::WtDir::Client : proxygen::detail::WtDir::Server,
          kStreamConfig,
          *this,
          peerStreams,
          priorityQueue
      ) {}

FabricChannelTransport::FabricChannelTransport(
    std::weak_ptr<FabricChannelIo> io,
    folly::Executor* exec,
    uint64_t node,
    uint64_t scope,
    bool client,
    uint64_t moqtVersion
)
    : FabricChannelStreams(client), WtSessionBase(exec, streams), io_(std::move(io)), exec_(exec),
      node_(node), scope_(scope), client_(client), moqtVersion_(moqtVersion),
      frames_(streams, *this), codec_(&frames_) {
  // The peer's send windows stay at 0 until these arrive.
  if (auto io = io_.lock()) {
    folly::IOBufQueue frame{folly::IOBufQueue::cacheChainLength()};
    proxygen::qmux::writeTransportParams(
        frame,
        {.initialMaxStreamDataBidiLocal = kStreamWindow,
         .initialMaxStreamDataBidiRemote = kStreamWindow,
         .initialMaxStreamDataUni = kStreamWindow}
    );
    Records records;
    records.add(frame);
    sendControl(*io, records.take());
  }
}

void FabricChannelTransport::Frames::onTransportParameters(proxygen::qmux::QxTransportParams params
) noexcept {
  static_cast<FabricChannelTransport&>(wtSess_).onPeerParams(params);
}

void FabricChannelTransport::Frames::onConnectionClose(proxygen::qmux::QxConnectionClose close
) noexcept {
  sm_.onCloseSession({.err = close.errorCode, .msg = std::move(close.reasonPhrase)});
}

FabricChannelTransport::~FabricChannelTransport() {
  if (!closed_) {
    closed_ = true;
    onClose_ = nullptr;
    streams.shutdown({.err = kSessionGone, .msg = "transport destroyed"});
    closeChannels(true);
  }
}

bool FabricChannelTransport::ownChannel(uint64_t streamId) const {
  return (streamId & 2) != 0 && controlUni_ != streamId;
}

void FabricChannelTransport::eventsAvailable() noexcept {
  if (closed_ || flushScheduled_) {
    return;
  }
  flushScheduled_ = true;
  exec_->add([weak = weak_from_this()] {
    if (auto self = weak.lock()) {
      self->flush();
    }
  });
}

void FabricChannelTransport::onWritable() {
  eventsAvailable();
}

void FabricChannelTransport::flush() {
  flushScheduled_ = false;
  auto io = io_.lock();
  if (closed_ || !io) {
    return;
  }
  using SM = proxygen::detail::WtStreamManager;
  Records records;
  folly::IOBufQueue frame{folly::IOBufQueue::cacheChainLength()};
  proxygen::detail::WtEventVisitor visitor{
      .egress = frame,
      .protocol = proxygen::FrameProtocol::QMUX
  };
  for (auto& event : streams.moveEvents()) {
    if (const auto* reset = std::get_if<SM::ResetStream>(&event);
        reset && ownChannel(reset->streamId)) {
      if (auto it = outStreams_.find(reset->streamId); it != outStreams_.end()) {
        io->closeChannel(it->second, true);
        outbound_.erase(it->second);
        outStreams_.erase(it);
      }
      continue;
    }
    if (const auto* stop = std::get_if<SM::StopSending>(&event)) {
      if (auto it = inStreams_.find(stop->streamId); it != inStreams_.end()) {
        io->stopInboundChannel(it->second);
        inbound_.erase(it->second);
        inStreams_.erase(it);
        // The peer's close of this channel no longer reaches the stream, so end its ingress
        // here. Otherwise the stream stays half closed until the session ends.
        streams.onResetStream({.streamId = stop->streamId, .err = stop->err});
        continue;
      }
    }
    // Closing the control channel ends the session at the peer.
    if (std::holds_alternative<SM::CloseSession>(event) ||
        std::holds_alternative<SM::DrainSession>(event)) {
      continue;
    }
    std::visit(visitor, event);
    records.add(frame);
  }
  while (auto* stream = streams.nextWritable()) {
    const auto id = stream->getID();
    const bool own = ownChannel(id);
    // onWritable flushes the rest.
    if (own && !io->channelsWritable()) {
      break;
    }
    const auto priority = channelPriority(stream->getPriority());
    auto out = streams.dequeue(*stream, own ? kMaxWrite : kMaxRecord - kStreamFrameOverhead);
    if (own) {
      sendStream(*io, id, priority, std::move(out.data), out.fin);
    } else {
      proxygen::writeWTStream(
          frame,
          proxygen::WTStreamCapsule{
              .streamId = id,
              .streamData = std::move(out.data),
              .fin = out.fin
          },
          proxygen::FrameProtocol::QMUX
      );
      records.add(frame);
    }
    if (out.deliveryCallback) {
      out.deliveryCallback->onByteEvent(id, out.lastByteStreamOffset);
    }
  }
  if (auto control = records.take()) {
    sendControl(*io, std::move(control));
  }
}

void FabricChannelTransport::sendControl(
    FabricChannelIo& io,
    std::unique_ptr<folly::IOBuf> records
) {
  if (!controlOut_) {
    controlOut_ = io.openChannel(node_, moq::fabric::DataType::kControlSignaling, kControlPriority);
    auto control = FabricChannelPreamble{
        .fromClient = client_,
        .control = true,
        .scope = scope_,
        .moqtVersion = moqtVersion_
    };
    io.sendChannel(*controlOut_, std::make_shared<const std::vector<uint8_t>>(control.encode()));
  }
  io.sendChannel(*controlOut_, copyOut(records.get()));
}

void FabricChannelTransport::sendStream(
    FabricChannelIo& io,
    uint64_t streamId,
    uint8_t priority,
    std::unique_ptr<folly::IOBuf> data,
    bool fin
) {
  auto it = outStreams_.find(streamId);
  if (it == outStreams_.end()) {
    // moxygen sets the priority before the stream's first write.
    const auto handle = io.openChannel(node_, moq::fabric::DataType::kFetchNewStream, priority);
    it = outStreams_.emplace(streamId, handle).first;
    outbound_.emplace(handle, streamId);
    auto preamble = FabricChannelPreamble{
        .fromClient = client_,
        .scope = scope_,
        .moqtVersion = moqtVersion_,
        .streamId = streamId
    };
    io.sendChannel(handle, std::make_shared<const std::vector<uint8_t>>(preamble.encode()));
  }
  if (data && !data->empty()) {
    io.sendChannel(it->second, copyOut(data.get()));
  }
  if (fin) {
    io.closeChannel(it->second, false);
    outbound_.erase(it->second);
    outStreams_.erase(it);
  }
}

void FabricChannelTransport::onPeerParams(const proxygen::qmux::QxTransportParams& params) {
  if (peerParams_) {
    return;
  }
  peerParams_ = params;
  for (const auto id : streams.streamIds()) {
    grantSend(id);
  }
}

void FabricChannelTransport::grantSend(uint64_t streamId) {
  if (!peerParams_ || !streams.getEgressHandle(streamId)) {
    return;
  }
  const bool local = ((streamId & 1) == 0) == client_;
  uint64_t window = peerParams_->initialMaxStreamDataUni;
  if ((streamId & 2) == 0) {
    // The peer's limits are relative to the peer, so a stream that this end opened is remote to it.
    window = local ? peerParams_->initialMaxStreamDataBidiRemote
                   : peerParams_->initialMaxStreamDataBidiLocal;
  }
  streams.onMaxData(proxygen::detail::WtStreamManager::MaxStreamData{{window}, streamId});
}

void FabricChannelTransport::notifyPeerStreams() {
  auto ids = std::move(peerStreams.peerStreams);
  for (const auto id : ids) {
    grantSend(id);
  }
  auto handler = handler_.lock();
  if (!handler) {
    return;
  }
  for (const auto id : ids) {
    auto stream = streams.getBidiHandle(id);
    if (stream.writeHandle) {
      handler->onNewBidiStream(stream);
    } else if (stream.readHandle) {
      handler->onNewUniStream(stream.readHandle);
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
  const bool peerStream = ((streamId & 1) == 0) != client_;
  if ((streamId & 2) == 0 || !peerStream || streams.getIngressHandle(streamId) ||
      !streams.getOrCreateIngressHandle(streamId)) {
    return false;
  }
  inbound_.emplace(channelId, streamId);
  inStreams_.emplace(streamId, channelId);
  notifyPeerStreams();
  return true;
}

void FabricChannelTransport::onInboundData(uint64_t channelId, std::unique_ptr<folly::IOBuf> data) {
  if (closed_) {
    return;
  }
  if (controlIn_ == channelId) {
    codec_.onIngress(std::move(data));
    notifyPeerStreams();
    if (streams.isClosed()) {
      // The codec closes the streams on a malformed frame or the peer's CONNECTION_CLOSE.
      fail(kSessionGone);
    }
    return;
  }
  auto it = inbound_.find(channelId);
  if (it == inbound_.end()) {
    return;
  }
  auto* stream = streams.getIngressHandle(it->second);
  if (stream && streams.enqueue(*stream, {std::move(data), false}) ==
                    proxygen::detail::WtStreamManager::Fail) {
    fail(kSessionGone);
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
  inStreams_.erase(streamId);
  if (reset) {
    streams.onResetStream({.streamId = streamId});
  } else if (auto* stream = streams.getIngressHandle(streamId)) {
    streams.enqueue(*stream, {nullptr, true});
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
  outStreams_.erase(streamId);
  streams.onStopSending({.streamId = streamId});
}

void FabricChannelTransport::closeChannels(bool reset) {
  if (auto io = io_.lock()) {
    for (const auto& [handle, _] : outbound_) {
      io->closeChannel(handle, true);
    }
    for (const auto& [channelId, _] : inbound_) {
      io->stopInboundChannel(channelId);
    }
    if (controlOut_) {
      io->closeChannel(*controlOut_, reset);
    }
    if (controlIn_) {
      io->stopInboundChannel(*controlIn_);
    }
  }
  inbound_.clear();
  inStreams_.clear();
  outbound_.clear();
  outStreams_.clear();
  controlOut_.reset();
  controlIn_.reset();
  if (onClose_) {
    exec_->add([onClose = std::move(onClose_)]() mutable { onClose(); });
  }
}

void FabricChannelTransport::fail(uint32_t error) {
  if (closed_) {
    return;
  }
  closed_ = true;
  auto handler = handler_.lock();
  streams.shutdown({.err = error, .msg = "moq-fabric channel session ended"});
  closeChannels(true);
  if (handler) {
    handler->onSessionEnd(error);
  }
}

folly::Expected<proxygen::WebTransport::StreamWriteHandle*, ErrorCode>
FabricChannelTransport::createUniStream() noexcept {
  auto stream = WtSessionBase::createUniStream();
  // A session that has a unidirectional control stream opens it first, in start().
  if (stream && !controlUni_ && moxygen::useUniControlStreams(moqtVersion_)) {
    controlUni_ = (*stream)->getID();
  }
  if (stream) {
    grantSend((*stream)->getID());
  }
  return stream;
}

folly::Expected<proxygen::WebTransport::BidiStreamHandle, ErrorCode>
FabricChannelTransport::createBidiStream() noexcept {
  auto stream = WtSessionBase::createBidiStream();
  if (stream) {
    grantSend(stream->writeHandle->getID());
  }
  return stream;
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::sendDatagram(std::unique_ptr<folly::IOBuf> /*datagram*/) noexcept {
  return folly::makeUnexpected(ErrorCode::GENERIC_ERROR);
}

folly::Expected<folly::Unit, ErrorCode>
FabricChannelTransport::closeSession(folly::Optional<uint32_t> error) noexcept {
  if (closed_) {
    return folly::unit;
  }
  closed_ = true;
  streams.shutdown({.err = error.value_or(0), .msg = "closeSession"});
  closeChannels(false);
  return folly::unit;
}

} // namespace openmoq::moqx
