/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelay.h"
#include "MoqxRelayContext.h"
#include "fabric/FabricBackend.h"
#include "fabric/FabricObject.h"
#include "relay/Participant.h"
#include "relay/PlainRouteCodec.h"

#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/WithCancellation.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/synchronization/Baton.h>
#include <gtest/gtest.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/test/Mocks.h>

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

class FabricSessionTest : public ::testing::Test {
protected:
  void SetUp() override {
    std::string tmpl = (fs::path(::testing::TempDir()) / "fabric-XXXXXX").string();
    ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
    dir_ = tmpl;
  }

  // The core's moq-fabric threads write sequence files under dir_ until it shuts down.
  void TearDown() override {
    if (core_) {
      core_->shutdown();
    }
    fs::remove_all(dir_);
  }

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
  std::unique_ptr<moq::fabric::PeerManager> subscriber_;
  // Declared before the core so it outlives the core's queued tasks.
  folly::ScopedEventBaseThread worker_{"fabric-worker"};
  std::shared_ptr<FabricCore> core_;
};

// A subgroup's objects share one stream and header.
TEST_F(FabricSessionTest, SubgroupKeepsOneHeader) {
  ASSERT_NO_FATAL_FAILURE(start());
  sendUntilDelivered();
  EXPECT_FALSE(recorder_.undecodable());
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

// Answers each FETCH with three objects in group 0.
class ThreeObjectPublisher : public moxygen::Publisher {
public:
  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    ++fetches;
    for (uint64_t id = 0; id < 3; ++id) {
      consumer->object(0, 0, id, folly::IOBuf::copyBuffer("object"));
    }
    consumer->endOfFetch();
    co_return std::make_shared<::testing::NiceMock<moxygen::MockFetchHandle>>(moxygen::FetchOk{
        fetch.requestID,
        moxygen::GroupOrder::OldestFirst,
        0,
        moxygen::AbsoluteLocation{0, 3},
        {}
    });
  }

  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus trackStatus) override {
    ++trackStatuses;
    moxygen::TrackStatusOk ok;
    ok.requestID = trackStatus.requestID;
    ok.largest = moxygen::AbsoluteLocation{0, 2};
    co_return ok;
  }

  std::atomic<int> fetches{0};
  std::atomic<int> trackStatuses{0};
};

// Counts the objects of a FETCH. Runs on the requesting node's worker.
class CountingFetchConsumer : public ::testing::NiceMock<moxygen::MockFetchConsumer> {
public:
  CountingFetchConsumer() {
    ON_CALL(
        *this,
        object(
            ::testing::_,
            ::testing::_,
            ::testing::_,
            ::testing::_,
            ::testing::_,
            ::testing::_,
            ::testing::_
        )
    )
        .WillByDefault(
            [this](
                uint64_t,
                uint64_t,
                uint64_t,
                moxygen::Payload,
                moxygen::Extensions,
                bool finFetch,
                bool
            ) -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
              ++objects;
              ended = ended || finFetch;
              return folly::unit;
            }
        );
    ON_CALL(*this, endOfFetch())
        .WillByDefault([this]() -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
          ended = true;
          return folly::unit;
        });
  }

  std::atomic<int> objects{0};
  std::atomic<bool> ended{false};
};

std::shared_ptr<ParticipantInfo> testParticipantInfo(folly::Executor* exec) {
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = makeSessionId();
  info->version = moxygen::kVersionDraft16;
  info->executor = exec;
  info->address = "test";
  info->routing = plainRouting({});
  return info;
}

// A FETCH that reaches one node's relay for a namespace published on another node travels
// to that node over channels. Its relay serves the FETCH as for any client session.
TEST_F(FabricSessionTest, FetchReachesTheOriginNodesRelay) {
  folly::ScopedEventBaseThread originWorker{"fabric-origin"};
  auto originExec = std::make_shared<moxygen::MoQFollyExecutorImpl>(originWorker.getEventBase());
  auto requesterExec = std::make_shared<moxygen::MoQFollyExecutorImpl>(worker_.getEventBase());
  auto originRelay = std::make_shared<MoqxRelay>();
  auto requesterRelay = std::make_shared<MoqxRelay>();

  const uint16_t originPort = ephemeralUdpPort();
  auto origin = std::make_shared<FabricCore>(makeConfig("origin", originPort));
  origin->addRelay(originRelay, {});
  origin->setWorker(originExec);
  origin->arm();
  auto config = makeConfig("requester", ephemeralUdpPort());
  config.peers = {{"127.0.0.1", originPort, std::nullopt}};
  core_ = std::make_shared<FabricCore>(config);
  core_->addRelay(requesterRelay, {});
  core_->setWorker(requesterExec);
  core_->arm();
  ASSERT_TRUE(waitFor([&] { return connected(*core_) && connected(*origin); }));

  const moxygen::TrackNamespace ns{{"origin"}};
  const moxygen::FullTrackName ftn{ns, "track"};
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  auto published =
      folly::coro::co_withExecutor(
          originExec.get(),
          folly::coro::co_invoke(
              [&](
              ) -> folly::coro::Task<std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle>> {
                ParticipantScope scope(
                    Participant(testParticipantInfo(originExec.get()), publisher, nullptr)
                );
                moxygen::PublishNamespace pub;
                pub.requestID = moxygen::RequestID(1);
                pub.trackNamespace = ns;
                auto result = co_await originRelay->publishNamespace(std::move(pub), nullptr);
                co_return result.hasValue() ? result.value() : nullptr;
              }
          )
      )
          .start()
          .get(10s);
  ASSERT_NE(published, nullptr);
  ASSERT_TRUE(waitFor([&] {
    bool routed = false;
    onWorker([&] { routed = requesterRelay->findNamespacePublisher(ns).has_value(); });
    return routed;
  }));

  auto consumer = std::make_shared<CountingFetchConsumer>();
  auto result =
      folly::coro::co_withExecutor(
          requesterExec.get(),
          folly::coro::co_invoke([&]() -> folly::coro::Task<moxygen::Publisher::FetchResult> {
            ParticipantScope scope(
                Participant(testParticipantInfo(requesterExec.get()), nullptr, nullptr)
            );
            moxygen::Fetch fetch(
                moxygen::RequestID(0),
                ftn,
                moxygen::AbsoluteLocation{0, 0},
                moxygen::AbsoluteLocation{1, 0}
            );
            co_return co_await requesterRelay->fetch(std::move(fetch), consumer);
          })
      )
          .start()
          .get(10s);
  ASSERT_TRUE(result.hasValue()) << result.error().reasonPhrase;
  EXPECT_TRUE(waitFor([&] { return consumer->ended.load(); }));
  EXPECT_EQ(consumer->objects.load(), 3);
  EXPECT_EQ(publisher->fetches.load(), 1);

  // TRACK_STATUS takes the same session to the origin node.
  auto status =
      folly::coro::co_withExecutor(
          requesterExec.get(),
          folly::coro::co_invoke([&]() -> folly::coro::Task<moxygen::Publisher::TrackStatusResult> {
            ParticipantScope scope(
                Participant(testParticipantInfo(requesterExec.get()), nullptr, nullptr)
            );
            moxygen::TrackStatus request;
            request.requestID = moxygen::RequestID(1);
            request.fullTrackName = ftn;
            co_return co_await requesterRelay->trackStatus(std::move(request));
          })
      )
          .start()
          .get(10s);
  ASSERT_TRUE(status.hasValue()) << status.error().reasonPhrase;
  ASSERT_TRUE(status->largest.has_value());
  EXPECT_EQ(*status->largest, (moxygen::AbsoluteLocation{0, 2}));
  EXPECT_EQ(publisher->trackStatuses.load(), 1);

  originWorker.getEventBase()->runInEventBaseThreadAndWait([&] {
    if (published) {
      published->publishNamespaceDone();
    }
  });
  core_->disarm();
  origin->disarm();
  onWorker([] {});
  originWorker.getEventBase()->runInEventBaseThreadAndWait([] {});
  core_->shutdown();
  origin->shutdown();
}

// A FETCH waiting for its origin nodes when the core disarms does not open a session after
// the disarm closed them.
TEST_F(FabricSessionTest, FetchAfterDisarmOpensNoSession) {
  const uint16_t port = ephemeralUdpPort();
  subscriber_ =
      std::make_unique<moq::fabric::PeerManager>(libraryConfig(makeConfig("subscriber", port)));
  moq::fabric::TrackName name;
  name.name_space = {{'p', 'e', 'e', 'r'}};
  name.name = {'t'};
  subscriber_->Announce(name, moq::fabric::Announcement::kTrack, moq::fabric::Encoding::kMoqt18);

  auto relay = std::make_shared<MoqxRelay>();
  auto exec = std::make_shared<moxygen::MoQFollyExecutorImpl>(worker_.getEventBase());
  auto config = makeConfig("publisher", ephemeralUdpPort());
  config.peers = {{"127.0.0.1", port, std::nullopt}};
  core_ = std::make_shared<FabricCore>(config);
  core_->addRelay(relay, {});
  core_->setWorker(exec);
  core_->arm();
  const moxygen::FullTrackName ftn{moxygen::TrackNamespace{{"peer"}}, "t"};
  ASSERT_TRUE(waitFor([&] {
    bool published = false;
    onWorker([&] { published = relay->findPublishState(ftn).publisher.has_value(); });
    return published;
  }));

  folly::Baton<> release;
  bool released = false;
  ASSERT_TRUE(core_->postForTesting([&] { release.wait(); }));
  SCOPE_EXIT {
    if (!released) {
      release.post();
    }
  };
  moxygen::Fetch fetch(
      moxygen::RequestID(0),
      ftn,
      moxygen::AbsoluteLocation{0, 0},
      moxygen::AbsoluteLocation{1, 0}
  );
  auto result = folly::coro::co_withExecutor(
                    exec.get(),
                    core_->fetch({}, std::move(fetch), std::make_shared<CountingFetchConsumer>())
  )
                    .start();
  // The FETCH waits for its origin nodes behind the held call.
  onWorker([] {});
  core_->disarm();
  onWorker([] {});
  released = true;
  release.post();

  auto fetched = std::move(result).get(10s);
  ASSERT_FALSE(fetched.hasValue());
  EXPECT_EQ(fetched.error().reasonPhrase, "moq-fabric stopped serving it");
  stop();
}

TEST_F(FabricSessionTest, BusyListenPortIsReported) {
  // Held on every IPv4 address, where moq-fabric listens.
  const int held = ::socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(held, 0);
  SCOPE_EXIT {
    ::close(held);
  };
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  socklen_t len = sizeof(addr);
  ASSERT_EQ(::bind(held, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(::getsockname(held, reinterpret_cast<sockaddr*>(&addr), &len), 0);
  const uint16_t port = ntohs(addr.sin_port);

  core_ = std::make_shared<FabricCore>(makeConfig("busy", port));
  core_->setWorker(std::make_shared<moxygen::MoQFollyExecutorImpl>(worker_.getEventBase()));
  try {
    core_->arm();
    FAIL() << "moq-fabric started on a busy UDP port";
  } catch (const std::runtime_error& ex) {
    const std::string what = ex.what();
    EXPECT_NE(what.find("failed to start moq-fabric"), std::string::npos) << what;
    EXPECT_NE(what.find("UDP port " + std::to_string(port)), std::string::npos) << what;
  }
}

} // namespace
} // namespace openmoq::moqx
