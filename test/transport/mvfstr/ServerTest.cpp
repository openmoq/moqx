/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// MoQMvfstrShardedServer and the mvfstr relay server.
//
// MvfstrShardedServerTest drives a MoQMvfstrShardedServer subclass that counts its sessions'
// onSessionEnd, with an in-process moxygen client (raw QUIC, mvfst). MvfstrRelayServerTest builds
// the relay's listener from a `quic_stack: mvfstr` config through makeRelayServer, and for the
// balance, ramp and stop tests drives it with moxygen's moqtest_server (the publisher) and
// moqperf_test_client (raw QUIC, 8 threads), both started from MOQBIN in the build's
// moqx-tools.env.
// Every listener binds port 0 on "::" (dual stack); clients connect to 127.0.0.1.

#include "transport/mvfstr/MoQMvfstrShardedServer.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <folly/Subprocess.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Timeout.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>
#include <moxygen/MoQClient.h>
#include <moxygen/MoQSession.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/util/InsecureVerifierDangerousDoNotUseInProduction.h>
#include <proxygen/lib/utils/URL.h>
#include <quic/client/QuicClientTransport.h>
#include <quic/common/events/FollyQuicEventBase.h>
#include <quic/common/udpsocket/FollyQuicAsyncUDPSocket.h>
#include <quic/state/StateData.h>

#include "HostProbe.h"
#include "MoqxMvfstrRelayServer.h"
#include "MoqxRelayContext.h"
#include "MoqxServerFactory.h"
#include "config/loader/ConfigResolver.h"
#include "config/loader/Loader.h"
#include "stats/StatsRegistry.h"

namespace openmoq::moqx::mvfstr {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kWorkers = 4;

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("cannot read " + path);
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string testFile(const char* name) {
  return std::string(MOQX_TEST_DIR) + "/" + name;
}

// MOQBIN from the build's moqx-tools.env (one line, MOQBIN='<dir>').
std::string moqbin() {
  std::ifstream in(MOQX_TOOLS_ENV);
  std::string line;
  constexpr std::string_view kKey = "MOQBIN=";
  while (std::getline(in, line)) {
    if (line.rfind(kKey, 0) != 0) {
      continue;
    }
    std::string value = line.substr(kKey.size());
    if (value.size() >= 2 && value.front() == '\'' && value.back() == '\'') {
      value = value.substr(1, value.size() - 2);
    }
    return value;
  }
  throw std::runtime_error(std::string("no MOQBIN line in ") + MOQX_TOOLS_ENV);
}

// moqperf_test_client opens one UDP socket per subscriber, so its descriptor limit is raised.
void raiseFdLimit() {
  rlimit rl{};
  if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 65536 && rl.rlim_cur < rl.rlim_max) {
    rl.rlim_cur = std::min<rlim_t>(65536, rl.rlim_max);
    ::setrlimit(RLIMIT_NOFILE, &rl);
  }
}

bool waitFor(const std::function<bool()>& pred, std::chrono::milliseconds timeout) {
  const auto deadline = Clock::now() + timeout;
  while (!pred()) {
    if (Clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(20ms);
  }
  return true;
}

// Runs evb's ready events until pred holds or timeout passes.
bool driveUntil(
    folly::EventBase& evb,
    const std::function<bool()>& pred,
    std::chrono::milliseconds timeout
) {
  const auto deadline = Clock::now() + timeout;
  while (true) {
    evb.loopOnce(EVLOOP_NONBLOCK);
    if (pred()) {
      return true;
    }
    if (Clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(5ms);
  }
}

size_t totalConnections(const std::vector<MoQMvfstrShardedServer::WorkerStats>& stats) {
  size_t n = 0;
  for (const auto& w : stats) {
    n += w.connections;
  }
  return n;
}

std::string describe(const std::vector<MoQMvfstrShardedServer::WorkerStats>& stats) {
  std::ostringstream ss;
  for (size_t i = 0; i < stats.size(); ++i) {
    ss << (i ? ", " : "") << "worker " << i << ": " << stats[i].connections << " connections, "
       << stats[i].droppedInitials << " dropped Initials";
  }
  return ss.str();
}

// A net.core sysctl in bytes (wmem_max, rmem_max).
uint64_t netCore(const std::string& name) {
  return std::stoull(readFile("/proc/sys/net/core/" + name));
}

// Every folly log message at minLevel (INFO unless given) or above while it lives, as its level
// and text.
class LogCapture {
public:
  struct Message {
    folly::LogLevel level;
    std::string text;
  };

  explicit LogCapture(folly::LogLevel minLevel = folly::LogLevel::INFO)
      : root_(folly::LoggerDB::get().getCategory("")),
        handler_(std::make_shared<Handler>(minLevel)) {
    savedLevel_ = root_->getLevel();
    savedHandlers_ = root_->getHandlers();
    root_->setLevel(minLevel);
    root_->addHandler(handler_);
  }

  ~LogCapture() {
    root_->replaceHandlers(savedHandlers_);
    root_->setLevel(savedLevel_);
  }

  LogCapture(const LogCapture&) = delete;
  LogCapture& operator=(const LogCapture&) = delete;

  // The messages at `level` whose text contains each of `parts`.
  std::vector<std::string>
  find(folly::LogLevel level, const std::vector<std::string>& parts) const {
    std::vector<std::string> out;
    for (const auto& m : handler_->messages()) {
      if (m.level != level) {
        continue;
      }
      bool all = true;
      for (const auto& part : parts) {
        all = all && m.text.find(part) != std::string::npos;
      }
      if (all) {
        out.push_back(m.text);
      }
    }
    return out;
  }

  // The messages at any captured level whose text contains each of `parts`.
  std::vector<Message> matching(const std::vector<std::string>& parts) const {
    std::vector<Message> out;
    for (const auto& m : handler_->messages()) {
      bool all = true;
      for (const auto& part : parts) {
        all = all && m.text.find(part) != std::string::npos;
      }
      if (all) {
        out.push_back(m);
      }
    }
    return out;
  }

  std::string dump() const {
    std::ostringstream ss;
    for (const auto& m : handler_->messages()) {
      ss << folly::logLevelToString(m.level) << ": " << m.text << "\n";
    }
    return ss.str();
  }

private:
  class Handler : public folly::LogHandler {
  public:
    explicit Handler(folly::LogLevel minLevel) : minLevel_(minLevel) {}

    void handleMessage(const folly::LogMessage& message, const folly::LogCategory*) override {
      if (message.getLevel() < minLevel_) {
        return;
      }
      std::lock_guard<std::mutex> g(mu_);
      messages_.push_back({message.getLevel(), message.getMessage()});
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override {
      return folly::LogHandlerConfig("mvfstr_server_test");
    }
    std::vector<Message> messages() const {
      std::lock_guard<std::mutex> g(mu_);
      return messages_;
    }

  private:
    const folly::LogLevel minLevel_;
    mutable std::mutex mu_;
    std::vector<Message> messages_;
  };

  folly::LogCategory* root_;
  folly::LogLevel savedLevel_{folly::LogLevel::INFO};
  std::vector<std::shared_ptr<folly::LogHandler>> savedHandlers_;
  std::shared_ptr<Handler> handler_;
};

std::string lastLines(const std::string& text, size_t n) {
  size_t pos = text.size();
  for (size_t i = 0; i < n && pos > 0; ++i) {
    pos = text.rfind('\n', pos - 1);
    if (pos == std::string::npos) {
      return text;
    }
  }
  return text.substr(pos);
}

// A child process with stdout and stderr in <dir>/<name>.log; SIGTERM, then SIGKILL after 2 s,
// when stopped or destroyed, and SIGKILL if the test process dies.
class Child {
public:
  Child(std::string name, const std::vector<std::string>& argv, const std::string& dir)
      : name_(std::move(name)), logPath_(dir + "/" + name_ + ".log") {
    int fd = ::open(logPath_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
      throw std::runtime_error("cannot open " + logPath_);
    }
    folly::Subprocess::Options options;
    options.fd(STDIN_FILENO, folly::Subprocess::DEV_NULL)
        .stdoutFd(fd)
        .stderrFd(fd)
        .parentDeathSignal(SIGKILL);
    try {
      proc_ = std::make_unique<folly::Subprocess>(argv, options);
    } catch (...) {
      ::close(fd);
      throw;
    }
    ::close(fd);
  }

  ~Child() { stop(); }

  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;

  void stop() {
    if (proc_ && proc_->returnCode().running()) {
      proc_->terminateOrKill(2000ms);
    }
  }

  const std::string& name() const { return name_; }
  const std::string& logPath() const { return logPath_; }
  std::string log() const { return readFile(logPath_); }

private:
  std::string name_;
  std::string logPath_;
  std::unique_ptr<folly::Subprocess> proc_;
};

// The worker settings the relay passes for a default `mvfstr:` block and moqx's QUIC defaults, with
// the given steering.
moqx_mvfstr_worker_config workerConfig(uint8_t steering) {
  moqx_mvfstr_worker_config cfg{};
  cfg.initial_max_data = 64ull << 20;
  cfg.initial_max_stream_data_bidi_local = 16ull << 20;
  cfg.initial_max_stream_data_bidi_remote = 16ull << 20;
  cfg.initial_max_stream_data_uni = 16ull << 20;
  cfg.initial_max_streams_bidi = 16;
  cfg.initial_max_streams_uni = 8192;
  cfg.idle_timeout_ms = 30000;
  cfg.udp_socket_buffer_bytes = 16777216;
  cfg.max_cwnd_in_mss = 860000;
  cfg.max_ack_delay_us = 25000;
  cfg.build_horizon_us = 2000;
  cfg.work_budget_us = 250;
  cfg.tx_batch = 64;
  cfg.tx_slots = 2048;
  cfg.max_unsent_kb = 128;
  cfg.rx_batch = 32;
  cfg.inline_copy_threshold = 256;
  cfg.cc_algo = MOQX_MVFSTR_CC_BBR3;
  cfg.txtime = MOQX_MVFSTR_TXTIME_AUTO;
  cfg.steering = steering;
  cfg.pacing = 1;
  cfg.ignore_path_mtu = 0;
  cfg.gso = 1;
  cfg.gro = 0;
  return cfg;
}

// Counts onSessionEnd calls, and those that came with an error code.
class CountingSession : public moxygen::MoQSession {
public:
  using moxygen::MoQSession::MoQSession;

  void onSessionEnd(folly::Optional<uint32_t> err) noexcept override {
    ends.fetch_add(1);
    if (err.has_value()) {
      codedEnds.fetch_add(1);
    }
    moxygen::MoQSession::onSessionEnd(err);
  }

  std::atomic<int> ends{0};
  std::atomic<int> codedEnds{0};
};

class TestServer : public MoQMvfstrShardedServer {
public:
  using MoQMvfstrShardedServer::MoQMvfstrShardedServer;

  struct Accepted {
    std::shared_ptr<CountingSession> session;
    folly::EventBase* evb{nullptr};
  };

  void onNewSession(std::shared_ptr<moxygen::MoQSession> session) override {
    std::lock_guard<std::mutex> g(mu_);
    accepted_.push_back(
        {std::dynamic_pointer_cast<CountingSession>(session),
         folly::EventBaseManager::get()->getExistingEventBase()}
    );
  }

  void terminateClientSession(std::shared_ptr<moxygen::MoQSession> session) override {
    terminated_.fetch_add(1);
    MoQMvfstrShardedServer::terminateClientSession(std::move(session));
  }

  std::vector<Accepted> accepted() const {
    std::lock_guard<std::mutex> g(mu_);
    return accepted_;
  }

  std::vector<uint64_t> negotiatedVersions() const {
    std::lock_guard<std::mutex> g(mu_);
    return negotiated_;
  }

  int terminated() const { return terminated_.load(); }

protected:
  std::shared_ptr<moxygen::MoQSession> createSession(
      folly::MaybeManagedPtr<proxygen::WebTransport> wt,
      uint64_t negotiatedVersion,
      std::shared_ptr<moxygen::MoQExecutor> executor
  ) override {
    {
      std::lock_guard<std::mutex> g(mu_);
      negotiated_.push_back(negotiatedVersion);
    }
    return std::make_shared<CountingSession>(
        std::move(wt),
        negotiatedVersion,
        *this,
        std::move(executor)
    );
  }

private:
  mutable std::mutex mu_;
  std::vector<Accepted> accepted_;
  std::vector<uint64_t> negotiated_;
  std::atomic<int> terminated_{0};
};

// A TestServer on kWorkers EventBase threads of its own.
class TestListener {
public:
  TestListener(const std::string& versions, uint8_t steering)
      : TestListener(versions, workerConfig(steering)) {}

  TestListener(const std::string& versions, const moqx_mvfstr_worker_config& config) {
    std::vector<folly::EventBase*> evbs;
    for (uint32_t i = 0; i < kWorkers; ++i) {
      threads_.push_back(
          std::make_unique<folly::ScopedEventBaseThread>("mvfstr-w" + std::to_string(i))
      );
      evbs.push_back(threads_.back()->getEventBase());
    }
    server_ = std::make_shared<TestServer>(
        readFile(testFile("test_cert.pem")),
        readFile(testFile("test_key.pem")),
        "/moq-relay",
        versions,
        config
    );
    server_->start(folly::SocketAddress("::", 0), std::move(evbs));
  }

  ~TestListener() {
    stop();
    server_.reset();
    threads_.clear();
  }

  void stop() {
    if (!server_) {
      return;
    }
    try {
      server_->stop();
    } catch (const std::exception& e) {
      ADD_FAILURE() << "stop() threw: " << e.what();
    }
  }

  TestServer& server() { return *server_; }
  uint16_t port() const { return server_->getAddress().getPort(); }

private:
  std::vector<std::unique_ptr<folly::ScopedEventBaseThread>> threads_;
  std::shared_ptr<TestServer> server_;
};

// moxygen's raw-QUIC client, keeping the QUIC transport it dialled.
class TestClient : public moxygen::MoQClient {
public:
  TestClient(folly::EventBase* evb, uint16_t port)
      : moxygen::MoQClient(
            std::make_shared<moxygen::MoQFollyExecutorImpl>(evb),
            proxygen::URL("https://127.0.0.1:" + std::to_string(port) + "/moq-relay"),
            std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>()
        ) {}

  std::shared_ptr<quic::QuicClientTransport> transport;

protected:
  folly::coro::Task<std::shared_ptr<quic::QuicClientTransport>> connectQuic(
      std::chrono::milliseconds timeoutMs,
      std::shared_ptr<fizz::CertificateVerifier> verifier,
      const std::vector<std::string>& alpns,
      const quic::TransportSettings& transportSettings
  ) override {
    auto t = co_await moxygen::MoQClient::connectQuic(
        timeoutMs,
        std::move(verifier),
        alpns,
        transportSettings
    );
    transport = t;
    co_return t;
  }
};

// Connects and completes MoQ SETUP, offering the given drafts in that order (client preference).
std::unique_ptr<TestClient>
connectClient(folly::EventBase& evb, uint16_t port, const std::string& drafts) {
  auto client = std::make_unique<TestClient>(&evb, port);
  folly::coro::blockingWait(
      folly::coro::timeout(
          client->setupMoQSession(
              5000ms,
              30000ms,
              nullptr,
              nullptr,
              quic::TransportSettings{},
              moxygen::getMoqtProtocols(drafts, true)
          ),
          10s
      ),
      &evb
  );
  return client;
}

void closeClient(folly::EventBase& evb, std::unique_ptr<TestClient>& client) {
  client.reset();
  driveUntil(evb, [] { return false; }, 300ms);
}

// --- MoQMvfstrShardedServer ---

// A client that changes its source port keeps its session under `steering: cid`: each new path
// carries a new server CID, which steers its datagrams to the worker that holds the connection.
// Four rebinds use the four spare CIDs an mvfst client holds (active_connection_id_limit 5; the
// client retires none while it keeps old paths), and with plain reuseport hashing each would reach
// the right worker with probability 1/4 (1/256 for all four).
TEST(MvfstrShardedServerTest, RebindingKeepsSessionUnderCidSteering) {
  constexpr int kRebinds = 4;
  TestListener listener("16", MOQX_MVFSTR_STEERING_CID);
  folly::EventBase evb;
  auto client = connectClient(evb, listener.port(), "16");
  ASSERT_NE(client->transport, nullptr);
  ASSERT_TRUE(driveUntil(evb, [&] { return listener.server().accepted().size() == 1; }, 5s));
  const auto accepted = listener.server().accepted().at(0);
  ASSERT_NE(accepted.session, nullptr);
  ASSERT_NE(accepted.evb, nullptr);
  auto serverPeerPort = [&] {
    uint16_t port = 0;
    accepted.evb->runInEventBaseThreadAndWait([&] {
      port = accepted.session->getPeerAddress().getPort();
    });
    return port;
  };
  EXPECT_EQ(serverPeerPort(), client->transport->getLocalAddress().getPort());

  // The client migrates only once the handshake is confirmed (HANDSHAKE_DONE, RFC 9000 9).
  driveUntil(evb, [] { return false; }, 200ms);
  auto qevb =
      std::dynamic_pointer_cast<quic::FollyQuicEventBase>(client->transport->getEventBase());
  ASSERT_NE(qevb, nullptr);
  for (int i = 1; i <= kRebinds; ++i) {
    SCOPED_TRACE("rebind " + std::to_string(i));
    auto sock = std::make_unique<quic::FollyQuicAsyncUDPSocket>(qevb);
    ASSERT_FALSE(sock->bind(folly::SocketAddress("0.0.0.0", 0)).hasError());
    auto local = sock->address();
    ASSERT_FALSE(local.hasError());
    const uint16_t newPort = local->getPort();
    client->transport->onNetworkSwitch(std::move(sock));

    // A MoQ round trip after the switch: TRACK_STATUS gets its reply (an error, since the server
    // has no publisher, is still a reply).
    auto reply = folly::coro::blockingWait(
        folly::coro::co_awaitTry(folly::coro::timeout(
            client->moqSession_->trackStatus(moxygen::TrackStatus::make(moxygen::FullTrackName{
                moxygen::TrackNamespace(std::vector<std::string>{"rebind"}),
                "t"
            })),
            5s
        )),
        &evb
    );
    ASSERT_FALSE(reply.hasException())
        << "no TRACK_STATUS reply within 5 s: " << reply.exception().what();
    ASSERT_FALSE(client->moqSession_->isClosed());
    EXPECT_TRUE(driveUntil(
        evb,
        [&] { return serverPeerPort() == newPort; },
        2s
    )) << "the server session's peer port is "
       << serverPeerPort() << ", not the new " << newPort;
    auto stats = listener.server().workerStats();
    EXPECT_EQ(totalConnections(stats), 1u) << describe(stats);
    EXPECT_EQ(accepted.session->ends.load(), 0);
  }
  EXPECT_EQ(listener.server().accepted().size(), 1u);
  closeClient(evb, client);
}

// A client offering drafts 18 and 16 (moxygen's client order puts 18 first) negotiates 16: the
// listener picks by its own preference order, and 16 comes first in it.
TEST(MvfstrShardedServerTest, ClientOfferingDrafts16And18Negotiates16) {
  for (const std::string serverVersions : {"16", "16,18"}) {
    SCOPED_TRACE("server versions " + serverVersions);
    TestListener listener(serverVersions, MOQX_MVFSTR_STEERING_CID);
    folly::EventBase evb;
    auto client = connectClient(evb, listener.port(), "18,16");
    EXPECT_EQ(client->getNegotiatedProtocol(), std::optional<std::string>("moqt-16"));
    EXPECT_EQ(client->moqSession_->getNegotiatedVersion(), moxygen::kVersionDraft16);
    ASSERT_TRUE(driveUntil(
        evb,
        [&] { return listener.server().negotiatedVersions().size() == 1; },
        5s
    ));
    EXPECT_EQ(listener.server().negotiatedVersions().at(0), moxygen::kVersionDraft16);
    closeClient(evb, client);
  }
}

// stop() with one session whose peer never answers (the client's EventBase stops running once the
// session is up) ends that session itself: the session's onSessionEnd runs once, with no code (the
// server's own NO_ERROR close, or the forced release if the close has not drained by the bound),
// the session is closed, and MoQServerBase's session coroutine ends in terminateClientSession.
TEST(MvfstrShardedServerTest, StopEndsSessionWhosePeerNeverAnswers) {
  TestListener listener("16", MOQX_MVFSTR_STEERING_CID);
  folly::EventBase evb;
  auto client = connectClient(evb, listener.port(), "16");
  ASSERT_TRUE(driveUntil(evb, [&] { return listener.server().accepted().size() == 1; }, 5s));
  const auto accepted = listener.server().accepted().at(0);
  ASSERT_NE(accepted.session, nullptr);
  ASSERT_NE(accepted.evb, nullptr);
  ASSERT_EQ(accepted.session->ends.load(), 0);

  listener.server().stop();

  EXPECT_EQ(accepted.session->ends.load(), 1);
  EXPECT_EQ(accepted.session->codedEnds.load(), 0)
      << "onSessionEnd came with a code, as on a peer's or a failed connection's close";
  bool closed = false;
  accepted.evb->runInEventBaseThreadAndWait([&] { closed = accepted.session->isClosed(); });
  EXPECT_TRUE(closed);
  EXPECT_TRUE(waitFor([&] { return listener.server().terminated() == 1; }, 2s));
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(accepted.session->ends.load(), 1);
  closeClient(evb, client);
}

// How long stop() may pump for the connections it closed to drain before it force-releases what
// is left, and what quiescing and tearing down the workers may add to that.
constexpr auto kStopDrainBound = 500ms;
constexpr auto kStopTeardownSlack = 250ms;

// Live MoQ clients of one listener on an EventBase of their own, which run() hands to a thread so
// that the clients read what the server sends them while the test thread stops the server.
class LiveClients {
public:
  LiveClients(uint16_t port, size_t n) {
    for (size_t i = 0; i < n; ++i) {
      clients_.push_back(connectClient(evb_, port, "16"));
    }
  }

  ~LiveClients() {
    pause();
    clients_.clear();
    driveUntil(evb_, [] { return false; }, 300ms);
  }

  LiveClients(const LiveClients&) = delete;
  LiveClients& operator=(const LiveClients&) = delete;

  void run() {
    thread_ = std::thread([this] { evb_.loopForever(); });
  }

  // Takes the EventBase back to the test thread.
  void pause() {
    if (thread_.joinable()) {
      evb_.terminateLoopSoon();
      thread_.join();
    }
  }

  folly::EventBase& evb() { return evb_; }
  const std::vector<std::unique_ptr<TestClient>>& clients() const { return clients_; }

private:
  folly::EventBase evb_;
  std::vector<std::unique_ptr<TestClient>> clients_;
  std::thread thread_;
};

// The error of the CONNECTION_CLOSE the client's QUIC transport got from the server; none if it
// got none.
std::optional<quic::QuicError> peerClose(const TestClient& client) {
  if (!client.transport) {
    return std::nullopt;
  }
  const auto* state = client.transport->getState();
  if (state == nullptr || !state->peerConnectionError) {
    return std::nullopt;
  }
  return *state->peerConnectionError;
}

size_t peerCloses(const LiveClients& live) {
  size_t n = 0;
  for (const auto& client : live.clients()) {
    n += peerClose(*client).has_value() ? 1 : 0;
  }
  return n;
}

// stop() with live clients closes every connection at once with a CONNECTION_CLOSE of NO_ERROR, as
// the mvfst and picoquic listeners close theirs: each client learns from the server that its
// session is over, not from its idle timeout (30 s), and each server session ends once.
TEST(MvfstrShardedServerTest, StopClosesEveryLiveClientWithNoError) {
  constexpr size_t kClients = 8;
  TestListener listener("16", MOQX_MVFSTR_STEERING_CID);
  LiveClients live(listener.port(), kClients);
  ASSERT_TRUE(driveUntil(
      live.evb(),
      [&] { return listener.server().accepted().size() == kClients; },
      5s
  ));
  const auto accepted = listener.server().accepted();

  live.run();
  listener.server().stop();
  live.pause();
  const auto allClosed = [&] { return peerCloses(live) == kClients; };
  EXPECT_TRUE(driveUntil(live.evb(), allClosed, 2s))
      << peerCloses(live) << " of " << kClients << " clients got a CONNECTION_CLOSE";
  for (size_t i = 0; i < kClients; ++i) {
    SCOPED_TRACE("client " + std::to_string(i));
    const auto close = peerClose(*live.clients()[i]);
    if (!close) {
      continue;
    }
    const auto* code = close->code.asTransportErrorCode();
    ASSERT_NE(code, nullptr) << "not a transport close: " << quic::toString(close->code);
    EXPECT_EQ(*code, quic::TransportErrorCode::NO_ERROR) << quic::toString(close->code);
  }
  for (const auto& a : accepted) {
    ASSERT_NE(a.session, nullptr);
    EXPECT_EQ(a.session->ends.load(), 1);
  }
  EXPECT_TRUE(
      waitFor([&] { return listener.server().terminated() == static_cast<int>(kClients); }, 2s)
  ) << listener.server().terminated()
    << " sessions ended in terminateClientSession";
}

// stop() with live clients returns within the drain bound plus the teardown slack: it closes the
// connections at once and pumps them for at most the bound, with no grace before. A wall-clock
// bound, so this test carries the mvfstr_timing label.
TEST(MvfstrShardedServerTest, StopWithLiveClientsReturnsWithinTheDrainBound) {
  constexpr size_t kClients = 8;
  TestListener listener("16", MOQX_MVFSTR_STEERING_CID);
  LiveClients live(listener.port(), kClients);
  ASSERT_TRUE(driveUntil(
      live.evb(),
      [&] { return listener.server().accepted().size() == kClients; },
      5s
  ));

  live.run();
  const auto t0 = Clock::now();
  listener.server().stop();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
  live.pause();
  EXPECT_LE(elapsed, kStopDrainBound + kStopTeardownSlack)
      << "stop() took " << elapsed.count() << " ms with " << kClients << " live clients";
}

// udp_socket_buffer_bytes 0 asks for 16 MiB, as it does in the worker's own buffer check: each
// worker's socket, as the worker read it back at its start, holds what the kernel grants of 16 MiB
// (at most net.core.{w,r}mem_max; the kernel reports twice what it grants).
TEST(MvfstrShardedServerTest, ZeroSocketBufferAsksFor16MiB) {
  auto config = workerConfig(MOQX_MVFSTR_STEERING_CID);
  config.udp_socket_buffer_bytes = 0;
  config.txtime = MOQX_MVFSTR_TXTIME_OFF;
  TestListener listener("16", config);
  constexpr uint64_t k16MiB = 16ull << 20;
  const uint64_t send = 2 * std::min(k16MiB, netCore("wmem_max"));
  const uint64_t recv = 2 * std::min(k16MiB, netCore("rmem_max"));
  const auto stats = listener.server().workerStats();
  ASSERT_EQ(stats.size(), kWorkers);
  for (uint32_t i = 0; i < kWorkers; ++i) {
    EXPECT_GE(stats[i].socketSendBuffer, send) << "worker " << i << " SO_SNDBUF";
    EXPECT_GE(stats[i].socketRecvBuffer, recv) << "worker " << i << " SO_RCVBUF";
  }
}

// The workers' start warnings reach the log at WARN once per listener, not once per worker, and
// the socket buffers they read back appear once, in the listener's start line. 1 GiB asks for
// more than net.core.{w,r}mem_max grants, so every worker warns.
TEST(MvfstrShardedServerTest, StartWarningsAndReadBackAreLoggedOncePerListener) {
  constexpr uint64_t k1GiB = 1ull << 30;
  if (netCore("wmem_max") >= k1GiB || netCore("rmem_max") >= k1GiB) {
    GTEST_SKIP() << "net.core.{w,r}mem_max grant 1 GiB, so no worker warns";
  }
  auto config = workerConfig(MOQX_MVFSTR_STEERING_CID);
  config.udp_socket_buffer_bytes = k1GiB;
  config.txtime = MOQX_MVFSTR_TXTIME_OFF;
  LogCapture capture;
  TestListener listener("16", config);
  const auto stats = listener.server().workerStats();
  ASSERT_EQ(stats.size(), kWorkers);
  const std::string addr = listener.server().getAddress().describe();

  const auto warnings = capture.find(
      folly::LogLevel::WARN,
      {"mvfstr listener " + addr + ": ", "udp_socket_buffer_bytes asks for 1073741824"}
  );
  EXPECT_EQ(warnings.size(), 1u) << "one WARN for the listener's " << kWorkers
                                 << " workers; the log:\n"
                                 << capture.dump();
  for (const auto& warning : warnings) {
    EXPECT_NE(
        warning.find(std::to_string(kWorkers) + " of " + std::to_string(kWorkers)),
        std::string::npos
    ) << "the WARN says how many workers gave it: "
      << warning;
  }

  const auto starts = capture.find(folly::LogLevel::INFO, {"mvfstr listener: serving " + addr});
  ASSERT_EQ(starts.size(), 1u) << capture.dump();
  const std::string readBack = "socket buffers asked 1073741824 got rcv " +
                               std::to_string(stats[0].socketRecvBuffer) + " snd " +
                               std::to_string(stats[0].socketSendBuffer);
  EXPECT_NE(starts[0].find(readBack), std::string::npos)
      << "the start line logs the read-back (" << readBack << "): " << starts[0];
  EXPECT_EQ(moqx_mvfstr_worker_start(nullptr), nullptr);
}

// One INFO line per listener gives the send path its workers resolved: kernel release as resolved,
// then the settings that shape the send path, the release hold included ("off" at 0), and the
// datagram size the crate configures (the sizes in rust/moqx-mvfstr/src/settings.rs:
// DatagramSize::Fixed(1232) without ignore_path_mtu, DatagramSize::PeerMaximum { initial: 1232,
// cap: 1452 } with it).
TEST(MvfstrShardedServerTest, StartLogsTheResolvedSendPathOncePerListener) {
  auto first = workerConfig(MOQX_MVFSTR_STEERING_CID);
  first.txtime = MOQX_MVFSTR_TXTIME_OFF;
  auto second = workerConfig(MOQX_MVFSTR_STEERING_TUPLE);
  second.txtime = MOQX_MVFSTR_TXTIME_OFF;
  second.pacing = 0;
  second.build_horizon_us = 500;
  second.release_hold_us = 50;
  second.tx_batch = 32;
  second.rx_batch = 16;
  second.tx_slots = 1024;
  second.max_unsent_kb = 64;
  second.work_budget_us = 0;
  second.gso = 0;
  second.gro = 1;
  second.ignore_path_mtu = 1;
  second.cc_algo = MOQX_MVFSTR_CC_CUBIC;
  const std::vector<std::pair<moqx_mvfstr_worker_config, std::vector<std::string>>> cases{
      {first,
       {"txtime off (asked off)",
        "pacing on",
        "build horizon 2000 us (unused without kernel release)",
        "release hold off",
        "tx_batch 64",
        "rx_batch 32",
        "tx_slots 2048",
        "max_unsent 128 KiB",
        "work budget 250 us",
        "GSO on",
        "GRO off",
        "datagram size 1232 bytes",
        "cc bbr3",
        "steering cid"}},
      {second,
       {"txtime off (asked off)",
        "pacing off",
        "build horizon 500 us (unused without kernel release)",
        "release hold 50 us",
        "tx_batch 32",
        "rx_batch 16",
        "tx_slots 1024",
        "max_unsent 64 KiB",
        "work budget off",
        "GSO off",
        "GRO on",
        "datagram size peer maximum (initial 1232, cap 1452 bytes)",
        "cc cubic",
        "steering tuple"}},
  };
  for (const auto& [config, parts] : cases) {
    LogCapture capture;
    TestListener listener("16", config);
    const std::string addr = listener.server().getAddress().describe();
    SCOPED_TRACE("listener " + addr);
    const auto lines =
        capture.find(folly::LogLevel::INFO, {"mvfstr listener " + addr + ": send path: "});
    ASSERT_EQ(lines.size(), 1u) << capture.dump();
    for (const auto& part : parts) {
      EXPECT_NE(lines[0].find(part), std::string::npos) << "no '" << part << "' in: " << lines[0];
    }
  }
}

// The start line says that the listener serves raw QUIC only, so WebTransport over HTTP/3 clients
// cannot connect to it: an INFO line at startup, not a warning.
TEST(MvfstrShardedServerTest, StartLineSaysTheListenerServesRawQuicOnly) {
  auto config = workerConfig(MOQX_MVFSTR_STEERING_CID);
  config.txtime = MOQX_MVFSTR_TXTIME_OFF;
  LogCapture capture;
  TestListener listener("16", config);
  const std::string addr = listener.server().getAddress().describe();
  const auto starts = capture.find(folly::LogLevel::INFO, {"mvfstr listener: serving " + addr});
  ASSERT_EQ(starts.size(), 1u) << capture.dump();
  for (const std::string part :
       {"raw QUIC only", "moqt-16", "WebTransport over HTTP/3 clients cannot connect"}) {
    EXPECT_NE(starts[0].find(part), std::string::npos) << "no '" << part << "' in: " << starts[0];
  }
  EXPECT_TRUE(capture.find(folly::LogLevel::WARN, {"WebTransport"}).empty()) << capture.dump();
}

// An accepted connection writes no line at INFO or above: a listener's INFO lines are once per
// listener, and the per-connection line is DBG1.
TEST(MvfstrShardedServerTest, AnAcceptedConnectionWritesNoInfoLine) {
  LogCapture capture;
  TestListener listener("16", MOQX_MVFSTR_STEERING_CID);
  folly::EventBase evb;
  auto client = connectClient(evb, listener.port(), "16");
  ASSERT_TRUE(driveUntil(evb, [&] { return listener.server().accepted().size() == 1; }, 5s));
  const auto lines = capture.matching({"accepted a connection"});
  EXPECT_TRUE(lines.empty()) << "INFO-or-higher lines for one accepted connection:\n"
                             << capture.dump();
  closeClient(evb, client);
}

// With DBG1 on, the accepted connection's line is still there, once, at DBG1, in its words: the
// listener, the worker, the peer and the ALPN.
TEST(MvfstrShardedServerTest, AnAcceptedConnectionIsLoggedOnceAtDbg1) {
  LogCapture capture(folly::LogLevel::DBG1);
  TestListener listener("16", MOQX_MVFSTR_STEERING_CID);
  const std::string addr = listener.server().getAddress().describe();
  folly::EventBase evb;
  auto client = connectClient(evb, listener.port(), "16");
  ASSERT_TRUE(driveUntil(evb, [&] { return listener.server().accepted().size() == 1; }, 5s));
  ASSERT_NE(client->transport, nullptr);
  const std::string peerPort = ":" + std::to_string(client->transport->getLocalAddress().getPort());
  const auto lines = capture.matching({"accepted a connection"});
  ASSERT_EQ(lines.size(), 1u) << capture.dump();
  EXPECT_EQ(lines[0].level, folly::LogLevel::DBG1)
      << "logged at " << folly::logLevelToString(lines[0].level) << ": " << lines[0].text;
  for (const std::string& part :
       {"mvfstr listener " + addr + ": worker ", peerPort, std::string(" (moqt-16)")}) {
    EXPECT_NE(lines[0].text.find(part), std::string::npos)
        << "no '" << part << "' in: " << lines[0].text;
  }
  closeClient(evb, client);
}

// The process's UDP sockets bound to an IP address.
std::vector<int> boundUdpSockets() {
  std::vector<int> fds;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
    const int fd = std::atoi(entry.path().filename().c_str());
    int type = 0;
    socklen_t typeLen = sizeof(type);
    sockaddr_storage addr{};
    socklen_t addrLen = sizeof(addr);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &typeLen) == 0 && type == SOCK_DGRAM &&
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &addrLen) == 0 &&
        (addr.ss_family == AF_INET || addr.ss_family == AF_INET6)) {
      fds.push_back(fd);
    }
  }
  return fds;
}

// Stats whose addWorker throws after noting the descriptors of the worker's socket. Destroyed
// after the worker's teardown closed them, it opens /dev/null at each of their numbers, so a second
// close of one of them closes /dev/null instead; reused gets those numbers.
class AddWorkerThrows : public MoQMvfstrShardedServer::Stats {
public:
  explicit AddWorkerThrows(std::vector<int>& reused) : reused_(reused) {}
  ~AddWorkerThrows() override {
    for (int fd : sockets_) {
      if (::fcntl(fd, F_GETFD) != -1) {
        continue;
      }
      const int devNull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
      if (devNull >= 0 && devNull != fd) {
        ::dup2(devNull, fd);
        ::close(devNull);
      }
      reused_.push_back(fd);
    }
  }
  AddWorkerThrows(const AddWorkerThrows&) = delete;
  AddWorkerThrows& operator=(const AddWorkerThrows&) = delete;

  void addWorker(uint64_t /*key*/, MvfstrWorker& /*worker*/) override {
    sockets_ = boundUdpSockets();
    throw std::runtime_error("the stats refused the worker");
  }
  void removeWorker(uint64_t /*key*/) override {}
  void
  onPump(const moqx_mvfstr_pump_in& /*in*/, const moqx_mvfstr_pump_out& /*out*/) noexcept override {
  }
  void hostFailed() noexcept override {}

private:
  std::vector<int>& reused_;
  std::vector<int> sockets_;
};

// A worker owns its socket from the moment it starts: when the listener's start fails after that
// (here in its stats), the worker's teardown closes the socket, and start() does not close the
// number again, which by then may name another file.
TEST(MvfstrShardedServerTest, AStartThatFailsAfterTheWorkerStartedClosesItsSocketOnce) {
  folly::ScopedEventBaseThread thread("mvfstr-w0");
  auto config = workerConfig(MOQX_MVFSTR_STEERING_TUPLE);
  config.txtime = MOQX_MVFSTR_TXTIME_OFF;
  auto server = std::make_shared<TestServer>(
      readFile(testFile("test_cert.pem")),
      readFile(testFile("test_key.pem")),
      "/moq-relay",
      "16",
      config
  );
  std::vector<int> reused;
  server->setStatsFactory([&reused](folly::EventBase& /*evb*/) {
    return std::make_shared<AddWorkerThrows>(reused);
  });
  EXPECT_THROW(
      server->start(folly::SocketAddress("::1", 0), {thread.getEventBase()}),
      std::runtime_error
  );
  ASSERT_FALSE(reused.empty()) << "harness: the worker's teardown closed none of its descriptors";
  for (int fd : reused) {
    EXPECT_NE(::fcntl(fd, F_GETFD), -1)
        << "start() closed fd " << fd << " again after the worker had closed it";
    ::close(fd);
  }
}

// --- The relay's mvfstr listener ---

// The listener's stateless reset secret goes into the worker config that every worker of the
// listener starts with, with its presence byte set; a listener without a secret file passes none.
TEST(MvfstrRelayServerConfigTest, WorkerConfigCarriesTheListenersStatelessResetSecret) {
  config::ListenerConfig listener;
  listener.quic.ccAlgo = "bbr3";
  const auto without = mvfstrWorkerConfig(listener);
  EXPECT_EQ(int{without.has_stateless_reset_secret}, 0);
  for (const uint8_t byte : without.stateless_reset_secret) {
    EXPECT_EQ(int{byte}, 0);
  }

  auto& secret = listener.quic.statelessResetSecret.emplace();
  for (size_t i = 0; i < secret.size(); ++i) {
    secret[i] = static_cast<uint8_t>(0xa0 + i);
  }
  const auto with = mvfstrWorkerConfig(listener);
  EXPECT_EQ(int{with.has_stateless_reset_secret}, 1);
  static_assert(sizeof(with.stateless_reset_secret) == config::kStatelessResetSecretBytes);
  for (size_t i = 0; i < secret.size(); ++i) {
    EXPECT_EQ(int{with.stateless_reset_secret[i]}, int{secret[i]}) << "byte " << i;
  }
}

class MvfstrRelayServerTest : public ::testing::Test {
protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    logDir_ = (std::filesystem::temp_directory_path() /
               ("mvfstr_server_test." + std::to_string(::getpid()) + "." + info->name()))
                  .string();
    std::filesystem::remove_all(logDir_);
    std::filesystem::create_directories(logDir_);
  }

  void TearDown() override {
    for (auto& child : children_) {
      child->stop();
    }
    if (context_) {
      context_->stop();
    }
    stopServer();
    stopOtherListeners();
    if (context_ && io_) {
      context_->drainExecs(io_->getAllEventBases());
      context_->join();
    }
    others_.clear();
    sharded_.reset();
    server_.reset();
    io_.reset();
    if (HasFailure()) {
      for (auto& child : children_) {
        std::cerr << "--- last lines of " << child->logPath() << "\n"
                  << lastLines(child->log(), 40) << "\n";
      }
    }
    children_.clear();
    if (!HasFailure()) {
      std::error_code ec;
      std::filesystem::remove_all(logDir_, ec);
    }
  }

  // A relay config of `listeners` listeners (main, then main1, main2, ...), each `quic_stack:
  // mvfstr` with the test certificate, resolved as the relay resolves it, then each bound to port 0
  // on "::" on one IO pool of kWorkers threads, as the relay's main does. mvfstrExtra adds lines to
  // each listener's `mvfstr:` block (6-space indent). With harvestPeriod, the relay server is
  // built as makeRelayServer builds it, but with its mvfstr collectors harvesting at that period.
  // The first listener is server_; the others are in others_.
  void startRelay(
      const std::string& mvfstrExtra = "",
      std::optional<std::chrono::milliseconds> harvestPeriod = std::nullopt,
      size_t listeners = 1
  ) {
    std::string yaml = "listeners:\n";
    for (size_t i = 0; i < listeners; ++i) {
      yaml += "  main" + (i == 0 ? std::string() : std::to_string(i)) + ":\n";
      yaml += "    udp:\n      socket:\n        address: \"::\"\n";
      yaml += "        port: " + std::to_string(9668 + 2 * i) + "\n";
      yaml += "    tls:\n      insecure: false\n";
      yaml += "      cert_file: " + testFile("test_cert.pem") + "\n";
      yaml += "      key_file: " + testFile("test_key.pem") + "\n";
      yaml += "    quic_stack: mvfstr\n";
      yaml += "    mvfstr:\n      steering: cid\n" + mvfstrExtra;
    }
    yaml += R"(services:
  default:
    match:
      - authority: {any: true}
        path: {prefix: "/"}
    cache:
      enabled: true
      max_tracks: 1000
      max_groups_per_track: 100
    max_subscription_buffer_kb: 51200
)";
    const std::string path = logDir_ + "/relay.yaml";
    {
      std::ofstream out(path);
      out << yaml;
    }
    auto resolved = config::resolveConfig(config::loadConfig(path, /*strict=*/true));
    ASSERT_TRUE(resolved.hasValue()) << resolved.error();
    const auto& cfg = resolved.value().config;
    ASSERT_EQ(cfg.listeners.size(), listeners);
    auto listener = cfg.listeners[0];
    ASSERT_EQ(listener.quicStack, config::QuicStack::Mvfstr);
    listener.address = folly::SocketAddress("::", 0);

    io_ = std::make_unique<folly::IOThreadPoolExecutor>(
        kWorkers,
        std::make_shared<folly::NamedThreadFactory>("mvfstr-relay"),
        folly::EventBaseManager::get(),
        folly::IOThreadPoolExecutor::Options().setWaitForAll(true)
    );
    context_ = std::make_shared<MoqxRelayContext>(
        cfg.services,
        "test-relay",
        cfg.useRelayThread,
        cfg.useLocalForwarders,
        cfg.cluster
    );
    context_->installServiceViews(io_->getAllEventBases());
    registry_ = std::make_shared<stats::StatsRegistry>();
    if (harvestPeriod) {
      auto relay = std::make_shared<MoqxMvfstrRelayServer>(listener, context_, io_.get());
      relay->setStatsRegistry(registry_, *harvestPeriod);
      server_ = relay;
    } else {
      auto built = makeRelayServer(listener, context_, io_.get(), registry_);
      // mvfstr listeners have no certificate reload.
      EXPECT_EQ(built.certificateManager, nullptr);
      server_ = std::move(built.server);
    }
    sharded_ = std::dynamic_pointer_cast<MoQMvfstrShardedServer>(server_);
    ASSERT_NE(sharded_, nullptr) << "makeRelayServer built no mvfstr server for quic_stack: mvfstr";
    server_->start(folly::SocketAddress{});
    port_ = server_->getAddress().getPort();
    ASSERT_NE(port_, 0);
    ASSERT_EQ(sharded_->numWorkers(), kWorkers);
    for (size_t i = 1; i < listeners; ++i) {
      auto other = cfg.listeners[i];
      ASSERT_EQ(other.quicStack, config::QuicStack::Mvfstr);
      other.address = folly::SocketAddress("::", 0);
      OtherListener o;
      o.server = makeRelayServer(other, context_, io_.get(), registry_).server;
      o.sharded = std::dynamic_pointer_cast<MoQMvfstrShardedServer>(o.server);
      ASSERT_NE(o.sharded, nullptr) << "makeRelayServer built no mvfstr server for " << other.name;
      o.server->start(folly::SocketAddress{});
      o.port = o.server->getAddress().getPort();
      ASSERT_NE(o.port, 0);
      ASSERT_EQ(o.sharded->numWorkers(), kWorkers);
      others_.push_back(std::move(o));
    }
  }

  void stopServer() {
    if (!server_ || stopped_) {
      return;
    }
    stopped_ = true;
    try {
      server_->stop();
    } catch (const std::exception& e) {
      ADD_FAILURE() << "stop() threw: " << e.what();
    }
  }

  // Stops the listeners after the first, one after another, as the relay's main stops its servers.
  void stopOtherListeners() {
    for (auto& o : others_) {
      if (o.stopped) {
        continue;
      }
      o.stopped = true;
      try {
        o.server->stop();
      } catch (const std::exception& e) {
        ADD_FAILURE() << "stop() threw: " << e.what();
      }
    }
  }

  // The relay's admin metrics as /metrics aggregates them.
  stats::StatsSnapshot metrics() { return folly::coro::blockingWait(registry_->aggregateAsync()); }

  std::string relayUrl() const { return relayUrl(port_); }
  static std::string relayUrl(uint16_t port) {
    return "https://127.0.0.1:" + std::to_string(port) + "/moq-relay";
  }

  // moqtest_server publishing through the relay over raw QUIC (its own listener on an ephemeral
  // port). Returns once its connection is up, plus 1 s for its namespace.
  void startPublisher() {
    children_.push_back(std::make_unique<Child>(
        "moqtest_server",
        std::vector<std::string>{
            moqbin() + "/moqtest_server",
            "--relay_url=" + relayUrl(),
            "--quic_transport=true",
            "--include_timestamp_extension=true",
            "--port=0",
        },
        logDir_
    ));
    ASSERT_TRUE(waitFor([&] { return totalConnections(sharded_->workerStats()) == 1; }, 10s))
        << "the publisher did not connect: " << describe(sharded_->workerStats());
    std::this_thread::sleep_for(1s);
  }

  // moqperf_test_client over raw QUIC with 8 threads, on the listener at `port` (the first one
  // when 0).
  Child& startBenchClient(
      uint32_t subscriberMax,
      uint32_t subscriberRamp,
      uint32_t durationSeconds,
      const std::vector<std::string>& extra = {},
      uint16_t port = 0
  ) {
    std::vector<std::string> argv{
        moqbin() + "/moqperf_test_client",
        "--relay_url=" + relayUrl(port == 0 ? port_ : port),
        "--quic_transport=true",
        "--num_threads=8",
        "--subscriber_max=" + std::to_string(subscriberMax),
        "--subscriber_ramp=" + std::to_string(subscriberRamp),
        "--duration=" + std::to_string(durationSeconds),
        "--delivery_timeout=5000",
    };
    argv.insert(argv.end(), extra.begin(), extra.end());
    const std::string name =
        port == 0 ? "moqperf_test_client" : "moqperf_test_client." + std::to_string(port);
    children_.push_back(std::make_unique<Child>(name, argv, logDir_));
    return *children_.back();
  }

  std::string logDir_;
  std::unique_ptr<folly::IOThreadPoolExecutor> io_;
  std::shared_ptr<MoqxRelayContext> context_;
  std::shared_ptr<stats::StatsRegistry> registry_;
  std::shared_ptr<moxygen::MoQServerBase> server_;
  std::shared_ptr<MoQMvfstrShardedServer> sharded_;
  uint16_t port_{0};
  bool stopped_{false};
  // The listeners after the first (startRelay's `listeners`).
  struct OtherListener {
    std::shared_ptr<moxygen::MoQServerBase> server;
    std::shared_ptr<MoQMvfstrShardedServer> sharded;
    uint16_t port{0};
    bool stopped{false};
  };
  std::vector<OtherListener> others_;
  std::vector<std::unique_ptr<Child>> children_;
};

// 168 subscriber connections from moqperf_test_client land 42 +/- 1 on each of the 4 workers with
// `steering: cid` (mvfstr's round robin; plain reuseport hashing of 168 source ports spreads with
// a standard deviation of about 5.6 per worker).
TEST_F(MvfstrRelayServerTest, BalanceCid168ConnectionsOverFourWorkers) {
  ASSERT_NO_FATAL_FAILURE(startRelay());
  ASSERT_NO_FATAL_FAILURE(startPublisher());
  const auto before = sharded_->workerStats();
  ASSERT_EQ(before.size(), kWorkers);

  startBenchClient(168, 168, 30);
  ASSERT_TRUE(waitFor([&] { return totalConnections(sharded_->workerStats()) >= 169; }, 30s))
      << describe(sharded_->workerStats());
  std::this_thread::sleep_for(1s);
  const auto after = sharded_->workerStats();
  ASSERT_EQ(after.size(), kWorkers);
  size_t subscribers = 0;
  for (uint32_t i = 0; i < kWorkers; ++i) {
    const size_t n = after[i].connections - before[i].connections;
    EXPECT_GE(n, 41u) << "worker " << i << "; " << describe(after);
    EXPECT_LE(n, 43u) << "worker " << i << "; " << describe(after);
    subscribers += n;
  }
  EXPECT_EQ(subscribers, 168u) << describe(after);
}

// moqperf_test_client's batch shape: 2,096 connections added 704 per batch, each batch spread over
// 1 s and followed by a 2 s pause (88 per thread on 8 threads; batches of 704, 704 and 688). No
// worker drops an Initial, the client sees no error, and each worker's connection count is
// recorded (test properties worker<N>_connections).
TEST_F(MvfstrRelayServerTest, Ramp2096ConnectionsIn704BatchesDropsNoInitials) {
  raiseFdLimit();
  ASSERT_NO_FATAL_FAILURE(startRelay());
  ASSERT_NO_FATAL_FAILURE(startPublisher());

  auto& client =
      startBenchClient(2096, 704, 60, {"--first_object_size=1000", "--other_object_size=100"});
  ASSERT_TRUE(waitFor([&] { return totalConnections(sharded_->workerStats()) >= 2097; }, 45s))
      << describe(sharded_->workerStats());
  std::this_thread::sleep_for(1s);
  const auto stats = sharded_->workerStats();
  ASSERT_EQ(stats.size(), kWorkers);
  EXPECT_EQ(totalConnections(stats), 2097u) << describe(stats);
  for (uint32_t i = 0; i < kWorkers; ++i) {
    EXPECT_EQ(stats[i].droppedInitials, 0u) << "worker " << i;
    const std::string key = "worker" + std::to_string(i) + "_connections";
    RecordProperty(key, std::to_string(stats[i].connections));
    std::cout << key << " = " << stats[i].connections << "\n";
  }
  const std::string log = client.log();
  EXPECT_EQ(log.find("Errors detected"), std::string::npos)
      << "moqperf_test_client backed off its ramp:\n"
      << lastLines(log, 40);
}

// stop() with 400 live sessions from moqperf_test_client returns within one listener's bound (the
// drain bound plus the teardown slack): it closes them all at once and force-releases what has not
// drained by the bound. A wall-clock bound, so this test carries the mvfstr_timing label.
TEST_F(MvfstrRelayServerTest, StopWith400LiveSessionsReturnsWithinTheDrainBound) {
  raiseFdLimit();
  ASSERT_NO_FATAL_FAILURE(startRelay());
  ASSERT_NO_FATAL_FAILURE(startPublisher());
  startBenchClient(400, 400, 60);
  ASSERT_TRUE(waitFor([&] { return totalConnections(sharded_->workerStats()) >= 401; }, 30s))
      << describe(sharded_->workerStats());

  context_->stop();
  const auto t0 = Clock::now();
  stopServer();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
  EXPECT_LE(elapsed, kStopDrainBound + kStopTeardownSlack)
      << "stop() took " << elapsed.count() << " ms with 400 live sessions";
}

// Two busy mvfstr listeners of one relay, on the same IO threads, stopped one after the other as
// main stops them after context->stop(), take at most twice one listener's bound (the drain bound
// plus the teardown slack): 1.5 s, well inside main's 10 s shutdown watchdog (src/main.cpp), which
// exits the process with status 1. Each listener has subscribers from its own moqperf_test_client;
// the publisher is on the first. A wall-clock bound, so this test carries the mvfstr_timing label.
TEST_F(MvfstrRelayServerTest, TwoBusyListenersStopWellInsideMainsWatchdog) {
  constexpr uint32_t kSubscribers = 96; // 12 on each of moqperf_test_client's 8 threads
  raiseFdLimit();
  ASSERT_NO_FATAL_FAILURE(startRelay("", std::nullopt, 2));
  ASSERT_EQ(others_.size(), 1u);
  auto& second = others_[0];
  ASSERT_NO_FATAL_FAILURE(startPublisher());
  startBenchClient(kSubscribers, kSubscribers, 60);
  startBenchClient(kSubscribers, kSubscribers, 60, {}, second.port);
  ASSERT_TRUE(waitFor(
      [&] {
        return totalConnections(sharded_->workerStats()) >= kSubscribers + 1 &&
               totalConnections(second.sharded->workerStats()) >= kSubscribers;
      },
      30s
  )) << "first: "
     << describe(sharded_->workerStats())
     << "; second: " << describe(second.sharded->workerStats());
  std::this_thread::sleep_for(1s);

  context_->stop();
  const auto t0 = Clock::now();
  stopServer();
  const auto t1 = Clock::now();
  stopOtherListeners();
  const auto ms = [](auto d) { return std::chrono::duration_cast<std::chrono::milliseconds>(d); };
  const auto elapsed = ms(Clock::now() - t0);
  EXPECT_LE(elapsed, 2 * (kStopDrainBound + kStopTeardownSlack))
      << "stopping the two listeners took " << elapsed.count() << " ms, the first "
      << ms(t1 - t0).count() << " ms";
}

// The relay config's mvfstr.release_hold_us reaches the listener's workers, whose send-path INFO
// line prints it.
TEST_F(MvfstrRelayServerTest, ReleaseHoldFromTheRelayConfigReachesTheSendPathLine) {
  LogCapture capture;
  ASSERT_NO_FATAL_FAILURE(startRelay("      release_hold_us: 75\n"));
  const auto lines = capture.find(folly::LogLevel::INFO, {"mvfstr listener ", ": send path: "});
  ASSERT_EQ(lines.size(), 1u) << capture.dump();
  EXPECT_NE(lines[0].find("release hold 75 us"), std::string::npos) << lines[0];
}

// The relay's waiting-peak gauges cover only the harvest window they close, through the real
// collector, the relay's reset hook and the C ABI. The relay's mvfstr collectors harvest every 100
// ms here, and every worker's first window closes within five periods. mvfstr's steering hands most
// of a burst of new connections to another worker, whose waiting queue takes each hand-off, so a
// window that holds the burst shows non-zero byte and datagram peaks. Once the burst is over, a
// window in which no Initial waited reads 0 in all three gauges within five periods, and they stay
// 0 (a reset starts the next window at the queue's occupancy, so an empty queue gives 0). Without
// the reset after each harvest the gauges would keep the burst's peaks, as maxima since the start.
// Its bounds are wall-clock bounds, so it carries the ctest label mvfstr_timing.
TEST_F(MvfstrRelayServerTest, WaitingPeaksStartEachHarvestWindowAfresh) {
  constexpr auto kHarvestPeriod = 100ms;
  constexpr auto kWithin = 5 * kHarvestPeriod;
  constexpr size_t kBurst = 24;
  ASSERT_NO_FATAL_FAILURE(startRelay("", kHarvestPeriod));
  const auto snapshot = [&] { return metrics().mvfstr; };
  const auto describePeaks = [](const stats::MvfstrSnapshot& s) {
    return "waiting peaks: " + std::to_string(s.waitingPeakBytes) + " bytes, " +
           std::to_string(s.waitingPeakDatagrams) + " datagrams, longest " +
           std::to_string(s.waitingLongestUs) + " us (" + std::to_string(s.workers) +
           " workers harvested)";
  };

  EXPECT_TRUE(waitFor([&] { return snapshot().workers == kWorkers; }, kWithin))
      << "the mvfstr collectors did not harvest every worker within " << kWithin.count()
      << " ms of the start, at a harvest period of " << kHarvestPeriod.count()
      << " ms: " << describePeaks(snapshot());
  ASSERT_TRUE(waitFor([&] { return snapshot().workers == kWorkers; }, 5s))
      << "harness: every worker is harvested: " << describePeaks(snapshot());
  const auto quiet = snapshot();
  EXPECT_EQ(quiet.waitingPeakBytes, 0u) << "no Initial has arrived yet";
  EXPECT_EQ(quiet.waitingPeakDatagrams, 0u);
  EXPECT_EQ(quiet.waitingLongestUs, 0u);

  // The burst: each client completes its handshake and MoQ SETUP before the next starts. The
  // gauges are sampled after each one and then polled, so a window that held part of the burst
  // goes unseen only if no sample falls in the harvest period in which it is the latest.
  folly::EventBase evb;
  std::vector<std::unique_ptr<TestClient>> clients;
  std::optional<stats::MvfstrSnapshot> burst;
  const auto sampleBurst = [&] {
    if (!burst) {
      if (auto s = snapshot(); s.waitingPeakDatagrams > 0) {
        burst = s;
      }
    }
    return burst.has_value();
  };
  for (size_t i = 0; i < kBurst; ++i) {
    clients.push_back(connectClient(evb, port_, "16"));
    sampleBurst();
  }
  ASSERT_TRUE(waitFor([&] { return totalConnections(sharded_->workerStats()) >= kBurst; }, 5s))
      << describe(sharded_->workerStats());
  ASSERT_TRUE(waitFor(sampleBurst, 5s))
      << "no harvest window showed the burst of " << kBurst
      << " connections, most of which steering hands to another worker's waiting queue: "
      << describePeaks(snapshot());
  EXPECT_GE(burst->waitingPeakBytes, 1200 * burst->waitingPeakDatagrams)
      << "each waiting datagram is charged at least 1,200 bytes: " << describePeaks(*burst);

  stats::MvfstrSnapshot after;
  const auto peaksAreZero = [&] {
    after = snapshot();
    return after.waitingPeakBytes == 0 && after.waitingPeakDatagrams == 0 &&
           after.waitingLongestUs == 0;
  };
  EXPECT_TRUE(waitFor(peaksAreZero, kWithin))
      << "no window read 0 within " << kWithin.count() << " ms (" << kWithin / kHarvestPeriod
      << " harvest periods) of the burst, though no Initial waited after it: "
      << describePeaks(after);
  std::this_thread::sleep_for(3 * kHarvestPeriod);
  EXPECT_TRUE(peaksAreZero()) << "the gauges are not 0 three periods later, with no new "
                                 "connection since the burst: "
                              << describePeaks(after);

  clients.clear();
  driveUntil(evb, [] { return false; }, 300ms);
}

// The relay's listener with moqt_versions unset (moqx's default) serves moqt-16 to a client
// offering drafts 18 and 16.
TEST_F(MvfstrRelayServerTest, ClientOfferingDrafts16And18Negotiates16) {
  ASSERT_NO_FATAL_FAILURE(startRelay());
  folly::EventBase evb;
  auto client = connectClient(evb, port_, "18,16");
  EXPECT_EQ(client->getNegotiatedProtocol(), std::optional<std::string>("moqt-16"));
  EXPECT_EQ(client->moqSession_->getNegotiatedVersion(), moxygen::kVersionDraft16);
  closeClient(evb, client);
}

// A forced release counts its connections closed: after stop() with a live session whose peer never
// closes, in a process that keeps running, the relay's quicActiveConnections and quicActiveStreams
// are back at 0, and every connection the collector counted is closed.
TEST_F(MvfstrRelayServerTest, StopWithALiveSessionReturnsTheQuicGaugesToZero) {
  ASSERT_NO_FATAL_FAILURE(startRelay());
  folly::EventBase evb;
  auto client = connectClient(evb, port_, "16");
  ASSERT_TRUE(waitFor([&] { return metrics().quicActiveConnections == 1; }, 5s))
      << "the live session's connection is not counted: quicActiveConnections "
      << metrics().quicActiveConnections;
  const auto live = metrics();
  EXPECT_GE(live.quicActiveStreams, 1) << "the session's control stream";
  EXPECT_EQ(live.quicConnectionsCreated, 1u);

  context_->stop();
  stopServer();
  const auto after = metrics();
  EXPECT_EQ(after.quicActiveConnections, 0);
  EXPECT_EQ(after.quicActiveStreams, 0);
  EXPECT_EQ(after.quicConnectionsCreated, 1u);
  EXPECT_EQ(after.quicConnectionsClosed, 1u);
  EXPECT_EQ(after.quicStreamsClosed, after.quicStreamsCreated);
  closeClient(evb, client);
}

// A failed host's connections close in the relay's statistics, each once: with clients that have
// completed MoQ SETUP and keep their sessions, every host that holds one of their connections
// fails (a pump panics outside any task poll, so the host drops its workers' connections). Then
// quicActiveConnections and quicActiveStreams are back at 0, every connection and stream counted
// is closed, and the stop that follows counts none of them again.
TEST_F(MvfstrRelayServerTest, AHostFailureClosesItsConnectionsInTheStatisticsOnce) {
  constexpr size_t kClients = 8;
  constexpr auto kLive = static_cast<int64_t>(kClients);
  ASSERT_NO_FATAL_FAILURE(startRelay());
  folly::EventBase evb;
  std::vector<std::unique_ptr<TestClient>> clients;
  for (size_t i = 0; i < kClients; ++i) {
    clients.push_back(connectClient(evb, port_, "16"));
    ASSERT_NE(clients.back()->transport, nullptr);
  }
  ASSERT_TRUE(waitFor([&] { return metrics().quicActiveConnections == kLive; }, 5s))
      << "harness: the clients' connections are not counted: quicActiveConnections "
      << metrics().quicActiveConnections;
  const auto live = metrics();
  ASSERT_EQ(live.quicConnectionsCreated, kClients);
  ASSERT_GE(live.quicActiveStreams, kLive) << "each session's control stream";

  // Every host's next pump panics, and a PING from each client makes the host that holds its
  // connection pump.
  moqx_mvfstr_probe_panic_every_pump(MOQX_MVFSTR_PROBE_PANIC_BEFORE_STAGE);
  for (auto& client : clients) {
    client->transport->sendPing(0ms);
  }
  const bool released =
      driveUntil(evb, [&] { return totalConnections(sharded_->workerStats()) == 0; }, 5s);
  moqx_mvfstr_probe_panic_every_pump(0);
  ASSERT_TRUE(released) << "harness: the hosts did not fail and drop their connections: "
                        << describe(sharded_->workerStats());

  stats::StatsSnapshot after;
  EXPECT_TRUE(waitFor(
      [&] {
        after = metrics();
        return after.quicActiveConnections == 0;
      },
      2s
  )) << "quicActiveConnections is "
     << after.quicActiveConnections << " after every host that held a connection failed";
  EXPECT_EQ(after.quicActiveStreams, 0);
  EXPECT_EQ(after.quicConnectionsCreated, kClients);
  EXPECT_EQ(after.quicConnectionsClosed, kClients);
  EXPECT_EQ(after.quicStreamsClosed, after.quicStreamsCreated);

  context_->stop();
  stopServer();
  const auto stopped = metrics();
  EXPECT_EQ(stopped.quicActiveConnections, 0);
  EXPECT_EQ(stopped.quicActiveStreams, 0);
  EXPECT_EQ(stopped.quicConnectionsCreated, kClients);
  EXPECT_EQ(stopped.quicConnectionsClosed, kClients) << "the stop counted a connection again";
  EXPECT_EQ(stopped.quicStreamsClosed, stopped.quicStreamsCreated);
  clients.clear();
  driveUntil(evb, [] { return false; }, 300ms);
}

} // namespace
} // namespace openmoq::moqx::mvfstr
