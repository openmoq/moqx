/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// Shared harness of the WebTransport contract tests: one folly::EventBase on the test thread
// carries a server backend (the mvfst oracle, QuicWtSession over QuicServer, or mvfstr,
// MvfstrWtSession over MvfstrWorker on an MvfstrEvbHost) and its mvfst client peers.

#pragma once

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <folly/CancellationToken.h>
#include <folly/SocketAddress.h>
#include <folly/futures/Future.h>
#include <folly/io/IOBuf.h>
#include <folly/io/async/AsyncTimeout.h>
#include <folly/io/async/EventBase.h>
#include <folly/net/NetworkSocket.h>
#include <gtest/gtest.h>
#include <moxygen/util/InsecureVerifierDangerousDoNotUseInProduction.h>
#include <proxygen/httpserver/samples/hq/FizzContext.h>
#include <proxygen/lib/http/webtransport/QuicWtSession.h>
#include <proxygen/lib/http/webtransport/WebTransport.h>
#include <quic/client/QuicClientTransport.h>
#include <quic/common/address/QuicSocketAddressBridge.h>
#include <quic/common/events/FollyQuicEventBase.h>
#include <quic/common/udpsocket/FollyQuicAsyncUDPSocket.h>
#include <quic/congestion_control/CongestionControllerFactory.h>
#include <quic/congestion_control/ServerCongestionControllerFactory.h>
#include <quic/fizz/client/handshake/FizzClientQuicHandshakeContext.h>
#include <quic/server/QuicHandshakeSocketHolder.h>
#include <quic/server/QuicServer.h>
#include <quic/server/QuicServerTransportFactory.h>
#include <quic/server/QuicSharedUDPSocketFactory.h>

#include "moqx_mvfstr.h"
#include "transport/mvfstr/MvfstrEvbHost.h"
#include "transport/mvfstr/MvfstrWorker.h"
#include "transport/mvfstr/MvfstrWtSession.h"

namespace openmoq::moqx::mvfstr::test {

using namespace std::chrono_literals;
using WT = proxygen::WebTransport;

inline constexpr const char* kAlpn = "moqt-16";
inline constexpr std::chrono::milliseconds kWait{5000};

enum class Backend { Oracle, Mvfstr };

inline std::string backendName(const ::testing::TestParamInfo<Backend>& info) {
  return info.param == Backend::Oracle ? "Oracle" : "Mvfstr";
}

inline std::string testFile(const char* name) {
  return std::string(MOQX_TEST_DIR) + "/" + name;
}

inline std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("cannot read " + path);
  }
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

inline std::string toString(const folly::IOBuf* buf) {
  std::string out;
  if (buf) {
    for (auto range : *buf) {
      out.append(reinterpret_cast<const char*>(range.data()), range.size());
    }
  }
  return out;
}

// The byte at stream offset k of every test payload, so a reader can check order and integrity:
// letters from a 64-bit mix of k, so no block of the stream repeats another at a short distance.
inline char patternByte(uint64_t k) {
  uint64_t x = (k + 1) * 0x9E3779B97F4A7C15ull;
  x ^= x >> 31;
  x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 29;
  return static_cast<char>('a' + x % 26);
}

inline std::string patternString(uint64_t offset, size_t len) {
  std::string s(len, '\0');
  for (size_t i = 0; i < len; ++i) {
    s[i] = patternByte(offset + i);
  }
  return s;
}

inline std::unique_ptr<folly::IOBuf> pattern(uint64_t offset, size_t len) {
  return folly::IOBuf::copyBuffer(patternString(offset, len));
}

// mvfst's byte-event offset for a write of len bytes at stream offset w.
inline uint64_t mvfstOffset(uint64_t w, uint64_t len, bool fin) {
  return w + len + (fin ? 1 : 0) - 1;
}

// Runs the EventBase on the test thread, waking at least every millisecond.
class Loop {
public:
  explicit Loop(folly::EventBase& evb) : evb_(evb), wake_(&evb) {}

  void tick() {
    if (!wake_.isScheduled()) {
      wake_.scheduleTimeout(1);
    }
    evb_.loopOnce();
  }

  template <typename Pred> bool until(Pred&& pred, std::chrono::milliseconds timeout = kWait) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return pred();
      }
      tick();
    }
    return true;
  }

  void runFor(std::chrono::milliseconds d) {
    const auto end = std::chrono::steady_clock::now() + d;
    while (std::chrono::steady_clock::now() < end) {
      tick();
    }
  }

private:
  struct Wake : folly::AsyncTimeout {
    explicit Wake(folly::EventBase* evb) : folly::AsyncTimeout(evb) {}
    void timeoutExpired() noexcept override {}
  };
  folly::EventBase& evb_;
  Wake wake_;
};

enum class Kind { Delivered, Canceled };

struct ByteEvent {
  uint64_t stream;
  uint64_t offset;
  Kind kind;
  bool operator==(const ByteEvent& o) const {
    return stream == o.stream && offset == o.offset && kind == o.kind;
  }
};

inline std::ostream& operator<<(std::ostream& os, const ByteEvent& e) {
  return os << "{stream " << e.stream << ", offset " << e.offset << ", "
            << (e.kind == Kind::Delivered ? "delivered" : "canceled") << "}";
}

// Records every byte event in arrival order; optionally appends a line to a shared log.
class ByteEvents : public WT::ByteEventCallback {
public:
  void onByteEvent(quic::StreamId id, uint64_t offset) noexcept override {
    events.push_back({id, offset, Kind::Delivered});
    if (log) {
      log->push_back("delivered " + std::to_string(id) + "@" + std::to_string(offset));
    }
  }
  void onByteEventCanceled(quic::StreamId id, uint64_t offset) noexcept override {
    events.push_back({id, offset, Kind::Canceled});
    if (log) {
      log->push_back("canceled " + std::to_string(id) + "@" + std::to_string(offset));
    }
  }

  size_t size() const { return events.size(); }
  size_t count(uint64_t id, uint64_t offset, Kind kind) const {
    size_t n = 0;
    for (const auto& e : events) {
      n += (e.stream == id && e.offset == offset && e.kind == kind) ? 1 : 0;
    }
    return n;
  }
  size_t count(Kind kind) const {
    size_t n = 0;
    for (const auto& e : events) {
      n += e.kind == kind ? 1 : 0;
    }
    return n;
  }
  std::vector<ByteEvent> forStream(uint64_t id) const {
    std::vector<ByteEvent> out;
    for (const auto& e : events) {
      if (e.stream == id) {
        out.push_back(e);
      }
    }
    return out;
  }

  std::vector<ByteEvent> events;
  std::vector<std::string>* log{nullptr};
};

class RecordingHandler : public proxygen::WebTransportHandler {
public:
  void onNewUniStream(WT::StreamReadHandle* handle) noexcept override { uni.push_back(handle); }
  void onNewBidiStream(WT::BidiStreamHandle handle) noexcept override { bidi.push_back(handle); }
  void onDatagrams(std::vector<std::unique_ptr<folly::IOBuf>> datagrams) noexcept override {
    for (auto& d : datagrams) {
      nullDatagrams += d ? 0 : 1;
      this->datagrams.push_back(toString(d.get()));
    }
  }
  void onSessionEnd(folly::Optional<uint32_t> error) noexcept override {
    ++sessionEnds;
    endError = error;
    if (log) {
      log->push_back("sessionEnd");
    }
    if (onEnd) {
      onEnd(error);
    }
  }
  void onSessionDrain() noexcept override { ++drains; }

  std::vector<WT::StreamReadHandle*> uni;
  std::vector<WT::BidiStreamHandle> bidi;
  std::vector<std::string> datagrams;
  // Datagrams delivered as a null IOBuf rather than a buffer (an empty one included).
  int nullDatagrams{0};
  int sessionEnds{0};
  int drains{0};
  folly::Optional<uint32_t> endError;
  std::function<void(folly::Optional<uint32_t>)> onEnd;
  std::vector<std::string>* log{nullptr};
};

// Server windows and stream counts the backend advertises.
struct ServerSettings {
  uint64_t uniWindow{1 << 20};
  uint64_t bidiLocalWindow{1 << 20};
  uint64_t bidiRemoteWindow{1 << 20};
  uint64_t connWindow{16 << 20};
  uint64_t maxStreamsUni{100};
  uint64_t maxStreamsBidi{100};
};

class ServerUnderTest {
public:
  virtual ~ServerUnderTest() = default;

  virtual Backend backend() const = 0;
  virtual folly::SocketAddress address() const = 0;

  // Starts a graceful shutdown that leaves open connections alone: mvfstr quiesces its worker
  // with a 60 s grace (so mvfstr closes nothing during a test); the oracle refuses new
  // connections.
  virtual void quiesce() = 0;

  // Shuts the backend down and frees it: mvfstr calls shutdown() and frees the worker (forced
  // release); the oracle calls QuicServer::shutdown and destroys the server. Idempotent.
  virtual void shutdownAndFree() = 0;

  // True once the backend holds no transport state for any connection (mvfstr: every connection
  // has had RELEASE_CONN staged).
  virtual bool drained() const = 0;

  virtual MvfstrWorker* worker() { return nullptr; }
  virtual MvfstrEvbHost* host() { return nullptr; }

  size_t sessionCount() const { return slots_.size(); }
  WT& session(size_t i) { return *slots_.at(i)->session; }
  std::shared_ptr<WT> sessionPtr(size_t i) { return slots_.at(i)->session; }
  RecordingHandler& handler(size_t i) { return *slots_.at(i)->handler; }
  void clearHooks() {
    for (auto& s : slots_) {
      s->handler->onEnd = nullptr;
      s->handler->log = nullptr;
    }
  }

protected:
  struct Slot {
    std::unique_ptr<RecordingHandler> handler; // declared first: outlives the session
    std::shared_ptr<WT> session;
  };
  std::vector<std::unique_ptr<Slot>> slots_;
};

// The oracle: QuicWtSession on an mvfst QuicServer with one worker on the test EventBase.
class OracleServer : public ServerUnderTest,
                     public quic::QuicServerTransportFactory,
                     public quic::QuicHandshakeSocketHolder::Callback {
public:
  OracleServer(folly::EventBase& evb, const ServerSettings& s) : evb_(evb) {
    quic::ServerOptions options;
    auto& ts = options.transportSettings;
    ts.advertisedInitialConnectionFlowControlWindow = s.connWindow;
    ts.advertisedInitialBidiLocalStreamFlowControlWindow = s.bidiLocalWindow;
    ts.advertisedInitialBidiRemoteStreamFlowControlWindow = s.bidiRemoteWindow;
    ts.advertisedInitialUniStreamFlowControlWindow = s.uniWindow;
    ts.advertisedInitialMaxStreamsBidi = s.maxStreamsBidi;
    ts.advertisedInitialMaxStreamsUni = s.maxStreamsUni;
    ts.idleTimeout = 30s;
    ts.datagramConfig.enabled = true;
    options.supportedVersions = {quic::QuicVersion::QUIC_V1};
    options.socketFactory = std::make_unique<quic::QuicSharedUDPSocketFactory>();
    fizzCtx_ = quic::samples::createFizzServerContext(
        {kAlpn},
        fizz::server::ClientAuthMode::None,
        testFile("test_cert.pem"),
        testFile("test_key.pem")
    );
    server_ = quic::QuicServer::createQuicServer(std::move(options));
    server_->bind(
        quic::fromFollySocketAddress<quic::SocketAddress>(folly::SocketAddress("::1", 0)),
        {&evb_}
    );
    server_->addTransportFactory(&evb_, this);
    server_->start();
    address_ = quic::toFollySocketAddress(server_->getAddress());
  }

  ~OracleServer() override {
    if (server_) {
      server_->shutdown();
      server_.reset();
    }
  }

  Backend backend() const override { return Backend::Oracle; }
  folly::SocketAddress address() const override { return address_; }

  void quiesce() override {
    if (server_) {
      server_->rejectNewConnections([](const quic::SocketAddress&) { return true; });
    }
  }

  void shutdownAndFree() override {
    if (!server_) {
      return;
    }
    server_->shutdown();
    server_.reset();
  }

  // mvfst exposes no drain signal; a closed connection drains within 3 PTOs, far under this wait.
  bool drained() const override {
    if (!drainClock_) {
      drainClock_ = std::chrono::steady_clock::now();
    }
    return std::chrono::steady_clock::now() - *drainClock_ > 1s;
  }

  quic::QuicServerTransport::Ptr make(
      folly::EventBase* evb,
      std::unique_ptr<quic::FollyAsyncUDPSocketAlias> socket,
      const quic::SocketAddress& /*addr*/,
      quic::QuicVersion /*version*/
  ) noexcept override {
    auto transport = quic::QuicHandshakeSocketHolder::makeServerTransport(
        evb,
        std::move(socket),
        fizzCtx_,
        this
    );
    transport->setCongestionControllerFactory(
        std::make_shared<quic::ServerCongestionControllerFactory>()
    );
    return transport;
  }

  void onQuicTransportReady(std::shared_ptr<quic::QuicSocket> socket) override {
    auto slot = std::make_unique<Slot>();
    slot->handler = std::make_unique<RecordingHandler>();
    slot->session = std::make_shared<proxygen::QuicWtSession>(socket, slot->handler.get());
    slots_.push_back(std::move(slot));
  }

  void onConnectionSetupError(std::shared_ptr<quic::QuicSocket>, quic::QuicError) override {}

private:
  folly::EventBase& evb_;
  std::shared_ptr<const fizz::server::FizzServerContext> fizzCtx_;
  std::shared_ptr<quic::QuicServer> server_;
  folly::SocketAddress address_;
  mutable folly::Optional<std::chrono::steady_clock::time_point> drainClock_;
};

// mvfstr: MvfstrWtSession over one MvfstrWorker on an MvfstrEvbHost of the test EventBase.
class MvfstrServer : public ServerUnderTest {
public:
  MvfstrServer(folly::EventBase& evb, const ServerSettings& s) : host_(evb) {
    // Read before the socket exists, so a missing file leaks no descriptor.
    cert_ = readFile(testFile("test_cert.pem"));
    key_ = readFile(testFile("test_key.pem"));
    alpn_ = std::string(1, static_cast<char>(std::char_traits<char>::length(kAlpn))) + kAlpn;

    int fd = ::socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      throw std::runtime_error("socket failed");
    }
    sockaddr_in6 sa{};
    sa.sin6_family = AF_INET6;
    sa.sin6_addr = in6addr_loopback;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
      ::close(fd);
      throw std::runtime_error("bind failed");
    }
    address_.setFromLocalAddress(folly::NetworkSocket::fromFd(fd));

    moqx_mvfstr_worker_config cfg{};
    cfg.cert_chain_pem = reinterpret_cast<const uint8_t*>(cert_.data());
    cfg.cert_chain_pem_len = cert_.size();
    cfg.private_key_pem = reinterpret_cast<const uint8_t*>(key_.data());
    cfg.private_key_pem_len = key_.size();
    cfg.alpn = reinterpret_cast<const uint8_t*>(alpn_.data());
    cfg.alpn_len = alpn_.size();
    cfg.initial_max_data = s.connWindow;
    cfg.initial_max_stream_data_bidi_local = s.bidiLocalWindow;
    cfg.initial_max_stream_data_bidi_remote = s.bidiRemoteWindow;
    cfg.initial_max_stream_data_uni = s.uniWindow;
    cfg.initial_max_streams_bidi = s.maxStreamsBidi;
    cfg.initial_max_streams_uni = s.maxStreamsUni;
    cfg.idle_timeout_ms = 30000;
    cfg.udp_socket_buffer_bytes = 4 << 20;
    cfg.max_cwnd_in_mss = 860000;
    cfg.max_ack_delay_us = 25000;
    cfg.build_horizon_us = 2000;
    cfg.work_budget_us = 0;
    cfg.tx_batch = 64;
    cfg.tx_slots = 2048;
    cfg.max_unsent_kb = 128;
    cfg.rx_batch = 32;
    cfg.inline_copy_threshold = 256;
    cfg.cc_algo = MOQX_MVFSTR_CC_CUBIC;
    cfg.txtime = MOQX_MVFSTR_TXTIME_OFF;
    cfg.steering = MOQX_MVFSTR_STEERING_TUPLE;
    cfg.pacing = 0;
    cfg.ignore_path_mtu = 1;
    cfg.gso = 1;
    cfg.gro = 0;
    config_ = cfg;

    try {
      worker_ = MvfstrWorker::create(
          host_,
          cfg,
          fd,
          nullptr,
          0,
          1,
          [this](std::shared_ptr<MvfstrWtSession> session) {
            auto slot = std::make_unique<Slot>();
            slot->handler = std::make_unique<RecordingHandler>();
            session->setHandler(slot->handler.get());
            slot->session = std::move(session);
            slots_.push_back(std::move(slot));
          }
      );
    } catch (...) {
      ::close(fd);
      throw;
    }
  }

  ~MvfstrServer() override {
    if (worker_) {
      worker_->shutdown();
      worker_.reset();
    }
  }

  Backend backend() const override { return Backend::Mvfstr; }
  folly::SocketAddress address() const override { return address_; }

  void quiesce() override {
    if (worker_) {
      worker_->quiesce(std::chrono::milliseconds(60000));
    }
  }

  void shutdownAndFree() override {
    if (!worker_) {
      return;
    }
    worker_->shutdown();
    worker_.reset();
  }

  bool drained() const override { return !worker_ || worker_->connectionCount() == 0; }

  MvfstrWorker* worker() override { return worker_.get(); }
  MvfstrEvbHost* host() override { return &host_; }

  // The settings the worker started with; its byte ranges view this server's certificate, key and
  // ALPN list.
  const moqx_mvfstr_worker_config& config() const { return config_; }

private:
  MvfstrEvbHost host_; // declared before worker_: outlives it
  std::string cert_;
  std::string key_;
  std::string alpn_;
  moqx_mvfstr_worker_config config_{};
  folly::SocketAddress address_;
  std::unique_ptr<MvfstrWorker> worker_;
};

inline std::unique_ptr<ServerUnderTest>
makeServer(Backend backend, folly::EventBase& evb, const ServerSettings& s) {
  if (backend == Backend::Oracle) {
    return std::make_unique<OracleServer>(evb, s);
  }
  return std::make_unique<MvfstrServer>(evb, s);
}

// The client's windows and stream counts; readIncoming false pauses every stream the server opens.
struct PeerOptions {
  uint64_t maxStreamsUni{100};
  uint64_t maxStreamsBidi{100};
  uint64_t uniWindow{1 << 20};
  uint64_t bidiLocalWindow{1 << 20};
  uint64_t bidiRemoteWindow{1 << 20};
  uint64_t connWindow{16 << 20};
  bool readIncoming{true};
};

struct PeerStream {
  std::string data;
  bool eof{false};
  folly::Optional<uint64_t> resetCode;
  bool readError{false};
  folly::Optional<uint64_t> stopSendingCode;
  bool paused{false};
};

// An mvfst client on the test EventBase.
class Peer : public quic::QuicSocket::ConnectionSetupCallback,
             public quic::QuicSocket::ConnectionCallback,
             public quic::QuicSocket::ReadCallback,
             public quic::QuicSocket::DatagramCallback {
public:
  Peer(folly::EventBase& evb, const folly::SocketAddress& server, const PeerOptions& opts)
      : opts_(opts) {
    auto qEvb = std::make_shared<quic::FollyQuicEventBase>(&evb);
    auto sock = std::make_unique<quic::FollyQuicAsyncUDPSocket>(qEvb);
    auto fizzCtx = std::make_shared<fizz::client::FizzClientContext>();
    fizzCtx->setSupportedAlpns({kAlpn});
    auto handshake =
        quic::FizzClientQuicHandshakeContext::Builder()
            .setFizzClientContext(fizzCtx)
            .setCertificateVerifier(
                std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>()
            )
            .build();
    client_ = quic::QuicClientTransport::newClient(qEvb, std::move(sock), std::move(handshake), 0);
    quic::TransportSettings ts;
    ts.advertisedInitialMaxStreamsUni = opts.maxStreamsUni;
    ts.advertisedInitialMaxStreamsBidi = opts.maxStreamsBidi;
    ts.advertisedInitialUniStreamFlowControlWindow = opts.uniWindow;
    ts.advertisedInitialBidiLocalStreamFlowControlWindow = opts.bidiLocalWindow;
    ts.advertisedInitialBidiRemoteStreamFlowControlWindow = opts.bidiRemoteWindow;
    ts.advertisedInitialConnectionFlowControlWindow = opts.connWindow;
    ts.idleTimeout = 30s;
    ts.datagramConfig.enabled = true;
    client_->setTransportSettings(ts);
    client_->setCongestionControllerFactory(
        std::make_shared<quic::DefaultCongestionControllerFactory>()
    );
    client_->addNewPeerAddress(quic::fromFollySocketAddress<quic::SocketAddress>(server));
    client_->setSupportedVersions({quic::QuicVersion::QUIC_V1});
    client_->setDatagramCallback(this);
    client_->start(this, this);
  }

  ~Peer() override { closeNow(); }

  bool ready() const { return ready_; }
  bool setupFailed() const { return setupFailed_; }
  bool ended() const { return ended_; }
  folly::Optional<uint64_t> endAppCode() const { return endAppCode_; }
  quic::QuicClientTransport& socket() { return *client_; }

  PeerStream& stream(uint64_t id) { return streams_[id]; }

  void pause(uint64_t id) {
    streams_[id].paused = true;
    client_->pauseRead(id);
  }
  void resume(uint64_t id) {
    streams_[id].paused = false;
    client_->resumeRead(id);
  }

  uint64_t openUni() {
    auto id = client_->createUnidirectionalStream();
    if (id.hasError()) {
      throw std::runtime_error("peer cannot open a uni stream");
    }
    return *id;
  }

  uint64_t openBidi(bool paused) {
    auto id = client_->createBidirectionalStream();
    if (id.hasError()) {
      throw std::runtime_error("peer cannot open a bidi stream");
    }
    client_->setReadCallback(*id, this);
    if (paused) {
      pause(*id);
    }
    return *id;
  }

  bool write(uint64_t id, const std::string& data, bool eof) {
    auto buf = data.empty() ? nullptr : folly::IOBuf::copyBuffer(data);
    return client_->writeChain(id, std::move(buf), eof).has_value();
  }

  void reset(uint64_t id, uint64_t code) {
    client_->resetStream(id, quic::ApplicationErrorCode(code));
  }
  void stopSending(uint64_t id, uint64_t code) {
    client_->stopSending(id, quic::ApplicationErrorCode(code));
  }
  void setStreamWindow(uint64_t id, uint64_t window) {
    client_->setStreamFlowControlWindow(id, window);
  }
  // {sendWindowMaxOffset, receiveWindowMaxOffset} of a stream, or {0, 0} if unknown.
  std::pair<uint64_t, uint64_t> flowControl(uint64_t id) const {
    auto fc = client_->getStreamFlowControl(id);
    if (fc.hasError()) {
      return {0, 0};
    }
    return {fc->sendWindowMaxOffset, fc->receiveWindowMaxOffset};
  }

  bool sendDatagram(const std::string& payload) {
    return client_->writeDatagram(folly::IOBuf::copyBuffer(payload)).has_value();
  }
  const std::vector<std::string>& datagrams() const { return datagrams_; }

  void close(uint64_t appCode) {
    client_->close(quic::QuicError(quic::ApplicationErrorCode(appCode), "peer close"));
  }
  void closeNow() {
    if (client_ && !closed_) {
      closed_ = true;
      client_->closeNow(std::nullopt);
    }
  }

  // ConnectionSetupCallback
  void onConnectionSetupError(quic::QuicError) noexcept override {
    setupFailed_ = true;
    ended_ = true;
  }
  void onTransportReady() noexcept override { ready_ = true; }

  // ConnectionCallback
  void onNewBidirectionalStream(quic::StreamId id) noexcept override { adopt(id); }
  void onNewUnidirectionalStream(quic::StreamId id) noexcept override { adopt(id); }
  void onStopSending(quic::StreamId id, quic::ApplicationErrorCode error) noexcept override {
    streams_[id].stopSendingCode = static_cast<uint64_t>(error);
  }
  void onConnectionEnd() noexcept override { ended_ = true; }
  void onConnectionError(quic::QuicError error) noexcept override {
    ended_ = true;
    if (auto* app = error.code.asApplicationErrorCode()) {
      endAppCode_ = static_cast<uint64_t>(*app);
    }
  }

  // ReadCallback
  void readAvailable(quic::StreamId id) noexcept override {
    auto res = client_->read(id, 0);
    if (res.hasError()) {
      return;
    }
    auto& s = streams_[id];
    s.data += toString(res->first.get());
    if (res->second) {
      s.eof = true;
    }
  }
  void readError(quic::StreamId id, quic::QuicError error) noexcept override {
    auto& s = streams_[id];
    s.readError = true;
    if (auto* app = error.code.asApplicationErrorCode()) {
      s.resetCode = static_cast<uint64_t>(*app);
    }
  }

  // DatagramCallback
  void onDatagramsAvailable() noexcept override {
    auto res = client_->readDatagramBufs();
    if (res.hasError()) {
      return;
    }
    for (auto& d : *res) {
      datagrams_.push_back(toString(d.get()));
    }
  }

private:
  void adopt(quic::StreamId id) {
    streams_[id];
    client_->setReadCallback(id, this);
    if (!opts_.readIncoming) {
      pause(id);
    }
  }

  PeerOptions opts_;
  std::shared_ptr<quic::QuicClientTransport> client_;
  std::map<uint64_t, PeerStream> streams_;
  std::vector<std::string> datagrams_;
  bool ready_{false};
  bool setupFailed_{false};
  bool ended_{false};
  bool closed_{false};
  folly::Optional<uint64_t> endAppCode_;
};

// Server-side reads, one outstanding read at a time (the WebTransport contract).
struct ReadResult {
  std::string data;
  bool fin{false};
  folly::exception_wrapper error;
  bool timedOut{false};
};

inline ReadResult readToEnd(
    Loop& loop,
    WT::StreamReadHandle* handle,
    size_t stopAfter = SIZE_MAX,
    std::chrono::milliseconds timeout = kWait
) {
  ReadResult out;
  while (!out.fin && !out.error && out.data.size() < stopAfter) {
    auto fut = handle->readStreamData();
    if (!loop.until([&] { return fut.isReady(); }, timeout)) {
      out.timedOut = true;
      return out;
    }
    auto t = std::move(fut).getTry();
    if (t.hasException()) {
      out.error = std::move(t.exception());
      break;
    }
    out.data += toString(t->data.get());
    out.fin = t->fin;
  }
  return out;
}

// Base fixture: one EventBase, a backend, its peers, and one shared byte-event recorder.
class BackendFixture {
protected:
  void startServer(Backend backend, const ServerSettings& s = {}) {
    server_ = makeServer(backend, evb_, s);
  }

  Peer& connect(const PeerOptions& o = {}) {
    const size_t want = server_->sessionCount() + 1;
    peers_.push_back(std::make_unique<Peer>(evb_, server_->address(), o));
    auto& peer = *peers_.back();
    if (!loop_.until([&] {
          return (peer.ready() && server_->sessionCount() >= want) || peer.ended();
        })) {
      throw std::runtime_error("peer did not connect");
    }
    if (!peer.ready() || peer.ended() || server_->sessionCount() < want) {
      throw std::runtime_error("peer connection failed");
    }
    return peer;
  }

  void teardown() {
    if (server_) {
      server_->clearHooks();
    }
    for (auto& p : peers_) {
      p->closeNow();
    }
    loop_.runFor(20ms);
    if (server_) {
      server_->clearHooks();
      server_->shutdownAndFree();
    }
    loop_.runFor(20ms);
    peers_.clear();
    server_.reset();
    loop_.runFor(10ms);
  }

  folly::EventBase evb_;
  Loop loop_{evb_};
  ByteEvents events_; // declared before server_: outlives every session
  std::vector<std::string> log_;
  std::unique_ptr<ServerUnderTest> server_;
  std::vector<std::unique_ptr<Peer>> peers_;
};

} // namespace openmoq::moqx::mvfstr::test
