/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <moq/fabric/peer_manager.h>

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>

namespace openmoq::moqx {
namespace {

namespace fs = std::filesystem;
using moq::fabric::Config;
using moq::fabric::PeerLinkStatus;
using moq::fabric::PeerManager;
using moq::fabric::PeerOrigin;
using moq::fabric::PeerSnapshot;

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

// moq-fabric saves subscribe sequences next to the certificate, so each test
// gets its own copy of the test cert in a scratch directory.
class FabricPeerManagerTest : public ::testing::Test {
protected:
  void SetUp() override {
    std::string tmpl = (fs::path(::testing::TempDir()) / "fabric-XXXXXX").string();
    ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
    dir_ = tmpl;
    fs::copy_file(fs::path(TEST_CERT_DIR) / "test_cert.pem", dir_ / "cert.pem");
    fs::copy_file(fs::path(TEST_CERT_DIR) / "test_key.pem", dir_ / "key.pem");
  }

  void TearDown() override { fs::remove_all(dir_); }

  Config makeConfig(const std::string& nodeId, uint16_t port) const {
    Config config;
    config.node_id = nodeId;
    config.listen_port = port;
    config.tls_cert_filename = (dir_ / "cert.pem").string();
    config.tls_key_filename = (dir_ / "key.pem").string();
    return config;
  }

  fs::path dir_;
};

std::optional<PeerSnapshot> waitForIdentifiedPeer(PeerManager& node, uint64_t remoteNodeId) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    for (const auto& peer : node.Peers()) {
      if (peer.identified && peer.node_id == remoteNodeId &&
          peer.status == PeerLinkStatus::kConnected) {
        return peer;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return std::nullopt;
}

TEST_F(FabricPeerManagerTest, DialedPeerCompletesHandshakeOverLoopback) {
  const uint16_t listenPort = ephemeralUdpPort();
  auto dialerConfig = makeConfig("fabric-dialer", ephemeralUdpPort());
  dialerConfig.peers = {{"127.0.0.1", listenPort}};

  // moq-fabric v0.1.3 leaks an accepted session whose peer closes first:
  // PeerSession::Handlers() holds the session by shared_ptr, and
  // Engine::PeerConnectionClosed drops it without clearing them. Declaring the
  // dialer first destroys the listener first, which closes that session from
  // the listener's side.
  PeerManager dialer(dialerConfig);
  PeerManager listener(makeConfig("fabric-listener", listenPort));

  ASSERT_NE(listener.LocalNodeId(), dialer.LocalNodeId());

  auto accepted = waitForIdentifiedPeer(listener, dialer.LocalNodeId());
  ASSERT_TRUE(accepted.has_value());
  EXPECT_EQ(accepted->origin, PeerOrigin::kAccepted);
  EXPECT_EQ(accepted->contact, "fabric-dialer");

  auto dialed = waitForIdentifiedPeer(dialer, listener.LocalNodeId());
  ASSERT_TRUE(dialed.has_value());
  EXPECT_EQ(dialed->origin, PeerOrigin::kDialed);
  EXPECT_EQ(dialed->port, listenPort);
  EXPECT_EQ(dialed->contact, "fabric-listener");
}

} // namespace
} // namespace openmoq::moqx
