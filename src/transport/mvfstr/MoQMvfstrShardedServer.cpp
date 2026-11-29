/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "transport/mvfstr/MoQMvfstrShardedServer.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/Try.h>
#include <folly/coro/Task.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include "transport/mvfstr/MvfstrEvbHost.h"
#include "transport/mvfstr/MvfstrWorker.h"
#include "transport/mvfstr/MvfstrWtSession.h"

namespace openmoq::moqx::mvfstr {

namespace {

// One MvfstrEvbHost per IO EventBase, shared by the workers of every mvfstr listener on it. Hosts
// are made and their last reference dropped on their EventBase's thread; the map only lets a
// second listener find the host the first one made.
std::mutex& hostsMutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<folly::EventBase*, std::weak_ptr<MvfstrEvbHost>>& hosts() {
  static auto* map = new std::map<folly::EventBase*, std::weak_ptr<MvfstrEvbHost>>();
  return *map;
}

std::shared_ptr<MvfstrEvbHost> acquireHost(folly::EventBase& evb) {
  evb.dcheckIsInEventBaseThread();
  std::lock_guard<std::mutex> lock(hostsMutex());
  auto& slot = hosts()[&evb];
  if (auto host = slot.lock()) {
    return host;
  }
  std::shared_ptr<MvfstrEvbHost> host(new MvfstrEvbHost(evb), [](MvfstrEvbHost* dying) {
    {
      std::lock_guard<std::mutex> lock(hostsMutex());
      auto it = hosts().find(&dying->eventBase());
      if (it != hosts().end() && it->second.expired()) {
        hosts().erase(it);
      }
    }
    delete dying;
  });
  slot = host;
  return host;
}

[[noreturn]] void throwErrno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), "mvfstr listener: " + what);
}

void setOption(int fd, int level, int name, int value, const char* what) {
  if (::setsockopt(fd, level, name, &value, sizeof(value)) != 0) {
    throwErrno(what);
  }
}

// A nonblocking SO_REUSEPORT UDP socket bound to addr: dual stack for an IPv6 address, with both
// buffers asked for bufferBytes (the kernel caps them at net.core.{r,w}mem_max; the worker reads
// them back).
int bindSocket(const folly::SocketAddress& addr, uint64_t bufferBytes) {
  const int family = addr.getFamily();
  const int fd = ::socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    throwErrno("socket");
  }
  auto closeOnError = folly::makeGuard([&] { ::close(fd); });
  if (family == AF_INET6) {
    setOption(fd, IPPROTO_IPV6, IPV6_V6ONLY, 0, "IPV6_V6ONLY");
  }
  setOption(fd, SOL_SOCKET, SO_REUSEPORT, 1, "SO_REUSEPORT");
  const int want = static_cast<int>(std::min<uint64_t>(bufferBytes, INT_MAX));
  setOption(fd, SOL_SOCKET, SO_RCVBUF, want, "SO_RCVBUF");
  setOption(fd, SOL_SOCKET, SO_SNDBUF, want, "SO_SNDBUF");
  sockaddr_storage storage{};
  const socklen_t len = addr.getAddress(&storage);
  if (::bind(fd, reinterpret_cast<const sockaddr*>(&storage), len) != 0) {
    throwErrno("bind " + addr.describe());
  }
  closeOnError.dismiss();
  return fd;
}

std::string encodeAlpns(const std::vector<std::string>& alpns) {
  std::string wire;
  for (const auto& alpn : alpns) {
    if (alpn.empty() || alpn.size() > 255) {
      throw std::invalid_argument("mvfstr listener: bad ALPN '" + alpn + "'");
    }
    wire.push_back(static_cast<char>(alpn.size()));
    wire += alpn;
  }
  return wire;
}

const char* steeringName(uint8_t steering) {
  return steering == MOQX_MVFSTR_STEERING_TUPLE ? "tuple" : "cid";
}

const char* txtimeName(uint8_t txtime) {
  switch (txtime) {
  case MOQX_MVFSTR_TXTIME_ON:
    return "on";
  case MOQX_MVFSTR_TXTIME_OFF:
    return "off";
  default:
    return "auto";
  }
}

const char* ccName(uint8_t cc) {
  switch (cc) {
  case MOQX_MVFSTR_CC_CUBIC:
    return "cubic";
  case MOQX_MVFSTR_CC_NEWRENO:
    return "newreno";
  default:
    return "bbr3";
  }
}

const char* onOff(uint8_t flag) {
  return flag != 0 ? "on" : "off";
}

// One value when every worker has it, else each worker's in worker order ("a/b/c/d").
std::string perListener(const std::vector<uint64_t>& values) {
  if (std::all_of(values.begin(), values.end(), [&](uint64_t v) { return v == values.front(); })) {
    return values.empty() ? std::string() : std::to_string(values.front());
  }
  return folly::join("/", values);
}

// A harvest key no other worker of the process has (MvfstrStatsCollector's worker key).
uint64_t nextStatsKey() {
  static std::atomic<uint64_t> next{0};
  return next.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

class MoQMvfstrShardedServer::Worker {
public:
  explicit Worker(folly::EventBase* evb) : evb(evb) {}

  folly::EventBase* const evb;
  std::shared_ptr<MvfstrEvbHost> host;
  std::unique_ptr<MvfstrWorker> mvfstr;
  std::shared_ptr<Stats> stats;
  uint64_t statsKey{0};
};

MoQMvfstrShardedServer::MoQMvfstrShardedServer(
    std::string certChainPem,
    std::string privateKeyPem,
    std::string endpoint,
    std::string versions,
    moqx_mvfstr_worker_config workerConfig
)
    : moxygen::MoQServerBase(std::move(endpoint)), certChainPem_(std::move(certChainPem)),
      privateKeyPem_(std::move(privateKeyPem)), alpns_(moxygen::getMoqtProtocols(versions, true)),
      alpnWire_(encodeAlpns(alpns_)), workerConfig_(workerConfig) {
  workerConfig_.cert_chain_pem = reinterpret_cast<const uint8_t*>(certChainPem_.data());
  workerConfig_.cert_chain_pem_len = certChainPem_.size();
  workerConfig_.private_key_pem = reinterpret_cast<const uint8_t*>(privateKeyPem_.data());
  workerConfig_.private_key_pem_len = privateKeyPem_.size();
  workerConfig_.alpn = reinterpret_cast<const uint8_t*>(alpnWire_.data());
  workerConfig_.alpn_len = alpnWire_.size();
}

MoQMvfstrShardedServer::~MoQMvfstrShardedServer() {
  if (started_ && !stopped_) {
    stopped_ = true;
    teardown();
  }
}

void MoQMvfstrShardedServer::start(
    const folly::SocketAddress& addr,
    std::vector<folly::EventBase*> evbs
) {
  if (started_) {
    throw std::logic_error("MoQMvfstrShardedServer::start called twice");
  }
  if (evbs.empty()) {
    ownedThread_ = std::make_unique<folly::ScopedEventBaseThread>("mvfstr-listener");
    evbs.push_back(ownedThread_->getEventBase());
  }
  const auto workers = static_cast<uint32_t>(evbs.size());

  // Bind order is the order of the kernel's reuseport group, which the steering program indexes
  // by worker. Every worker keeps its socket in the group until stop() frees it, a worker whose
  // host failed included, since a socket that left would move the last-bound one into its index.
  std::vector<int> fds;
  auto closeFds = folly::makeGuard([&] {
    for (int fd : fds) {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  });
  folly::SocketAddress bindAddr = addr;
  const uint64_t bufferBytes = workerConfig_.udp_socket_buffer_bytes == 0
                                   ? kDefaultUdpSocketBufferBytes
                                   : workerConfig_.udp_socket_buffer_bytes;
  for (uint32_t i = 0; i < workers; ++i) {
    fds.push_back(bindSocket(bindAddr, bufferBytes));
    if (i == 0 && bindAddr.getPort() == 0) {
      bindAddr.setFromLocalAddress(folly::NetworkSocket::fromFd(fds[0]));
    }
  }
  boundAddr_ = bindAddr;

  moqx_mvfstr_steering* steering = nullptr;
  if (workerConfig_.steering == MOQX_MVFSTR_STEERING_CID && workers > 1) {
    steering = moqx_mvfstr_steering_new(workers);
    if (steering == nullptr) {
      throw std::runtime_error("mvfstr listener: moqx_mvfstr_steering_new failed");
    }
  }
  // The workers hold their own shares of the group.
  SCOPE_EXIT {
    moqx_mvfstr_steering_free(steering);
  };

  auto rollback = folly::makeGuard([&] { teardown(); });
  std::vector<WorkerStart> starts(workers);
  for (uint32_t i = 0; i < workers; ++i) {
    auto* evb = evbs[i];
    workers_.push_back(std::make_unique<Worker>(evb));
    auto& worker = *workers_.back();
    auto executor = std::make_shared<moxygen::MoQFollyExecutorImpl>(evb);
    folly::Try<void> started;
    evb->runImmediatelyOrRunInEventBaseThreadAndWait([&] {
      started = folly::makeTryWith([&] {
        worker.host = acquireHost(*evb);
        if (statsFactory_) {
          worker.stats = statsFactory_(*evb);
          worker.host->addPumpObserver(worker.stats);
        }
        worker.mvfstr = MvfstrWorker::create(
            *worker.host,
            workerConfig_,
            fds[i],
            steering,
            i,
            workers,
            [this, executor, i](std::shared_ptr<MvfstrWtSession> wt) {
              onWorkerSession(std::move(wt), executor, i);
            }
        );
        if (worker.stats) {
          worker.statsKey = nextStatsKey();
          worker.stats->addWorker(worker.statsKey, *worker.mvfstr);
        }
        // Workers are built on their EventBase's thread, whose network namespace the fq check of
        // `txtime: auto` reads.
        if (const auto* report = worker.mvfstr->startReport()) {
          starts[i].socketSendBuffer = report->socket_send_buffer;
          starts[i].socketRecvBuffer = report->socket_recv_buffer;
          if (report->warnings != nullptr) {
            folly::split(
                '\n',
                folly::StringPiece(
                    reinterpret_cast<const char*>(report->warnings),
                    report->warnings_len
                ),
                starts[i].warnings,
                /*ignoreEmpty=*/true
            );
          }
        }
        if (const auto* counters = worker.mvfstr->counters()) {
          starts[i].txtime = counters->txtime_enabled != 0;
        }
      });
    });
    started.throwUnlessValue();
    fds[i] = -1;
    if (worker.stats && std::find(stats_.begin(), stats_.end(), worker.stats) == stats_.end()) {
      stats_.push_back(worker.stats);
    }
    sessionExecutors_.push_back(std::move(executor));
  }
  rollback.dismiss();
  started_ = true;
  logStart(starts, bufferBytes);
}

void MoQMvfstrShardedServer::setStatsFactory(StatsFactory factory) {
  statsFactory_ = std::move(factory);
}

void MoQMvfstrShardedServer::logStart(
    const std::vector<WorkerStart>& starts,
    uint64_t askedBufferBytes
) const {
  const std::string addr = boundAddr_.describe();
  // One WARN per listener: every worker runs the same checks.
  std::vector<std::pair<std::string, size_t>> warnings;
  for (const auto& start : starts) {
    for (const auto& line : start.warnings) {
      auto it = std::find_if(warnings.begin(), warnings.end(), [&](const auto& w) {
        return w.first == line;
      });
      if (it == warnings.end()) {
        warnings.emplace_back(line, 1);
      } else {
        ++it->second;
      }
    }
  }
  for (const auto& [line, count] : warnings) {
    XLOG(WARN) << "mvfstr listener " << addr << ": " << line << " (" << count << " of "
               << starts.size() << " workers)";
  }
  std::vector<uint64_t> recv;
  std::vector<uint64_t> send;
  for (const auto& start : starts) {
    recv.push_back(start.socketRecvBuffer);
    send.push_back(start.socketSendBuffer);
  }
  XLOG(INFO) << "mvfstr listener: serving " << addr << " on " << starts.size()
             << " workers (raw QUIC only, ALPNs " << folly::join(",", alpns_)
             << ", so WebTransport over HTTP/3 clients cannot connect; steering "
             << steeringName(workerConfig_.steering) << ", socket buffers asked "
             << askedBufferBytes << " got rcv " << perListener(recv) << " snd " << perListener(send)
             << ")";
  XLOG(INFO) << "mvfstr listener " << addr << ": send path: " << sendPath(starts);
}

std::string MoQMvfstrShardedServer::sendPath(const std::vector<WorkerStart>& starts) const {
  const auto& c = workerConfig_;
  const auto release = static_cast<size_t>(
      std::count_if(starts.begin(), starts.end(), [](const auto& start) { return start.txtime; })
  );
  std::ostringstream out;
  out << "txtime ";
  if (release == starts.size()) {
    out << "on";
  } else if (release == 0) {
    out << "off";
  } else {
    out << "on for " << release << " of " << starts.size() << " workers";
  }
  out << " (asked " << txtimeName(c.txtime) << "), pacing " << onOff(c.pacing) << ", build horizon "
      << c.build_horizon_us << " us";
  if (release == 0) {
    out << " (unused without kernel release)";
  }
  out << ", release hold ";
  if (c.release_hold_us == 0) {
    out << "off";
  } else {
    out << c.release_hold_us << " us";
    if (release == 0) {
      out << " (unused without kernel release)";
    }
  }
  out << ", tx_batch " << c.tx_batch << ", rx_batch " << c.rx_batch << ", tx_slots " << c.tx_slots
      << ", max_unsent " << c.max_unsent_kb << " KiB, work budget ";
  if (c.work_budget_us == 0) {
    out << "off";
  } else {
    out << c.work_budget_us << " us";
  }
  out << ", GSO " << onOff(c.gso) << ", GRO " << onOff(c.gro) << ", datagram size ";
  if (c.ignore_path_mtu != 0) {
    out << "peer maximum (initial " << MOQX_MVFSTR_UDP_SEND_PACKET_LEN << ", cap "
        << MOQX_MVFSTR_MAX_UDP_SEND_PAYLOAD << " bytes)";
  } else {
    out << MOQX_MVFSTR_UDP_SEND_PACKET_LEN << " bytes";
  }
  out << ", cc " << ccName(c.cc_algo) << ", steering " << steeringName(c.steering);
  return out.str();
}

void MoQMvfstrShardedServer::onWorkerSession(
    std::shared_ptr<MvfstrWtSession> wt,
    const std::shared_ptr<moxygen::MoQExecutor>& executor,
    uint32_t index
) {
  const uint32_t alpnIndex = wt->alpnIndex();
  std::optional<uint64_t> version;
  if (alpnIndex < alpns_.size()) {
    version = moxygen::getVersionFromAlpn(alpns_[alpnIndex]);
  }
  if (!version) {
    // MvfstrWorker closes the connection.
    throw std::runtime_error(
        "mvfstr listener: no MoQT version for ALPN index " + std::to_string(alpnIndex)
    );
  }
  auto session = createSession(std::shared_ptr<proxygen::WebTransport>(wt), *version, executor);
  if (mLoggerFactory_) {
    session->setLogger(createLogger());
  }
  wt->setHandler(session.get());
  XLOG(DBG1) << "mvfstr listener " << boundAddr_.describe() << ": worker " << index
             << " accepted a connection from " << wt->getPeerAddress().describe() << " ("
             << alpns_[alpnIndex] << ")";
  folly::coro::co_withExecutor(executor.get(), handleClientSession(std::move(session))).start();
}

void MoQMvfstrShardedServer::stop() {
  XCHECK(!isInWorkerPool()
  ) << "MoQMvfstrShardedServer::stop must not be called from a worker's EventBase thread";
  if (!started_ || stopped_) {
    return;
  }
  stopped_ = true;

  // A quiesce with no grace closes every connection with NO_ERROR at the worker's next turn. A
  // closed connection drains after three PTOs, as QUIC's closing state lasts; one still open at the
  // bound takes the forced release.
  for (auto& worker : workers_) {
    worker->evb->runImmediatelyOrRunInEventBaseThreadAndWait([&] {
      worker->mvfstr->quiesce(std::chrono::milliseconds(0));
    });
  }
  const auto deadline = std::chrono::steady_clock::now() + kStopDrainBound;
  for (;;) {
    size_t open = 0;
    for (auto& worker : workers_) {
      worker->evb->runImmediatelyOrRunInEventBaseThreadAndWait([&] {
        open += worker->mvfstr->connectionCount();
      });
    }
    const auto now = std::chrono::steady_clock::now();
    if (open == 0 || now >= deadline) {
      break;
    }
    std::this_thread::sleep_for(
        std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds(10), deadline - now)
    );
  }
  teardown();
}

void MoQMvfstrShardedServer::teardown() noexcept {
  for (auto& worker : workers_) {
    // The forced release (onSessionEnd once, no code) pumps its RELEASE_CONN ops through the host
    // while the worker is whole, so the stats count those connections closed; then the worker's
    // last harvest, and ~MvfstrWorker frees the Rust worker. The host goes with its last listener.
    worker->evb->runImmediatelyOrRunInEventBaseThreadAndWait([&] {
      if (worker->mvfstr) {
        worker->mvfstr->forceRelease();
        if (worker->stats) {
          worker->stats->removeWorker(worker->statsKey);
        }
      }
      worker->mvfstr.reset();
      worker->host.reset();
    });
  }
  workers_.clear();
}

bool MoQMvfstrShardedServer::isInWorkerPool() const noexcept {
  return std::any_of(workers_.begin(), workers_.end(), [](const auto& worker) {
    return worker->evb->isInEventBaseThread();
  });
}

folly::SocketAddress MoQMvfstrShardedServer::getAddress() const {
  return boundAddr_;
}

size_t MoQMvfstrShardedServer::numWorkers() const noexcept {
  return workers_.size();
}

std::vector<MoQMvfstrShardedServer::WorkerStats> MoQMvfstrShardedServer::workerStats() const {
  XCHECK(!isInWorkerPool()
  ) << "MoQMvfstrShardedServer::workerStats must not be called from a worker's EventBase thread";
  std::vector<WorkerStats> stats(workers_.size());
  for (size_t i = 0; i < workers_.size(); ++i) {
    const auto& worker = *workers_[i];
    worker.evb->runImmediatelyOrRunInEventBaseThreadAndWait([&] {
      if (!worker.mvfstr) {
        return;
      }
      stats[i].connections = worker.mvfstr->connectionCount();
      if (const auto* counters = worker.mvfstr->counters()) {
        stats[i].droppedInitials = counters->dropped_initials;
      }
      if (const auto* start = worker.mvfstr->startReport()) {
        stats[i].socketSendBuffer = start->socket_send_buffer;
        stats[i].socketRecvBuffer = start->socket_recv_buffer;
      }
    });
  }
  return stats;
}

} // namespace openmoq::moqx::mvfstr
