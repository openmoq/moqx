/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>
#include <stdexcept>
#include <string>

#include "MoqxPicoRelayServer.h"
#include "MoqxQmuxRelayServer.h"
#include "MoqxRelayContext.h"
#include "MoqxRelayServer.h"
#include "config/Config.h"
#include "stats/StatsRegistry.h"
#include <folly/executors/IOThreadPoolExecutor.h>
#include <moxygen/MoQServerBase.h>
#include <moxygen/mlog/MLoggerFactory.h>

#if MOQX_WITH_MVFSTR
#include "MoqxMvfstrRelayServer.h"
#endif

namespace openmoq::moqx {

struct RelayServer {
  std::shared_ptr<moxygen::MoQServerBase> server;
  // Null for picoquic, mvfstr and insecure listeners.
  std::shared_ptr<tls::ReloadableCertManager> certificateManager;
};

// Creates the appropriate relay server for the given listener config and wires
// stats. Both stack paths accept the same ioExecutor for a uniform call site.
// Optionally wires an mlog factory for per-session logging.
inline RelayServer makeRelayServer(
    const config::ListenerConfig& listenerCfg,
    std::shared_ptr<MoqxRelayContext> context,
    folly::IOThreadPoolExecutor* ioExecutor,
    std::shared_ptr<stats::StatsRegistry> statsRegistry,
    std::shared_ptr<moxygen::MLoggerFactory> mlogFactory = nullptr,
    const config::QLogConfig* qlogConfig = nullptr,
    std::shared_ptr<logging::QLogCapture> qlogCapture = nullptr
) {
  if (listenerCfg.quicStack == config::QuicStack::Picoquic) {
    auto server =
        std::make_shared<MoqxPicoRelayServer>(listenerCfg, std::move(context), ioExecutor);
    server->setStatsRegistry(std::move(statsRegistry));
    if (mlogFactory) {
      server->setMLoggerFactory(std::move(mlogFactory));
    }
    return {std::move(server), nullptr};
  }
  if (listenerCfg.quicStack == config::QuicStack::Mvfstr) {
#if MOQX_WITH_MVFSTR
    auto server =
        std::make_shared<MoqxMvfstrRelayServer>(listenerCfg, std::move(context), ioExecutor);
    server->setStatsRegistry(std::move(statsRegistry));
    if (mlogFactory) {
      server->setMLoggerFactory(std::move(mlogFactory));
    }
    return {std::move(server), nullptr};
#else
    throw std::runtime_error(
        "listener '" + listenerCfg.name +
        "': quic_stack mvfstr: this moqx does not include the mvfstr server"
    );
#endif
  }
  if (listenerCfg.quicStack == config::QuicStack::ProxygenQmux) {
    auto server =
        std::make_shared<MoqxQmuxRelayServer>(listenerCfg, std::move(context), ioExecutor);
    server->setStatsRegistry(std::move(statsRegistry));
    auto manager = server->getCertificateManager();
    return {std::move(server), std::move(manager)};
  }
  auto server = std::make_shared<MoqxRelayServer>(listenerCfg, std::move(context), ioExecutor);
  server->setStatsRegistry(std::move(statsRegistry));
  if (mlogFactory) {
    server->setMLoggerFactory(std::move(mlogFactory));
  }
  if (qlogConfig && !qlogConfig->dir.empty()) {
    server->setQLogConfig(*qlogConfig);
    server->setQLogCapture(std::move(qlogCapture));
  }
  auto manager = server->getCertificateManager();
  return {std::move(server), std::move(manager)};
}

} // namespace openmoq::moqx
