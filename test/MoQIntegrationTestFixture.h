/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/io/async/EventBase.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/xlog.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Baton.h>
#include <moxygen/MoQClient.h>
#include <moxygen/MoQRelaySession.h>
#include <moxygen/MoQServer.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/util/InsecureVerifierDangerousDoNotUseInProduction.h>
#include <proxygen/httpserver/samples/hq/FizzContext.h>
#include <proxygen/lib/utils/URL.h>

#include <optional>
#include <thread>
#include <vector>

namespace openmoq::moqx::test {

/**
 * MoQIntegrationTestFixture - Reusable GTest fixture that runs a real MoQ
 * server in-process and provides helpers to create real MoQ clients.
 *
 * Subclasses override createServerPublishHandler() and optionally
 * createServerSubscribeHandler() to provide the server-side handlers.
 */
class MoQIntegrationTestFixture : public ::testing::Test {
protected:
  // Subclasses must override to provide server's Publisher handler
  virtual std::shared_ptr<moxygen::Publisher> createServerPublishHandler() = 0;

  // Subclasses optionally override to provide server's Subscriber handler
  virtual std::shared_ptr<moxygen::Subscriber> createServerSubscribeHandler() { return nullptr; }

  // Override to kill the client's session while it awaits SERVER_SETUP
  virtual bool refuseClientSetup() { return false; }

  // Override to add setup parameters; runs before the server accepts sessions.
  virtual void configureServer(moxygen::MoQServer& /*server*/) {}

  // The server's QUIC settings; nullopt keeps MoQServer's defaults.
  virtual std::optional<quic::TransportSettings> serverTransportSettings() const {
    return std::nullopt;
  }

  // Runs on the server thread for each CLIENT_SETUP it accepts.
  virtual void onServerClientSetup(const moxygen::Setup& /*clientSetup*/) {}

  // Running loops that exchange work with the server's sessions. TearDown() drains them.
  virtual std::vector<folly::EventBase*> evbsToDrain() { return {}; }

  // Empty paths make the server present proxygen's built-in insecure cert.
  virtual std::string serverCertFile() const { return ""; }
  virtual std::string serverKeyFile() const { return ""; }

  void SetUp() override {
    // Start the server thread. The server must be constructed and started
    // on the same thread (QuicServer requirement).
    folly::Baton<> serverReady;
    serverThread_ = std::thread([this, &serverReady]() {
      XLOG(DBG1) << "Server thread starting";

      // Create insecure fizz context
      // Include both experimental (Meta-specific) and standard ALPNs so
      // clients offering either variant can connect.
      auto alpns = moxygen::getDefaultMoqtProtocols(true);
      auto standard = moxygen::getMoqtProtocols("", /*useStandard=*/true);
      alpns.insert(alpns.end(), standard.begin(), standard.end());
      alpns.push_back("h3");
      auto fizzContext = quic::samples::createFizzServerContextWithInsecureDefault(
          alpns,
          fizz::server::ClientAuthMode::None,
          serverCertFile(),
          serverKeyFile()
      );

      // Create and start the server on this thread
      server_ = std::make_shared<TestServer>(*this, std::move(fizzContext));
      configureServer(*server_);
      server_->start(folly::SocketAddress("::1", 0), {sessionThread_.getEventBase()});

      // Get the assigned port
      auto addr = server_->getAddress();
      port_ = addr.getPort();
      XLOG(DBG1) << "Test server started on port " << port_;

      serverReady.post();

      // Run event loop (sessions run on sessionThread_)
      serverEvb_.loopForever();
      XLOG(DBG1) << "Server thread exiting";
    });

    serverReady.wait();
    XLOG(DBG1) << "Server ready on port " << port_;

    // Create client executor - the EVB will be driven by blockingWait
    // in the test thread (not a separate thread)
    clientExec_ = std::make_shared<moxygen::MoQFollyExecutorImpl>(&clientEvb_);
  }

  void TearDown() override {
    // Stop the server
    if (server_) {
      server_->stop();
    }

    // Drain the client EventBase so any pending close/cleanup work can run
    // before tearing down the server.
    clientEvb_.loop();

    drainSessionWork();

    // Stop event bases
    serverEvb_.terminateLoopSoon();

    if (serverThread_.joinable()) {
      serverThread_.join();
    }

    server_.reset();
  }

  // Create a URL pointing at the test server
  proxygen::URL serverUrl() const {
    return proxygen::URL(folly::to<std::string>("moqt://localhost:", port_, "/test"));
  }

  // Create a new MoQ client configured for the test server
  std::unique_ptr<moxygen::MoQClient> createClient() {
    return std::make_unique<moxygen::MoQClient>(
        clientExec_,
        serverUrl(),
        moxygen::MoQRelaySession::createRelaySessionFactory(),
        std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>()
    );
  }

  // Get the client executor
  std::shared_ptr<moxygen::MoQExecutor> clientExec() const { return clientExec_; }

  // Get the server's assigned port
  uint16_t serverPort() const { return port_; }

  // Access the client event base for scheduling
  folly::EventBase& clientEvb() { return clientEvb_; }

  // Access the server event base for scheduling
  folly::EventBase& serverEvb() { return serverEvb_; }

private:
  // Simple MoQServer subclass that delegates to fixture's handler factories
  class TestServer : public moxygen::MoQServer {
  public:
    TestServer(
        MoQIntegrationTestFixture& fixture,
        std::shared_ptr<const fizz::server::FizzServerContext> fizzContext
    )
        : MoQServer(
              std::move(fizzContext),
              "/test",
              Options{.transportSettings = fixture.serverTransportSettings()}
          ),
          fixture_(fixture) {}

    folly::Try<moxygen::Setup> onClientSetup(
        moxygen::Setup clientSetup,
        const std::shared_ptr<moxygen::MoQSession>& session
    ) override {
      if (fixture_.refuseClientSetup()) {
        return folly::Try<moxygen::Setup>(std::runtime_error("test server refused the handshake"));
      }
      fixture_.onServerClientSetup(clientSetup);
      return moxygen::MoQServer::onClientSetup(std::move(clientSetup), session);
    }

    void onNewSession(std::shared_ptr<moxygen::MoQSession> session) override {
      XLOG(DBG1) << "TestServer: new session " << session.get();
      auto pub = fixture_.createServerPublishHandler();
      auto sub = fixture_.createServerSubscribeHandler();
      if (pub) {
        session->setPublishHandler(pub);
      }
      if (sub) {
        session->setSubscribeHandler(sub);
      }
    }

  protected:
    std::shared_ptr<moxygen::MoQSession> createSession(
        folly::MaybeManagedPtr<proxygen::WebTransport> wt,
        uint64_t negotiatedVersion,
        std::shared_ptr<moxygen::MoQExecutor> executor
    ) override {
      return std::make_shared<moxygen::MoQRelaySession>(
          folly::MaybeManagedPtr<proxygen::WebTransport>(std::move(wt)),
          negotiatedVersion,
          *this,
          std::move(executor)
      );
    }

  private:
    MoQIntegrationTestFixture& fixture_;
  };

  // Lets work that the closed sessions queued across threads finish. It can refer to the session
  // loop and to executors that the server owns, so both must still exist.
  void drainSessionWork() {
    constexpr int kRounds = 10; // each round completes one hop between threads
    auto evbs = evbsToDrain();
    evbs.push_back(sessionThread_.getEventBase());
    for (int round = 0; round < kRounds; ++round) {
      for (auto* evb : evbs) {
        evb->runInEventBaseThreadAndWait([] {});
      }
    }
  }

  folly::ScopedEventBaseThread sessionThread_{"session"};
  std::shared_ptr<TestServer> server_;
  folly::EventBase serverEvb_;
  folly::EventBase clientEvb_;
  std::thread serverThread_;
  uint16_t port_{0};
  std::shared_ptr<moxygen::MoQFollyExecutorImpl> clientExec_;
};

} // namespace openmoq::moqx::test
