/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>
#include <string_view>

#include "MoqxRelay.h"
#include "ServiceMatcher.h"
#include "UpstreamProvider.h"
#include "analytics/ClientReportCollection.h"
#include "analytics/SessionReports.h"
#include "auth/Auth.h"
#include "config/Config.h"
#include "fabric/FabricStatus.h"
#include "relay/ServiceDrain.h"
#include "stats/MoQStatsCollector.h"
#include "stats/StatsRegistry.h"
#include <moxygen/MoQExtension.h>
#include <moxygen/MoQServerBase.h>
#include <moxygen/MoQSession.h>

#include <folly/CancellationToken.h>
#include <folly/Expected.h>
#include <folly/Synchronized.h>
#include <folly/ThreadLocal.h>
#include <folly/container/F14Map.h>
#include <folly/coro/Task.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/ScopedEventBaseThread.h>

#include <vector>

#include <optional>

namespace openmoq::moqx {

namespace logging {
class AccessLog;
class AccessLogSessionContext;
} // namespace logging

class FabricCore;

namespace analytics {
class AnalyticsSink;
}

// Visitor interface for the top-level relay context state dump.
// onServiceBegin returns the RelayStateVisitor to use for that service's relay.
class RelayContextVisitor {
public:
  virtual ~RelayContextVisitor() = default;
  virtual void onRelayBegin(std::string_view relayID, int64_t activeSessions) = 0;
  virtual void onServicesBegin() = 0;
  virtual void onClusterPeering(bool enabled, std::optional<uint64_t> hopID) = 0;
  virtual void onFabric(const std::optional<fabric::FabricStatus>& status) = 0;
  // Called before relay->dumpState(). Returns the visitor to pass into dumpState.
  virtual RelayStateVisitor& onServiceBegin(std::string_view name) = 0;
  struct UpstreamState {
    std::string url;
    std::string state;
  };
  // Called after relay->dumpState() if an upstream is configured for this service.
  virtual void onServiceUpstream(std::string_view url, std::string_view state) = 0;
  // As onServiceUpstream, for a service configured with an upstreams list.
  virtual void onServiceUpstreams(const std::vector<UpstreamState>& upstreams) = 0;
  virtual void onServiceEnd() = 0;
  virtual void onRelayEnd() = 0;
  // Checked between services so a consumer that has gone away stops the walk
  // rather than paying for every remaining service.
  virtual bool alive() const = 0;
};

// Holds relay state shared across all listener instances.
// A single MoqxRelayContext is shared by every MoqxRelayServer so that
// publishers and subscribers connecting on different listeners can exchange
// data through the same MoqxRelay instances.
class MoqxRelayContext {
public:
  struct ServiceEntry {
    std::string name;
    config::ServiceConfig config;
    // Members are destroyed in reverse order: the relay, then its thread, then the backend.
    // Joining the thread runs the tasks still queued on it, and those reach the backend
    // through raw pointers held by the relay, so the backend must outlive the thread.
    std::unique_ptr<PeeringBackend> peering;
    // Null in single-thread mode.
    std::unique_ptr<folly::ScopedEventBaseThread> relayThread;
    std::shared_ptr<MoqxRelay> relay;
    std::shared_ptr<const auth::AuthTokenVerifier> verifier;
  };

  // Matches services bound to one listener.
  // The context must outlive the matcher.
  // Reads the calling thread's service view, so a thread that has not had a view
  // installed matches nothing.
  class ListenerMatcher {
  public:
    const std::string& name() const { return name_; }

    // Matches only the services bound to this listener. The entry stays valid until the context
    // is destroyed, so it survives a suspension and a view swap; null when nothing matches.
    ServiceEntry* match(std::string_view authority, std::string_view path) const;

  private:
    friend class MoqxRelayContext;
    ListenerMatcher(std::string name, const MoqxRelayContext* ctx)
        : name_(std::move(name)), ctx_(ctx) {}

    std::string name_;
    const MoqxRelayContext* ctx_;
  };

  // fabric is set when the process selected moq-fabric. Each service then uses
  // that backend instead of MoqtRelayBackend. Null selects MoQT relay peering.
  MoqxRelayContext(
      const folly::F14FastMap<std::string, config::ServiceConfig>& services,
      const std::string& relayID,
      bool useRelayThread = true,
      bool useLocalForwarders = false,
      std::optional<config::ClusterConfig> cluster = config::ClusterConfig{},
      std::shared_ptr<FabricCore> fabric = nullptr
  );
  ~MoqxRelayContext();

  // If listenerName is unknown or no service is bound to it,
  // the matcher does not match any service.
  ListenerMatcher listenerMatcher(std::string_view listenerName) const;

  void setStatsRegistry(std::shared_ptr<stats::StatsRegistry> registry);

  // The local moq-fabric node, when this process selected that method and it
  // has not shut down.
  folly::coro::Task<std::optional<fabric::FabricStatus>> fabricStatus() const;

  // Runs the op on the moq-fabric backend. Cluster peering answers Unsupported.
  folly::coro::Task<PeerAdminResult> executePeerAdminOp(PeerAdminOp op);

  // The HOP_ID to declare in SETUP. Unset when MoQ Cluster is disabled.
  std::optional<uint64_t> getRelayHopID() const {
    return cluster_ ? std::optional<uint64_t>(cluster_->hopID) : std::nullopt;
  }

  // The access log peer_class: relay-peer when this relay and clientSetup both declare a MoQ
  // Cluster HOP_ID.
  std::string_view accessLogPeerClass(const moxygen::ClientSetup& clientSetup) const;

  // The extensions every listener adds: MoQ Cluster when it is enabled, and Top
  // Tracks so subscribers may send TOP_TRACKS_FILTER.
  std::vector<std::shared_ptr<moxygen::MoQExtension>> makeServerExtensions() const;

  // Starts each service's peering backend. Call once, before the servers start accepting.
  // The backends may use workerEvb for anything that needs an EventBase.
  void initUpstreams(folly::EventBase* workerEvb);

  // False until initUpstreams() runs, before which there is nothing to walk.
  bool ready() const { return workerEvb_ != nullptr; }

  // Walks every service, calling visitor methods as it goes. Each service's
  // walk is placed on the executor that owns that service's state; the visitor
  // is called from there for the walk itself and from the caller's executor for
  // everything around it, one service at a time. Any thread, once ready() is true.
  folly::coro::Task<void> dumpState(RelayContextVisitor& visitor) const;

  // Signals all relay upstreams to stop. Call before destroying servers so
  // reconnect coroutines can exit before worker EVBs are drained. A drain or drain status read
  // that resumes after this throws OperationCancelled instead of touching the context.
  void stop();

  // Runs a barrier across ioEvbs and every relay executor, waiting for each
  // round to finish everywhere before posting the next.
  // This is an expedient fixup to ensure the threads live long enough without holding
  // KeepAlive tokens throughout.
  void drainExecs(const std::vector<folly::Executor::KeepAlive<folly::EventBase>>& ioEvbs);

  // Stops the peering backends' own threads. Call after drainExecs().
  void join();

  struct DrainStatus {
    std::string service;
    ServiceDrain::Status status;
  };

  // The drain calls run on the main EventBase, after installServiceViews().

  // Drains one service, or every service when serviceName is empty. Returns their status once each
  // I/O thread has sent its GOAWAYs, or nullopt for an unknown service. A service that is already
  // draining keeps its deadline and policy. Upstream links stay up.
  folly::coro::Task<std::optional<std::vector<DrainStatus>>>
  drain(std::string serviceName, DrainRequest request);

  // Drains every service, and completes when they have all drained.
  folly::coro::Task<void> drainForShutdown(DrainRequest request);

  // Every service, sorted by name.
  folly::coro::Task<std::vector<DrainStatus>> drainStatus() const;

  enum class PurgeError { ServiceRequired, UnknownService };

  // Force-evicts one service's tracks matching ftn or ns, or all of them when
  // both are empty, and returns the count. An empty serviceName selects the
  // only service. Any thread, once ready() is true.
  folly::coro::Task<folly::Expected<size_t, PurgeError>> purgeCache(
      std::string_view serviceName,
      std::optional<moxygen::FullTrackName> ftn = {},
      std::optional<moxygen::TrackNamespace> ns = {}
  );

  struct TrackMetricsEntry {
    std::string service;
    moxygen::FullTrackName ftn;
    stats::TrackCounters counters;
    size_t cachedBytes{0};
    bool active{false}; // matches the service's active_tracks
  };

  struct TrackMetricsResult {
    std::vector<TrackMetricsEntry> tracks;
    // Total matches across services, before the limit; tracks is empty when
    // this exceeds the limit so the caller can reject rather than truncate.
    size_t matched{0};
  };

  // serviceName empty matches every service; trackName null matches the whole
  // namespace prefix. Any thread, once ready() is true.
  folly::coro::Task<TrackMetricsResult> aggregateTrackMetrics(
      std::string serviceName,
      moxygen::TrackNamespace nsPrefix,
      std::optional<std::string> trackName,
      size_t limit
  ) const;

  // --- Delegation targets for MoqxRelayServer virtual overrides ---

  void onNewSession(const ListenerMatcher& listener, std::shared_ptr<moxygen::MoQSession> session);
  // Ends the session on the relay it was bound to at SETUP, and releases that relay from the
  // session. Call on the session's executor.
  void onSessionEnd(std::shared_ptr<moxygen::MoQSession> session);
  // The server rejected the setup before validateAuthority ran.
  void onSetupRejected(
      const ListenerMatcher& listener,
      const std::shared_ptr<moxygen::MoQSession>& session,
      moxygen::SessionCloseErrorCode error
  );

  // Must run before any listener accepts sessions.
  void setAccessLog(std::shared_ptr<logging::AccessLog> accessLog);

  // Collects the reports of each client on draft 18 or later into sink, which must outlive every
  // session. Must run before any listener accepts sessions.
  void setClientReportSink(
      analytics::AnalyticsSink* sink,
      analytics::ClientReportSettings settings = {}
  ) {
    clientReportSink_ = sink;
    clientReportSettings_ = std::move(settings);
  }

  // Serves `.session/analytics` to each client on draft 18 or later. Must run before any listener
  // accepts sessions.
  void setSessionReports(analytics::SessionReportSettings settings) {
    sessionReports_ = std::move(settings);
  }

  // Must run after setStatsRegistry and before any listener accepts sessions.
  // initTrackStats=false skips per-track counting entirely, leaving the
  // data-path filters uninstalled rather than installed-and-ignored.
  void
  initThreadStatsCollectors(folly::IOThreadPoolExecutor& ioExecutor, bool initTrackStats = true);

  // listener: the one the session arrived on. Only services bound to it can match.
  folly::Expected<folly::Unit, moxygen::SessionCloseErrorCode> validateAuthority(
      const ListenerMatcher& listener,
      const moxygen::ClientSetup& clientSetup,
      uint64_t negotiatedVersion,
      std::shared_ptr<moxygen::MoQSession> session
  );

  // Blocking form of installServiceViewsAsync: call it only when no target needs the
  // calling thread (startup, tests). Also records evbs as the I/O threads that addServicesAsync
  // keeps up to date, so pass the I/O EventBases and call it once, at startup.
  void installServiceViews(const std::vector<folly::Executor::KeepAlive<folly::EventBase>>& evbs);

  struct ServiceError {
    std::string service;
    std::string message;
  };

  struct AddResult {
    std::vector<std::string> applied; // routable on every I/O thread
    std::vector<ServiceError> errors;
  };

  // Adds services to a running context. Each service is either applied or dropped; failures are
  // reported in `errors`. Fails for every service once the whole relay is draining. Call from the
  // main EventBase only, one call at a time.
  folly::coro::Task<AddResult>
  addServicesAsync(folly::F14FastMap<std::string, config::ServiceConfig> newServices);

private:
  folly::Expected<folly::Unit, moxygen::SessionCloseErrorCode> authorizeSession(
      const ListenerMatcher& listener,
      const moxygen::ClientSetup& clientSetup,
      const std::shared_ptr<moxygen::MoQSession>& session,
      ServiceEntry& entry,
      std::shared_ptr<logging::AccessLogSessionContext> accessLogContext
  );

  // Builds a service without inserting it or touching any thread's view; the entry's address
  // is fixed from here on. Starts the relay's thread (when enabled) but not peering->start(), so
  // an entry that was never started can be discarded. Throws if the backend rejects the service,
  // e.g. an upstream CA that cannot be loaded.
  std::unique_ptr<ServiceEntry>
  prepareService(const std::string& name, const config::ServiceConfig& svc) const;

  using ServiceTable = folly::F14FastMap<std::string, std::unique_ptr<ServiceEntry>>;

  // Immutable once built, so every I/O thread can share one.
  struct ThreadServiceView {
    folly::F14FastMap<std::string, ServiceMatcher> listenerMatchers;
    folly::F14FastMap<std::string, ServiceEntry*> services;
  };

  // Reads the table through `table`, so a caller already holding services_'s lock does not
  // lock it again.
  std::shared_ptr<const ThreadServiceView> buildView(const ServiceTable& table) const;

  // What the admin walks (dumpState, purgeCache, aggregateTrackMetrics) need from one service.
  // peering points into the table: valid only because entries stay in services_ until the
  // context is destroyed, and the admin server stops before that.
  struct ServiceRef {
    std::string name;
    std::shared_ptr<MoqxRelay> relay;
    const PeeringBackend* peering;
    bool upstreamList; // the service configured an `upstreams` list
  };

  // Any thread. Copies every service, or only `name` when it is non-empty, under the read lock
  // and releases it before returning, so the caller can hop executors with the result.
  std::vector<ServiceRef> snapshotServices(std::string_view name = {}) const;

  // Any thread. Copies every entry's address under the read lock and releases it before
  // returning, so the caller may block or call back into the context while walking them.
  // The addresses stay valid because entries are never removed before the context is destroyed.
  std::vector<ServiceEntry*> entries() const;

  // Starts draining the services together and waits until each has sent its GOAWAYs.
  folly::coro::Task<void> beginDrain(std::vector<ServiceEntry*> services, DrainRequest request);

  // Builds one service view and swaps it in on each target thread. Targets are the I/O
  // EventBases; do not include the constructing thread's.
  folly::coro::Task<void>
  installServiceViewsAsync(std::vector<folly::Executor::KeepAlive<folly::EventBase>> evbs);

  // Runs on the target: replaces its view; must not fail.
  folly::coro::Task<folly::Unit> swapView(std::shared_ptr<const ThreadServiceView> view);

  using StageResult = folly::Expected<std::unique_ptr<ServiceEntry>, std::string>;

  // Builds one service that is ready to start: relay, backend, and track stats bound
  // on every thread. Starts nothing and inserts nothing; a failure leaves nothing behind. The
  // arguments must outlive the task.
  folly::coro::Task<StageResult>
  stageService(const std::string& name, const config::ServiceConfig& config);

  // Every access takes the lock: main writes under wlock(), everyone else reads under rlock().
  folly::Synchronized<ServiceTable> services_;
  // Set once the whole relay drains. On main only.
  std::optional<DrainRequest> relayDrain_;
  // Cancelled by stop(). Teardown can free the context and the I/O threads while a drain waits.
  folly::CancellationSource stopping_;
  std::string relayID_;
  std::optional<config::ClusterConfig> cluster_;
  // One dedicated thread per service, each with its own executor, isolating relay state from
  // I/O threads. Off when use_relay_thread=false.
  bool useRelayThread_;
  bool useLocalForwarders_;
  std::shared_ptr<stats::StatsRegistry> statsRegistry_;
  // One collector per io thread; tlStatsCollector_ binds each to its own thread.
  std::vector<std::shared_ptr<stats::MoQStatsCollector>> statsCollectors_;
  folly::ThreadLocal<std::shared_ptr<stats::MoQStatsCollector>> tlStatsCollector_;
  folly::ThreadLocal<std::shared_ptr<const ThreadServiceView>> tlServiceView_;
  folly::EventBase* workerEvb_{nullptr};
  // Process-wide moq-fabric state. Null when the method is cluster. main shuts it down before
  // the relays in services_ go, so the destructor's disarm() is for a context destroyed early.
  std::shared_ptr<FabricCore> fabric_;
  // Set at startup (installServiceViews, initThreadStatsCollectors), before admin starts, and only
  // read after that. Raw pointers: holding keep-alives would pin the I/O pool past
  // ioExecutor.reset().
  std::vector<folly::EventBase*> ioEvbs_;
  bool trackStats_{false};
  std::shared_ptr<logging::AccessLog> accessLog_;
  // Null when the relay does not collect clients' reports.
  analytics::AnalyticsSink* clientReportSink_{nullptr};
  analytics::ClientReportSettings clientReportSettings_;
  // Unset when the relay does not serve `.session/analytics`.
  std::optional<analytics::SessionReportSettings> sessionReports_;
};

} // namespace openmoq::moqx
