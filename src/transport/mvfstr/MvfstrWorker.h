/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <folly/Function.h>
#include <folly/SocketAddress.h>
#include <folly/container/F14Map.h>
#include <folly/io/IOBuf.h>
#include <proxygen/lib/http/webtransport/WtStreamManager.h>

#include "moqx_mvfstr.h"
#include "transport/mvfstr/MvfstrEvbHost.h"

namespace openmoq::moqx::mvfstr {

class MvfstrWtSession;

/**
 * One mvfstr driver of one listener on one IO EventBase: the C++ half of the crate's
 * moqx_mvfstr_worker. It stages its sessions' operations into the host's next pump (payload cache,
 * inline arena, op and part vectors reused per pump), decodes and dispatches the events the pump
 * returns, keeps the byte-event FIFOs and the stream-count mirrors, and builds an MvfstrWtSession
 * at each NEW_CONN. Make, use and destroy it on the host's EventBase thread.
 */
class MvfstrWorker : private MvfstrEvbHost::PumpClient {
public:
  // Called once per connection at NEW_CONN with the session the worker built; sets the session's
  // handler before it returns.
  using NewSessionCallback = folly::Function<void(std::shared_ptr<MvfstrWtSession>)>;

  // Starts the worker's mvfstr driver on host's EventBase, serving udpFd (bound and nonblocking;
  // the worker owns it from this call on) with config, which is read only during the call.
  // index and workers place it among the listener's workers; steering is the listener's steering
  // group for `steering: cid` with more than one worker, else null. Throws when the driver cannot
  // start, or the host has failed; udpFd is then still the caller's.
  static std::unique_ptr<MvfstrWorker> create(
      MvfstrEvbHost& host,
      const moqx_mvfstr_worker_config& config,
      int udpFd,
      moqx_mvfstr_steering* steering,
      uint32_t index,
      uint32_t workers,
      NewSessionCallback onNewSession
  );

  // shutdown(), then frees the Rust worker.
  ~MvfstrWorker() override;

  MvfstrWorker(const MvfstrWorker&) = delete;
  MvfstrWorker& operator=(const MvfstrWorker&) = delete;

  // Starts a graceful shutdown: new connections are refused, and mvfstr closes those still open
  // once grace has passed.
  void quiesce(std::chrono::milliseconds grace);

  // Forced release: every connection that has not drained is collected first, then each gets its
  // final snapshot copied into its session and its moqx_mvfstr_conn_shared pointer dropped; a
  // session still open is closed as closeSession closes it, without the CLOSE op (handles and byte
  // events cancelled, onSessionEnd once, with no code); then RELEASE_CONN is staged for it.
  // Idempotent.
  void shutdown();

  // shutdown(), then pumps the host until it has taken every op the worker staged (a few pumps at
  // most), so the RELEASE_CONN ops reach Rust and the host's pump observers (the stats collector)
  // while the worker is still whole. From inside a pump it only stages them.
  void forceRelease();

  // Connections from NEW_CONN until their RELEASE_CONN is staged.
  size_t connectionCount() const;

  // Ops of kind (MOQX_MVFSTR_OP_*) this worker has staged.
  uint64_t stagedOps(uint8_t kind) const;

  // Events of kind (MOQX_MVFSTR_EVENT_*) for a connection this worker holds that it has
  // dispatched.
  uint64_t dispatchedEvents(uint8_t kind) const;

  // The worker's counter block, as of the last pump.
  const moqx_mvfstr_counters* counters() const;

  // Starts a new window of the waiting queue's peaks: the endpoint's and the counter block's are
  // zeroed at once (moqx_mvfstr_worker_reset_waiting_peaks). Outside pumps.
  void resetWaitingPeaks();

  // What the worker's start found: its socket buffers as read back, and its warnings.
  const moqx_mvfstr_worker_start_info* startReport() const;

  // Calls fn with the snapshot of each connection that still holds one, for the stats harvest:
  // RELEASE_CONN's step 2 drops it.
  void forEachConnShared(folly::FunctionRef<void(const moqx_mvfstr_conn_shared&)> fn) const;

  // The worker's tag on its host: the moqx_mvfstr_op.worker of its ops and the
  // moqx_mvfstr_event.worker of its events.
  uint8_t tag() const { return tag_; }

private:
  friend class MvfstrWtSession;
  using WtConfig = proxygen::detail::WtStreamManager::WtConfig;

  MvfstrWorker(
      MvfstrEvbHost& host,
      moqx_mvfstr_worker* rustWorker,
      const moqx_mvfstr_worker_config& config,
      folly::SocketAddress listener,
      uint32_t index,
      uint32_t workers,
      NewSessionCallback onNewSession
  );

  // MvfstrEvbHost::PumpClient: the events of one pump that carry this worker's tag, then the end
  // of that pump's dispatch.
  void dispatch(const moqx_mvfstr_event& event, const moqx_mvfstr_pump_out& out) noexcept override;
  void endDispatch() noexcept override;
  // A pump of the host failed, so the crate serves this worker no more (a panic at the FFI layer
  // logs, and the failed pump dropped the worker's endpoint driver; the worker's socket stays in
  // the listener's reuseport group until the worker is freed, unread, and moqx_mvfstr_pump says
  // which connections that loses): every connection gets RELEASE_CONN's steps 1-3, its session
  // closed with code 0, as the mvfst reference (QuicWtSession) reports an internal transport error;
  // no op is staged, since no pump will take it, and Rust frees the snapshots with the worker.
  void hostFailed() noexcept override;
  // "listener ADDRESS worker INDEX of WORKERS", for the host's failure line.
  std::string name() const override;

  void onNewConn(const moqx_mvfstr_event& event, const moqx_mvfstr_pump_out& out) noexcept;
  // RELEASE_CONN: the session's final snapshot and closed state first, then the op.
  void releaseConn(const std::shared_ptr<MvfstrWtSession>& session) noexcept;

  // Staging, for the sessions. stageOp appends one op and returns its index in the host's batch;
  // stageParts appends a WRITE or DATAGRAM op with chain's segments as its parts.
  size_t stageOp(
      uint8_t kind,
      moqx_mvfstr_conn_key key,
      uint64_t stream,
      uint64_t value,
      uint8_t flags = 0
  );
  void stageParts(
      uint8_t kind,
      uint8_t flags,
      moqx_mvfstr_conn_key key,
      uint64_t stream,
      std::unique_ptr<folly::IOBuf> chain
  );
  void stagePart(std::unique_ptr<folly::IOBuf> segment, moqx_mvfstr_op& op);
  uint32_t stagePayload(const uint8_t* data, uint32_t len, folly::IOBuf* owner);
  moqx_mvfstr_op& stagedOp(size_t index) { return host_.batch().ops[index]; }
  uint64_t batchEpoch() const { return host_.batchEpoch(); }
  void noteDatagrams(std::shared_ptr<MvfstrWtSession> session);

  // The WtStreamManager configuration of a connection whose snapshot is shared.
  WtConfig wtConfig(const moqx_mvfstr_conn_shared& shared) const;

  static uint64_t connId(moqx_mvfstr_conn_key key) {
    return uint64_t{key.index} | (uint64_t{key.gen} << 32);
  }

  // One shared segment staged in this pump: the payload index it got.
  struct CachedPayload {
    const uint8_t* buffer{nullptr};
    const uint8_t* data{nullptr};
    size_t length{0};
    uint32_t index{0};
  };

  MvfstrEvbHost& host_;
  moqx_mvfstr_worker* rustWorker_;
  const uint8_t tag_;
  // The address the listener's socket is bound to, and the worker's place among its workers.
  const folly::SocketAddress listener_;
  const uint32_t index_;
  const uint32_t workers_;
  const uint64_t selfBidiLocal_;
  const uint64_t selfBidiRemote_;
  const uint64_t selfUni_;
  const uint32_t inlineThreshold_;
  NewSessionCallback onNewSession_;
  folly::F14FastMap<uint64_t, std::shared_ptr<MvfstrWtSession>> conns_;
  std::array<uint64_t, 16> staged_{};
  std::array<uint64_t, 16> dispatched_{};
  std::array<CachedPayload, 4> cache_{};
  size_t cacheNext_{0};
  uint64_t cacheEpoch_{~uint64_t{0}};
  std::vector<std::shared_ptr<MvfstrWtSession>> datagramSessions_;
  // The host's batchEpoch() at the worker's last stageOp: equal while the batch holds its ops.
  uint64_t stagedEpoch_{~uint64_t{0}};
  bool shutdown_{false};
};

} // namespace openmoq::moqx::mvfstr
