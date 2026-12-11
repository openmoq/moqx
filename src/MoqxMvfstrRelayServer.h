/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <memory>

#include "MoqxRelayContext.h"
#include "config/Config.h"
#include "stats/StatsRegistry.h"
#include "transport/mvfstr/MoQMvfstrShardedServer.h"
#include <folly/executors/IOThreadPoolExecutor.h>
#include <moxygen/events/MoQExecutor.h>
#include <moxygen/mlog/MLoggerFactory.h>
#include <proxygen/lib/http/webtransport/WebTransport.h>

namespace openmoq::moqx {

// The worker settings of a resolved mvfstr listener, which every worker of the listener starts
// with; the server fills in the cert, key and ALPNs. Throws for a cc_algo mvfstr does not have.
moqx_mvfstr_worker_config mvfstrWorkerConfig(const config::ListenerConfig& cfg);

// MoQ relay server on the mvfstr stack (quic_stack: mvfstr).
//
// One mvfstr worker per EventBase of the supplied IOThreadPoolExecutor (see
// MoQMvfstrShardedServer). It serves raw QUIC (moqt-NN ALPNs) only.
class MoqxMvfstrRelayServer : public mvfstr::MoQMvfstrShardedServer {
public:
  MoqxMvfstrRelayServer(
      const config::ListenerConfig& listenerCfg,
      std::shared_ptr<MoqxRelayContext> context,
      folly::IOThreadPoolExecutor* ioExecutor
  );

  ~MoqxMvfstrRelayServer() override;

  // Idempotent; safe to call from main and again from ~MoqxMvfstrRelayServer.
  void stop() override;

  void setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry);

  // As setStatsRegistry(registry), with the mvfstr collectors harvesting each worker, and so
  // closing its window of waiting peaks, every harvestPeriod instead of
  // MvfstrStatsCollector::kHarvestPeriod (tests use a short one). The mvfstr listeners of one
  // registry share one collector per EventBase, whose period is that of the first to start there.
  void setStatsRegistry(
      std::shared_ptr<stats::StatsRegistry> registry,
      std::chrono::milliseconds harvestPeriod
  );

  void setMLoggerFactory(std::shared_ptr<moxygen::MLoggerFactory> factory) {
    moxygen::MoQServerBase::setMLoggerFactory(std::move(factory));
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
  config::ListenerConfig listenerCfg_;
  std::shared_ptr<MoqxRelayContext> context_;
  MoqxRelayContext::ListenerMatcher listenerMatcher_;
  folly::IOThreadPoolExecutor* ioExecutor_;
  bool stopped_{false};
};

} // namespace openmoq::moqx
