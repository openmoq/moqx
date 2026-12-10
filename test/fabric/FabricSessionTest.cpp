/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricBackend.h"
#include "fabric/FabricObject.h"

#include <folly/io/async/ScopedEventBaseThread.h>
#include <gtest/gtest.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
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
  auto status = core.status();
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
      readers_[*streamId] = std::make_unique<FabricStreamReader>(moxygen::kVersionDraft18);
    }
    auto it = readers_.find(*streamId);
    if (it == readers_.end() || !it->second->ingest(bytes.data(), bytes.size(), false)) {
      undecodable_ = true;
      return;
    }
    for (const auto& event : it->second->take()) {
      if (event.kind == FabricStreamReader::Event::Kind::Object) {
        objects_[event.object.group].push_back(event.object.objectId);
        if (isNewStream) {
          streamStarts_.emplace_back(event.object.group, event.object.objectId);
          isNewStream = false;
        }
      }
    }
  }

  bool hasStreamStartingAt(uint64_t group, uint64_t objectId) const {
    std::lock_guard<std::mutex> lock(mu_);
    return std::find(streamStarts_.begin(), streamStarts_.end(), std::make_pair(group, objectId)) !=
           streamStarts_.end();
  }

  bool undecodable() const {
    std::lock_guard<std::mutex> lock(mu_);
    return undecodable_;
  }

  bool hasGroup(const std::vector<uint64_t>& ids) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [group, got] : objects_) {
      if (got == ids) {
        return true;
      }
    }
    return false;
  }

private:
  mutable std::mutex mu_;
  std::map<uint64_t, std::unique_ptr<FabricStreamReader>> readers_;
  std::map<uint64_t, std::vector<uint64_t>> objects_;
  std::vector<std::pair<uint64_t, uint64_t>> streamStarts_;
  bool undecodable_{false};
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

  fs::path dir_;
};

TEST_F(FabricSessionTest, SessionUpBeforeArmKeepsOneHeaderPerSubgroup) {
  const uint16_t port = ephemeralUdpPort();
  StreamRecorder recorder;
  auto subscriber =
      std::make_unique<moq::fabric::PeerManager>(libraryConfig(makeConfig("subscriber", port)));
  subscriber->SetDelegate(&recorder);

  // The core runs on its worker, as it does on a relay's I/O thread. Declared
  // first so it outlives the core's queued tasks.
  folly::ScopedEventBaseThread workerThread("fabric-worker");
  auto onWorker = [&](folly::Function<void()> fn) {
    workerThread.getEventBase()->runInEventBaseThreadAndWait(std::move(fn));
  };
  auto config = makeConfig("publisher", ephemeralUdpPort());
  config.peers = {{"127.0.0.1", port, std::nullopt}};
  auto core = std::make_shared<FabricCore>(config);
  ASSERT_TRUE(waitFor([&] { return connected(*core) && connected(*subscriber); }));

  core->setWorker(std::make_shared<moxygen::MoQFollyExecutorImpl>(workerThread.getEventBase()));
  core->arm();

  const moxygen::FullTrackName ftn{moxygen::TrackNamespace{{"ns"}}, "track"};
  onWorker([&] { core->announceTrack(ftn); });
  moq::fabric::TrackName name;
  name.name_space = {{'n', 's'}};
  name.name = {'t', 'r', 'a', 'c', 'k'};
  moq::fabric::SubscribeParams params;
  params.priority = moxygen::kDefaultPriority;
  params.forward = 1;
  subscriber->Subscribe(name, params);

  // Objects sent before the subscribe arrives are not delivered, so keep
  // sending groups until one gets through.
  uint64_t group = 0;
  EXPECT_TRUE(waitFor([&] {
    onWorker([&] {
      for (uint64_t id = 0; id < 3; ++id) {
        FabricObject object;
        object.group = group;
        object.objectId = id;
        object.priority = moxygen::kDefaultPriority;
        object.lastInGroup = id == 2;
        object.payload = {1, 2, 3};
        core->sendObject(ftn, std::move(object));
      }
    });
    ++group;
    return recorder.undecodable() || recorder.hasGroup({0, 1, 2});
  }));
  EXPECT_FALSE(recorder.undecodable());

  core->disarm();
  onWorker([] {});
  subscriber->SetDelegate(nullptr);
  // The listener closes first: moq-fabric 0.1.3 leaks an accepted session that
  // its peer closes.
  subscriber.reset();
}

// A subgroup whose object overflowed the call queue resumes on a new stream.
TEST_F(FabricSessionTest, SubgroupResumesAfterQueueDrop) {
  const uint16_t port = ephemeralUdpPort();
  StreamRecorder recorder;
  auto subscriber =
      std::make_unique<moq::fabric::PeerManager>(libraryConfig(makeConfig("subscriber", port)));
  subscriber->SetDelegate(&recorder);
  folly::ScopedEventBaseThread workerThread("fabric-worker");
  auto onWorker = [&](folly::Function<void()> fn) {
    workerThread.getEventBase()->runInEventBaseThreadAndWait(std::move(fn));
  };
  auto config = makeConfig("publisher", ephemeralUdpPort());
  config.peers = {{"127.0.0.1", port, std::nullopt}};
  auto core = std::make_shared<FabricCore>(config);
  ASSERT_TRUE(waitFor([&] { return connected(*core) && connected(*subscriber); }));
  core->setWorker(std::make_shared<moxygen::MoQFollyExecutorImpl>(workerThread.getEventBase()));
  core->arm();

  const moxygen::FullTrackName ftn{moxygen::TrackNamespace{{"ns"}}, "track"};
  onWorker([&] { core->announceTrack(ftn); });
  moq::fabric::TrackName name;
  name.name_space = {{'n', 's'}};
  name.name = {'t', 'r', 'a', 'c', 'k'};
  moq::fabric::SubscribeParams params;
  params.priority = moxygen::kDefaultPriority;
  params.forward = 1;
  subscriber->Subscribe(name, params);

  auto sendOn =
      [&](const moxygen::FullTrackName& track, uint64_t group, uint64_t id, size_t bytes, bool last
      ) {
        FabricObject object;
        object.group = group;
        object.objectId = id;
        object.priority = moxygen::kDefaultPriority;
        object.lastInGroup = last;
        object.payload.assign(bytes, 1);
        core->sendObject(track, std::move(object));
      };
  auto send = [&](uint64_t group, uint64_t id, size_t bytes, bool last) {
    sendOn(ftn, group, id, bytes, last);
  };
  uint64_t group = 0;
  ASSERT_TRUE(waitFor([&] {
    onWorker([&] {
      for (uint64_t id = 0; id < 3; ++id) {
        send(group, id, 3, id == 2);
      }
    });
    ++group;
    return recorder.hasGroup({0, 1, 2});
  }));

  // A subscribe saves moq-fabric's sequence file through this temporary file. As a FIFO
  // it holds the call thread until it is read. Seven 1 MiB objects on a track that has
  // no subscriber fill most of the 8 MiB queue, so object 1 overflows it.
  const auto fifo = dir_ / "publisher" / "subscribe-seq-publisher.tmp";
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  const moxygen::FullTrackName filler{moxygen::TrackNamespace{{"filler"}}, "track"};
  onWorker([&] {
    core->announceTrack(filler);
    core->subscribeTrack(moxygen::FullTrackName{moxygen::TrackNamespace{{"other"}}, "track"});
    send(group, 0, 3, false);
    for (uint64_t id = 0; id < 7; ++id) {
      sendOn(filler, 0, id, 1u << 20, id == 6);
    }
    send(group, 1, 1u << 20, false);
    send(group, 2, 3, true);
  });
  std::ifstream(fifo).ignore(std::numeric_limits<std::streamsize>::max());
  EXPECT_TRUE(waitFor([&] { return recorder.hasStreamStartingAt(group, 2); }));
  EXPECT_FALSE(recorder.undecodable());

  core->disarm();
  onWorker([] {});
  subscriber->SetDelegate(nullptr);
  subscriber.reset();
}

} // namespace
} // namespace openmoq::moqx
