/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <folly/SocketAddress.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <moxygen/MoQServerBase.h>
#include <moxygen/events/MoQExecutor.h>

#include "moqx_mvfstr.h"
#include "transport/mvfstr/MvfstrEvbHost.h"

namespace openmoq::moqx::mvfstr {

class MvfstrWorker;
class MvfstrWtSession;

/**
 * MoQMvfstrShardedServer - an mvfstr listener sharded across N EventBases, shaped like moxygen's
 * MoQPicoQuicShardedServer.
 *
 * start() binds one SO_REUSEPORT UDP socket per EventBase on the calling thread, in worker order,
 * then starts one MvfstrWorker per EventBase on an MvfstrEvbHost of that EventBase, with a
 * MoQFollyExecutorImpl per worker. With `steering: cid` (workerConfig.steering) the sockets form an
 * mvfstr steering group, so each connection stays on the worker that holds it across a client
 * address change; with `tuple` the kernel's reuseport hash places datagrams and migration is off.
 * Each listener logs its workers' start warnings at WARN once, then one INFO start line, which
 * says that the listener serves raw QUIC only and gives the socket buffers the workers read back,
 * and one INFO line with the send path they resolved.
 * Subclasses override the MoQServerBase virtuals.
 */
class MoQMvfstrShardedServer : public moxygen::MoQServerBase {
public:
  // How long stop() pumps the connections it closed before it force-releases what is left.
  static constexpr std::chrono::milliseconds kStopDrainBound{500};

  // The socket buffer size a udp_socket_buffer_bytes of 0 asks for, as in the crate.
  static constexpr uint64_t kDefaultUdpSocketBufferBytes = 16ull << 20;

  // The mvfstr statistics of one IO EventBase, shared by every mvfstr listener on it (the
  // MvfstrStatsCollector, which the relay server wires in): as a pump observer it sees every pump
  // of that EventBase's host. Every call runs on that EventBase's thread.
  class Stats : public MvfstrEvbHost::PumpObserver {
  public:
    // Harvests worker's counter block and samples its live connections every period, under key,
    // until removeWorker(key); each periodic harvest also starts the worker's next window of
    // waiting peaks.
    virtual void addWorker(uint64_t key, MvfstrWorker& worker) = 0;
    // The worker's last harvest, while the worker is still whole; none after it.
    virtual void removeWorker(uint64_t key) = 0;
  };
  using StatsFactory = std::function<std::shared_ptr<Stats>(folly::EventBase& evb)>;

  // certChainPem and privateKeyPem are PEM contents, not paths. versions are MoQT draft numbers in
  // server preference order ("16,18"; empty: moxygen's default); the listener offers their moqt-NN
  // ALPNs. workerConfig carries every other worker setting; its cert, key and ALPN ranges are
  // ignored and filled in by the server.
  MoQMvfstrShardedServer(
      std::string certChainPem,
      std::string privateKeyPem,
      std::string endpoint,
      std::string versions,
      moqx_mvfstr_worker_config workerConfig
  );
  ~MoQMvfstrShardedServer() override;

  MoQMvfstrShardedServer(const MoQMvfstrShardedServer&) = delete;
  MoQMvfstrShardedServer& operator=(const MoQMvfstrShardedServer&) = delete;

  void start(const folly::SocketAddress& addr) override { start(addr, {}); }

  // Binds addr (port 0 picks one port for every worker) across evbs, one worker per EventBase; an
  // empty evbs runs one worker on a thread of the server's own. Call once. Throws if a socket fails
  // to bind or a worker fails to start.
  void start(const folly::SocketAddress& addr, std::vector<folly::EventBase*> evbs);

  // Closes every connection at once, as the mvfst and picoquic listeners do: each worker quiesces
  // with no grace, so mvfstr refuses new connections and sends each open one CONNECTION_CLOSE with
  // NO_ERROR. Then waits up to kStopDrainBound for the closed connections to drain,
  // force-releases what is left and waits for the workers to finish. Idempotent. Must not be
  // called from a worker's EventBase thread.
  void stop() override;

  // Gives start() the Stats of each of its EventBases, called on that EventBase's thread; a
  // null result gives none. Call before start(). The server keeps what it returns until it is
  // destroyed, so the counts outlive stop().
  void setStatsFactory(StatsFactory factory);

  [[nodiscard]] folly::SocketAddress getAddress() const override;

  [[nodiscard]] size_t numWorkers() const noexcept;

  struct WorkerStats {
    // Connections the worker holds (MvfstrWorker::connectionCount()).
    size_t connections{0};
    // Initials the worker's endpoint dropped (moqx_mvfstr_counters::dropped_initials).
    uint64_t droppedInitials{0};
    // SO_SNDBUF and SO_RCVBUF of the worker's socket as the worker read them back at its start
    // (moqx_mvfstr_worker_start_info; twice what the kernel granted).
    uint64_t socketSendBuffer{0};
    uint64_t socketRecvBuffer{0};
  };

  // One entry per worker, in worker order, each read on its worker's EventBase. Must not be called
  // from a worker's EventBase thread.
  [[nodiscard]] std::vector<WorkerStats> workerStats() const;

private:
  class Worker;
  // What one worker's start found (moqx_mvfstr_worker_start_info), and whether it resolved kernel
  // release.
  struct WorkerStart {
    uint64_t socketSendBuffer{0};
    uint64_t socketRecvBuffer{0};
    std::vector<std::string> warnings;
    bool txtime{false};
  };

  // The workers' warnings at WARN, each once with how many workers gave it, then the start line
  // and the send path at INFO.
  void logStart(const std::vector<WorkerStart>& starts, uint64_t askedBufferBytes) const;
  [[nodiscard]] std::string sendPath(const std::vector<WorkerStart>& starts) const;

  void onWorkerSession(
      std::shared_ptr<MvfstrWtSession> wt,
      const std::shared_ptr<moxygen::MoQExecutor>& executor,
      uint32_t index
  );
  void teardown() noexcept;
  bool isInWorkerPool() const noexcept;

  std::string certChainPem_;
  std::string privateKeyPem_;
  // The listener's ALPNs in server preference order, and moqx_mvfstr_worker_config.alpn's encoding
  // of them.
  std::vector<std::string> alpns_;
  std::string alpnWire_;
  moqx_mvfstr_worker_config workerConfig_;
  // start()'s EventBase when it is given none; declared before the workers, so it outlives them.
  std::unique_ptr<folly::ScopedEventBaseThread> ownedThread_;
  StatsFactory statsFactory_;
  // The Stats of the workers' EventBases, kept past stop() until the server is destroyed.
  std::vector<std::shared_ptr<Stats>> stats_;
  std::vector<std::unique_ptr<Worker>> workers_;
  // Session owners may post through these after stop(), until they destroy this server.
  std::vector<std::shared_ptr<moxygen::MoQExecutor>> sessionExecutors_;
  folly::SocketAddress boundAddr_;
  bool started_{false};
  bool stopped_{false};
};

} // namespace openmoq::moqx::mvfstr
