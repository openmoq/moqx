/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayServer.h"
#include "MoqxRelaySession.h"
#include "logging/CaptureQLogger.h"
#include "stats/EventBaseStatsCollector.h"
#include "stats/QuicStatsCollector.h"
#include "tls/FizzContextBuilder.h"
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/util/InsecureVerifierDangerousDoNotUseInProduction.h>

#include <folly/Random.h>
#include <folly/logging/xlog.h>
#include <proxygen/lib/http/webtransport/QuicWtSession.h>
#include <quic/QuicConstants.h>
#include <quic/logging/FileQLogger.h>

using namespace moxygen;

namespace openmoq::moqx {

namespace {

std::vector<std::string> buildAlpns(const std::string& versions) {
  std::vector<std::string> alpns = {"h3"};
  auto moqt = getMoqtProtocols(versions, true);
  alpns.insert(alpns.end(), moqt.begin(), moqt.end());
  return alpns;
}

tls::FizzContextBundle buildFizzContext(const config::ListenerConfig& cfg) {
  return tls::buildReloadableFizzServerContext(cfg.tlsMode, buildAlpns(cfg.moqtVersions));
}

quic::TransportSettings
buildTransportSettings(const config::QuicConfig& quic, const config::MvfstConfig& mvfst) {
  // Start with MoQServer's optimized defaults, then apply config overrides.
  quic::TransportSettings ts;
  // WebTransport over HTTP/3 requires reset_stream_at; native MoQT peers
  // that do not enable it are unaffected. Also sent under the earlier
  // codepoint, the only one Apple's Network.framework (Safari) recognizes.
  ts.advertisedReliableResetStreamSupport = true;
  ts.advertisedReliableResetStreamLegacyParameter = true;
  ts.defaultCongestionController = quic::CongestionControlType::Copa;
  ts.pacingEnabled = mvfst.pacingEnabled;
  ts.maxCwndInMss = mvfst.maxCwndInMss;
  ts.batchingMode = mvfst.enableGSO ? quic::QuicBatchingMode::BATCHING_MODE_GSO
                                    : quic::QuicBatchingMode::BATCHING_MODE_SENDMMSG;
  ts.maxBatchSize = mvfst.maxConnPacketsSentPerLoop;
  ts.writeConnectionDataPacketsLimit = mvfst.maxConnPacketsSentPerLoop;
  ts.shouldUseWrapperRecvmmsgForBatchRecv = mvfst.useRecvmmsg;
  ts.maxServerRecvPacketsPerLoop = mvfst.maxServerRecvPacketsPerLoop;
  ts.maxRecvBatchSize = mvfst.maxServerRecvPacketsPerLoop;
  ts.numGROBuffers_ = mvfst.numGROBuffers;
  ts.canIgnorePathMTU = mvfst.canIgnorePathMTU;
  ts.useAdaptiveLossTimeThresholds = mvfst.adaptiveLossTimeThreshold;
  ts.batchWritesAcrossConnections = mvfst.batchWritesAcrossConnections;
  static_assert(config::kStatelessResetSecretBytes == quic::kStatelessResetTokenSecretLength);
  if (quic.statelessResetSecret) {
    ts.statelessResetTokenSecret = *quic.statelessResetSecret;
  }
  ts.advertisedInitialConnectionFlowControlWindow = quic.maxData;
  ts.advertisedInitialBidiLocalStreamFlowControlWindow = quic.maxStreamData;
  ts.advertisedInitialBidiRemoteStreamFlowControlWindow = quic.maxStreamData;
  ts.advertisedInitialUniStreamFlowControlWindow = quic.maxStreamData;
  ts.advertisedInitialMaxStreamsBidi = quic.maxBidiStreams;
  ts.advertisedInitialMaxStreamsUni = quic.maxUniStreams;
  // Deep datagram queue dropping oldest-first: a write stall sheds stale frames
  // rather than rejecting new ones.
  ts.datagramConfig.writeBufSize = 500;
  ts.datagramConfig.sendDropOldDataFirst = true;
  ts.idleTimeout = std::chrono::milliseconds(quic.idleTimeoutMs);
  ts.minAckDelay = std::chrono::microseconds(quic.minAckDelayUs);
  if (quic.maxAckDelayUs != config::QuicConfig{}.maxAckDelayUs) {
    XLOG(DBG1) << "quic.max_ack_delay_us is set but mvfst does not support it; ignoring";
  }
  auto ccType = quic::congestionControlStrToType(quic.ccAlgo);
  XDCHECK(ccType) << "cc_algo '" << quic.ccAlgo << "' passed validation but is unknown to mvfst";
  if (ccType) {
    ts.defaultCongestionController = *ccType;
  }
  // Wire CongestionControlConfig fields.
  auto& cca = ts.ccaConfig;
  // Copa
  ts.copaDeltaParam = mvfst.copa.deltaParam;

  // BBR
  cca.conservativeRecovery = mvfst.bbr.conservativeRecovery;
  cca.largeProbeRttCwnd = mvfst.bbr.largeProbeRttCwnd;
  cca.enableAckAggregationInStartup = mvfst.bbr.enableAckAggregationInStartup;
  cca.probeRttDisabledIfAppLimited = mvfst.bbr.probeRttDisabledIfAppLimited;
  cca.drainToTarget = mvfst.bbr.drainToTarget;

  // Cubic
  cca.additiveIncreaseAfterHystart = mvfst.cubic.additiveIncreaseAfterHystart;
  cca.onlyGrowCwndWhenLimited = mvfst.cubic.onlyGrowCwndWhenLimited;
  cca.leaveHeadroomForCwndLimited = mvfst.cubic.leaveHeadroomForCwndLimited;

  // BBR2
  cca.ignoreInflightLongTerm = mvfst.bbr2.ignoreInflightLongTerm;
  cca.ignoreShortTerm = mvfst.bbr2.ignoreShortTerm;
  cca.exitStartupOnLoss = mvfst.bbr2.exitStartupOnLoss;
  cca.enableRecoveryInStartup = mvfst.bbr2.enableRecoveryInStartup;
  cca.enableRecoveryInProbeStates = mvfst.bbr2.enableRecoveryInProbeStates;
  cca.enableRenoCoexistence = mvfst.bbr2.enableRenoCoexistence;
  cca.paceInitCwnd = mvfst.bbr2.paceInitCwnd;
  cca.overrideCruisePacingGain = mvfst.bbr2.overrideCruisePacingGain;
  cca.overrideCruiseCwndGain = mvfst.bbr2.overrideCruiseCwndGain;
  cca.overrideStartupPacingGain = mvfst.bbr2.overrideStartupPacingGain;
  cca.overrideBwShortBeta = mvfst.bbr2.overrideBwShortBeta;

  // L4S
  cca.l4sCETarget = mvfst.l4s.ceTarget;
  // TODO: wire defaultStreamPriority / defaultDatagramPriority for mvfst once
  // moxygen exposes a function to construct a PriorityQueue::Priority from an integer.
  return ts;
}

// MoQServer ignores a non-positive txnTimeout, so "none" is the maximum.
std::chrono::milliseconds h3TxnTimeout(const config::MvfstConfig& mvfst) {
  if (mvfst.h3TxnTimeoutMs == 0) {
    return std::chrono::milliseconds(config::MvfstConfig::kMaxH3TxnTimeoutMs);
  }
  return std::chrono::milliseconds(mvfst.h3TxnTimeoutMs);
}

} // namespace

MoqxRelayServer::MoqxRelayServer(
    const config::ListenerConfig& listenerCfg,
    std::shared_ptr<MoqxRelayContext> context,
    folly::IOThreadPoolExecutor* ioExecutor
)
    : MoqxRelayServer(listenerCfg, std::move(context), ioExecutor, buildFizzContext(listenerCfg)) {}

MoqxRelayServer::MoqxRelayServer(
    const config::ListenerConfig& listenerCfg,
    std::shared_ptr<MoqxRelayContext> context,
    folly::IOThreadPoolExecutor* ioExecutor,
    tls::FizzContextBundle tlsContext
)
    : MoQServer(
          std::move(tlsContext.context),
          std::string(kAnyEndpoint),
          MoQServer::Options{
              .transportSettings = buildTransportSettings(listenerCfg.quic, listenerCfg.mvfst),
              .udpSendBufferBytes = listenerCfg.mvfst.udpSocketBufferBytes,
              .udpRecvBufferBytes = listenerCfg.mvfst.udpSocketBufferBytes,
              .txnTimeout = h3TxnTimeout(listenerCfg.mvfst),
          }
      ),
      certificateManager_(std::move(tlsContext.certificateManager)), listenerCfg_(listenerCfg),
      context_(std::move(context)), listenerMatcher_(context_->listenerMatcher(listenerCfg_.name)),
      ioExecutor_(ioExecutor) {
  // Advertise on every listener: activation is bilateral and loop protection
  // must not vary by listener configuration.
  for (auto& extension : context_->makeServerExtensions()) {
    addExtension(std::move(extension));
  }
}

MoqxRelayServer::~MoqxRelayServer() {
  // Close incoming connections, drain worker EVBs, then destroy EVBs.
  stop();
}

void MoqxRelayServer::stop() {
  if (stopped_) {
    return;
  }
  stopped_ = true;
  // Keep context_ alive: terminateClientSession can run after stop() returns,
  // from handleClientSession coroutines still draining on IO threads.
  MoQServer::stop();
}

void MoqxRelayServer::setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry) {
  context_->setStatsRegistry(registry);
  for (auto& ka : ioExecutor_->getAllEventBases()) {
    stats::EventBaseStatsCollector::create(registry, ka.get());
  }
  setQuicStatsFactory(std::make_unique<stats::QuicStatsCollector::Factory>(std::move(registry)));
}

void MoqxRelayServer::start() {
  auto evbKAs = ioExecutor_->getAllEventBases();
  std::vector<folly::EventBase*> evbs;
  evbs.reserve(evbKAs.size());
  for (auto& ka : evbKAs) {
    evbs.push_back(ka.get());
  }
  ioExecutor_ = nullptr;
  if (certificateManager_) {
    certificateManager_->serveOn(evbs); // before the first handshake
  }
  MoQServer::start(listenerCfg_.address, std::move(evbs));
}

void MoqxRelayServer::start(const folly::SocketAddress& /*addr*/) {
  start();
}

void MoqxRelayServer::onNewSession(std::shared_ptr<MoQSession> clientSession) {
  context_->onNewSession(listenerMatcher_, std::move(clientSession));
}

void MoqxRelayServer::terminateClientSession(std::shared_ptr<MoQSession> session) {
  context_->onSessionEnd(session);
  MoQServer::terminateClientSession(std::move(session));
}

folly::Expected<folly::Unit, SessionCloseErrorCode> MoqxRelayServer::validateAuthority(
    const ClientSetup& clientSetup,
    uint64_t negotiatedVersion,
    std::shared_ptr<MoQSession> session
) {
  // Base class format validation
  auto base = MoQServer::validateAuthority(clientSetup, negotiatedVersion, session);
  if (!base.hasValue()) {
    context_->onSetupRejected(listenerMatcher_, session, base.error());
    return base;
  }
  return context_
      ->validateAuthority(listenerMatcher_, clientSetup, negotiatedVersion, std::move(session));
}

std::shared_ptr<MoQSession> MoqxRelayServer::createSession(
    folly::MaybeManagedPtr<proxygen::WebTransport> wt,
    uint64_t negotiatedVersion,
    std::shared_ptr<MoQExecutor> executor
) {
  // Any other transport is an HTTP/3 session's.
  const bool isWebTransport = dynamic_cast<proxygen::QuicWtSession*>(wt.get()) == nullptr;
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

std::shared_ptr<quic::QLogger> MoqxRelayServer::makeQLogger(quic::VantagePoint vantagePoint) {
  if (qlogDir_.empty()) {
    return nullptr;
  }
  if (qlogCapture_) {
    if (auto mode = qlogCapture_->take()) {
      if (*mode == logging::QLogCapture::Mode::Cc) {
        return std::make_shared<logging::CcQLogger>(vantagePoint, qlogDir_);
      }
      return std::make_shared<logging::CaptureQLogger>(vantagePoint, qlogDir_, *mode);
    }
  }
  if (qlogSampleRate_ <= 0.0f) {
    return nullptr;
  }
  // Per-connection sampling: skip with probability (1 - sampleRate).
  // folly::Random::oneIn is thread-safe (ThreadLocalPRNG).
  if (qlogSampleRate_ < 1.0f) {
    const auto bucket = static_cast<uint32_t>(1.0f / qlogSampleRate_);
    if (!folly::Random::oneIn(bucket)) {
      return nullptr;
    }
  }
  // streaming=true → AsyncFileWriter runs in its own background thread;
  // the event-loop thread only pays for JSON serialisation + queue push.
  return std::make_shared<quic::FileQLogger>(
      vantagePoint,
      "MOQT",
      qlogDir_,
      /*prettyJson=*/false,
      /*streaming=*/true,
      /*compress=*/false
  );
}

} // namespace openmoq::moqx
