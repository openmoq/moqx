/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayServer.h"

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Sleep.h>
#include <folly/io/IOBuf.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/MoQClient.h>
#include <moxygen/MoQWebTransportClient.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/test/Mocks.h>
#include <moxygen/util/InsecureVerifierDangerousDoNotUseInProduction.h>
#include <moxygen/util/QuicConnector.h>
#include <quic/client/QuicClientTransport.h>
#include <quic/state/StateData.h>

#include <chrono>
#include <memory>
#include <string>

namespace openmoq::moqx::test {
namespace {

class MoqxRelayServerTest : public ::testing::Test {
protected:
  void SetUp() override { startServer(); }

  void startServer(uint64_t h3TxnTimeoutMs = 0) {
    stopServer();
    config::ListenerConfig listener;
    listener.name = "main";
    listener.address = folly::SocketAddress("::1", 0);
    listener.tlsMode = config::Insecure{};
    listener.moqtVersions = "18";
    listener.mvfst.h3TxnTimeoutMs = h3TxnTimeoutMs;
    context_ = std::make_shared<MoqxRelayContext>(
        folly::F14FastMap<std::string, config::ServiceConfig>{
            {"default",
             config::ServiceConfig{
                 .match = {{
                     .authority = config::ServiceConfig::MatchEntry::AnyAuthority{},
                     .path = config::ServiceConfig::MatchEntry::PrefixPath{"/"},
                 }},
                 .listeners = {"main"},
             }},
        },
        "test-relay"
    );
    server_ = std::make_unique<MoqxRelayServer>(listener, context_, &ioExecutor_);
    server_->start();
  }

  // Drain the relay work that stop() queues before destroying the context, as main() does.
  void stopServer() {
    if (!server_) {
      return;
    }
    server_->stop();
    context_->drainExecs(ioExecutor_.getAllEventBases());
    server_.reset();
    context_.reset();
  }

  void TearDown() override {
    moqClient_.reset();
    wtClient_.reset();
    if (client_) {
      client_->closeNow({});
      client_.reset();
    }
    stopServer();
    clientEvb_.loop();
  }

  void connect(const std::string& alpn, bool reliableResetSupport) {
    quic::TransportSettings settings;
    settings.advertisedReliableResetStreamSupport = reliableResetSupport;
    client_ = folly::coro::blockingWait(
        moxygen::QuicConnector::connectQuic(
            &clientEvb_,
            server_->getAddress(),
            std::chrono::seconds(5),
            std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
            {alpn},
            settings
        ),
        &clientEvb_
    );
  }

  void connectWebTransport(const std::string& path = "/moq") {
    wtClient_ = std::make_unique<moxygen::MoQWebTransportClient>(
        std::make_shared<moxygen::MoQFollyExecutorImpl>(&clientEvb_),
        proxygen::URL(
            folly::to<std::string>("https://localhost:", server_->getAddress().getPort(), path)
        ),
        std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>()
    );
    folly::coro::blockingWait(
        wtClient_->setupMoQSession(
            std::chrono::seconds(5),
            std::chrono::seconds(30),
            nullptr,
            nullptr,
            quic::TransportSettings(),
            moxygen::getMoqtProtocols("18", true)
        ),
        &clientEvb_
    );
  }

  void connectNativeMoQ() {
    moqClient_ = std::make_unique<moxygen::MoQClient>(
        std::make_shared<moxygen::MoQFollyExecutorImpl>(&clientEvb_),
        proxygen::URL(
            folly::to<std::string>("moqt://localhost:", server_->getAddress().getPort(), "/moq")
        ),
        std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>()
    );
    folly::coro::blockingWait(
        moqClient_->setupMoQSession(
            std::chrono::seconds(5),
            std::chrono::seconds(5),
            nullptr,
            nullptr,
            quic::TransportSettings(),
            moxygen::getMoqtProtocols("18", true)
        ),
        &clientEvb_
    );
  }

  void expectIdleSessionRequestsRefused(const std::shared_ptr<moxygen::MoQSession>& session) {
    using namespace moxygen;
    ASSERT_NE(session, nullptr);
    ASSERT_FALSE(session->isClosed());
    auto status = context_->beginDrain("default");
    ASSERT_TRUE(status.hasValue());
    EXPECT_EQ(status->admission.admittedSessions, 1);
    FullTrackName track{TrackNamespace{{"live"}}, "video"};
    auto sub = folly::coro::blockingWait(
        session->subscribe(
            SubscribeRequest::make(
                track,
                kDefaultPriority,
                GroupOrder::OldestFirst,
                true,
                LocationType::LargestObject
            ),
            std::make_shared<testing::NiceMock<MockTrackConsumer>>()
        ),
        &clientEvb_
    );
    ASSERT_TRUE(sub.hasError());
    EXPECT_EQ(sub.error().errorCode, RequestErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(sub.error().reasonPhrase, "Service is draining");

    Fetch fetch(RequestID(0), track, AbsoluteLocation{0, 0}, AbsoluteLocation{1, 0});
    auto fetched = folly::coro::blockingWait(
        session->fetch(std::move(fetch), std::make_shared<testing::NiceMock<MockFetchConsumer>>()),
        &clientEvb_
    );
    ASSERT_TRUE(fetched.hasError());
    EXPECT_EQ(fetched.error().errorCode, RequestErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(fetched.error().reasonPhrase, "Service is draining");

    PublishRequest pub;
    pub.fullTrackName = track;
    auto published = session->publish(
        std::move(pub),
        std::make_shared<testing::NiceMock<MockSubscriptionHandle>>(SubscribeOk{})
    );
    ASSERT_TRUE(published.hasValue());
    auto reply = folly::coro::blockingWait(std::move(published->reply), &clientEvb_);
    ASSERT_TRUE(reply.hasError());
    EXPECT_EQ(reply.error().errorCode, RequestErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(reply.error().reasonPhrase, "Service is draining");
    EXPECT_FALSE(session->isClosed());
    EXPECT_FALSE(session->isDraining());
    EXPECT_EQ(context_->drainStatus("default")->admission.admittedSessions, 1);

    session->close(SessionCloseErrorCode::NO_ERROR);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (context_->drainStatus("default")->admission.admittedSessions != 0 &&
           std::chrono::steady_clock::now() < deadline) {
      folly::coro::blockingWait(folly::coro::sleep(std::chrono::milliseconds(10)), &clientEvb_);
    }
    EXPECT_EQ(context_->drainStatus("default")->admission.admittedSessions, 0);
    EXPECT_TRUE(context_->drainStatus("default")->admission.draining);
  }

  folly::EventBase clientEvb_;
  folly::IOThreadPoolExecutor ioExecutor_{1};
  std::shared_ptr<MoqxRelayContext> context_;
  std::unique_ptr<MoqxRelayServer> server_;
  std::shared_ptr<quic::QuicClientTransport> client_;
  std::unique_ptr<moxygen::MoQWebTransportClient> wtClient_;
  std::unique_ptr<moxygen::MoQClient> moqClient_;
};

TEST_F(MoqxRelayServerTest, AdvertisesReliableResetSupportForWebTransport) {
  connect("h3", true);

  ASSERT_NE(client_, nullptr);
  ASSERT_NE(client_->getState(), nullptr);
  EXPECT_TRUE(client_->getState()->peerAdvertisedReliableStreamResetSupport);
}

TEST_F(MoqxRelayServerTest, AcceptsHttp3PeerWithoutReliableResetSupport) {
  connect("h3", false);

  ASSERT_NE(client_, nullptr);
  EXPECT_TRUE(client_->good());
}

TEST_F(MoqxRelayServerTest, ReliableResetKeepsConnectionOpen) {
  connect("h3", true);
  ASSERT_NE(client_, nullptr);
  ASSERT_TRUE(client_->getState()->peerAdvertisedReliableStreamResetSupport);

  auto stream = client_->createUnidirectionalStream();
  ASSERT_TRUE(stream.has_value());
  // Reserved HTTP/3 stream type 0x21, which the server must ignore.
  ASSERT_TRUE(client_->writeChain(*stream, folly::IOBuf::copyBuffer("\x21reliable"), false));
  ASSERT_TRUE(client_->updateReliableDeliveryCheckpoint(*stream));
  ASSERT_TRUE(client_->writeChain(*stream, folly::IOBuf::copyBuffer("unreliable"), false));
  ASSERT_TRUE(client_->resetStreamReliably(*stream, quic::ApplicationErrorCode(0x10c)));

  folly::coro::blockingWait(folly::coro::sleep(std::chrono::seconds(1)), &clientEvb_);

  EXPECT_TRUE(client_->good());
  EXPECT_FALSE(client_->getState()->localConnectionError.has_value());
  EXPECT_FALSE(client_->getState()->peerConnectionError.has_value());
}

TEST_F(MoqxRelayServerTest, WebTransportReachesServiceOnAnyPath) {
  connectWebTransport("/live/feed");
  auto session = wtClient_->moqSession_;
  ASSERT_NE(session, nullptr);
  EXPECT_FALSE(session->isClosed());
}

TEST_F(MoqxRelayServerTest, H3TxnTimeoutEndsIdleWebTransportSession) {
  startServer(/*h3TxnTimeoutMs=*/1000);
  connectWebTransport();
  auto session = wtClient_->moqSession_;
  ASSERT_NE(session, nullptr);
  ASSERT_FALSE(session->isClosed());

  // Deadline under the 30 s QUIC and client timeouts and the 60 s default.
  auto start = std::chrono::steady_clock::now();
  while (!session->isClosed() && std::chrono::steady_clock::now() < start + std::chrono::seconds(10)
  ) {
    folly::coro::blockingWait(folly::coro::sleep(std::chrono::milliseconds(50)), &clientEvb_);
  }
  EXPECT_TRUE(session->isClosed());
  EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
}

TEST_F(MoqxRelayServerTest, IdleNativeSessionCannotStartWorkAfterDrain) {
  connectNativeMoQ();
  expectIdleSessionRequestsRefused(moqClient_->moqSession_);
}

TEST_F(MoqxRelayServerTest, IdleWebTransportSessionCannotStartWorkAfterDrain) {
  connectWebTransport();
  expectIdleSessionRequestsRefused(wtClient_->moqSession_);
}

} // namespace
} // namespace openmoq::moqx::test
