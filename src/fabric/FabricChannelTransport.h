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
#include <moq/fabric/types.h>
#include <proxygen/lib/http/webtransport/WebTransport.h>
#include <proxygen/lib/http/webtransport/WtStreamManager.h>
#include <proxygen/lib/http/webtransport/WtUtils.h>
#include <proxygen/lib/transport/qmux/QmuxCodec.h>
#include <quic/priority/HTTPPriorityQueue.h>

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
  // and the MoQT control streams as QMUX records. Any other channel carries one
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

// Built before WtSessionBase, which holds a reference to the WtStreamManager.
struct FabricChannelStreams : proxygen::detail::WtStreamManager::EgressCallback {
  explicit FabricChannelStreams(bool client);
  void eventsAvailable() noexcept override = 0;

  quic::HTTPPriorityQueue priorityQueue;
  proxygen::detail::WtStreamManagerIngressCallback peerStreams;
  proxygen::detail::WtStreamManager streams;
};

// One MoQT session to one fabric node, carried on node channels. WtStreamManager holds the
// streams. Each end opens one control channel when the session starts, and sends QMUX records
// on it for every bidirectional stream and the unidirectional control stream. Every
// other unidirectional stream, such as a FETCH response, has a channel of its own at the
// stream's MoQT priority, so one stalled stream does not delay the others. Writes to those
// channels wait while FabricChannelIo::channelsWritable is false. Datagrams are not
// supported. Runs on one executor.
class FabricChannelTransport : private FabricChannelStreams,
                               public proxygen::detail::WtSessionBase,
                               public std::enable_shared_from_this<FabricChannelTransport> {
public:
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
  // The channel bytes drained below the budget.
  void onWritable();

  folly::Expected<StreamWriteHandle*, ErrorCode> createUniStream() noexcept override;
  folly::Expected<BidiStreamHandle, ErrorCode> createBidiStream() noexcept override;
  folly::Expected<folly::Unit, ErrorCode> sendDatagram(std::unique_ptr<folly::IOBuf> datagram
  ) noexcept override;
  const folly::SocketAddress& getLocalAddress() const override { return address_; }
  const folly::SocketAddress& getPeerAddress() const override { return address_; }
  folly::Expected<folly::Unit, ErrorCode> closeSession(folly::Optional<uint32_t> error
  ) noexcept override;

private:
  // Feeds the peer's QMUX frames to the streams.
  class Frames : public proxygen::qmux::QmuxCodec::Callback {
  public:
    using proxygen::qmux::QmuxCodec::Callback::Callback;
    void onConnectionClose(proxygen::qmux::QxConnectionClose close) noexcept override;
    void onTransportParameters(proxygen::qmux::QxTransportParams params) noexcept override;
    void onPing(proxygen::qmux::QxPing) noexcept override {}
    void onPong(proxygen::qmux::QxPing) noexcept override {}
  };

  void eventsAvailable() noexcept override;
  // Writes what the streams have queued: control frames, then stream data by priority.
  void flush();
  // A unidirectional stream other than the control stream has a channel of its own.
  bool ownChannel(uint64_t streamId) const;
  void sendControl(FabricChannelIo& io, std::unique_ptr<folly::IOBuf> records);
  void sendStream(
      FabricChannelIo& io,
      uint64_t streamId,
      uint8_t priority,
      std::unique_ptr<folly::IOBuf> data,
      bool fin
  );
  // Sets the send windows of every stream from the peer's transport parameters.
  void onPeerParams(const proxygen::qmux::QxTransportParams& params);
  // Grants the stream its send window from the peer's transport parameters, if they have arrived.
  void grantSend(uint64_t streamId);
  // Hands the peer streams that the last input opened to the handler.
  void notifyPeerStreams();
  // Releases every channel, and runs onClose_ a turn later.
  void closeChannels(bool reset);

  std::weak_ptr<FabricChannelIo> io_;
  folly::Executor* exec_;
  const uint64_t node_;
  const uint64_t scope_;
  const bool client_;
  const uint64_t moqtVersion_;
  std::weak_ptr<proxygen::WebTransportHandler> handler_;
  folly::Function<void()> onClose_;
  bool closed_{false};
  bool flushScheduled_{false};
  // The unidirectional control stream that this end opened.
  std::optional<uint64_t> controlUni_;
  std::optional<uint64_t> controlOut_; // handle
  std::optional<uint64_t> controlIn_;  // channel id
  std::optional<proxygen::qmux::QxTransportParams> peerParams_;
  Frames frames_;
  proxygen::qmux::QmuxCodec codec_;
  folly::F14FastMap<uint64_t, uint64_t> inbound_;    // channel id to stream id
  folly::F14FastMap<uint64_t, uint64_t> inStreams_;  // stream id to channel id
  folly::F14FastMap<uint64_t, uint64_t> outbound_;   // channel handle to stream id
  folly::F14FastMap<uint64_t, uint64_t> outStreams_; // stream id to channel handle
  folly::SocketAddress address_;
};

} // namespace openmoq::moqx
