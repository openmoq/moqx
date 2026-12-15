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
};

// The first bytes of every channel a channel session opens.
struct FabricChannelPreamble {
  static constexpr uint8_t kVersion = 1;
  // The longest encoding: version, flags, and two 8-byte varints.
  static constexpr size_t kMaxBytes = 18;

  // The sender is the MoQT client of the session.
  bool fromClient{false};
  uint64_t scope{0};
  // WebTransport numbering: bit 0 is set for a server-initiated stream, bit 1 for a
  // unidirectional one.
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

// One MoQT session to one fabric node, carried on node channels. Each direction of a
// WebTransport stream is one channel: a bidirectional stream is a channel each way, and a
// unidirectional stream is one channel. Datagrams are not supported. Runs on one executor.
class FabricChannelTransport : public proxygen::WebTransport,
                               public std::enable_shared_from_this<FabricChannelTransport> {
public:
  FabricChannelTransport(
      std::weak_ptr<FabricChannelIo> io,
      folly::Executor* exec,
      uint64_t node,
      uint64_t scope,
      bool client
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
  bool closed() const { return closed_; }

  // An inbound channel carrying streamId, after FabricCore read its preamble. False when the
  // stream cannot take it; the caller stops the channel.
  bool onInboundChannel(uint64_t channelId, uint64_t streamId);
  void onInboundData(uint64_t channelId, std::unique_ptr<folly::IOBuf> data);
  void onInboundClosed(uint64_t channelId, bool reset);
  // An outbound channel failed to open, or was stopped or lost.
  void onOutboundClosed(uint64_t handle);
  // Ends the session from below: the handler sees onSessionEnd.
  void fail(uint32_t error);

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

  uint64_t nextStreamId(bool uni);
  bool isLocal(uint64_t streamId) const;
  Stream* addStream(uint64_t streamId, bool readable, bool writable);
  Stream* findStream(uint64_t streamId);
  // Drops the stream a turn later: its handle can be on the caller's stack.
  void retire(Stream& stream);
  // Releases every stream and runs onClose_ a turn later.
  void closeStreams();

  std::weak_ptr<FabricChannelIo> io_;
  folly::Executor* exec_;
  const uint64_t node_;
  const uint64_t scope_;
  const bool client_;
  std::weak_ptr<proxygen::WebTransportHandler> handler_;
  folly::Function<void()> onClose_;
  bool closed_{false};
  uint64_t nextBidi_{0};
  uint64_t nextUni_{0};
  folly::F14NodeMap<uint64_t, std::unique_ptr<Stream>> streams_;
  folly::F14FastMap<uint64_t, uint64_t> inbound_;  // channel id to stream id
  folly::F14FastMap<uint64_t, uint64_t> outbound_; // channel handle to stream id
  folly::SocketAddress address_;
};

} // namespace openmoq::moqx
