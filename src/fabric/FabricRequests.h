/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Executor.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/coro/Promise.h>
#include <folly/coro/Task.h>
#include <folly/futures/Promise.h>
#include <folly/hash/Hash.h>
#include <folly/io/IOBuf.h>
#include <moq/fabric/types.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQPublishError.h>
#include <moxygen/MoQTypes.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/Publisher.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace openmoq::moqx {

// Where FabricRequests writes. FabricCore queues each call behind the earlier ones.
class FabricChannelIo {
public:
  virtual ~FabricChannelIo() = default;
  // A local handle for a new channel to node. Sends and the close queue behind the open.
  virtual uint64_t openChannel(uint64_t node, moq::fabric::DataType type, uint8_t priority) = 0;
  virtual void sendChannel(uint64_t handle, std::shared_ptr<const std::vector<uint8_t>> bytes) = 0;
  virtual void closeChannel(uint64_t handle, bool reset) = 0;
  // Asks the sender of an inbound channel to stop.
  virtual void stopInboundChannel(uint64_t channelId) = 0;
  // False while the bytes queued ahead of moq-fabric are over the channel budget. Then
  // FabricRequests::onChannelsWritable follows once they drain.
  virtual bool channelsWritable() = 0;
};

// Answers the requests peers send. FabricCore serves each through the scope's participant, so
// the relay answers from its cache or a local publisher and never sends it back to a peer.
// Called on the worker.
class FabricRequestServer {
public:
  virtual ~FabricRequestServer() = default;
  virtual bool servesScope(uint64_t scope) const = 0;
  virtual folly::coro::Task<moxygen::Publisher::FetchResult> serveFetch(
      uint64_t scope,
      moxygen::Fetch fetch,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  ) = 0;
  virtual folly::coro::Task<moxygen::Publisher::TrackStatusResult>
  serveTrackStatus(uint64_t scope, moxygen::TrackStatus trackStatus) = 0;
};

// The newest MoQT draft moxygen implements. A node writes its requests in it unless the peer
// opened its control channel first, in a draft this node also supports.
inline constexpr uint64_t kFabricRequestVersion = std::ranges::max(moxygen::kSupportedVersions);

// How long a request waits for its reply. A FETCH's objects after FETCH_OK are not bounded.
inline constexpr std::chrono::milliseconds kFabricReplyTimeout{5000};

// The bytes of a FETCH response held for a requesting consumer that reported BLOCKED. Past
// this the FETCH is reset: a node channel cannot pause, so backpressure ends here.
inline constexpr size_t kFabricMaxHeldBytes = 1u << 20;

// The first bytes of every channel FabricRequests opens.
struct FabricChannelPreamble {
  static constexpr uint8_t kVersion = 1;
  // The longest encoding: version, kind, and three 8-byte varints.
  static constexpr size_t kMaxBytes = 26;

  enum class Kind : uint8_t {
    // Every request, reply, and cancel the sender has for the receiver in the scope.
    kControl = 0,
    // The objects of one FETCH, in a MoQT FETCH stream.
    kFetchResponse = 1,
  };

  Kind kind{Kind::kControl};
  uint64_t scope{0};
  // The MoQT version of every message on the channel.
  uint64_t moqtVersion{0};
  // The receiver's transaction a FETCH response answers. Not encoded on a control channel.
  uint64_t transaction{0};

  std::vector<uint8_t> encode() const;
};

struct DecodedChannelPreamble {
  enum class Status { NeedMore, Invalid, Ok };
  Status status{Status::NeedMore};
  FabricChannelPreamble preamble;
  // The bytes it took. The channel's data follows.
  size_t length{0};
};
DecodedChannelPreamble decodeChannelPreamble(const uint8_t* data, size_t size);

// A message on a control channel: a varint transaction, a varint type, a varint payload length,
// and the payload. A transaction is numbered by the node that sent the request, so it names the
// request on every draft, including those whose replies carry no Request ID.
struct FabricControlFrame {
  enum class Type : uint8_t {
    // The sender's MoQT FETCH or TRACK_STATUS.
    kRequest = 0,
    // The MoQT reply to the receiver's request: FETCH_OK, REQUEST_OK, or REQUEST_ERROR.
    kReply = 1,
    // The requester cancels its FETCH. No payload: from draft 18 a FETCH is cancelled by
    // resetting its request stream, which the transaction stands in for.
    kCancel = 2,
    // The serving node abandons the response to the receiver's FETCH. No payload.
    kAbandon = 3,
  };
  // A MoQT control message has a 16-bit length.
  static constexpr size_t kMaxPayload = (1u << 16) + 16;

  uint64_t transaction{0};
  Type type{Type::kRequest};
  std::vector<uint8_t> payload;

  std::vector<uint8_t> encode() const;
};

struct DecodedControlFrame {
  enum class Status { NeedMore, Invalid, Ok };
  Status status{Status::NeedMore};
  FabricControlFrame frame;
  size_t length{0};
};
DecodedControlFrame decodeControlFrame(const uint8_t* data, size_t size);

// FETCH and TRACK_STATUS between fabric nodes on moq-fabric node channels, with moxygen's MoQT
// encoders and parsers and no MoQT session. Each node sends on one control channel per peer node
// and scope, opened on its first message and kept for every later request and reply. Each FETCH
// response is a channel of its own, at the FETCH's subscriber priority. The control channels of a
// node pair are torn down together: when either closes, both close, and every request and response
// on them ends. The next request opens new ones. Runs on one executor.
class FabricRequests : public std::enable_shared_from_this<FabricRequests> {
public:
  // requestVersion is the MoQT version of the control channels this node opens first.
  FabricRequests(
      std::weak_ptr<FabricChannelIo> io,
      std::weak_ptr<FabricRequestServer> server,
      std::shared_ptr<folly::Executor> exec,
      uint64_t requestVersion = kFabricRequestVersion,
      std::chrono::milliseconds replyTimeout = kFabricReplyTimeout,
      size_t maxHeldBytes = kFabricMaxHeldBytes
  );
  ~FabricRequests();

  FabricRequests(const FabricRequests&) = delete;
  FabricRequests& operator=(const FabricRequests&) = delete;

  // Sends a standalone FETCH to node. nullopt when the node never took it: the control
  // channel failed to open, or closed or timed out before the node answered anything on it.
  // The caller can then try another node.
  folly::coro::Task<std::optional<moxygen::Publisher::FetchResult>> fetch(
      uint64_t node,
      uint64_t scope,
      moxygen::Fetch fetch,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  );
  // Sends a TRACK_STATUS to node. nullopt as for fetch().
  folly::coro::Task<std::optional<moxygen::Publisher::TrackStatusResult>>
  trackStatus(uint64_t node, uint64_t scope, moxygen::TrackStatus trackStatus);

  void onChannelData(
      uint64_t node,
      uint64_t channelId,
      bool isNewChannel,
      std::shared_ptr<const std::vector<uint8_t>> data
  );
  void onInboundClosed(uint64_t channelId, bool reset);
  // An outbound channel to node failed to open, or was stopped or lost.
  void onOutboundClosed(uint64_t node, uint64_t handle);
  // The queued channel bytes drained below FabricChannelIo's budget.
  void onChannelsWritable();

  void closeScope(uint64_t scope);
  void closeAll();

  // Node and scope pairs with a control channel in either direction.
  size_t peerCount() const { return peers_.size(); }
  // This node's requests that are waiting for a reply or receiving a response.
  size_t pendingCount() const;
  // Peer requests this node is answering.
  size_t servingCount() const;

private:
  class ResponseReader;
  class ResponseWriter;
  class RemoteFetchHandle;

  struct PeerKey {
    uint64_t node{0};
    uint64_t scope{0};
    bool operator==(const PeerKey&) const = default;
    struct Hash {
      size_t operator()(const PeerKey& k) const {
        return folly::hash::hash_combine(k.node, k.scope);
      }
    };
  };
  // What a FETCH response read did.
  enum class Ingest {
    kOk,
    // The consumer reported BLOCKED: it took the last call and waits to be ready.
    kBlocked,
    // The response is malformed, or the consumer refused it.
    kFailed,
  };
  // How a request ended without a reply.
  struct Unanswered {
    bool tryAnotherNode{false};
    std::string reason;
  };
  using Outcome =
      std::variant<moxygen::FetchOk, moxygen::TrackStatusOk, moxygen::RequestError, Unanswered>;

  // One of this node's requests.
  struct Pending {
    // Reset once the request has its outcome.
    std::optional<folly::coro::Promise<Outcome>> promise;
    // A TRACK_STATUS has no consumer and no response channel.
    bool trackStatus{false};
    std::shared_ptr<moxygen::FetchConsumer> consumer;
    moxygen::GroupOrder groupOrder{moxygen::GroupOrder::OldestFirst};
    std::unique_ptr<ResponseReader> response;
    std::optional<uint64_t> responseChannel;
    bool responseDone{false};
    // Waiting for the consumer's awaitReadyToConsume().
    bool awaitingReady{false};
  };
  // A peer's FETCH this node answers.
  struct Serving {
    std::shared_ptr<ResponseWriter> writer;
    // Set once the relay answered.
    std::shared_ptr<moxygen::Publisher::FetchHandle> handle;
  };
  struct Peer {
    // This node's control channel to the peer, and the version of every message on it.
    std::optional<uint64_t> outHandle;
    uint64_t outVersion{0};
    // The peer answered a request since this node's control channel opened.
    bool outConfirmed{false};
    // The peer's control channel to this node.
    std::optional<uint64_t> inChannel;
    uint64_t inVersion{0};
    std::vector<uint8_t> inBuffer;
    // Node maps: the requests' readers and writers are held across consumer calls.
    folly::F14NodeMap<uint64_t, Pending> pending;
    folly::F14NodeMap<uint64_t, Serving> serving;
    // The peer's TRACK_STATUS requests the relay is answering.
    folly::F14FastSet<uint64_t> statusing;
  };
  struct Route {
    PeerKey key;
    bool control{false};
    uint64_t transaction{0};
  };
  struct PendingChannel {
    uint64_t node{0};
    std::vector<uint8_t> bytes;
  };
  struct ResponseRef {
    PeerKey key;
    uint64_t transaction{0};
  };

  Peer* findPeer(const PeerKey& key);
  Pending* findPending(const PeerKey& key, uint64_t transaction);
  Serving* findServing(const PeerKey& key, uint64_t transaction);
  // Opens this node's control channel to the peer if it has none. False when it cannot.
  bool ensureOutbound(const PeerKey& key, Peer& peer);
  bool sendControl(
      const PeerKey& key,
      uint64_t transaction,
      FabricControlFrame::Type type,
      std::unique_ptr<folly::IOBuf> payload
  );
  void sendFetchReply(const PeerKey& key, uint64_t transaction, const moxygen::FetchOk& ok);
  void
  sendTrackStatusReply(const PeerKey& key, uint64_t transaction, const moxygen::TrackStatusOk& ok);
  void sendErrorReply(const PeerKey& key, uint64_t transaction, const moxygen::RequestError& error);
  // Closes both control channels and ends every request and response on them.
  void resetPeer(const PeerKey& key, std::string_view reason);
  void eraseIfIdle(const PeerKey& key);
  void stopInbound(uint64_t channelId);

  void acceptChannel(uint64_t node, uint64_t channelId, std::vector<uint8_t> bytes);
  bool acceptControl(uint64_t node, uint64_t channelId, const FabricChannelPreamble& preamble);
  bool acceptResponse(uint64_t node, uint64_t channelId, const FabricChannelPreamble& preamble);
  void onControlData(const PeerKey& key, uint64_t channelId, const uint8_t* data, size_t size);
  // False when the frame tore the peer down.
  bool onControlFrame(const PeerKey& key, FabricControlFrame frame);
  bool onRequest(const PeerKey& key, uint64_t transaction, std::unique_ptr<folly::IOBuf> payload);
  void onReply(const PeerKey& key, uint64_t transaction, std::unique_ptr<folly::IOBuf> payload);
  void onCancel(const PeerKey& key, uint64_t transaction);
  void onAbandon(const PeerKey& key, uint64_t transaction);

  // Requester side.
  void finishPending(const PeerKey& key, uint64_t transaction);
  // Records the request and writes it. The future gets its outcome.
  folly::coro::Future<Outcome> startRequest(
      const PeerKey& key,
      uint64_t transaction,
      std::unique_ptr<folly::IOBuf> message,
      Pending pending
  );
  // The request's outcome, Unanswered after replyTimeout_. nullopt when the caller was
  // cancelled.
  folly::coro::Task<std::optional<Outcome>>
  awaitReply(PeerKey key, uint64_t transaction, folly::coro::Future<Outcome> reply);
  void cancelRequest(const PeerKey& key, uint64_t transaction);
  void onResponseData(const PeerKey& key, uint64_t transaction, const uint8_t* data, size_t size);
  void onResponseClosed(const PeerKey& key, uint64_t transaction, bool reset);
  void afterIngest(const PeerKey& key, uint64_t transaction, Ingest ingested);
  void awaitConsumer(const PeerKey& key, uint64_t transaction, Pending& pending);
  void onConsumerReady(const PeerKey& key, uint64_t transaction, bool failed);
  // Ends the FETCH: resets the consumer if reset is set, fails a request still waiting for its
  // reply, stops the response channel, and cancels at the serving node.
  void failResponse(
      const PeerKey& key,
      uint64_t transaction,
      std::string reason,
      std::optional<moxygen::ResetStreamErrorCode> reset
  );

  // Serving side.
  void serveFetch(const PeerKey& key, uint64_t transaction, moxygen::Fetch fetch);
  folly::coro::Task<void> runServeFetch(
      PeerKey key,
      uint64_t transaction,
      moxygen::Fetch fetch,
      std::shared_ptr<ResponseWriter> writer
  );
  void serveTrackStatus(const PeerKey& key, uint64_t transaction, moxygen::TrackStatus trackStatus);
  folly::coro::Task<void>
  runServeTrackStatus(PeerKey key, uint64_t transaction, moxygen::TrackStatus trackStatus);
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  writeResponse(ResponseWriter& writer, bool fin);
  // Releases the response channel. announce tells the requester with a kCancel.
  void abandonResponse(ResponseWriter& writer, bool announce);
  void onResponseWritten(const PeerKey& key, uint64_t transaction);
  folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError> awaitWritable();

  std::weak_ptr<FabricChannelIo> io_;
  std::weak_ptr<FabricRequestServer> server_;
  // The worker, held as the participants hold it, for the tasks this queues.
  std::shared_ptr<folly::Executor> exec_;
  const uint64_t requestVersion_;
  const std::chrono::milliseconds replyTimeout_;
  const size_t maxHeldBytes_;
  folly::F14NodeMap<PeerKey, Peer, PeerKey::Hash> peers_;
  // Inbound channels by moq-fabric id, once their preamble is read.
  folly::F14FastMap<uint64_t, Route> routes_;
  // Inbound channels whose preamble has not fully arrived.
  folly::F14FastMap<uint64_t, PendingChannel> preambles_;
  // Outbound channels by handle.
  folly::F14FastMap<uint64_t, PeerKey> controlHandles_;
  folly::F14FastMap<uint64_t, ResponseRef> responseHandles_;
  // FETCH responses waiting for the channel budget.
  std::vector<folly::Promise<uint64_t>> writableWaiters_;
  uint64_t nextTransaction_{0};
  // The Request ID of each peer request this node serves, unique across peers.
  uint64_t nextServingId_{0};
};

} // namespace openmoq::moqx
