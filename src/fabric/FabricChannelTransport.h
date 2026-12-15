/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Executor.h>
#include <folly/Function.h>
#include <folly/SocketAddress.h>
#include <folly/container/F14Map.h>
#include <folly/futures/Promise.h>
#include <folly/io/IOBufQueue.h>
#include <moq/fabric/types.h>
#include <proxygen/lib/http/webtransport/WebTransport.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace openmoq::moqx {

// Where a FabricChannelTransport writes. FabricCore queues each call behind the earlier ones.
class FabricChannelIo {
public:
  virtual ~FabricChannelIo() = default;
  // A local handle for a new channel to node. Sends and the close queue behind the open.
  virtual uint64_t openChannel(uint64_t node, moq::fabric::DataType type, uint8_t priority) = 0;
  virtual void sendChannel(uint64_t handle, std::shared_ptr<const std::vector<uint8_t>> bytes) = 0;
  virtual void closeChannel(uint64_t handle, bool reset) = 0;
  // Asks the sender of an inbound channel to stop.
  virtual void stopInboundChannel(uint64_t channelId) = 0;
  // False while the bytes queued ahead of moq-fabric are over the channel budget. The sessions
  // then hear FabricChannelSessions::onChannelsWritable once they drain.
  virtual bool channelsWritable() = 0;
};

// The first bytes of every channel a channel session opens.
struct FabricChannelPreamble {
  static constexpr uint8_t kVersion = 1;
  // The longest encoding: version, flags, and three 8-byte varints.
  static constexpr size_t kMaxBytes = 26;

  // The sender is the MoQT client of the session.
  bool fromClient{false};
  // The session's control channel in this direction. It carries every bidirectional stream
  // and the MoQT control streams as control frames. Any other channel carries one
  // unidirectional stream.
  bool control{false};
  uint64_t scope{0};
  // The session's MoQT version. A server session answers in the version its client sent.
  uint64_t moqtVersion{0};
  // The stream a non-control channel carries, in WebTransport numbering: bit 0 is set for a
  // server-initiated stream, bit 1 for a unidirectional one. Not encoded on a control channel.
  uint64_t streamId{0};

  std::vector<uint8_t> encode() const;
};

struct DecodedChannelPreamble {
  enum class Status { NeedMore, Invalid, Ok };
  Status status{Status::NeedMore};
  FabricChannelPreamble preamble;
  // The bytes it took. The channel's stream data follows.
  size_t length{0};
};
DecodedChannelPreamble decodeChannelPreamble(const uint8_t* data, size_t size);

// One MoQT session to one fabric node, carried on node channels. Each end sends on one
// control channel, opened on its first control write. Every bidirectional stream is a
// transaction on the control channels, and so are the unidirectional control streams of
// drafts that have them. Every other unidirectional stream, such as a FETCH response, is one
// channel of its own, opened at the stream's MoQT priority. Writes to those channels block
// while FabricChannelIo::channelsWritable is false. Datagrams are not supported. Runs on one
// executor.
//
// A control frame is a varint stream id, a varint type, and a varint that is the payload
// length for kData and kFin and the error code for kReset and kStopSending. The payload
// follows. kFin ends the stream's data in the sender's direction.
class FabricChannelTransport : public proxygen::WebTransport,
                               public std::enable_shared_from_this<FabricChannelTransport> {
public:
  enum class FrameType : uint8_t { kData = 0, kFin = 1, kReset = 2, kStopSending = 3 };

  FabricChannelTransport(
      std::weak_ptr<FabricChannelIo> io,
      folly::Executor* exec,
      uint64_t node,
      uint64_t scope,
      bool client,
      uint64_t moqtVersion
  );
  ~FabricChannelTransport() override;

  // The session's MoQSession. Held weakly: the session owns this transport.
  void setHandler(std::weak_ptr<proxygen::WebTransportHandler> handler) {
    handler_ = std::move(handler);
  }
  // Runs once, a turn after the session closes.
  void setOnClose(folly::Function<void()> onClose) { onClose_ = std::move(onClose); }

  uint64_t node() const { return node_; }
  uint64_t scope() const { return scope_; }
  bool client() const { return client_; }
  uint64_t moqtVersion() const { return moqtVersion_; }
  bool closed() const { return closed_; }

  // An inbound channel with this preamble, which FabricChannelSessions has read and matched
  // to this session. False when the session cannot take it; the caller stops the channel.
  bool onInboundChannel(uint64_t channelId, const FabricChannelPreamble& preamble);
  void onInboundData(uint64_t channelId, std::unique_ptr<folly::IOBuf> data);
  void onInboundClosed(uint64_t channelId, bool reset);
  // An outbound channel failed to open, or was stopped or lost.
  void onOutboundClosed(uint64_t handle);
  // Ends the session from below: the handler sees onSessionEnd.
  void fail(uint32_t error);
  // The channel bytes drained below the budget. Wakes the streams waiting to write.
  void onWritable();

  folly::Expected<StreamWriteHandle*, ErrorCode> createUniStream() override;
  folly::Expected<BidiStreamHandle, ErrorCode> createBidiStream() override;
  folly::SemiFuture<folly::Unit> awaitUniStreamCredit() override;
  folly::SemiFuture<folly::Unit> awaitBidiStreamCredit() override;
  folly::Expected<folly::SemiFuture<StreamData>, ErrorCode> readStreamData(uint64_t id) override;
  using WebTransport::writeStreamData;
  folly::Expected<FCState, ErrorCode> writeStreamData(
      uint64_t id,
      std::unique_ptr<folly::IOBuf> data,
      bool fin,
      ByteEventCallback* deliveryCallback,
      bool checkpoint
  ) override;
  folly::Expected<folly::Unit, ErrorCode> resetStream(uint64_t streamId, uint32_t error) override;
  folly::Expected<folly::Unit, ErrorCode>
  setPriority(uint64_t streamId, quic::PriorityQueue::Priority priority) override;
  folly::Expected<folly::Unit, ErrorCode>
  setPriorityQueue(std::unique_ptr<quic::PriorityQueue> queue) noexcept override;
  folly::Expected<folly::SemiFuture<uint64_t>, ErrorCode> awaitWritable(uint64_t streamId) override;
  folly::Expected<folly::Unit, ErrorCode> stopSending(uint64_t streamId, uint32_t error) override;
  folly::Expected<folly::Unit, ErrorCode> sendDatagram(std::unique_ptr<folly::IOBuf> datagram
  ) override;
  const folly::SocketAddress& getLocalAddress() const override { return address_; }
  const folly::SocketAddress& getPeerAddress() const override { return address_; }
  quic::TransportInfo getTransportInfo() const override;
  folly::Expected<folly::Unit, ErrorCode> closeSession(folly::Optional<uint32_t> error) override;

private:
  class Stream;
  friend class Stream;

  // A frame being read whose payload has not all arrived.
  struct PendingPayload {
    uint64_t streamId{0};
    uint64_t remaining{0};
    bool fin{false};
  };

  uint64_t nextStreamId(bool uni);
  bool isLocal(uint64_t streamId) const;
  FabricChannelPreamble preamble() const;
  Stream* addStream(uint64_t streamId, bool readable, bool writable, bool control);
  Stream* findStream(uint64_t streamId);
  // Drops the stream a turn later: its handle can be on the caller's stack.
  void retire(Stream& stream);
  // Releases every stream and both control channels, and runs onClose_ a turn later.
  void closeStreams(bool reset);
  bool writable() const;
  // Writes one control frame, opening the control channel first. False when it cannot.
  bool sendFrame(uint64_t streamId, FrameType type, uint64_t value, const folly::IOBuf* payload);
  void onControlData(std::unique_ptr<folly::IOBuf> data);
  // The stream a peer's control frame is for, accepting a new peer stream. Null when the
  // stream is gone.
  Stream* frameStream(uint64_t streamId, bool opens);

  std::weak_ptr<FabricChannelIo> io_;
  folly::Executor* exec_;
  const uint64_t node_;
  const uint64_t scope_;
  const bool client_;
  const uint64_t moqtVersion_;
  std::weak_ptr<proxygen::WebTransportHandler> handler_;
  folly::Function<void()> onClose_;
  bool closed_{false};
  uint64_t nextBidi_{0};
  uint64_t nextUni_{0};
  // The next index of a peer stream that control frames can open, of each kind. Control
  // frames arrive in order, so a frame for a lower one is for a stream that is gone.
  uint64_t nextPeerBidi_{0};
  uint64_t nextPeerUni_{0};
  std::optional<uint64_t> controlOut_; // handle
  std::optional<uint64_t> controlIn_;  // channel id
  folly::IOBufQueue controlBuf_{folly::IOBufQueue::cacheChainLength()};
  std::optional<PendingPayload> payload_;
  folly::F14NodeMap<uint64_t, std::unique_ptr<Stream>> streams_;
  folly::F14FastMap<uint64_t, uint64_t> inbound_;  // channel id to stream id
  folly::F14FastMap<uint64_t, uint64_t> outbound_; // channel handle to stream id
  folly::SocketAddress address_;
};

} // namespace openmoq::moqx
