/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include <folly/SocketAddress.h>
#include <folly/container/F14Map.h>
#include <folly/futures/SharedPromise.h>
#include <proxygen/lib/http/webtransport/WebTransport.h>
#include <proxygen/lib/http/webtransport/WtStreamManager.h>
#include <proxygen/lib/http/webtransport/WtUtils.h>
#include <quic/priority/HTTPPriorityQueue.h>

#include "moqx_mvfstr.h"

namespace openmoq::moqx::mvfstr {

class MvfstrWorker;

namespace detail {

// One callback-bearing staged write: mvfst's offset of its last byte, the FIN counting as the byte
// at the final size.
struct ByteEvent {
  uint64_t stream;
  uint64_t offset;
  proxygen::WebTransport::ByteEventCallback* callback;
};

// The staged byte events of one egress stream, oldest first. Fired entries are dropped from the
// front once they are at least half of what is held (and at least kCompactAt), so a stream that
// always has writes outstanding holds at most about twice its live entries.
class ByteEventFifo {
public:
  bool empty() const { return head_ == items_.size(); }
  // Live entries.
  size_t size() const { return items_.size() - head_; }
  // Entries held, live or already fired.
  size_t held() const { return items_.size(); }
  const ByteEvent& front() const { return items_[head_]; }
  void push(const ByteEvent& event) { items_.push_back(event); }
  void pop();
  // Moves the entries at offset `from` or above (a suffix) to the end of `out`.
  void takeFrom(uint64_t from, std::vector<ByteEvent>& out);

  static constexpr size_t kCompactAt = 16;

private:
  std::vector<ByteEvent> items_;
  size_t head_{0};
};

} // namespace detail

/**
 * proxygen::WebTransport over one mvfstr connection, on WtStreamManager. MvfstrWorker builds one
 * at NEW_CONN and hands it to its new-session callback, which sets the handler before it returns.
 * Every QuicSocket call of QuicWtSession is a staged op of the worker's batch; every event of the
 * connection comes from the worker's dispatch.
 *
 * readStreamData, writeStreamData, resetStream, setPriority, awaitWritable and stopSending forward
 * by ID to the WtStreamManager handle, and setPriorityQueue is a no-op success (WtSessionBase).
 * Stream creation follows a mirror of the peer's stream limits, seeded at NEW_CONN and raised by
 * STREAMS_AVAILABLE; byte events follow mvfst's offsets from a FIFO per egress stream.
 *
 * Lives on the worker's EventBase. It may outlive its connection and its worker: then it answers
 * getTransportInfo from its copy of the final snapshot, returns success from closeSession and
 * refuses every other call.
 */
class MvfstrWtSession : public proxygen::detail::WtSessionBase {
public:
  ~MvfstrWtSession() override;

  MvfstrWtSession(const MvfstrWtSession&) = delete;
  MvfstrWtSession& operator=(const MvfstrWtSession&) = delete;

  // The handler of the session's events (not owned). Null closes the session, as
  // QuicWtSession::setHandler does; a closed session keeps none.
  void setHandler(proxygen::WebTransportHandler* handler) noexcept;

  folly::Expected<StreamWriteHandle*, ErrorCode> createUniStream() noexcept override;
  folly::Expected<BidiStreamHandle, ErrorCode> createBidiStream() noexcept override;
  folly::SemiFuture<folly::Unit> awaitUniStreamCredit() noexcept override;
  folly::SemiFuture<folly::Unit> awaitBidiStreamCredit() noexcept override;

  folly::Expected<folly::Unit, ErrorCode> sendDatagram(std::unique_ptr<folly::IOBuf> datagram
  ) noexcept override;

  const folly::SocketAddress& getLocalAddress() const override;
  const folly::SocketAddress& getPeerAddress() const override;

  quic::TransportInfo getTransportInfo() const noexcept override;

  folly::Expected<folly::Unit, ErrorCode>
  closeSession(folly::Optional<uint32_t> error = folly::none) noexcept override;

  // The connection's key in the crate: the conn_index and conn_gen of its ops and events.
  moqx_mvfstr_conn_key key() const { return key_; }

  // The negotiated protocol's place in the listener's moqx_mvfstr_worker_config.alpn, as of
  // NEW_CONN.
  uint32_t alpnIndex() const { return alpnIndex_; }

private:
  friend class MvfstrWorker;
  using WtStreamManager = proxygen::detail::WtStreamManager;

  // The WtStreamManager callbacks.
  class Callbacks : public WtStreamManager::EgressCallback,
                    public WtStreamManager::IngressCallback,
                    public WtStreamManager::ReadCallback,
                    public WtStreamManager::WriteCallback {
  public:
    explicit Callbacks(MvfstrWtSession& session) : session_(session) {}
    void eventsAvailable() noexcept override { session_.eventsAvailable(); }
    void onNewPeerStream(uint64_t /*streamId*/) noexcept override {}
    void readReady(WtStreamManager::WtReadHandle& rh, uint64_t bytesRead) noexcept override {
      session_.readReady(rh, bytesRead);
    }
    void writeReady(WtStreamManager::WtWriteHandle& wh) noexcept override {
      session_.writeReady(wh);
    }

  private:
    MvfstrWtSession& session_;
  };

  using ByteEvent = detail::ByteEvent;

  // What the session keeps of one egress stream.
  struct EgressStream {
    uint64_t written{0}; // stream offset after the last staged byte
    detail::ByteEventFifo fifo;
    uint64_t openEpoch{~uint64_t{0}}; // batch epoch of its staged OPEN
    size_t openIndex{0};              // and its index in that batch
    bool writeDone{false};            // FIN staged, or the send half reset or stopped
    bool blocked{false};              // ARM_CREDIT staged and the write callback cleared
    bool rustClosed{false};           // STREAM_CLOSED came
  };

  // The stream-count mirror of one direction.
  struct Mirror {
    uint64_t limit{0};
    uint64_t opened{0};
    std::optional<folly::SharedPromise<folly::Unit>> wait;
  };

  MvfstrWtSession(
      MvfstrWorker& worker,
      moqx_mvfstr_conn_key key,
      const moqx_mvfstr_conn_shared* shared,
      const WtStreamManager::WtConfig& config,
      folly::SocketAddress local,
      folly::SocketAddress peer
  );

  bool attached() const { return worker_ != nullptr && !closed_; }

  // WtStreamManager callbacks.
  void eventsAvailable() noexcept;
  void readReady(WtStreamManager::WtReadHandle& rh, uint64_t bytesRead) noexcept;
  void writeReady(WtStreamManager::WtWriteHandle& wh) noexcept;
  void writeLoop(WtStreamManager::WtWriteHandle& wh) noexcept;
  void armIfNoCredit(WtStreamManager::WtWriteHandle& wh) noexcept;
  void onLocalReset(uint64_t id, uint64_t error) noexcept;
  void onEgressPriority(uint64_t id, const quic::PriorityQueue::Priority& priority) noexcept;

  // Events from the worker's dispatch.
  void onStreamOpened(uint64_t id) noexcept;
  void
  onStreamData(uint64_t id, const moqx_mvfstr_segment* segments, uint64_t count, bool fin) noexcept;
  void onStreamReset(uint64_t id, uint64_t code) noexcept;
  void onStreamStopped(uint64_t id, uint64_t code) noexcept;
  void onBytesAcked(uint64_t id, uint64_t through) noexcept;
  void onWriteCanceled(uint64_t id, uint64_t from) noexcept;
  void onStreamCredit(uint64_t id, uint64_t limit) noexcept;
  void onStreamClosed(uint64_t id) noexcept;
  void onStreamsAvailable(uint64_t dir, uint64_t limit) noexcept;
  // Queues one received datagram for the end of the dispatch; true if it is the first queued.
  bool onDatagram(const moqx_mvfstr_segment& segment) noexcept;
  void flushDatagrams() noexcept;
  void onPathMigrated(const folly::SocketAddress& peer) noexcept;
  void onConnClosed(folly::Optional<uint32_t> error) noexcept;
  // RELEASE_CONN's steps 1-3: copy the final snapshot, drop the pointer, and close the session
  // without a CLOSE op, with `error`, if it is still open.
  void release(folly::Optional<uint32_t> error = folly::none) noexcept;
  void detach() noexcept { worker_ = nullptr; }

  // closeSession's steps after the closed flag; the CLOSE op only when stageClose.
  void endSession(folly::Optional<uint32_t> error, bool stageClose) noexcept;
  void cancelAllByteEvents() noexcept;
  void cancelByteEvents(uint64_t id, uint64_t from) noexcept;
  void eraseIfDone(uint64_t id) noexcept;
  folly::Expected<WtStreamManager::BidiStreamHandle, ErrorCode> openStream(bool bidi) noexcept;
  folly::SemiFuture<folly::Unit> awaitCredit(Mirror& mirror, bool bidi) noexcept;

  MvfstrWorker* worker_;
  const moqx_mvfstr_conn_key key_;
  const moqx_mvfstr_conn_shared* shared_;
  const uint32_t alpnIndex_;
  moqx_mvfstr_conn_shared final_{};
  folly::SocketAddress local_;
  folly::SocketAddress peer_;
  proxygen::WebTransportHandler* handler_{nullptr};
  bool closed_{false};
  Mirror uni_;
  Mirror bidi_;
  folly::F14FastMap<uint64_t, EgressStream> streams_;
  std::vector<std::unique_ptr<folly::IOBuf>> datagrams_;
  bool inWriteReady_{false};
  std::vector<uint64_t> deferredWrites_;
  uint32_t eventsAvailable_{0};
  quic::HTTPPriorityQueue priorityQueue_;
  Callbacks callbacks_{*this};
  WtStreamManager sm_;
};

} // namespace openmoq::moqx::mvfstr
