/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxMvfstrRelayServer.h"
#include "MoqxRelaySession.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

#include "stats/EventBaseStatsCollector.h"
#include "stats/MvfstrStatsCollector.h"
#include "transport/mvfstr/MvfstrWorker.h"
#include <folly/FileUtil.h>
#include <folly/io/async/EventBase.h>

using namespace moxygen;

namespace openmoq::moqx {

namespace {

std::string readPem(const std::string& path, const char* what) {
  std::string pem;
  if (path.empty() || !folly::readFile(path.c_str(), pem)) {
    throw std::runtime_error(
        std::string("quic_stack mvfstr: cannot read ") + what + " '" + path + "'"
    );
  }
  return pem;
}

const config::TlsConfig& tlsConfig(const config::ListenerConfig& cfg) {
  const auto* tls = std::get_if<config::TlsConfig>(&cfg.tlsMode);
  if (tls == nullptr) {
    throw std::runtime_error(
        "quic_stack mvfstr requires real TLS credentials (insecure: true is not supported)"
    );
  }
  return *tls;
}

std::string resolveCertPem(const config::ListenerConfig& cfg) {
  const auto& tls = tlsConfig(cfg);
  return tls.material ? tls.material->certChainPem : readPem(tls.certFile, "cert_file");
}

std::string resolveKeyPem(const config::ListenerConfig& cfg) {
  const auto& tls = tlsConfig(cfg);
  return tls.material ? tls.material->keyPem : readPem(tls.keyFile, "key_file");
}

uint8_t ccAlgo(const std::string& name) {
  if (name == "bbr3") {
    return MOQX_MVFSTR_CC_BBR3;
  }
  if (name == "cubic") {
    return MOQX_MVFSTR_CC_CUBIC;
  }
  if (name == "newreno") {
    return MOQX_MVFSTR_CC_NEWRENO;
  }
  throw std::runtime_error("cc_algo '" + name + "' is not valid for quic_stack mvfstr");
}

uint8_t txtime(config::MvfstrTxtime mode) {
  switch (mode) {
  case config::MvfstrTxtime::On:
    return MOQX_MVFSTR_TXTIME_ON;
  case config::MvfstrTxtime::Off:
    return MOQX_MVFSTR_TXTIME_OFF;
  case config::MvfstrTxtime::Auto:
    break;
  }
  return MOQX_MVFSTR_TXTIME_AUTO;
}

} // namespace

moqx_mvfstr_worker_config mvfstrWorkerConfig(const config::ListenerConfig& cfg) {
  const auto& quic = cfg.quic;
  const auto& settings = cfg.mvfstr;
  moqx_mvfstr_worker_config out{};
  out.initial_max_data = quic.maxData;
  out.initial_max_stream_data_bidi_local = quic.maxStreamData;
  out.initial_max_stream_data_bidi_remote = quic.maxStreamData;
  out.initial_max_stream_data_uni = quic.maxStreamData;
  out.initial_max_streams_bidi = quic.maxBidiStreams;
  out.initial_max_streams_uni = quic.maxUniStreams;
  out.idle_timeout_ms = quic.idleTimeoutMs;
  out.udp_socket_buffer_bytes = settings.udpSocketBufferBytes;
  out.max_cwnd_in_mss = settings.maxCwndInMss;
  out.max_ack_delay_us = quic.maxAckDelayUs;
  out.build_horizon_us = settings.buildHorizonUs;
  out.release_hold_us = settings.releaseHoldUs;
  out.work_budget_us = settings.workBudgetUs;
  out.tx_batch = settings.txBatch;
  out.tx_slots = settings.txSlots;
  out.max_unsent_kb = settings.maxUnsentKb;
  out.rx_batch = settings.rxBatch;
  out.inline_copy_threshold = settings.inlineCopyThreshold;
  out.cc_algo = ccAlgo(quic.ccAlgo);
  out.txtime = txtime(settings.txtime);
  out.steering = settings.steering == config::MvfstrSteering::Tuple ? MOQX_MVFSTR_STEERING_TUPLE
                                                                    : MOQX_MVFSTR_STEERING_CID;
  out.pacing = settings.pacing ? 1 : 0;
  out.ignore_path_mtu = settings.ignorePathMtu ? 1 : 0;
  out.gso = settings.gso ? 1 : 0;
  out.gro = settings.gro ? 1 : 0;
  if (quic.statelessResetSecret) {
    static_assert(sizeof(out.stateless_reset_secret) == config::kStatelessResetSecretBytes);
    std::copy(
        quic.statelessResetSecret->begin(),
        quic.statelessResetSecret->end(),
        out.stateless_reset_secret
    );
    out.has_stateless_reset_secret = 1;
  }
  return out;
}

namespace {

// The collector as the mvfstr statistics of one IO EventBase: it counts every pump of the
// EventBase's host, and each worker's harvest, every harvestPeriod, reads the worker's counter
// block and its live connections' snapshots, then starts the worker's next window of waiting peaks.
class CollectorStats : public mvfstr::MoQMvfstrShardedServer::Stats {
public:
  CollectorStats(
      std::shared_ptr<stats::StatsRegistry> registry,
      folly::EventBase& evb,
      std::chrono::milliseconds harvestPeriod
  )
      : collector_(stats::MvfstrStatsCollector::create(std::move(registry), &evb, harvestPeriod)) {}

  void onPump(const moqx_mvfstr_pump_in& in, const moqx_mvfstr_pump_out& out) noexcept override {
    collector_->onPump(in, out);
  }

  void hostFailed() noexcept override { collector_->hostFailed(); }

  void addWorker(uint64_t key, mvfstr::MvfstrWorker& worker) override {
    collector_->scheduleHarvest(
        key,
        [key, &worker](stats::MvfstrStatsCollector& collector) {
          if (const auto* block = worker.counters()) {
            collector.harvest(key, *block);
          }
          worker.forEachConnShared([&](const moqx_mvfstr_conn_shared& shared) {
            collector.sampleConnection(shared);
          });
        },
        [&worker] { worker.resetWaitingPeaks(); }
    );
  }

  void removeWorker(uint64_t key) override { collector_->removeWorker(key); }

private:
  std::shared_ptr<stats::MvfstrStatsCollector> collector_;
};

// The mvfstr statistics of registry on evb, shared by every mvfstr listener there: each
// EventBase's host pumps the ops and events of all of them, which one collector counts once. The
// first of them to start there sets the collector's harvest period.
std::shared_ptr<CollectorStats> statsOf(
    const std::shared_ptr<stats::StatsRegistry>& registry,
    folly::EventBase& evb,
    std::chrono::milliseconds harvestPeriod
) {
  struct Entry {
    std::weak_ptr<stats::StatsRegistry> registry;
    std::weak_ptr<CollectorStats> stats;
  };
  static std::mutex mutex;
  static auto* entries =
      new std::map<std::pair<const stats::StatsRegistry*, const folly::EventBase*>, Entry>();
  std::lock_guard<std::mutex> lock(mutex);
  for (auto it = entries->begin(); it != entries->end();) {
    it = it->second.stats.expired() ? entries->erase(it) : std::next(it);
  }
  auto& entry = (*entries)[{registry.get(), &evb}];
  std::shared_ptr<CollectorStats> stats;
  if (entry.registry.lock() == registry) {
    stats = entry.stats.lock();
  }
  if (!stats) {
    stats = std::make_shared<CollectorStats>(registry, evb, harvestPeriod);
    entry = Entry{registry, stats};
  }
  return stats;
}

} // namespace

MoqxMvfstrRelayServer::MoqxMvfstrRelayServer(
    const config::ListenerConfig& listenerCfg,
    std::shared_ptr<MoqxRelayContext> context,
    folly::IOThreadPoolExecutor* ioExecutor
)
    : MoQMvfstrShardedServer(
          resolveCertPem(listenerCfg),
          resolveKeyPem(listenerCfg),
          std::string(kAnyEndpoint),
          listenerCfg.moqtVersions,
          mvfstrWorkerConfig(listenerCfg)
      ),
      listenerCfg_(listenerCfg), context_(std::move(context)),
      listenerMatcher_(context_->listenerMatcher(listenerCfg_.name)), ioExecutor_(ioExecutor) {
  // Advertise on every listener: activation is bilateral and loop protection
  // must not vary by listener configuration.
  for (auto& extension : context_->makeServerExtensions()) {
    addExtension(std::move(extension));
  }
}

MoqxMvfstrRelayServer::~MoqxMvfstrRelayServer() {
  stop();
}

void MoqxMvfstrRelayServer::stop() {
  if (stopped_) {
    return;
  }
  stopped_ = true;
  // Keep context_ alive: terminateClientSession can run after stop() returns,
  // from handleClientSession coroutines still draining on worker evbs.
  context_->stop();
  MoQMvfstrShardedServer::stop();
}

void MoqxMvfstrRelayServer::setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry) {
  setStatsRegistry(std::move(registry), stats::MvfstrStatsCollector::kHarvestPeriod);
}

void MoqxMvfstrRelayServer::setStatsRegistry(
    std::shared_ptr<stats::StatsRegistry> registry,
    std::chrono::milliseconds harvestPeriod
) {
  context_->setStatsRegistry(registry);
  for (auto& ka : ioExecutor_->getAllEventBases()) {
    stats::EventBaseStatsCollector::create(registry, ka.get());
  }
  // start() makes the mvfstr collectors, so they are registered before admin serves.
  setStatsFactory([registry, harvestPeriod](folly::EventBase& evb) {
    return statsOf(registry, evb, harvestPeriod);
  });
}

void MoqxMvfstrRelayServer::start() {
  auto evbKAs = ioExecutor_->getAllEventBases();
  std::vector<folly::EventBase*> evbs;
  evbs.reserve(evbKAs.size());
  for (auto& ka : evbKAs) {
    evbs.push_back(ka.get());
  }
  ioExecutor_ = nullptr;
  MoQMvfstrShardedServer::start(listenerCfg_.address, std::move(evbs));
}

void MoqxMvfstrRelayServer::start(const folly::SocketAddress& /*addr*/) {
  start();
}

void MoqxMvfstrRelayServer::onNewSession(std::shared_ptr<MoQSession> clientSession) {
  context_->onNewSession(listenerMatcher_, std::move(clientSession));
}

void MoqxMvfstrRelayServer::terminateClientSession(std::shared_ptr<MoQSession> session) {
  context_->onSessionEnd(session);
  MoQMvfstrShardedServer::terminateClientSession(std::move(session));
}

folly::Expected<folly::Unit, SessionCloseErrorCode> MoqxMvfstrRelayServer::validateAuthority(
    const ClientSetup& clientSetup,
    uint64_t negotiatedVersion,
    std::shared_ptr<MoQSession> session
) {
  auto base = MoQMvfstrShardedServer::validateAuthority(clientSetup, negotiatedVersion, session);
  if (!base.hasValue()) {
    context_->onSetupRejected(listenerMatcher_, session, base.error());
    return base;
  }
  return context_
      ->validateAuthority(listenerMatcher_, clientSetup, negotiatedVersion, std::move(session));
}

std::shared_ptr<MoQSession> MoqxMvfstrRelayServer::createSession(
    folly::MaybeManagedPtr<proxygen::WebTransport> wt,
    uint64_t negotiatedVersion,
    std::shared_ptr<MoQExecutor> executor
) {
  return MoqxRelaySession::make(
      listenerMatcher_.name(),
      folly::MaybeManagedPtr<proxygen::WebTransport>(std::move(wt)),
      negotiatedVersion,
      *this,
      std::move(executor)
  );
}

} // namespace openmoq::moqx
