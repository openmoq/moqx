/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayContext.h"
#include "MoqxRelaySession.h"
#include "logging/access/MoQSessionAccessLog.h"
#include "peering/MoqtRelayBackend.h"
#include "relay/AuthFilters.h"
#include "relay/ExecutorCheck.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/RelayExecUtil.h"
#include "relay/SessionParticipant.h"
#include "relay/SubscriberCrossExecFilter.h"
#include "stats/MoQStatsCollector.h"
#include "util/ForEachExec.h"

#include <fizz/protocol/DefaultCertificateVerifier.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>
#include <moxygen/openmoq/extensions/TopTracksExtension.h>
#include <moxygen/util/InsecureVerifierDangerousDoNotUseInProduction.h>

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Collect.h>
#include <folly/coro/Task.h>
#include <folly/futures/Future.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/xlog.h>

#include <stdexcept>

using namespace moxygen;

namespace openmoq::moqx {

MoqxRelayContext::MoqxRelayContext(
    const folly::F14FastMap<std::string, config::ServiceConfig>& services,
    const std::string& relayID,
    bool useRelayThread,
    bool useLocalForwarders,
    std::optional<config::ClusterConfig> cluster
)
    : relayID_(relayID), cluster_(cluster), useRelayThread_(useRelayThread),
      useLocalForwarders_(useLocalForwarders) {
  // Built before any thread starts, so a bad CA throws without leaving a relay running.
  folly::F14FastMap<std::string, UpstreamVerifiers> verifiers;
  for (const auto& [name, svc] : services) {
    auto built = buildUpstreamVerifiers(svc);
    if (built.hasError()) {
      throw std::runtime_error("service '" + name + "': " + built.error());
    }
    verifiers.emplace(name, std::move(*built));
  }
  for (const auto& [name, svc] : services) {
    servicesUnlocked().emplace(name, prepareService(svc, std::move(verifiers.at(name))));
  }

  // Lets tests route on the constructing thread; the I/O threads get theirs from
  // installServiceViews().
  *tlServiceView_ = buildView();
}

std::vector<std::shared_ptr<MoQExtension>> MoqxRelayContext::makeServerExtensions() const {
  std::vector<std::shared_ptr<MoQExtension>> extensions{
      std::make_shared<TopTracksExtension>(MoqxRelay::kMaxTopTracks)
  };
  if (const auto hopID = getRelayHopID()) {
    extensions.push_back(std::make_shared<MoQClusterExtension>(*hopID));
  }
  return extensions;
}

std::string_view MoqxRelayContext::accessLogPeerClass(const ClientSetup& clientSetup) const {
  return getRelayHopID() && clientSetup.params.hasParam(MoQClusterExtension::kHopIdOption)
             ? logging::kAccessLogRelayPeer
             : logging::kAccessLogParticipant;
}

folly::coro::Task<MoqxRelayContext::AddResult>
MoqxRelayContext::addServicesAsync(folly::F14FastMap<std::string, config::ServiceConfig> newServices
) {
  XCHECK(workerEvb_) << "initUpstreams must run first";
  XCHECK(!ioEvbs_.empty()) << "installServiceViews must run first";

  const auto cancelToken = co_await folly::coro::co_current_cancellation_token;

  // Stage every service in parallel (they only interleave while binding track stats). A service
  // that fails is dropped without affecting the others.
  std::vector<std::string> names;
  std::vector<folly::coro::Task<StageResult>> stages;
  names.reserve(newServices.size());
  stages.reserve(newServices.size());
  for (const auto& [name, config] : newServices) {
    XDCHECK(!servicesUnlocked().contains(name)) << "service already exists: " << name;
    names.push_back(name);
    stages.push_back(stageService(name, config));
  }
  auto results = co_await folly::coro::collectAllRange(std::move(stages));

  std::vector<ServiceError> serviceErrors;
  std::vector<std::pair<std::string, std::unique_ptr<ServiceEntry>>> staged;
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i].hasError()) {
      serviceErrors.push_back({std::move(names[i]), std::move(results[i].error())});
    } else {
      staged.emplace_back(std::move(names[i]), std::move(*results[i]));
    }
  }
  if (staged.empty()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  // The last suspension before the backends start. Nothing has started, so a cancelled reload
  // (shutdown) discards the batch by destroying the staged entries.
  if (cancelToken.isCancellationRequested()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  // Allocates before any backend starts, so the emplaces below cannot throw. Under the write lock
  // because a rehash moves entries that admin may be reading.
  services_.withWLock([&](auto& table) { table.reserve(table.size() + staged.size()); });

  // Start the backends. This must not throw and nothing below suspends before the commit, so
  // from here the batch cannot be backed out.
  for (auto& [name, entry] : staged) {
    entry->peering->start(workerEvb_);
  }

  // Past this point nothing aborts: entries enter the table first, so no view points at an
  // absent entry, and each view swap cannot fail. One write lock for the whole batch, so admin
  // sees all of it or none of it. Admin can list these services before the I/O threads route
  // to them, since the views are installed below.
  std::vector<std::string> addedServices;
  addedServices.reserve(staged.size());
  {
    auto table = services_.wlock();
    for (auto& [name, entry] : staged) {
      addedServices.push_back(name);
      table->emplace(std::move(name), std::move(entry));
    }
  }

  // Install new views on every I/O thread, making the services routable.
  std::vector<folly::Executor::KeepAlive<folly::EventBase>> ioKeepAlives;
  ioKeepAlives.reserve(ioEvbs_.size());
  for (auto* evb : ioEvbs_) {
    ioKeepAlives.push_back(folly::getKeepAliveToken(evb));
  }
  co_await installServiceViewsAsync(std::move(ioKeepAlives));

  co_return AddResult{std::move(addedServices), std::move(serviceErrors)};
}

folly::coro::Task<MoqxRelayContext::StageResult>
MoqxRelayContext::stageService(const std::string& name, const config::ServiceConfig& config) {
  // Verifiers first, so a bad CA is rejected before the relay's thread starts.
  auto verifiers = buildUpstreamVerifiers(config);
  if (verifiers.hasError()) {
    co_return folly::makeUnexpected(std::move(verifiers.error()));
  }
  try {
    auto entry = prepareService(config, std::move(*verifiers));
    entry->peering->setAccessLog(accessLog_, name);
    // Before any session can reach the service.
    if (trackStats_) {
      std::vector<folly::Executor*> execs(ioEvbs_.begin(), ioEvbs_.end());
      if (auto* relayExec = entry->relay->getRelayExec()) {
        execs.push_back(relayExec);
      }
      co_await entry->relay->trackStatsRegistry().bindAllAsync(std::move(execs));
    }
    co_return std::move(entry);
  } catch (const std::exception& ex) {
    co_return folly::makeUnexpected(std::string(ex.what()));
  }
}

std::unique_ptr<MoqxRelayContext::ServiceEntry> MoqxRelayContext::prepareService(
    const config::ServiceConfig& svc,
    UpstreamVerifiers verifiers
) const {
  // The relay's own thread, or none in single-thread mode. Local forwarders need a relay
  // EventBase; without one they stay off.
  auto relayThread =
      useRelayThread_ ? std::make_unique<folly::ScopedEventBaseThread>("moqx-relay") : nullptr;
  auto* evb = relayThread ? relayThread->getEventBase() : nullptr;
  auto relay = std::make_shared<MoqxRelay>(
      svc.cache,
      relayID_,
      evb ? std::make_shared<moxygen::MoQFollyExecutorImpl>(evb) : nullptr,
      useLocalForwarders_ && evb != nullptr,
      MoqxRelay::kDefaultMaxDeselected,
      MoqxRelay::kDefaultIdleTimeout,
      MoqxRelay::kDefaultActivityThreshold
  );
  auto peering =
      std::make_unique<MoqtRelayBackend>(relay, svc, getRelayHopID(), std::move(verifiers));
  relay->setPeering(peering.get());
  relay->setReciprocalPeerHandler(peering->reciprocalMoqtPeerHandler());
  return std::make_unique<ServiceEntry>(
      svc,
      std::move(relayThread),
      std::move(peering),
      std::move(relay),
      std::make_shared<const auth::AuthTokenVerifier>(svc.auth)
  );
}

void MoqxRelayContext::setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry) {
  statsRegistry_ = std::move(registry);
}

// Relay chaining requires draft 16+ for wildcard subscribeNamespace and
// NAMESPACE messages on the bidi stream. Connections negotiating an earlier
// draft will not receive namespace announcements from the upstream relay.
std::shared_ptr<fizz::CertificateVerifier> makeUpstreamVerifier(const config::UpstreamTlsConfig& tls
) {
  if (tls.insecure) {
    return std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>();
  }
  if (!tls.caCertFile) {
    return nullptr; // nullptr = fizz uses system CAs
  }
  std::unique_ptr<fizz::DefaultCertificateVerifier> verifier;
  fizz::Error err;
  auto status = fizz::Status::Fail;
  try {
    status = fizz::DefaultCertificateVerifier::createFromCAFile(
        verifier,
        err,
        fizz::VerificationContext::Client,
        *tls.caCertFile
    );
  } catch (const std::exception& e) {
    XLOG(WARN) << "upstream.tls.ca_cert: " << e.what();
  }
  if (status != fizz::Status::Success) {
    throw std::runtime_error("upstream.tls.ca_cert: cannot load " + *tls.caCertFile);
  }
  return verifier;
}

folly::Expected<UpstreamVerifiers, std::string>
buildUpstreamVerifiers(const config::ServiceConfig& svc) {
  UpstreamVerifiers out;
  const auto configs = MoqtRelayBackend::upstreamConfigs(svc);
  out.reserve(configs.size());
  for (size_t i = 0; i < configs.size(); ++i) {
    try {
      out.push_back(makeUpstreamVerifier(configs[i].tls));
    } catch (const std::exception& e) {
      // The index and reason only: the URL can carry a private query value, and this message
      // reaches reload logs and HTTP responses. The caller adds the service name.
      return folly::makeUnexpected("upstreams[" + std::to_string(i) + "]: " + e.what());
    }
  }
  return out;
}

void MoqxRelayContext::initUpstreams(folly::EventBase* workerEvb) {
  XCHECK(workerEvb) << "initUpstreams: workerEvb must not be null";
  workerEvb_ = workerEvb;
  for (auto& [name, entry] : servicesUnlocked()) {
    entry->peering->start(workerEvb);
  }
}

void MoqxRelayContext::stop() {
  for (auto& [name, entry] : servicesUnlocked()) {
    entry->peering->stop();
  }
}

void MoqxRelayContext::join() {
  for (auto& [name, entry] : servicesUnlocked()) {
    entry->peering->join();
  }
}

namespace {
// This should be sufficient to ensure all cross-exec messages run at teardown,
// but can be increased if necessary.
constexpr int kShutdownDrainRounds = 10;
} // namespace

void MoqxRelayContext::drainExecs(
    const std::vector<folly::Executor::KeepAlive<folly::EventBase>>& ioEvbs
) {
  std::vector<folly::Executor*> execs;
  execs.reserve(ioEvbs.size() + servicesUnlocked().size());
  for (const auto& ka : ioEvbs) {
    execs.push_back(ka.get());
  }
  for (auto& [name, entry] : servicesUnlocked()) {
    // Null in single-thread mode, where relay state runs on the io threads.
    if (auto* relayExec = entry->relay->getRelayExec()) {
      execs.push_back(relayExec);
    }
    for (auto* exec : entry->peering->executors()) {
      execs.push_back(exec);
    }
  }

  for (int round = 0; round < kShutdownDrainRounds; ++round) {
    std::vector<folly::SemiFuture<folly::Unit>> pending;
    pending.reserve(execs.size());
    for (auto* exec : execs) {
      pending.push_back(folly::via(exec, [] {}).semi());
    }
    folly::collectAll(std::move(pending)).get();
  }

  // Once the IO threads stop, releasing a leftover handle would post to a freed executor.
  // Reads the table unlocked on purpose: main is its only writer.
  if constexpr (folly::kIsDebug) {
    for (auto& [name, entry] : servicesUnlocked()) {
      auto* exec = entry->relay->getRelayExec();
      if (!exec && execs.empty()) {
        continue;
      }
      folly::via(
          exec ? exec : execs.front(),
          [relay = entry->relay, peering = entry->peering.get(), name = name] {
            XCHECK(!relay->holdsSessionHandles() && !peering->holdsSessionHandles())
                << "relay " << name << " still holds session handles";
          }
      ).get();
    }
  }
}

folly::coro::Task<folly::Expected<size_t, MoqxRelayContext::PurgeError>>
MoqxRelayContext::purgeCache(
    std::string_view serviceName,
    std::optional<moxygen::FullTrackName> ftn,
    std::optional<moxygen::TrackNamespace> ns
) {
  XCHECK(workerEvb_) << "purgeCache: initUpstreams must run first";
  auto services = snapshotServices(serviceName);
  if (serviceName.empty()) {
    if (services.size() != 1) {
      co_return folly::makeUnexpected(PurgeError::ServiceRequired);
    }
  } else if (services.empty()) {
    co_return folly::makeUnexpected(PurgeError::UnknownService);
  }
  auto& service = services.front();

  auto purgeOn = [](std::shared_ptr<MoqxRelay> relay,
                    std::optional<moxygen::FullTrackName> ftn,
                    std::optional<moxygen::TrackNamespace> ns) -> folly::coro::Task<size_t> {
    if (ftn) {
      co_return relay->purge(*ftn);
    }
    if (ns) {
      co_return relay->purge(*ns);
    }
    co_return relay->purge();
  };
  XLOG(DBG1) << "Purging service: " << service.name;
  // Config allows a null relay exec only with threads==1, where the worker EVB owns the cache.
  auto* exec = service.relay->getRelayExec();
  co_return co_await folly::coro::co_withExecutor(
      exec ? exec : static_cast<folly::Executor*>(workerEvb_),
      purgeOn(service.relay, std::move(ftn), std::move(ns))
  );
}

void MoqxRelayContext::initThreadStatsCollectors(
    folly::IOThreadPoolExecutor& ioExecutor,
    bool initTrackStats
) {
  XCHECK(statsRegistry_) << "initThreadStatsCollectors: setStatsRegistry must run first";
  trackStats_ = initTrackStats;
  std::vector<folly::Executor*> ioExecs;
  for (auto& ka : ioExecutor.getAllEventBases()) {
    auto* evb = ka.get();
    ioExecs.push_back(evb);
    auto collector = stats::MoQStatsCollector::create_moq_stats_collector(statsRegistry_);
    collector->setExecutor(evb);
    statsCollectors_.push_back(collector);
    // Bind on the owning thread; blocks so every thread is bound before serving.
    evb->runInEventBaseThreadAndWait([this, collector] { *tlStatsCollector_ = collector; });
  }

  if (!initTrackStats) {
    return;
  }
  for (auto& [name, entry] : servicesUnlocked()) {
    auto execs = ioExecs;
    if (auto* relayExec = entry->relay->getRelayExec()) {
      execs.push_back(relayExec);
    }
    entry->relay->trackStatsRegistry().bindAll(execs);
  }
}

void MoqxRelayContext::onNewSession(
    const ListenerMatcher& listener,
    std::shared_ptr<MoQSession> clientSession
) {
  auto& collector = *tlStatsCollector_;
  if (collector) {
    clientSession->setPublisherStatsCallback(collector->publisherCallback());
    clientSession->setSubscriberStatsCallback(collector->subscriberCallback());
    collector->onSessionStart();
  }
  if (accessLog_) {
    if (auto* session = dynamic_cast<MoqxRelaySession*>(clientSession.get())) {
      auto context = std::make_shared<logging::AccessLogSessionContext>(
          accessLog_,
          logging::AccessLogOpenedBy::Peer
      );
      // Only a WebTransport session has a path before CLIENT_SETUP.
      std::optional<std::string_view> matchedName;
      if (!clientSession->getPath().empty()) {
        matchedName = listener.match(clientSession->getAuthority(), clientSession->getPath());
      }
      context->setup(
          logging::accessLogSource(clientSession, {}, session->localAddress()),
          logging::accessLogSetup(
              *clientSession,
              std::string(matchedName.value_or("")),
              std::string(logging::kAccessLogParticipant)
          )
      );
      session->setAccessLogContext(std::move(context));
    }
  }
}

void MoqxRelayContext::setAccessLog(std::shared_ptr<logging::AccessLog> accessLog) {
  accessLog_ = accessLog->enabled() ? std::move(accessLog) : nullptr;
  for (auto& [name, entry] : servicesUnlocked()) {
    entry->peering->setAccessLog(accessLog_, name);
  }
}

void MoqxRelayContext::onSetupRejected(
    const ListenerMatcher& listener,
    const std::shared_ptr<MoQSession>& session,
    SessionCloseErrorCode error
) {
  if (auto accessLogContext = MoqxRelaySession::accessLogContextOf(*session)) {
    auto matchedName = listener.match(session->getAuthority(), session->getPath());
    accessLogContext->update(logging::accessLogSetup(
        *session,
        std::string(matchedName.value_or("")),
        std::string(logging::kAccessLogParticipant)
    ));
    accessLogContext->writeSetup(logging::AccessLogStatus::Rejected, folly::to_underlying(error));
  }
}

MoqxRelayContext::ListenerMatcher MoqxRelayContext::listenerMatcher(std::string_view listenerName
) const {
  return ListenerMatcher(std::string(listenerName), this);
}

std::optional<std::string_view>
MoqxRelayContext::ListenerMatcher::match(std::string_view authority, std::string_view path) const {
  const auto* matcher = current();
  if (!matcher) {
    return std::nullopt;
  }
  return matcher->match(authority, path);
}

const ServiceMatcher* MoqxRelayContext::ListenerMatcher::current() const {
  const auto& view = *ctx_->tlServiceView_;
  if (!view) {
    return nullptr;
  }
  auto it = view->listenerMatchers.find(name_);
  return it == view->listenerMatchers.end() ? nullptr : &it->second;
}

void MoqxRelayContext::onSessionEnd(std::shared_ptr<MoQSession> session) {
  if (auto& collector = *tlStatsCollector_) {
    collector->onSessionEnd();
  }
  if (auto accessLogContext = MoqxRelaySession::accessLogContextOf(*session)) {
    accessLogContext->writeSessionEnd(logging::accessLogCloseCode(*session));
  }
  XDCHECK(onExecutor(session->getExecutor())) << "teardown off the session's executor";
  // The relay chosen at SETUP, not a fresh match: a service added since may match now.
  if (auto relay = MoqxRelaySession::takeRelay(*session)) {
    runOnExec(relay->getRelayExec(), [relay, sessionId = session->sessionId()] {
      relay->onSessionEnd(sessionId);
    });
  }
  // Per-session auth state lives on the session's AuthFilter and is released
  // when the session drops it.
}

folly::Expected<folly::Unit, SessionCloseErrorCode> MoqxRelayContext::validateAuthority(
    const ListenerMatcher& listener,
    const ClientSetup& clientSetup,
    uint64_t /*negotiatedVersion*/,
    std::shared_ptr<MoQSession> session
) {
  // Match service by authority + path
  auto matchedName = listener.match(session->getAuthority(), session->getPath());
  auto accessLogContext = MoqxRelaySession::accessLogContextOf(*session);
  if (accessLogContext) {
    accessLogContext->update(logging::accessLogSetup(
        *session,
        std::string(matchedName.value_or("")),
        std::string(accessLogPeerClass(clientSetup))
    ));
  }
  auto result = authorizeSession(listener, clientSetup, session, matchedName, accessLogContext);
  if (accessLogContext) {
    if (result.hasValue()) {
      accessLogContext->writeSetup(logging::AccessLogStatus::Ok);
    } else {
      accessLogContext->writeSetup(
          logging::AccessLogStatus::Rejected,
          folly::to_underlying(result.error())
      );
    }
  }
  return result;
}

folly::Expected<folly::Unit, SessionCloseErrorCode> MoqxRelayContext::authorizeSession(
    const ListenerMatcher& listener,
    const ClientSetup& clientSetup,
    const std::shared_ptr<MoQSession>& session,
    std::optional<std::string_view> matchedName,
    std::shared_ptr<logging::AccessLogSessionContext> accessLogContext
) {
  const auto& authority = session->getAuthority();
  const auto& path = session->getPath();
  if (!matchedName) {
    XLOG(ERR) << "No service matched on listener '" << listener.name()
              << "' authority=" << authority << " path=" << path;
    return folly::makeUnexpected(SessionCloseErrorCode::INVALID_AUTHORITY);
  }

  // Route: verify the setup token, then install the session's filter handlers.
  // createPublisher/SubscriberFilter wraps the relay in cross-exec filters when
  // the service runs on a dedicated relay thread.
  const auto& view = *tlServiceView_;
  XCHECK(view) << "No service view installed for the current thread";
  auto it = view->services.find(*matchedName);
  XCHECK(it != view->services.end())
      << "Service '" << *matchedName << "' matched but no entry found";
  auto& entry = *it->second;
  auto grants = auth::authenticateSetup(*entry.verifier, clientSetup.params);
  if (grants.hasError()) {
    XLOG(ERR) << "Authorization failed on listener '" << listener.name()
              << "' authority=" << authority << " path=" << path
              << " reason=" << auth::toString(grants.error());
    switch (grants.error()) {
    case auth::AuthError::Expired:
      return folly::makeUnexpected(SessionCloseErrorCode::EXPIRED_AUTH_TOKEN);
    case auth::AuthError::Malformed:
      return folly::makeUnexpected(SessionCloseErrorCode::MALFORMED_AUTH_TOKEN);
    case auth::AuthError::BadSignature:
    case auth::AuthError::Forbidden:
    case auth::AuthError::Missing:
    case auth::AuthError::WrongTokenType:
    case auth::AuthError::TooManyTokens:
      return folly::makeUnexpected(SessionCloseErrorCode::UNAUTHORIZED);
    }
    return folly::makeUnexpected(SessionCloseErrorCode::UNAUTHORIZED);
  }
  // Wrap the relay's handlers in auth filters when grants are present (auth on);
  // a null grants pointer means auth is disabled, so install the relay directly.
  std::shared_ptr<Publisher> pub = entry.relay->createPublisherFilter();
  std::shared_ptr<Subscriber> sub = entry.relay->createSubscriberFilter();
  if (grants.value()) {
    pub = std::make_shared<AuthPublisherFilter>(
        std::move(pub),
        entry.verifier,
        grants.value(),
        entry.peering->reciprocalMoqtPeerHandler()
    );
    sub = std::make_shared<AuthSubscriberFilter>(std::move(sub), entry.verifier, grants.value());
  }
  auto participant = std::make_shared<SessionParticipant>(
      std::move(pub),
      std::move(sub),
      entry.relay->getRelayExec(),
      entry.peering.get(),
      std::move(accessLogContext)
  );
  session->setPublishHandler(participant);
  session->setSubscribeHandler(std::move(participant));
  auto settings = session->getMoqSettings();
  settings.bufferingThresholds.perSubscription = config::subscriptionBufferBytes(entry.config);
  session->setMoqSettings(settings);
  XDCHECK(onExecutor(session->getExecutor())) << "SETUP off the session's executor";
  // Last step before success, so a failed SETUP never records a service.
  if (auto* accepted = dynamic_cast<MoqxRelaySession*>(session.get())) {
    accepted->bindRelay(entry.relay);
  }
  return folly::unit;
}

folly::coro::Task<MoqxRelayContext::TrackMetricsResult> MoqxRelayContext::aggregateTrackMetrics(
    std::string serviceName,
    TrackNamespace nsPrefix,
    std::optional<std::string> trackName,
    size_t limit
) const {
  const auto services = snapshotServices(serviceName);

  auto matchOn = [](std::shared_ptr<MoqxRelay> relay,
                    const TrackNamespace& ns,
                    const std::string* track,
                    size_t limit) -> folly::coro::Task<MoqxRelay::TrackMatch> {
    co_return relay->matchTracks(ns, track, limit);
  };

  std::vector<folly::coro::TaskWithExecutor<MoqxRelay::TrackMatch>> matchTasks;
  matchTasks.reserve(services.size());
  for (const auto& service : services) {
    // registry_ lives on the relay exec when there is one. Without one, config
    // forces threads==1, so the worker EVB is that single io thread.
    auto* exec = service.relay->getRelayExec();
    matchTasks.push_back(folly::coro::co_withExecutor(
        exec ? exec : static_cast<folly::Executor*>(workerEvb_),
        matchOn(service.relay, nsPrefix, trackName ? &*trackName : nullptr, limit)
    ));
  }

  TrackMetricsResult result;
  // matches[i] belongs to services[i].
  const auto matches = co_await folly::coro::collectAllRange(std::move(matchTasks));
  for (const auto& match : matches) {
    result.matched += match.matched;
  }

  if (result.matched > limit) {
    co_return result;
  }

  // A service with no matches would cost one executor hop per thread for an
  // empty result, so it contributes no task and no name.
  std::vector<std::string> counted;
  std::vector<folly::coro::Task<stats::TrackCountersMap>> countTasks;
  counted.reserve(services.size());
  countTasks.reserve(services.size());
  for (size_t i = 0; i < services.size(); ++i) {
    if (matches[i].keys.empty()) {
      continue;
    }
    counted.push_back(services[i].name);
    countTasks.push_back(services[i].relay->trackStatsRegistry().aggregateAsync(matches[i].keys));
  }

  auto counters = co_await folly::coro::collectAllRange(std::move(countTasks));
  for (size_t i = 0; i < counted.size(); ++i) {
    for (auto& [ftn, trackCounters] : counters[i]) {
      result.tracks.push_back({counted[i], ftn, trackCounters});
    }
  }
  co_return result;
}

namespace {

std::string_view linkStateName(PeerLink::State state) {
  switch (state) {
  case PeerLink::State::Connected:
    return "connected";
  case PeerLink::State::Connecting:
    return "connecting";
  case PeerLink::State::Disconnected:
    return "disconnected";
  }
  return "unknown";
}

// Reports the service's accepted links as /state's downstream_peers, and its dialed links as
// upstream or upstreams.
folly::coro::Task<void> reportPeers(
    const PeeringBackend& peering,
    bool upstreamList,
    RelayContextVisitor& visitor,
    RelayStateVisitor& relayVisitor
) {
  struct Collect : PeerVisitor {
    std::vector<PeerLink> accepted;
    std::vector<RelayContextVisitor::UpstreamState> upstreams;
    void onPeer(const PeerLink& link) override {
      if (link.direction == PeerLink::Direction::Accepted) {
        accepted.push_back(link);
      } else {
        upstreams.push_back({link.address, std::string(linkStateName(link.state))});
      }
    }
  } collect;
  co_await peering.visitPeers(collect);
  relayVisitor.onPeersBegin();
  for (const auto& link : collect.accepted) {
    relayVisitor.onPeer(link.address, link.authority, link.relayID, link.listener);
  }
  relayVisitor.onPeersEnd();
  if (collect.upstreams.empty()) {
    co_return;
  }
  if (upstreamList) {
    visitor.onServiceUpstreams(collect.upstreams);
  } else {
    visitor.onServiceUpstream(collect.upstreams.front().url, collect.upstreams.front().state);
  }
}

// No suspension inside, so holding the visitor by pointer across the call is
// safe: the caller's frame outlives it.
folly::coro::Task<void> dumpOnOwner(std::shared_ptr<MoqxRelay> relay, RelayStateVisitor* visitor) {
  relay->dumpState(*visitor);
  co_return;
}

} // namespace

folly::coro::Task<void> MoqxRelayContext::dumpState(RelayContextVisitor& visitor) const {
  XCHECK(workerEvb_) << "dumpState: initUpstreams must run first";

  int64_t activeSessions = 0;
  if (statsRegistry_) {
    activeSessions = (co_await statsRegistry_->aggregateAsync()).moqActiveSessions;
  }
  visitor.onRelayBegin(relayID_, activeSessions);

  // Copied before the first hop below; the lock is not held across it.
  auto services = snapshotServices();

  for (auto& service : services) {
    if (!visitor.alive()) {
      break;
    }
    RelayStateVisitor& rv = visitor.onServiceBegin(service.name);
    // registry_ lives on the relay exec when there is one; without one, config
    // forces threads==1, so the worker EVB is that single io thread.
    auto* exec = service.relay->getRelayExec();
    co_await folly::coro::co_withExecutor(
        exec ? exec : static_cast<folly::Executor*>(workerEvb_),
        dumpOnOwner(service.relay, &rv)
    );
    co_await reportPeers(*service.peering, service.upstreamList, visitor, rv);
    visitor.onServiceEnd();
  }
  visitor.onRelayEnd();
}

std::vector<MoqxRelayContext::ServiceRef> MoqxRelayContext::snapshotServices(std::string_view name
) const {
  std::vector<ServiceRef> out;
  auto table = services_.rlock();
  auto add = [&](const std::string& serviceName, const ServiceEntry& entry) {
    out.push_back({serviceName, entry.relay, entry.peering.get(), !entry.config.upstreams.empty()});
  };
  if (!name.empty()) {
    if (auto it = table->find(name); it != table->end()) {
      add(it->first, *it->second);
    }
    return out;
  }
  out.reserve(table->size());
  for (const auto& [serviceName, entry] : *table) {
    add(serviceName, *entry);
  }
  return out;
}

std::unique_ptr<MoqxRelayContext::ThreadServiceView> MoqxRelayContext::buildView() const {
  auto view = std::make_unique<ThreadServiceView>();
  folly::F14FastMap<std::string, config::ServiceConfig> configs;
  for (const auto& [name, entry] : servicesUnlocked()) {
    configs.emplace(name, entry->config);
    view->services.emplace(name, entry.get());
  }
  // try_emplace skips a listener that is already present, so each matcher is built once.
  for (const auto& [name, entry] : servicesUnlocked()) {
    for (const auto& listener : entry->config.listeners) {
      view->listenerMatchers.try_emplace(listener, configs, listener);
    }
  }
  return view;
}

void MoqxRelayContext::installServiceViews(
    const std::vector<folly::Executor::KeepAlive<folly::EventBase>>& evbs
) {
  ioEvbs_.clear();
  for (const auto& ka : evbs) {
    ioEvbs_.push_back(ka.get());
  }
  folly::coro::blockingWait(installServiceViewsAsync(evbs));
}

folly::coro::Task<void> MoqxRelayContext::installServiceViewsAsync(
    std::vector<folly::Executor::KeepAlive<folly::EventBase>> evbs
) {
  std::vector<folly::Executor::KeepAlive<>> execs;
  execs.reserve(evbs.size());
  std::vector<std::unique_ptr<ThreadServiceView>> views;
  views.reserve(evbs.size());
  for (const auto& evb : evbs) {
    // Waiting on our own loop would deadlock. A loop that has not started yet is fine.
    XCHECK(!evb->inRunningEventBaseThread())
        << "installServiceViews: must not be called from a target EventBase's own thread";
    views.push_back(buildView());
    execs.push_back(evb);
  }
  co_await openmoq::moqx::forEachExec<folly::Unit>(
      std::move(execs),
      std::move(views),
      [this](std::unique_ptr<ThreadServiceView> view) { return swapView(std::move(view)); }
  );
}

folly::coro::Task<folly::Unit> MoqxRelayContext::swapView(std::unique_ptr<ThreadServiceView> view) {
  *tlServiceView_ = std::move(view);
  co_return folly::unit;
}

} // namespace openmoq::moqx
