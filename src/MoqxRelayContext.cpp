/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayContext.h"

#include "MoqxRelaySession.h"
#include "SessionUidExtension.h"
#include "analytics/ClientReportCollection.h"
#include "analytics/SessionTrackFilter.h"
#include "fabric/FabricBackend.h"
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

#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>
#include <moxygen/openmoq/extensions/TopTracksExtension.h>

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Collect.h>
#include <folly/coro/Error.h>
#include <folly/coro/Task.h>
#include <folly/futures/Future.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/xlog.h>

#include <algorithm>
#include <stdexcept>

using namespace moxygen;

namespace openmoq::moqx {

namespace {

ServiceDrain& drainOf(const MoqxRelayContext::ServiceEntry& entry) {
  return *entry.relay->drain();
}

// Sorted by name.
folly::coro::Task<std::vector<MoqxRelayContext::DrainStatus>>
statusOf(std::vector<MoqxRelayContext::ServiceEntry*> services, folly::CancellationToken stopped) {
  std::vector<folly::coro::Task<ServiceDrain::Status>> reads;
  reads.reserve(services.size());
  for (const auto* entry : services) {
    reads.push_back(drainOf(*entry).status());
  }
  auto collected = folly::coro::collectAllRange(std::move(reads));
  auto statuses = co_await std::move(collected);
  if (stopped.isCancellationRequested()) {
    co_yield folly::coro::co_stopped_may_throw;
  }
  std::vector<MoqxRelayContext::DrainStatus> out;
  out.reserve(services.size());
  for (size_t i = 0; i < services.size(); ++i) {
    out.push_back({services[i]->name, statuses[i]});
  }
  std::ranges::sort(out, {}, &MoqxRelayContext::DrainStatus::service);
  co_return out;
}

} // namespace

MoqxRelayContext::MoqxRelayContext(
    const folly::F14FastMap<std::string, config::ServiceConfig>& services,
    const std::string& relayID,
    bool useRelayThread,
    bool useLocalForwarders,
    std::optional<config::ClusterConfig> cluster,
    std::shared_ptr<FabricCore> fabric
)
    : relayID_(relayID), cluster_(cluster), useRelayThread_(useRelayThread),
      useLocalForwarders_(useLocalForwarders), fabric_(std::move(fabric)) {
  for (const auto& [name, svc] : services) {
    // A throw here unwinds the services built so far; none has been started.
    try {
      auto entry = prepareService(name, svc);
      services_.wlock()->emplace(name, std::move(entry));
    } catch (const std::exception& e) {
      throw std::runtime_error("service '" + name + "': " + e.what());
    }
  }

  // Lets tests route on the constructing thread; the I/O threads get theirs from
  // installServiceViews().
  *tlServiceView_ = buildView(*services_.rlock());
}

MoqxRelayContext::~MoqxRelayContext() {
  if (fabric_) {
    fabric_->disarm();
  }
}

folly::coro::Task<std::optional<fabric::FabricStatus>> MoqxRelayContext::fabricStatus() const {
  if (!fabric_) {
    co_return std::nullopt;
  }
  auto status = co_await fabric_->status();
  if (!status) {
    co_return std::nullopt;
  }
  {
    auto table = services_.rlock();
    for (const auto& [name, entry] : *table) {
      status->services.push_back({name, entry->config.scopeId});
    }
  }
  std::sort(status->services.begin(), status->services.end(), [](const auto& a, const auto& b) {
    return a.service < b.service;
  });
  co_return status;
}

folly::coro::Task<PeerAdminResult> MoqxRelayContext::executePeerAdminOp(PeerAdminOp op) {
  if (!fabric_) {
    co_return PeerAdminResult{
        .error = PeerAdminResult::Error::Unsupported,
        .peer = std::move(op.peer),
        .metric = op.metric,
        .message = "peering method is cluster"
    };
  }
  co_return co_await fabric_->execute(std::move(op));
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

  if (relayDrain_) {
    AddResult refused;
    for (const auto& [name, config] : newServices) {
      refused.errors.push_back({name, "the relay is draining"});
    }
    co_return refused;
  }

  // Stage every service in parallel (they only interleave while binding track stats). A service
  // that fails is dropped without affecting the others.
  std::vector<std::string> names;
  std::vector<folly::coro::Task<StageResult>> stages;
  names.reserve(newServices.size());
  stages.reserve(newServices.size());
  for (const auto& [name, config] : newServices) {
    XDCHECK(!services_.rlock()->contains(name)) << "service already exists: " << name;
    names.push_back(name);
    stages.push_back(stageService(name, config));
  }
  auto results = co_await folly::coro::collectAllRange(std::move(stages));

  std::vector<ServiceError> serviceErrors;
  std::vector<std::unique_ptr<ServiceEntry>> staged;
  for (size_t i = 0; i < results.size(); ++i) {
    if (results[i].hasError()) {
      serviceErrors.push_back({std::move(names[i]), std::move(results[i].error())});
    } else {
      staged.push_back(std::move(*results[i]));
    }
  }
  if (staged.empty()) {
    co_return AddResult{{}, std::move(serviceErrors)};
  }

  // Allocates before any backend starts, so the emplaces below cannot throw. Under the write lock
  // because a rehash moves entries that admin may be reading.
  services_.withWLock([&](auto& table) { table.reserve(table.size() + staged.size()); });

  // Start the backends. This must not throw and nothing below suspends before the commit, so
  // from here the batch cannot be backed out.
  for (auto& entry : staged) {
    entry->peering->start(workerEvb_);
  }

  // Past this point nothing aborts: entries enter the table first, so no view points at an
  // absent entry, and each view swap cannot fail. One write lock for the whole batch, so admin
  // sees all of it or none of it. Admin can list these services before the I/O threads route
  // to them, since the views are installed below.
  std::vector<std::string> addedServices;
  std::vector<ServiceEntry*> addedEntries;
  addedServices.reserve(staged.size());
  addedEntries.reserve(staged.size());
  {
    auto table = services_.wlock();
    for (auto& entry : staged) {
      addedServices.push_back(entry->name);
      addedEntries.push_back(entry.get());
      auto name = entry->name;
      table->emplace(std::move(name), std::move(entry));
    }
  }

  // The whole relay may have started draining while the services were staged. Before the views,
  // so that no session is served.
  if (relayDrain_) {
    auto begun = beginDrain(std::move(addedEntries), *relayDrain_);
    co_await std::move(begun);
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
  try {
    // A bad upstream CA throws here, after the relay's thread has started; unwinding joins it.
    auto entry = prepareService(name, config);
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

std::unique_ptr<MoqxRelayContext::ServiceEntry>
MoqxRelayContext::prepareService(const std::string& name, const config::ServiceConfig& svc) const {
  // The relay's own thread, or none in single-thread mode. Local forwarders need a relay
  // EventBase; without one they stay off.
  auto relayThread =
      useRelayThread_
          ? std::make_unique<folly::ScopedEventBaseThread>("moqx-r-" + name.substr(0, 8))
          : nullptr;
  auto* evb = relayThread ? relayThread->getEventBase() : nullptr;
  auto relay = std::make_shared<MoqxRelay>(
      MoqxRelay::Config{.cache = svc.cache, .activeTracks = svc.activeTracks},
      relayID_,
      evb ? std::make_shared<moxygen::MoQFollyExecutorImpl>(evb) : nullptr,
      useLocalForwarders_ && evb != nullptr,
      MoqxRelay::kDefaultMaxDeselected,
      MoqxRelay::kDefaultIdleTimeout,
      MoqxRelay::kDefaultActivityThreshold
  );
  std::unique_ptr<PeeringBackend> peering;
  if (fabric_) {
    if (svc.scopeId) {
      XLOG(INFO) << "service " << name << " peers over fabric in scope " << *svc.scopeId;
    } else {
      XLOG(INFO) << "service " << name << " has no scope_id and does not peer over fabric";
    }
  }
  if (fabric_ && svc.scopeId) {
    peering = std::make_unique<FabricBackend>(relay, fabric_, FabricAnnouncer::Scope{*svc.scopeId});
    relay->setPeering(peering.get());
  } else {
    auto moqt = std::make_unique<MoqtRelayBackend>(relay, svc, getRelayHopID());
    relay->setPeering(moqt.get());
    relay->setReciprocalPeerHandler(moqt->reciprocalMoqtPeerHandler());
    peering = std::move(moqt);
  }
  relay->setDrain(std::make_shared<ServiceDrain>(name));
  return std::make_unique<ServiceEntry>(
      name,
      svc,
      std::move(peering),
      std::move(relayThread),
      std::move(relay),
      std::make_shared<const auth::AuthTokenVerifier>(svc.auth)
  );
}

void MoqxRelayContext::setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry) {
  statsRegistry_ = std::move(registry);
}

void MoqxRelayContext::initUpstreams(folly::EventBase* workerEvb) {
  XCHECK(workerEvb) << "initUpstreams: workerEvb must not be null";
  workerEvb_ = workerEvb;
  if (fabric_) {
    // The node peers even when no service has a scope_id, so it can carry fabric traffic.
    // Every service's participant runs on this I/O thread, like an upstream session.
    fabric_->setWorker(std::make_shared<moxygen::MoQFollyExecutorImpl>(workerEvb));
    fabric_->arm();
  }
  for (auto* entry : entries()) {
    entry->peering->start(workerEvb);
  }
}

void MoqxRelayContext::stop() {
  stopping_.requestCancellation();
  for (auto* entry : entries()) {
    entry->peering->stop();
  }
}

void MoqxRelayContext::join() {
  for (auto* entry : entries()) {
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
  // Copied out so the lock is not held across the blocking waits below.
  const auto services = entries();
  std::vector<folly::Executor*> execs;
  execs.reserve(ioEvbs.size() + services.size());
  for (const auto& ka : ioEvbs) {
    execs.push_back(ka.get());
  }
  for (auto* entry : services) {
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
  if constexpr (folly::kIsDebug) {
    for (auto* entry : services) {
      auto* exec = entry->relay->getRelayExec();
      if (!exec && execs.empty()) {
        continue;
      }
      folly::via(
          exec ? exec : execs.front(),
          [relay = entry->relay, peering = entry->peering.get(), name = entry->name] {
            XCHECK(!relay->holdsSessionHandles() && !peering->holdsSessionHandles())
                << "relay " << name << " still holds session handles";
          }
      ).get();
    }
  }
}

folly::coro::Task<void>
MoqxRelayContext::beginDrain(std::vector<ServiceEntry*> services, DrainRequest request) {
  const auto stopped = stopping_.getToken();
  std::vector<folly::coro::Task<void>> begins;
  begins.reserve(services.size());
  for (auto* entry : services) {
    begins.push_back(drainOf(*entry).begin(ioEvbs_, request));
  }
  auto begun = folly::coro::collectAllRange(std::move(begins));
  co_await std::move(begun);
  if (stopped.isCancellationRequested()) {
    co_yield folly::coro::co_stopped_may_throw;
  }
}

folly::coro::Task<std::optional<std::vector<MoqxRelayContext::DrainStatus>>>
MoqxRelayContext::drain(std::string serviceName, DrainRequest request) {
  auto selected = entries();
  if (serviceName.empty()) {
    relayDrain_ = request;
  } else {
    std::erase_if(selected, [&](const auto* entry) { return entry->name != serviceName; });
    if (selected.empty()) {
      co_return std::nullopt;
    }
  }
  auto begun = beginDrain(selected, std::move(request));
  co_await std::move(begun);
  auto read = statusOf(std::move(selected), stopping_.getToken());
  co_return co_await std::move(read);
}

folly::coro::Task<void> MoqxRelayContext::drainForShutdown(DrainRequest request) {
  relayDrain_ = request;
  auto all = entries();
  auto begun = beginDrain(all, std::move(request));
  co_await std::move(begun);
  std::vector<folly::SemiFuture<folly::Unit>> drained;
  drained.reserve(all.size());
  for (auto* entry : all) {
    drained.push_back(drainOf(*entry).drained());
  }
  auto collected = folly::collectAll(std::move(drained));
  const auto results = co_await std::move(collected);
  // An I/O thread that exits first breaks its promise, and that is not a completed drain.
  for (const auto& result : results) {
    result.throwUnlessValue();
  }
}

folly::coro::Task<std::vector<MoqxRelayContext::DrainStatus>>
MoqxRelayContext::drainStatus() const {
  return statusOf(entries(), stopping_.getToken());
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
  for (auto* entry : entries()) {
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
  // Per session, since an extension's SETUP options cannot depend on the session.
  clientSession->addExtension(std::make_shared<SessionUidExtension>(clientSession->mlogSessionId())
  );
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
      const ServiceEntry* matched = nullptr;
      if (!clientSession->getPath().empty()) {
        matched = listener.match(clientSession->getAuthority(), clientSession->getPath());
      }
      context->setup(
          logging::accessLogSource(clientSession, {}, session->localAddress()),
          logging::accessLogSetup(
              *clientSession,
              matched ? matched->name : std::string(),
              std::string(logging::kAccessLogParticipant)
          )
      );
      session->setAccessLogContext(std::move(context));
    }
  }
}

void MoqxRelayContext::setAccessLog(std::shared_ptr<logging::AccessLog> accessLog) {
  accessLog_ = accessLog->enabled() ? std::move(accessLog) : nullptr;
  for (auto* entry : entries()) {
    entry->peering->setAccessLog(accessLog_, entry->name);
  }
}

void MoqxRelayContext::onSetupRejected(
    const ListenerMatcher& listener,
    const std::shared_ptr<MoQSession>& session,
    SessionCloseErrorCode error
) {
  if (auto accessLogContext = MoqxRelaySession::accessLogContextOf(*session)) {
    const auto* matched = listener.match(session->getAuthority(), session->getPath());
    accessLogContext->update(logging::accessLogSetup(
        *session,
        matched ? matched->name : std::string(),
        std::string(logging::kAccessLogParticipant)
    ));
    accessLogContext->writeSetup(logging::AccessLogStatus::Rejected, folly::to_underlying(error));
  }
}

MoqxRelayContext::ListenerMatcher MoqxRelayContext::listenerMatcher(std::string_view listenerName
) const {
  return ListenerMatcher(std::string(listenerName), this);
}

MoqxRelayContext::ServiceEntry*
MoqxRelayContext::ListenerMatcher::match(std::string_view authority, std::string_view path) const {
  const auto& view = *ctx_->tlServiceView_;
  if (!view) {
    return nullptr;
  }
  auto matcher = view->listenerMatchers.find(name_);
  if (matcher == view->listenerMatchers.end()) {
    return nullptr;
  }
  auto name = matcher->second.match(authority, path);
  if (!name) {
    return nullptr;
  }
  // The matcher and the table come from one build, so a matched name is always in the table.
  auto entry = view->services.find(*name);
  XCHECK(entry != view->services.end()) << "Service '" << *name << "' matched but has no entry";
  return entry->second;
}

void MoqxRelayContext::onSessionEnd(std::shared_ptr<MoQSession> session) {
  if (auto& collector = *tlStatsCollector_) {
    collector->onSessionEnd();
  }
  if (auto accessLogContext = MoqxRelaySession::accessLogContextOf(*session)) {
    accessLogContext->writeSessionEnd(logging::accessLogCloseCode(*session));
  }
  XDCHECK(onExecutor(session->getExecutor())) << "teardown off the session's executor";
  MoqxRelaySession::stopClientReports(*session);
  MoqxRelaySession::stopSessionReports(*session);
  // The relay chosen at SETUP, not a fresh match: a service added since may match now.
  if (auto relay = MoqxRelaySession::takeRelay(*session)) {
    // Only a MoqxRelaySession has a relay.
    if (auto* drain = relay->drain()) {
      drain->onSessionEnd(static_cast<MoqxRelaySession&>(*session));
    }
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
  auto* entry = listener.match(session->getAuthority(), session->getPath());
  auto accessLogContext = MoqxRelaySession::accessLogContextOf(*session);
  if (accessLogContext) {
    accessLogContext->update(logging::accessLogSetup(
        *session,
        entry ? entry->name : std::string(),
        std::string(accessLogPeerClass(clientSetup))
    ));
  }
  folly::Expected<folly::Unit, SessionCloseErrorCode> result;
  if (entry) {
    result = authorizeSession(listener, clientSetup, session, *entry, accessLogContext);
  } else {
    XLOG(ERR) << "No service matched on listener '" << listener.name()
              << "' authority=" << session->getAuthority() << " path=" << session->getPath();
    result = folly::makeUnexpected(SessionCloseErrorCode::INVALID_AUTHORITY);
  }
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
    ServiceEntry& entry,
    std::shared_ptr<logging::AccessLogSessionContext> accessLogContext
) {
  const auto& authority = session->getAuthority();
  const auto& path = session->getPath();

  // Route: verify the setup token, then install the session's filter handlers.
  // createPublisher/SubscriberFilter wraps the relay in cross-exec filters when
  // the service runs on a dedicated relay thread.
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
    case auth::AuthError::NotYetValid:
    case auth::AuthError::UnsupportedClaim:
      return folly::makeUnexpected(SessionCloseErrorCode::UNAUTHORIZED);
    }
    return folly::makeUnexpected(SessionCloseErrorCode::UNAUTHORIZED);
  }
  // After authentication, so that only an authorized client learns the destination.
  auto accepted = std::dynamic_pointer_cast<MoqxRelaySession>(session);
  const auto admission = accepted ? drainOf(entry).admit(accepted) : ServiceDrain::Admission::Serve;
  if (admission == ServiceDrain::Admission::Refuse) {
    XLOG(DBG1) << "Refusing a session: service '" << entry.name << "' is draining";
    return folly::makeUnexpected(SessionCloseErrorCode::NO_ERROR);
  }
  // Wrap the relay's handlers in auth filters when grants are present (auth on);
  // a null grants pointer means auth is disabled, so install the relay directly.
  // Session-level tracks need request streams, and a relay peer is not a client.
  const bool analyticsClient = accepted && admission == ServiceDrain::Admission::Serve &&
                               getDraftMajorVersion(session->getNegotiatedVersion()) >= 18 &&
                               accessLogPeerClass(clientSetup) != logging::kAccessLogRelayPeer;
  std::shared_ptr<analytics::ClientReportCollection> clientReports;
  analytics::SessionReports* sessionReports = nullptr;
  if (analyticsClient && clientReportSink_) {
    clientReports = std::make_shared<analytics::ClientReportCollection>(
        *clientReportSink_,
        clientReportSettings_,
        session->sessionId().value,
        session->mlogSessionId()
    );
  }
  if (analyticsClient && sessionReports_) {
    sessionReports = accepted->setSessionReports(std::make_unique<analytics::SessionReports>(
        *sessionReports_,
        session->getExecutor(),
        session->sessionId().value,
        session->mlogSessionId(),
        clientReports
    ));
  }
  // Session-level tracks stop here, after authorization and before the relay.
  std::shared_ptr<Publisher> pub = std::make_shared<analytics::SessionTrackPublisherFilter>(
      entry.relay->createPublisherFilter(),
      sessionReports
  );
  std::shared_ptr<Subscriber> sub = std::make_shared<analytics::SessionTrackSubscriberFilter>(
      entry.relay->createSubscriberFilter(),
      clientReports.get()
  );
  std::shared_ptr<DependentRequestTracker> depTracker;
  if (grants.value()) {
    depTracker = std::make_shared<DependentRequestTracker>();
    pub = std::make_shared<AuthPublisherFilter>(
        std::move(pub),
        entry.verifier,
        grants.value(),
        entry.peering->reciprocalMoqtPeerHandler(),
        session->getExecutor(),
        session->getNegotiatedVersion(),
        depTracker
    );
    sub = std::make_shared<AuthSubscriberFilter>(
        std::move(sub),
        entry.verifier,
        grants.value(),
        session->getExecutor(),
        depTracker
    );
  }
  auto participant = std::make_shared<SessionParticipant>(
      std::move(pub),
      std::move(sub),
      entry.relay->getRelayExec(),
      entry.peering.get(),
      std::move(accessLogContext),
      std::move(depTracker)
  );
  session->setPublishHandler(participant);
  session->setSubscribeHandler(std::move(participant));
  auto settings = session->getMoqSettings();
  settings.bufferingThresholds.perSubscription = config::subscriptionBufferBytes(entry.config);
  session->setMoqSettings(settings);
  XDCHECK(onExecutor(session->getExecutor())) << "SETUP off the session's executor";
  // Last step before success, so a failed SETUP never records a service.
  // A redirected session is not served, so it has no service to record.
  if (accepted && admission == ServiceDrain::Admission::Serve) {
    accepted->bindRelay(entry.relay);
  }
  if (clientReports) {
    accepted->setClientReports(clientReports);
    clientReports->start(*session);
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
  // empty result, so it contributes no task.
  std::vector<size_t> counted; // indices into services
  std::vector<folly::coro::Task<stats::TrackCountersMap>> countTasks;
  counted.reserve(services.size());
  countTasks.reserve(services.size());
  for (size_t i = 0; i < services.size(); ++i) {
    if (matches[i].tracks.empty()) {
      continue;
    }
    std::vector<FullTrackName> keys;
    keys.reserve(matches[i].tracks.size());
    for (const auto& track : matches[i].tracks) {
      keys.push_back(track.ftn);
    }
    counted.push_back(i);
    countTasks.push_back(services[i].relay->trackStatsRegistry().aggregateAsync(std::move(keys)));
  }

  // Only tracks with counters are reported.
  auto counters = co_await folly::coro::collectAllRange(std::move(countTasks));
  for (size_t i = 0; i < counted.size(); ++i) {
    for (const auto& track : matches[counted[i]].tracks) {
      auto trackCounters = counters[i].find(track.ftn);
      if (trackCounters == counters[i].end()) {
        continue;
      }
      result.tracks.push_back(
          {services[counted[i]].name,
           track.ftn,
           trackCounters->second,
           track.cachedBytes,
           track.active}
      );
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
  if (fabric_) {
    visitor.onFabric(co_await fabricStatus());
  } else {
    visitor.onClusterPeering(cluster_.has_value(), getRelayHopID());
  }
  visitor.onServicesBegin();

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
    // Fabric peers belong to the process, not a service. /fabric reports them.
    if (!fabric_) {
      co_await reportPeers(*service.peering, service.upstreamList, visitor, rv);
    }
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

std::vector<MoqxRelayContext::ServiceEntry*> MoqxRelayContext::entries() const {
  std::vector<ServiceEntry*> out;
  auto table = services_.rlock();
  out.reserve(table->size());
  for (const auto& [name, entry] : *table) {
    out.push_back(entry.get());
  }
  return out;
}

std::shared_ptr<const MoqxRelayContext::ThreadServiceView>
MoqxRelayContext::buildView(const ServiceTable& table) const {
  auto view = std::make_shared<ThreadServiceView>();
  folly::F14FastMap<std::string, config::ServiceConfig> configs;
  for (const auto& [name, entry] : table) {
    configs.emplace(name, entry->config);
    view->services.emplace(name, entry.get());
  }
  // try_emplace skips a listener that is already present, so each matcher is built once.
  for (const auto& [name, entry] : table) {
    for (const auto& listener : entry->config.listeners) {
      view->listenerMatchers.try_emplace(listener, configs, listener);
    }
  }
  return view;
}

void MoqxRelayContext::installServiceViews(
    const std::vector<folly::Executor::KeepAlive<folly::EventBase>>& evbs
) {
  XCHECK(ioEvbs_.empty()) << "installServiceViews must run only once";
  for (const auto& ka : evbs) {
    ioEvbs_.push_back(ka.get());
  }
  folly::coro::blockingWait(installServiceViewsAsync(evbs));
}

folly::coro::Task<void> MoqxRelayContext::installServiceViewsAsync(
    std::vector<folly::Executor::KeepAlive<folly::EventBase>> evbs
) {
  // Waiting on a loop we are running on would deadlock. A loop that has not started yet is
  // fine: the swap runs once it does.
  for (const auto& evb : evbs) {
    XCHECK(!evb->inRunningEventBaseThread())
        << "installServiceViews: must not be called from a target EventBase's own thread";
  }

  // One view for every thread, built under the read lock and released before waiting on them.
  auto view = buildView(*services_.rlock());

  std::vector<folly::Executor::KeepAlive<>> execs;
  execs.reserve(evbs.size());
  std::vector<std::shared_ptr<const ThreadServiceView>> views(evbs.size(), view);
  for (auto& evb : evbs) {
    execs.push_back(std::move(evb));
  }
  co_await openmoq::moqx::forEachExec<folly::Unit>(
      std::move(execs),
      std::move(views),
      [this](std::shared_ptr<const ThreadServiceView> v) { return swapView(std::move(v)); }
  );
}

folly::coro::Task<folly::Unit>
MoqxRelayContext::swapView(std::shared_ptr<const ThreadServiceView> view) {
  *tlServiceView_ = std::move(view);
  co_return folly::unit;
}

} // namespace openmoq::moqx
