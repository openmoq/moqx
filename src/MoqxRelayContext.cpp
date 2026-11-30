/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayContext.h"
#include "MoqxRelaySession.h"
#include "logging/access/AccessLogSessionContext.h"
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
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>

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
  std::vector<folly::EventBase*> evbs;
  if (useRelayThread && !services.empty()) {
    evbs = acquireRelayEvbs(services.size());
  }
  size_t i = 0;
  for (const auto& [name, svc] : services) {
    addService(name, svc, evbs.empty() ? nullptr : evbs[i++]);
  }

  // The constructing thread reads its view directly (pico constructors, tests);
  // other threads get theirs from installServiceViews().
  *tlServiceView_ = buildView();
}

std::vector<folly::EventBase*> MoqxRelayContext::acquireRelayEvbs(size_t k) {
  if (!useRelayThread_) {
    return std::vector<folly::EventBase*>(k, nullptr);
  }
  auto unused = [this] {
    auto out = std::vector<folly::EventBase*>();
    if (relayThreadPool_) {
      for (const auto& ka : relayThreadPool_->getAllEventBases()) {
        if (!inUseRelayEvbs_.contains(ka.get())) {
          out.push_back(ka.get());
        }
      }
    }
    return out;
  };

  auto evbs = unused();
  if (evbs.size() < k) {
    const auto need = k - evbs.size();
    if (!relayThreadPool_) {
      relayThreadPool_ = std::make_unique<folly::IOThreadPoolExecutor>(
          need,
          std::make_shared<folly::NamedThreadFactory>("moqx-relay")
      );
    } else {
      relayThreadPool_->setNumThreads(relayThreadPool_->numThreads() + need);
    }
    evbs = unused();
  }

  XCHECK(evbs.size() >= k) << "Failed to acquire enough relay EventBases";
  evbs.resize(k);
  inUseRelayEvbs_.insert(evbs.begin(), evbs.end());
  return evbs;
}

void MoqxRelayContext::releaseRelayEvb(folly::EventBase* evb) {
  inUseRelayEvbs_.erase(evb);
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

void MoqxRelayContext::addService(
    const std::string& name,
    const config::ServiceConfig& svc,
    folly::EventBase* evb
) {
  services_.emplace(name, prepareService(svc, evb, std::nullopt));
}

folly::coro::Task<MoqxRelayContext::AddResult>
MoqxRelayContext::addServicesAsync(std::vector<NewService> services, ReloadTargets targets) {
  // Preconditions: reload runs after initUpstreams.
  XCHECK(targets.io) << "IO targets must be provided";
  XCHECK(workerEvb_) << "initUpstreams must run first";

  std::vector<ServiceError> serviceErrors;
  serviceErrors.reserve(services.size());
  std::vector<Staged> staged;
  staged.reserve(services.size());

  // Called after each suspension that precedes the commit point. If cancelled, discards the
  // whole batch and returns true. The lambda outlives every coroutine it creates.
  const auto cancelToken = co_await folly::coro::co_current_cancellation_token;
  auto backOutIfCancelled = [&]() -> folly::coro::Task<bool> {
    if (!cancelToken.isCancellationRequested()) {
      co_return false;
    }
    for (auto& s : staged) {
      co_await discardStaged(std::move(s));
      releaseRelayEvb(s.evb);
    }
    staged.clear();
    co_return true;
  };

  // Each step marks failures with `errored` and cleans them up at the failure site; this then
  // removes them, so a service left in `staged` has passed every earlier step.
  auto dropFailed = [&] {
    std::erase_if(staged, [&](Staged& s) {
      if (!s.errored)
        return false;
      releaseRelayEvb(s.evb);
      return true;
    });
  };

  // Reject names that are taken, then build upstream verifiers, so a bad name or CA is rejected
  // before any thread or dial. The first of a duplicated name in the batch wins.
  folly::F14FastSet<std::string> batchNames;
  for (auto& service : services) {
    if (services_.contains(service.name)) {
      serviceErrors.push_back({service.name, "service already exists"});
      continue;
    }
    if (!batchNames.insert(service.name).second) {
      serviceErrors.push_back({service.name, "duplicate service name in batch"});
      continue;
    }
    auto result = buildUpstreamVerifiers(service.config);
    if (!result.hasValue()) {
      serviceErrors.push_back({service.name, result.error()});
      continue;
    }
    staged.push_back(
        {.name = std::move(service.name),
         .config = std::move(service.config),
         .verifiers = std::move(*result)}
    );
  }

  if (staged.empty()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  // Acquire one relay EventBase per surviving service, growing the pool only if needed.
  auto evbs = acquireRelayEvbs(staged.size());
  for (size_t i = 0; i < staged.size(); ++i) {
    staged[i].evb = evbs[i];
  }
  // Prepare each service (relay, backend, auth) without starting anything.
  for (auto& s : staged) {
    try {
      s.entry = prepareService(s.config, s.evb, std::move(s.verifiers));
      s.entry->peering->setAccessLog(accessLog_, s.name);
    } catch (const std::exception& ex) {
      s.errored = true;
      serviceErrors.push_back({s.name, ex.what()});
    }
  }
  dropFailed();

  // Bind track stats for all services in parallel, before any session can reach them.
  if (!staged.empty() && targets.trackStats) {
    std::vector<folly::Executor*> ioExecs;
    for (const auto& ka : targets.io->getAllEventBases()) {
      ioExecs.push_back(ka.get());
    }
    std::vector<folly::coro::Task<void>> binds;
    binds.reserve(staged.size());
    for (auto& s : staged) {
      auto execs = ioExecs;
      if (auto* relayExec = s.entry->relay->getRelayExec()) {
        execs.push_back(relayExec);
      }
      binds.push_back(s.entry->relay->trackStatsRegistry().bindAllAsync(std::move(execs)));
    }
    auto results = co_await folly::coro::collectAllTryRange(std::move(binds));
    for (size_t i = 0; i < results.size(); ++i) {
      if (results[i].hasException()) {
        serviceErrors.push_back({staged[i].name, results[i].exception().what().toStdString()});
        staged[i].errored = true;
      }
    }
  }
  dropFailed();

  if (staged.empty()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  // Before any backend dials upstream.
  if (co_await backOutIfCancelled()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  services_.reserve(services_.size() + staged.size());

  // Start the backends (the last fallible step); a failed one is discarded.
  for (auto& s : staged) {
    try {
      s.started = true;
      s.entry->peering->start(workerEvb_);
    } catch (const std::exception& ex) {
      s.errored = true;
      serviceErrors.push_back({s.name, ex.what()});
    }
    if (s.errored) {
      co_await discardStaged(std::move(s));
    }
  }
  dropFailed();

  if (staged.empty()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  // Nothing is routable yet, so a cancelled reload (shutdown) can still back out cleanly.
  if (co_await backOutIfCancelled()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  // Past this point nothing aborts: entries enter the table first, so no view points at an
  // absent entry, and each view swap cannot fail.
  std::vector<std::string> addedServices;
  for (auto& s : staged) {
    services_.emplace(s.name, std::move(s.entry));
    addedServices.push_back(s.name);
  }

  // Install new views on every I/O thread and admin, making the services routable.
  auto viewEvbs = targets.io->getAllEventBases();
  if (targets.admin) {
    viewEvbs.push_back(folly::getKeepAliveToken(targets.admin));
  }
  co_await installServiceViewsAsync(std::move(viewEvbs));

  co_return AddResult{std::move(addedServices), std::move(serviceErrors)};
}

namespace {
// This should be sufficient to ensure all cross-exec messages run at teardown,
// but can be increased if necessary.
constexpr int kShutdownDrainRounds = 10;
} // namespace

// Tears down a prepared service that will not be applied: stops its backend if started, lets
// work queued on its executors settle (it holds pointers into the entry), then destroys it.
folly::coro::Task<void> MoqxRelayContext::discardStaged(Staged s) {
  if (s.entry && s.started) {
    s.entry->peering->stop(); // cancels reconnect backoff; safe if some upstreams never started
  }

  std::vector<folly::Executor::KeepAlive<>> execs;
  if (s.evb) {
    execs.push_back(folly::getKeepAliveToken(s.evb));
  }
  if (s.entry) {
    for (auto* exec : s.entry->peering->executors()) {
      execs.push_back(folly::getKeepAliveToken(exec));
    }
  }
  if (s.started) {
    execs.push_back(folly::getKeepAliveToken(workerEvb_));
  }
  for (int round = 0; round < kShutdownDrainRounds; ++round) {
    co_await openmoq::moqx::forEachExec<folly::Unit>(
        execs,
        std::vector<folly::Unit>(execs.size()),
        [](folly::Unit u) -> folly::coro::Task<folly::Unit> { co_return folly::unit; }
    );
  }
  if (s.entry && s.started) {
    s.entry->peering->join();
  }
  s.entry.reset();
}

std::unique_ptr<MoqxRelayContext::ServiceEntry> MoqxRelayContext::prepareService(
    const config::ServiceConfig& svc,
    folly::EventBase* evb,
    std::optional<UpstreamVerifiers> verifiers
) const {
  auto relay = makeRelay(svc, evb);
  auto peering =
      std::make_unique<MoqtRelayBackend>(relay, svc, getRelayHopID(), std::move(verifiers));
  relay->setPeering(peering.get());
  relay->setReciprocalPeerHandler(peering->reciprocalMoqtPeerHandler());
  return std::make_unique<ServiceEntry>(
      svc,
      std::move(peering),
      std::move(relay),
      std::make_shared<const auth::AuthTokenVerifier>(svc.auth)
  );
}

std::shared_ptr<MoqxRelay>
MoqxRelayContext::makeRelay(const config::ServiceConfig& svc, folly::EventBase* evb) const {
  return std::make_shared<MoqxRelay>(
      svc.cache,
      relayID_,
      evb ? std::make_shared<moxygen::MoQFollyExecutorImpl>(evb) : nullptr,
      useLocalForwarders_ && evb != nullptr, // single-threaded mode wouldn't have an evb
      MoqxRelay::kDefaultMaxDeselected,
      MoqxRelay::kDefaultIdleTimeout,
      MoqxRelay::kDefaultActivityThreshold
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
      return folly::makeUnexpected(
          "upstreams[" + std::to_string(i) + "] (" + configs[i].url + "): " + e.what()
      );
    }
  }
  return out;
}

void MoqxRelayContext::initUpstreams(folly::EventBase* workerEvb) {
  XCHECK(workerEvb) << "initUpstreams: workerEvb must not be null";
  workerEvb_ = workerEvb;
  for (auto& [name, entry] : services_) {
    entry->peering->start(workerEvb);
  }
}

void MoqxRelayContext::stop() {
  for (auto& [name, entry] : services_) {
    entry->peering->stop();
  }
}

void MoqxRelayContext::join() {
  for (auto& [name, entry] : services_) {
    entry->peering->join();
  }
}

void MoqxRelayContext::drainExecs(
    const std::vector<folly::Executor::KeepAlive<folly::EventBase>>& ioEvbs
) {
  std::vector<folly::Executor*> execs;
  execs.reserve(ioEvbs.size() + services_.size());
  for (const auto& ka : ioEvbs) {
    execs.push_back(ka.get());
  }
  for (auto& [name, entry] : services_) {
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
  // Reads services_ directly on the main thread on purpose: it is the table's owner.
  if constexpr (folly::kIsDebug) {
    for (auto& [name, entry] : services_) {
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
  const auto& view = *tlServiceView_;
  XCHECK(view) << "No service view installed for the current thread";
  auto it = view->services.end();
  if (serviceName.empty()) {
    if (view->services.size() != 1) {
      co_return folly::makeUnexpected(PurgeError::ServiceRequired);
    }
    it = view->services.begin();
  } else {
    it = view->services.find(std::string(serviceName));
    if (it == view->services.end()) {
      co_return folly::makeUnexpected(PurgeError::UnknownService);
    }
  }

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
  XLOG(DBG1) << "Purging service: " << it->first;
  // Config allows a null relay exec only with threads==1, where the worker EVB owns the cache.
  auto* exec = it->second->relay->getRelayExec();
  co_return co_await folly::coro::co_withExecutor(
      exec ? exec : static_cast<folly::Executor*>(workerEvb_),
      purgeOn(it->second->relay, std::move(ftn), std::move(ns))
  );
}

void MoqxRelayContext::initThreadStatsCollectors(
    folly::IOThreadPoolExecutor& ioExecutor,
    bool initTrackStats
) {
  XCHECK(statsRegistry_) << "initThreadStatsCollectors: setStatsRegistry must run first";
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
  for (auto& [name, entry] : services_) {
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
          clientSession,
          std::string(matchedName.value_or("")),
          std::string(logging::kAccessLogParticipant),
          {},
          session->localAddress()
      );
      session->setAccessLogContext(std::move(context));
    }
  }
}

void MoqxRelayContext::setAccessLog(std::shared_ptr<logging::AccessLog> accessLog) {
  accessLog_ = accessLog->enabled() ? std::move(accessLog) : nullptr;
  for (auto& [name, entry] : services_) {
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
    accessLogContext->setService(*session, std::string(matchedName.value_or("")));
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

std::vector<std::string> MoqxRelayContext::ListenerMatcher::exactPaths() const {
  const auto* matcher = current();
  if (!matcher) {
    return {};
  }
  return matcher->allExactPaths();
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
    accessLogContext->writeSessionEnd(*session);
  }
  XDCHECK(onExecutor(session->getExecutor())) << "teardown off the session's executor";
  // The service chosen at SETUP, not a fresh match: a service added since may match now.
  if (auto service = MoqxRelaySession::serviceOf(*session); !service.empty()) {
    const auto& view = *tlServiceView_;
    XCHECK(view) << "No service view installed for the current thread";
    auto it = view->services.find(service);
    if (it == view->services.end()) {
      XLOG(DFATAL) << "Session bound to service '" << service << "' but the thread's view lacks it";
    } else {
      auto relay = it->second->relay;
      runOnExec(relay->getRelayExec(), [relay, sessionId = session->sessionId()] {
        relay->onSessionEnd(sessionId);
      });
    }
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
    accessLogContext->setService(*session, std::string(matchedName.value_or("")));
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
    accepted->bindService(*matchedName);
  }
  return folly::unit;
}

folly::coro::Task<MoqxRelayContext::TrackMetricsResult> MoqxRelayContext::aggregateTrackMetrics(
    std::string serviceName,
    TrackNamespace nsPrefix,
    std::optional<std::string> trackName,
    size_t limit
) const {
  const auto& view = *tlServiceView_;
  XCHECK(view) << "Service view must be installed for the current thread";
  struct Service {
    std::string name;
    std::shared_ptr<MoqxRelay> relay;
    MoqxRelay::TrackMatch match;
  };

  std::vector<Service> services;
  for (const auto& [name, entry] : view->services) {
    if (serviceName.empty() || name == serviceName) {
      services.push_back({name, entry->relay, {}});
    }
  }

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
  auto matches = co_await folly::coro::collectAllRange(std::move(matchTasks));
  for (size_t i = 0; i < services.size(); ++i) {
    result.matched += matches[i].matched;
    services[i].match = std::move(matches[i]);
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
  for (const auto& service : services) {
    if (service.match.keys.empty()) {
      continue;
    }
    counted.push_back(service.name);
    countTasks.push_back(service.relay->trackStatsRegistry().aggregateAsync(service.match.keys));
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

  auto& view = *tlServiceView_;
  XCHECK(view) << "Service view must be installed for the current thread";
  // Copied by value: the view is this thread's and must not be read after the first hop below.
  struct Service {
    std::string name;
    std::shared_ptr<MoqxRelay> relay;
    const PeeringBackend* peering;
    bool upstreamList; // the service configured an `upstreams` list
  };
  std::vector<Service> services;
  services.reserve(view->services.size());
  for (const auto& [name, entry] : view->services) {
    services.push_back(
        Service{name, entry->relay, entry->peering.get(), !entry->config.upstreams.empty()}
    );
  }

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

std::unique_ptr<MoqxRelayContext::ThreadServiceView> MoqxRelayContext::buildView() const {
  auto view = std::make_unique<ThreadServiceView>();
  folly::F14FastMap<std::string, config::ServiceConfig> configs;
  folly::F14FastSet<std::string> listeners;
  for (const auto& [name, entry] : services_) {
    configs.emplace(name, entry->config);
    view->services.emplace(name, entry.get());
    listeners.insert(entry->config.listeners.begin(), entry->config.listeners.end());
  }
  for (const auto& listener : listeners) {
    view->listenerMatchers.try_emplace(listener, configs, listener);
  }
  return view;
}

void MoqxRelayContext::installServiceViews(
    const std::vector<folly::Executor::KeepAlive<folly::EventBase>>& evbs
) {
  folly::coro::blockingWait(installServiceViewsAsync(evbs));
}

folly::coro::Task<void> MoqxRelayContext::installServiceViewsAsync(
    std::vector<folly::Executor::KeepAlive<folly::EventBase>> evbs
) {
  std::vector<folly::Executor::KeepAlive<>> execs;
  execs.reserve(evbs.size());
  std::vector<std::unique_ptr<ThreadServiceView>> views;
  views.reserve(evbs.size());
  for (size_t i = 0; i < evbs.size(); ++i) {
    // Waiting on our own loop would deadlock. A loop that has not started yet is fine.
    XCHECK(!evbs[i]->inRunningEventBaseThread())
        << "installServiceViews: must not be called from a target EventBase's own thread";
    views.push_back(buildView());
    execs.push_back(evbs[i]);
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
