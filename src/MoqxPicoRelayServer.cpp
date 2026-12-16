/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxPicoRelayServer.h"
#include "MoqxRelaySession.h"

#include "stats/EventBaseStatsCollector.h"
#include "stats/PicoQuicStatsCollector.h"
#include <folly/io/async/EventBase.h>
#include <folly/logging/xlog.h>
#include <moxygen/openmoq/transport/pico/PicoH3WebTransport.h>
#include <moxygen/openmoq/transport/pico/PicoTransportConfig.h>

#include <algorithm>

using namespace moxygen;

namespace openmoq::moqx {

namespace {

moxygen::PicoTransportConfig picoTransportConfigFromQuicConfig(const config::QuicConfig& quic) {
  moxygen::PicoTransportConfig cfg{
      .maxData = quic.maxData,
      .maxStreamData = quic.maxStreamData,
      .maxUniStreams = quic.maxUniStreams,
      .maxBidiStreams = quic.maxBidiStreams,
      .maxDatagramFrameSize = 1280, // not user-configurable; MoQ requires datagrams
      .idleTimeoutMs = quic.idleTimeoutMs,
      .maxAckDelayUs = quic.maxAckDelayUs,
      .minAckDelayUs = quic.minAckDelayUs,
      .defaultStreamPriority = quic.defaultStreamPriority,
      .defaultDatagramPriority = quic.defaultDatagramPriority,
      .ccAlgo = quic.ccAlgo,
  };
  if (quic.statelessResetSecret) {
    // picoquic takes a 16-byte seed: the first bytes of the listener's secret.
    auto& seed = cfg.resetSeed.emplace();
    static_assert(
        std::tuple_size_v<std::decay_t<decltype(seed)>> <= config::kStatelessResetSecretBytes
    );
    std::copy_n(quic.statelessResetSecret->begin(), seed.size(), seed.begin());
  }
  return cfg;
}

std::string resolveCert(const config::ListenerConfig& cfg) {
  return std::visit(
      [](const auto& tls) -> std::string {
        using T = std::decay_t<decltype(tls)>;
        if constexpr (std::is_same_v<T, config::Insecure>) {
          return "";
        } else {
          return tls.certFile;
        }
      },
      cfg.tlsMode
  );
}

std::string resolveKey(const config::ListenerConfig& cfg) {
  return std::visit(
      [](const auto& tls) -> std::string {
        using T = std::decay_t<decltype(tls)>;
        if constexpr (std::is_same_v<T, config::Insecure>) {
          return "";
        } else {
          return tls.keyFile;
        }
      },
      cfg.tlsMode
  );
}

} // namespace

MoqxPicoRelayServer::MoqxPicoRelayServer(
    const config::ListenerConfig& listenerCfg,
    std::shared_ptr<MoqxRelayContext> context,
    folly::IOThreadPoolExecutor* ioExecutor
)
    : MoQPicoQuicShardedServer(
          resolveCert(listenerCfg),
          resolveKey(listenerCfg),
          std::string(kAnyEndpoint),
          listenerCfg.moqtVersions,
          picoTransportConfigFromQuicConfig(listenerCfg.quic),
          moxygen::PicoWebTransportConfig{
              .enableWebTransport = true,
              .enableQuicTransport = true,
              .wtEndpoints = {std::string(kAnyEndpoint)},
              // pico doesn't support session flow control, so limit to one per connection
              .wtMaxSessions = 1,
          }
      ),
      listenerCfg_(listenerCfg), context_(std::move(context)),
      listenerMatcher_(context_->listenerMatcher(listenerCfg_.name)), ioExecutor_(ioExecutor) {
  // Advertise on every listener: activation is bilateral and loop protection
  // must not vary by listener configuration.
  for (auto& extension : context_->makeServerExtensions()) {
    addExtension(std::move(extension));
  }
}

MoqxPicoRelayServer::~MoqxPicoRelayServer() {
  stop();
}

void MoqxPicoRelayServer::stop() {
  if (stopped_) {
    return;
  }
  stopped_ = true;
  // Keep context_ alive: terminateClientSession can run after stop() returns,
  // from handleClientSession coroutines still draining on worker evbs.
  context_->stop();
  MoQPicoQuicShardedServer::stop();
}

void MoqxPicoRelayServer::setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry) {
  context_->setStatsRegistry(registry);
  setPicoQuicStatsCallbackFactory(
      [registry](folly::EventBase* evb) -> std::shared_ptr<stats::PicoQuicStatsCollector> {
        auto evbCollector = stats::EventBaseStatsCollector::create(registry, evb);
        return stats::PicoQuicStatsCollector::create(registry, evb, evbCollector);
      }
  );
}

void MoqxPicoRelayServer::start() {
  auto evbKAs = ioExecutor_->getAllEventBases();
  std::vector<folly::EventBase*> evbs;
  evbs.reserve(evbKAs.size());
  for (auto& ka : evbKAs) {
    evbs.push_back(ka.get());
  }
  ioExecutor_ = nullptr;
  MoQPicoQuicShardedServer::start(listenerCfg_.address, std::move(evbs));
}

void MoqxPicoRelayServer::start(const folly::SocketAddress& /*addr*/) {
  start();
}

void MoqxPicoRelayServer::onNewSession(std::shared_ptr<MoQSession> clientSession) {
  context_->onNewSession(listenerMatcher_, std::move(clientSession));
}

void MoqxPicoRelayServer::terminateClientSession(std::shared_ptr<MoQSession> session) {
  context_->onSessionEnd(session);
  MoQPicoQuicShardedServer::terminateClientSession(std::move(session));
}

folly::Expected<folly::Unit, SessionCloseErrorCode> MoqxPicoRelayServer::validateAuthority(
    const ClientSetup& clientSetup,
    uint64_t negotiatedVersion,
    std::shared_ptr<MoQSession> session
) {
  auto base = MoQPicoQuicShardedServer::validateAuthority(clientSetup, negotiatedVersion, session);
  if (!base.hasValue()) {
    context_->onSetupRejected(listenerMatcher_, session, base.error());
    return base;
  }
  return context_
      ->validateAuthority(listenerMatcher_, clientSetup, negotiatedVersion, std::move(session));
}

std::shared_ptr<MoQSession> MoqxPicoRelayServer::createSession(
    folly::MaybeManagedPtr<proxygen::WebTransport> wt,
    uint64_t negotiatedVersion,
    std::shared_ptr<MoQExecutor> executor
) {
  const bool isWebTransport = dynamic_cast<PicoH3WebTransport*>(wt.get()) != nullptr;
  auto session = MoqxRelaySession::make(
      listenerMatcher_.name(),
      folly::MaybeManagedPtr<proxygen::WebTransport>(std::move(wt)),
      negotiatedVersion,
      *this,
      std::move(executor)
  );
  session->setWebTransport(isWebTransport);
  return session;
}

} // namespace openmoq::moqx
