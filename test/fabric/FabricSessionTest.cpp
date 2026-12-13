/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelay.h"
#include "MoqxRelayContext.h"
#include "fabric/FabricBackend.h"
#include "fabric/FabricObject.h"

#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/WithCancellation.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/synchronization/Baton.h>
#include <gtest/gtest.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace openmoq::moqx {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

uint16_t ephemeralUdpPort() {
  int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  EXPECT_GE(fd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  socklen_t len = sizeof(addr);
  EXPECT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len), 0);
  ::close(fd);
  return ntohs(addr.sin_port);
}

bool waitFor(const std::function<bool()>& done) {
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (done()) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

bool connected(moq::fabric::PeerManager& manager) {
  for (const auto& peer : manager.Peers()) {
    if (peer.status == moq::fabric::PeerLinkStatus::kConnected) {
      return true;
    }
  }
  return false;
}

bool connected(const FabricCore& core) {
  auto status = folly::coro::blockingWait(core.status());
  if (!status) {
    return false;
  }
  for (const auto& peer : status->peers) {
    if (peer.status == "connected") {
      return true;
    }
  }
  return false;
}

moq::fabric::Config libraryConfig(const config::FabricConfig& config) {
  moq::fabric::Config library;
  library.node_id = config.nodeId;
  library.listen_port = config.listenPort;
  library.tls_cert_filename = config.tls.certFile;
  library.tls_key_filename = config.tls.keyFile;
  library.check_interval_ms = config.checkIntervalMs;
  return library;
}

// Decodes each peer stream and records the object ids it carries.
class StreamRecorder : public moq::fabric::Delegate {
public:
  void OnPeerData(
      uint64_t,
      moq::fabric::ScopeId,
      uint64_t,
      bool isNewStream,
      std::optional<uint64_t> streamId,
      std::shared_ptr<const std::vector<uint8_t>> data
  ) override {
    const auto& bytes = *data;
    std::lock_guard<std::mutex> lock(mu_);
    if (!streamId) {
      return;
    }
    if (isNewStream) {
      streams_.erase(*streamId);
      streams_.try_emplace(*streamId);
    }
    auto it = streams_.find(*streamId);
    if (it == streams_.end() || !it->second.reader.ingest(bytes.data(), bytes.size(), false)) {
      undecodable_ = true;
      return;
    }
    for (const auto& event : it->second.reader.take()) {
      if (event.kind == FabricStreamReader::Event::Kind::Object) {
        it->second.group = event.object.group;
        it->second.ids.push_back(event.object.objectId);
      }
    }
  }

  bool hasStreamStartingAt(uint64_t group, uint64_t objectId) const {
    return anyStream([&](const Stream& s) {
      return s.group == group && !s.ids.empty() && s.ids.front() == objectId;
    });
  }

  bool hasStreamStartingAfter(uint64_t group, uint64_t objectId) const {
    return anyStream([&](const Stream& s) {
      return s.group == group && !s.ids.empty() && s.ids.front() > objectId;
    });
  }

  // One stream carried exactly these object ids.
  bool hasStream(const std::vector<uint64_t>& ids) const {
    return anyStream([&](const Stream& s) { return s.ids == ids; });
  }

  bool hasStream(uint64_t group, const std::vector<uint64_t>& ids) const {
    return anyStream([&](const Stream& s) { return s.group == group && s.ids == ids; });
  }

  bool received(uint64_t group, uint64_t objectId) const {
    return anyStream([&](const Stream& s) {
      return s.group == group && std::find(s.ids.begin(), s.ids.end(), objectId) != s.ids.end();
    });
  }

  bool undecodable() const {
    std::lock_guard<std::mutex> lock(mu_);
    return undecodable_;
  }

private:
  struct Stream {
    FabricStreamReader reader{moxygen::kVersionDraft18};
    uint64_t group{0};
    std::vector<uint64_t> ids;
  };

  bool anyStream(const std::function<bool(const Stream&)>& match) const {
    std::lock_guard<std::mutex> lock(mu_);
    return std::any_of(streams_.begin(), streams_.end(), [&](const auto& entry) {
      return match(entry.second);
    });
  }

  mutable std::mutex mu_;
  std::map<uint64_t, Stream> streams_;
  bool undecodable_{false};
};

// Records the answers to a request this node sent.
class RecordingRequest : public FabricRequest {
public:
  void onTrackStatusOk(const moq::fabric::TrackStatusOk& ok) override {
    std::lock_guard<std::mutex> lock(mu);
    status = ok;
  }
  void onFetchOk(const moq::fabric::FetchOk&) override {
    std::lock_guard<std::mutex> lock(mu);
    fetchOk = true;
  }
  void onFetchData(std::shared_ptr<const std::vector<uint8_t>> data) override {
    std::lock_guard<std::mutex> lock(mu);
    bytes.insert(bytes.end(), data->begin(), data->end());
  }
  void onFetchEnd(bool reset) override {
    std::lock_guard<std::mutex> lock(mu);
    endReset = reset;
  }
  void onError(const moq::fabric::RequestError& error) override {
    std::lock_guard<std::mutex> lock(mu);
    reason = error.reason;
  }
  std::optional<std::string> ended() const {
    std::lock_guard<std::mutex> lock(mu);
    return reason;
  }

  mutable std::mutex mu;
  std::optional<moq::fabric::TrackStatusOk> status;
  bool fetchOk{false};
  std::vector<uint8_t> bytes;
  std::optional<bool> endReset;

private:
  std::optional<std::string> reason;
};

// A peer that answers TRACK_STATUS and FETCH for every track, as a publishing relay does.
class AnsweringPeer : public StreamRecorder {
public:
  void OnPeerTrackStatus(const moq::fabric::PeerRequest& request, const moq::fabric::TrackName&)
      override {
    moq::fabric::TrackStatusOk ok;
    ok.largest = moq::fabric::Location{5, 3};
    ok.properties.push_back(moq::fabric::TrackProperty{.type = 0x10, .value = 7});
    manager->AnswerTrackStatus(request, ok);
  }

  // The stream comes before FETCH_OK, which moq-fabric allows.
  void OnPeerFetch(
      const moq::fabric::PeerRequest& request,
      const moq::fabric::TrackName&,
      const moq::fabric::FetchParams& params
  ) override {
    manager->SendFetchData(request, std::make_shared<const std::vector<uint8_t>>(fetchBytes));
    manager->EndFetch(request);
    moq::fabric::FetchOk ok;
    ok.end = params.end;
    manager->AcceptFetch(request, ok);
  }

  moq::fabric::PeerManager* manager{nullptr};
  std::vector<uint8_t> fetchBytes;
};

class FabricSessionTest : public ::testing::Test {
protected:
  void SetUp() override {
    std::string tmpl = (fs::path(::testing::TempDir()) / "fabric-XXXXXX").string();
    ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
    dir_ = tmpl;
  }

  void TearDown() override { fs::remove_all(dir_); }

  // moq-fabric saves subscribe sequences next to the certificate, so each node
  // has its own copy.
  config::FabricConfig makeConfig(const std::string& nodeId, uint16_t port) const {
    const auto dir = dir_ / nodeId;
    fs::create_directory(dir);
    fs::copy_file(fs::path(TEST_CERT_DIR) / "test_cert.pem", dir / "cert.pem");
    fs::copy_file(fs::path(TEST_CERT_DIR) / "test_key.pem", dir / "key.pem");
    config::FabricConfig config;
    config.nodeId = nodeId;
    config.listenPort = port;
    config.tls.certFile = (dir / "cert.pem").string();
    config.tls.keyFile = (dir / "key.pem").string();
    // Shutdown waits for half an interval.
    config.checkIntervalMs = config::kFabricMinCheckIntervalMs;
    return config;
  }

  // Connects a subscriber node to a publishing core, announces ftn_ from the core, and
  // subscribes the subscriber to it.
  void start() {
    const uint16_t port = ephemeralUdpPort();
    subscriber_ =
        std::make_unique<moq::fabric::PeerManager>(libraryConfig(makeConfig("subscriber", port)));
    subscriber_->SetDelegate(&recorder_);
    auto config = makeConfig("publisher", ephemeralUdpPort());
    config.peers = {{"127.0.0.1", port, std::nullopt}};
    core_ = std::make_shared<FabricCore>(config);
    core_->setWorker(std::make_shared<moxygen::MoQFollyExecutorImpl>(worker_.getEventBase()));
    core_->arm();
    ASSERT_TRUE(waitFor([&] { return connected(*core_) && connected(*subscriber_); }));

    onWorker([&] { core_->announceTrack({}, ftn_); });
    moq::fabric::TrackName name;
    name.name_space = {{'n', 's'}};
    name.name = {'t', 'r', 'a', 'c', 'k'};
    moq::fabric::SubscribeParams params;
    params.priority = moxygen::kDefaultPriority;
    params.forward = 1;
    subscriber_->Subscribe(name, params);
  }

  void stop() {
    core_->disarm();
    onWorker([] {});
    subscriber_->SetDelegate(nullptr);
    // The listener closes first: moq-fabric 0.1.3 leaks an accepted session that
    // its peer closes.
    subscriber_.reset();
  }

  // The core runs on its worker, as it does on a relay's I/O thread.
  void onWorker(folly::Function<void()> fn) {
    worker_.getEventBase()->runInEventBaseThreadAndWait(std::move(fn));
  }

  // On the worker.
  void
  send(const moxygen::FullTrackName& track, uint64_t group, uint64_t id, size_t bytes, bool last) {
    FabricObject object;
    object.group = group;
    object.objectId = id;
    object.priority = moxygen::kDefaultPriority;
    object.lastInGroup = last;
    object.payload.assign(bytes, 1);
    core_->sendObject({}, track, std::move(object));
  }

  // Sends a TRACK_STATUS that the peer leaves unanswered, once the peer's announcement arrived.
  std::shared_ptr<RecordingRequest> sendUnansweredStatus() {
    moq::fabric::TrackName name;
    name.name_space = {{'p'}};
    name.name = {'t'};
    subscriber_->Announce(name, moq::fabric::Announcement::kTrack, moq::fabric::Encoding::kMoqt18);
    const moxygen::FullTrackName peerTrack{moxygen::TrackNamespace{{"p"}}, "t"};
    // A request sent before the announcement arrives fails at once.
    std::shared_ptr<RecordingRequest> request;
    EXPECT_TRUE(waitFor([&] {
      request = std::make_shared<RecordingRequest>();
      bool sent = false;
      onWorker([&] { sent = core_->requestTrackStatus({}, peerTrack, request); });
      std::this_thread::sleep_for(200ms);
      return sent && !request->ended();
    }));
    return request;
  }

  // Objects sent before the subscribe arrives are not delivered, so this sends
  // three-object groups until one gets through. Returns the next unused group.
  uint64_t sendUntilDelivered() {
    uint64_t group = 0;
    EXPECT_TRUE(waitFor([&] {
      onWorker([&] {
        for (uint64_t id = 0; id < 3; ++id) {
          send(ftn_, group, id, 3, id == 2);
        }
      });
      ++group;
      return recorder_.undecodable() || recorder_.hasStream({0, 1, 2});
    }));
    return group;
  }

  fs::path dir_;
  const moxygen::FullTrackName ftn_{moxygen::TrackNamespace{{"ns"}}, "track"};
  StreamRecorder recorder_;
  AnsweringPeer answering_;
  std::unique_ptr<moq::fabric::PeerManager> subscriber_;
  // Declared before the core so it outlives the core's queued tasks.
  folly::ScopedEventBaseThread worker_{"fabric-worker"};
  std::shared_ptr<FabricCore> core_;
};

// The core sees the session come up, so a subgroup's objects share one stream and header.
TEST_F(FabricSessionTest, SubgroupKeepsOneHeader) {
  ASSERT_NO_FATAL_FAILURE(start());
  sendUntilDelivered();
  EXPECT_FALSE(recorder_.undecodable());
  stop();
}

// moq-fabric reports neither an answer nor a timeout after the delegate is cleared, so the core
// fails a request that is still waiting when it disarms.
TEST_F(FabricSessionTest, DisarmFailsPendingRequest) {
  ASSERT_NO_FATAL_FAILURE(start());
  auto request = sendUnansweredStatus();
  stop();
  EXPECT_TRUE(waitFor([&] { return request->ended().has_value(); }));
  EXPECT_EQ(request->ended(), "moq-fabric stopped");
}

// A shutdown that comes before any disarm also fails a request that is still waiting.
TEST_F(FabricSessionTest, ShutdownFailsPendingRequest) {
  ASSERT_NO_FATAL_FAILURE(start());
  auto request = sendUnansweredStatus();
  core_->shutdown();
  EXPECT_EQ(request->ended(), "moq-fabric stopped");
  stop();
}

// A node asks the peer that announced a track. The answers come back through moq-fabric: the
// status with its properties, and a fetch stream that arrives before FETCH_OK.
TEST_F(FabricSessionTest, PeerAnswersTrackStatusAndFetch) {
  ASSERT_NO_FATAL_FAILURE(start());
  FabricFetchWriter writer(1, moxygen::GroupOrder::OldestFirst, moxygen::kVersionDraft18);
  for (uint64_t id : {0, 1}) {
    FabricObject object;
    object.group = 2;
    object.objectId = id;
    object.payload = {'x'};
    auto bytes = writer.write(object);
    ASSERT_TRUE(bytes);
    answering_.fetchBytes.insert(answering_.fetchBytes.end(), bytes->begin(), bytes->end());
  }
  answering_.manager = subscriber_.get();
  subscriber_->SetDelegate(&answering_);
  moq::fabric::TrackName name;
  name.name_space = {{'p'}};
  name.name = {'t'};
  subscriber_->Announce(name, moq::fabric::Announcement::kTrack, moq::fabric::Encoding::kMoqt18);
  const moxygen::FullTrackName peerTrack{moxygen::TrackNamespace{{"p"}}, "t"};

  // A request sent before the announcement arrives fails, so a failed one is sent again.
  auto status = std::make_shared<RecordingRequest>();
  onWorker([&] { core_->requestTrackStatus({}, peerTrack, status); });
  ASSERT_TRUE(waitFor([&] {
    if (status->ended()) {
      status = std::make_shared<RecordingRequest>();
      onWorker([&] { core_->requestTrackStatus({}, peerTrack, status); });
    }
    std::lock_guard<std::mutex> lock(status->mu);
    return status->status.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(status->mu);
    ASSERT_TRUE(status->status->largest);
    EXPECT_EQ(status->status->largest->group, 5u);
    EXPECT_EQ(status->status->largest->object, 3u);
    ASSERT_EQ(status->status->properties.size(), 1u);
    EXPECT_EQ(status->status->properties[0].value, 7u);
  }

  moq::fabric::FetchParams params;
  params.end = moq::fabric::Location{3, 0};
  auto fetch = std::make_shared<RecordingRequest>();
  std::optional<uint64_t> version;
  onWorker([&] { version = core_->fetch({}, peerTrack, params, fetch); });
  EXPECT_EQ(version, moxygen::kVersionDraft18);
  EXPECT_TRUE(waitFor([&] {
    std::lock_guard<std::mutex> lock(fetch->mu);
    return fetch->fetchOk && fetch->endReset.has_value();
  }));
  {
    std::lock_guard<std::mutex> lock(fetch->mu);
    EXPECT_EQ(fetch->bytes, answering_.fetchBytes);
    EXPECT_EQ(fetch->endReset, false);
  }
  EXPECT_FALSE(fetch->ended());
  stop();
}

// A cancelled status wait returns at once. Its call stays queued, runs after the waiter is
// gone, and the next status still answers.
TEST_F(FabricSessionTest, CancelledStatusWaitLeavesTheCoreUsable) {
  ASSERT_NO_FATAL_FAILURE(start());
  folly::Baton<> release;
  ASSERT_TRUE(core_->postForTesting([&] { release.wait(); }));
  {
    // The status call queues behind the barrier, so only the cancel can end this wait.
    SCOPE_EXIT {
      release.post();
    };
    folly::CancellationSource cancel;
    cancel.requestCancellation();
    EXPECT_FALSE(folly::coro::blockingWait(
        folly::coro::co_withCancellation(cancel.getToken(), core_->status())
    ));
  }
  auto status = folly::coro::blockingWait(core_->status());
  ASSERT_TRUE(status);
  EXPECT_FALSE(status->nodeId.empty());
  stop();
}

// A track that a peer announced before this node started reaches the relay. The node does
// not dial until arm(), so the announcement does not arrive before the delegate is set.
TEST_F(FabricSessionTest, PeerTrackAnnouncedBeforeStartReachesRelay) {
  const uint16_t port = ephemeralUdpPort();
  subscriber_ =
      std::make_unique<moq::fabric::PeerManager>(libraryConfig(makeConfig("subscriber", port)));
  moq::fabric::TrackName name;
  name.name_space = {{'p', 'e', 'e', 'r'}};
  name.name = {'t'};
  subscriber_->Announce(name, moq::fabric::Announcement::kTrack, moq::fabric::Encoding::kMoqt18);

  auto relay = std::make_shared<MoqxRelay>();
  auto config = makeConfig("publisher", ephemeralUdpPort());
  config.peers = {{"127.0.0.1", port, std::nullopt}};
  core_ = std::make_shared<FabricCore>(config);
  core_->addRelay(relay, {});
  // As main() builds the services before the peering backends start.
  std::this_thread::sleep_for(500ms);
  core_->setWorker(std::make_shared<moxygen::MoQFollyExecutorImpl>(worker_.getEventBase()));
  core_->arm();

  const moxygen::FullTrackName ftn{moxygen::TrackNamespace{{"peer"}}, "t"};
  EXPECT_TRUE(waitFor([&] {
    bool published = false;
    onWorker([&] { published = relay->findPublishState(ftn).publisher.has_value(); });
    return published;
  }));
  stop();
}

config::ServiceConfig makeService(std::string authority, std::optional<uint64_t> scopeId) {
  using MatchEntry = config::ServiceConfig::MatchEntry;
  return config::ServiceConfig{
      .match = {MatchEntry{
          .authority = MatchEntry::ExactAuthority{std::move(authority)},
          .path = MatchEntry::PrefixPath{"/"},
      }},
      .listeners = {"main"},
      .cache = {100, 3},
      .scopeId = scopeId,
  };
}

// A node whose services do not set scope_id still dials its peers.
TEST_F(FabricSessionTest, NodeWithoutScopedServicePeers) {
  const uint16_t port = ephemeralUdpPort();
  subscriber_ =
      std::make_unique<moq::fabric::PeerManager>(libraryConfig(makeConfig("subscriber", port)));
  auto config = makeConfig("publisher", ephemeralUdpPort());
  config.peers = {{"127.0.0.1", port, std::nullopt}};
  core_ = std::make_shared<FabricCore>(config);
  auto ctx = std::make_unique<MoqxRelayContext>(
      folly::F14FastMap<std::string, config::ServiceConfig>{
          {"local", makeService("local.example.com", std::nullopt)}
      },
      "test-relay",
      /*useRelayThread=*/false,
      /*useLocalForwarders=*/false,
      std::nullopt,
      core_
  );
  ctx->initUpstreams(worker_.getEventBase());

  EXPECT_TRUE(waitFor([&] { return connected(*core_) && connected(*subscriber_); }));
  ctx->stop();
  ctx.reset();
  stop();
}

// The context arms the core before it adds the scoped services, and a peer track still
// reaches them.
TEST_F(FabricSessionTest, ScopedServiceAddedAfterArmGetsPeerTrack) {
  const uint16_t port = ephemeralUdpPort();
  subscriber_ =
      std::make_unique<moq::fabric::PeerManager>(libraryConfig(makeConfig("subscriber", port)));
  moq::fabric::TrackName name;
  name.name_space = {{'p', 'e', 'e', 'r'}};
  name.name = {'t'};
  subscriber_->Announce(name, moq::fabric::Announcement::kTrack, moq::fabric::Encoding::kMoqt18);

  auto config = makeConfig("publisher", ephemeralUdpPort());
  config.peers = {{"127.0.0.1", port, std::nullopt}};
  core_ = std::make_shared<FabricCore>(config);
  auto ctx = std::make_unique<MoqxRelayContext>(
      folly::F14FastMap<std::string, config::ServiceConfig>{
          {"live", makeService("live.example.com", 0)},
          {"local", makeService("local.example.com", std::nullopt)},
      },
      "test-relay",
      /*useRelayThread=*/false,
      /*useLocalForwarders=*/false,
      std::nullopt,
      core_
  );
  auto* live = ctx->listenerMatcher("main").match("live.example.com", "/");
  ASSERT_NE(live, nullptr);
  ctx->initUpstreams(worker_.getEventBase());

  const moxygen::FullTrackName ftn{moxygen::TrackNamespace{{"peer"}}, "t"};
  EXPECT_TRUE(waitFor([&] {
    bool published = false;
    onWorker([&] { published = live->relay->findPublishState(ftn).publisher.has_value(); });
    return published;
  }));
  ctx->stop();
  ctx.reset();
  stop();
}

// A subgroup whose object overflowed the call queue resumes on a new stream.
TEST_F(FabricSessionTest, SubgroupResumesAfterQueueDrop) {
  ASSERT_NO_FATAL_FAILURE(start());
  const uint64_t group = sendUntilDelivered();

  // A subscribe saves moq-fabric's sequence file through this temporary file. As a FIFO
  // it holds the call thread until a reader opens it. Seven 1 MiB objects on a track that
  // has no subscriber fill most of the 8 MiB queue, so object 1 overflows it.
  const auto fifo = dir_ / "publisher" / "subscribe-seq-publisher.tmp";
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  const moxygen::FullTrackName filler{moxygen::TrackNamespace{{"filler"}}, "track"};
  onWorker([&] {
    core_->announceTrack({}, filler);
    core_->subscribeTrack({}, moxygen::FullTrackName{moxygen::TrackNamespace{{"other"}}, "track"});
    send(ftn_, group, 0, 3, false);
    for (uint64_t id = 0; id < 7; ++id) {
      send(filler, 0, id, 1u << 20, id == 6);
    }
    send(ftn_, group, 1, 1u << 20, false);
    send(ftn_, group, 2, 3, true);
  });
  // Opening read-write does not block, and the descriptor stays a reader until the test
  // ends, so every writer of the sequence file gets through, including the check thread.
  const int reader = ::open(fifo.c_str(), O_RDWR);
  ASSERT_GE(reader, 0);
  SCOPE_EXIT {
    ::close(reader);
  };
  EXPECT_TRUE(waitFor([&] { return recorder_.hasStreamStartingAt(group, 2); }));
  EXPECT_FALSE(recorder_.received(group, 1));
  EXPECT_FALSE(recorder_.undecodable());
  stop();
}

// A datagram that overflows the call queue leaves an open subgroup 0 stream of the same group
// in place, so the subgroup continues on that stream.
TEST_F(FabricSessionTest, DroppedDatagramKeepsOpenSubgroup) {
  ASSERT_NO_FATAL_FAILURE(start());
  const uint64_t group = sendUntilDelivered();

  // As in SubgroupResumesAfterQueueDrop: the FIFO holds the call thread, and the filler
  // objects fill most of the queue, so the datagram overflows it.
  const auto fifo = dir_ / "publisher" / "subscribe-seq-publisher.tmp";
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  const moxygen::FullTrackName filler{moxygen::TrackNamespace{{"filler"}}, "track"};
  onWorker([&] {
    core_->announceTrack({}, filler);
    core_->subscribeTrack({}, moxygen::FullTrackName{moxygen::TrackNamespace{{"other"}}, "track"});
    send(ftn_, group, 0, 3, false);
    for (uint64_t id = 0; id < 7; ++id) {
      send(filler, 0, id, 1u << 20, id == 6);
    }
    FabricObject datagram;
    datagram.datagram = true;
    datagram.group = group;
    datagram.objectId = 9;
    datagram.priority = moxygen::kDefaultPriority;
    datagram.payload.assign(1u << 20, 1);
    core_->sendObject({}, ftn_, std::move(datagram));
  });
  const int reader = ::open(fifo.c_str(), O_RDWR);
  ASSERT_GE(reader, 0);
  SCOPE_EXIT {
    ::close(reader);
  };
  onWorker([&] {
    send(ftn_, group, 1, 3, false);
    send(ftn_, group, 2, 3, true);
  });
  EXPECT_TRUE(waitFor([&] { return recorder_.hasStream(group, {0, 1, 2}); }));
  EXPECT_FALSE(recorder_.undecodable());
  stop();
}

// A peer that subscribes again after the last one left gets a new stream mid-subgroup.
TEST_F(FabricSessionTest, ResubscribeMidSubgroupStartsNewStream) {
  ASSERT_NO_FATAL_FAILURE(start());
  const uint64_t group = sendUntilDelivered();
  onWorker([&] { send(ftn_, group, 0, 3, false); });
  ASSERT_TRUE(waitFor([&] { return recorder_.received(group, 0); }));

  moq::fabric::TrackName name;
  name.name_space = {{'n', 's'}};
  name.name = {'t', 'r', 'a', 'c', 'k'};
  subscriber_->Unsubscribe(name.scope_id, moq::fabric::PeerManager::HashTrack(name));
  moq::fabric::SubscribeParams params;
  params.priority = moxygen::kDefaultPriority;
  params.forward = 1;
  subscriber_->Subscribe(name, params);

  uint64_t id = 1;
  EXPECT_TRUE(waitFor([&] {
    onWorker([&] { send(ftn_, group, id++, 3, false); });
    return recorder_.hasStreamStartingAfter(group, 0);
  }));
  EXPECT_FALSE(recorder_.undecodable());
  stop();
}

// After resetSubgroups, the next object of a subgroup that was open starts a new stream.
TEST_F(FabricSessionTest, ResetSubgroupsStartsNewStreams) {
  ASSERT_NO_FATAL_FAILURE(start());
  const uint64_t group = sendUntilDelivered();
  onWorker([&] {
    send(ftn_, group, 0, 3, false);
    core_->resetSubgroups({}, ftn_);
    send(ftn_, group, 1, 3, true);
  });
  EXPECT_TRUE(waitFor([&] { return recorder_.hasStreamStartingAt(group, 1); }));
  EXPECT_FALSE(recorder_.undecodable());
  stop();
}

} // namespace
} // namespace openmoq::moqx
