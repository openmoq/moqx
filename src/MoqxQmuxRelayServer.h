/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>

#include "MoqxRelayContext.h"
#include "config/Config.h"
#include "stats/StatsRegistry.h"
#include "tls/FizzContextBuilder.h"
#include <folly/executors/IOThreadPoolExecutor.h>
#include <moxygen/MoQQmuxServer.h>

namespace openmoq::moqx {

// Relay server accepting MoQ sessions over QMUX-on-TCP + Fizz TLS.
// Sibling to MoqxRelayServer (mvfst) / MoqxPicoRelayServer; shares MoqxRelayContext.
class MoqxQmuxRelayServer : public moxygen::MoQQmuxServer {
public:
  MoqxQmuxRelayServer(
      const config::ListenerConfig& listenerCfg,
      std::shared_ptr<MoqxRelayContext> context,
      folly::IOThreadPoolExecutor* ioExecutor
  );

  ~MoqxQmuxRelayServer() override;

  // Idempotent; safe to call from main and again from ~MoqxQmuxRelayServer.
  void stop() override;

  void setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry);

  std::shared_ptr<tls::ReloadableCertManager> getCertificateManager() const {
    return certificateManager_;
  }

  // Preferred entry point: binds the address from the stored ListenerConfig.
  void start();

  // Satisfies MoQServerBase pure virtual; delegates to start().
  void start(const folly::SocketAddress& addr) override;

  void onNewSession(std::shared_ptr<moxygen::MoQSession> clientSession) override;

  void terminateClientSession(std::shared_ptr<moxygen::MoQSession> session) override;

  folly::Expected<folly::Unit, moxygen::SessionCloseErrorCode> validateAuthority(
      const moxygen::ClientSetup& clientSetup,
      uint64_t negotiatedVersion,
      std::shared_ptr<moxygen::MoQSession> session
  ) override;

protected:
  std::shared_ptr<moxygen::MoQSession> createSession(
      folly::MaybeManagedPtr<proxygen::WebTransport> wt,
      uint64_t negotiatedVersion,
      std::shared_ptr<moxygen::MoQExecutor> executor
  ) override;

private:
  MoqxQmuxRelayServer(
      const config::ListenerConfig& listenerCfg,
      std::shared_ptr<MoqxRelayContext> context,
      folly::IOThreadPoolExecutor* ioExecutor,
      tls::FizzContextBundle tlsContext
  );

  std::shared_ptr<tls::ReloadableCertManager> certificateManager_;
  config::ListenerConfig listenerCfg_;
  std::shared_ptr<MoqxRelayContext> context_;
  MoqxRelayContext::ListenerMatcher listenerMatcher_;
  folly::IOThreadPoolExecutor* ioExecutor_;
  bool stopped_{false};
};

} // namespace openmoq::moqx
