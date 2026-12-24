/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayContext.h"
#include "MoqxServerFactory.h"
#include "admin/AdminServer.h"
#include "admin/BuiltinRoutes.h"
#include "admin/CachePurgeHandler.h"
#include "admin/ConfigHandler.h"
#include "admin/ConnectionLogsHandler.h"
#include "admin/DrainHandler.h"
#include "admin/FabricHandler.h"
#include "admin/MetricsHandler.h"
#include "admin/QLogCaptureHandler.h"
#include "admin/ReloadHandler.h"
#include "admin/ReopenLogsHandler.h"
#include "admin/StateHandler.h"
#include "admin/TrackMetricsHandler.h"
#include "analytics/AnalyticsCollector.h"
#include "analytics/SessionReports.h"
#include "bpf/QuicReuseportSteering.h"
#include "config/loader/ConfigInit.h"
#include "fabric/FabricBackend.h"
#include "logging/LogSetup.h"
#include "logging/ProcessInfo.h"
#include "logging/access/AccessLogSetup.h"
#include "logging/otlp/OtlpLogHandler.h"
#include "moqx/Version.h"
#include "reload/CertificateReloader.h"
#include "reload/ConfigReloader.h"
#include "stats/StatsRegistry.h"

#include <csignal>

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <utility>

#include <folly/ScopeGuard.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/init/Init.h>
#include <folly/io/async/AsyncSignalHandler.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/logging/Init.h>
#include <folly/logging/xlog.h>

#include "LoggingMultiFlag.h"

#include <cstdlib>
#include <iostream>
#include <string_view>

// Default folly logging config: root at INFO, async sink with WARN+ flushed
// synchronously so we don't lose warnings/errors on crash. Overridable at
// runtime via --logging=... or FOLLY_LOGGING= env var (folly::Init wires both).
FOLLY_INIT_LOGGING_CONFIG(".=INFO;default:async=true,sync_level=WARN");

DEFINE_string(config, "", "Path to config file (required)");
DEFINE_bool(strict_config, false, "Reject unknown config fields");

#ifdef __linux__
// libgcov's counter writer: linked in only by MOQX_PGO=generate builds, null otherwise.
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl51-cpp)
extern "C" void __gcov_dump() __attribute__((weak));
#endif

using namespace openmoq::moqx;

namespace {

namespace cfg = config;

constexpr std::string_view kServeCommand = "serve";

class SignalHandler : public folly::AsyncSignalHandler {
public:
  // A SIGUSR1 that arrives before the handler is registered would terminate the process.
  static void ignoreUntilHandled() {
    std::signal(SIGHUP, SIG_IGN);
    std::signal(SIGUSR1, SIG_IGN);
  }

  SignalHandler(folly::EventBase* evb, std::shared_ptr<logging::MoqxAccessLog> accessLog)
      : AsyncSignalHandler(evb), accessLog_(std::move(accessLog)) {
    registerSignalHandler(SIGTERM);
    registerSignalHandler(SIGINT);
    registerSignalHandler(SIGHUP);
    registerSignalHandler(SIGUSR1);
  }

  // Runs on the first SIGTERM or SIGINT, in place of stopping the loop. The second one stops it.
  void setDrainCallback(std::function<void()> drain) { drain_ = std::move(drain); }

  void signalReceived(int signum) noexcept override {
    if (signum == SIGHUP) {
      if (!reloader_) {
        XLOG(WARNING) << "Ignoring SIGHUP: relay is not ready to reload";
      } else if (!reloader_->submit()) { // an accepted run logs its own result
        XLOG(INFO) << "Config reload refused: shutting down";
      }
      return;
    }
    if (signum == SIGUSR1) {
      accessLog_->reopen();
      XLOG(INFO) << "Received SIGUSR1, reopening the access log";
      return;
    }
    if (reloader_) {
      reloader_->beginShutdown();
    }
    if (auto drain = std::exchange(drain_, nullptr)) {
      XLOG(INFO) << "Received signal " << signum << ", draining (send again to stop now)";
      try {
        drain();
        return;
      } catch (const std::exception& ex) {
        XLOG(ERR) << "Drain failed to start: " << ex.what();
      }
    }
    XLOG(INFO) << "Received signal " << signum << ", shutting down";
    getEventBase()->terminateLoopSoon();
  }

  void setReloader(reload::ConfigReloader* r) { reloader_ = r; }

private:
  std::shared_ptr<logging::MoqxAccessLog> accessLog_;
  reload::ConfigReloader* reloader_{nullptr};
  std::function<void()> drain_;
};

} // namespace

int main(int argc, char* argv[]) {
  SignalHandler::ignoreUntilHandled();
  // A write to a pipe or socket whose reader closed, such as stdout or stderr, fails with EPIPE.
  std::signal(SIGPIPE, SIG_IGN);

  // === 1. Parse command-line flags/config ===
  // CLI args, config files, env vars
  google::SetUsageMessage(
      "moqx MoQ relay server\n\n"
      "Subcommands:\n"
      "  serve                Start the relay (default)\n" +
      cfg::configSubcommandUsage() + "\nUsage: moqx [subcommand] --config <path>"
  );
  // gflags handles --version inside folly::Init, before any config load.
  google::SetVersionString(MOQX_VERSION);
  // MOQX_LOGGING is the moqx-namespaced alias for folly's own FOLLY_LOGGING env
  // var (folly::Init reads FOLLY_LOGGING). Promote it here — before folly::Init
  // — so the knob works for any launch method (docker, systemd, bare metal)
  // with no wrapper. An explicitly-set FOLLY_LOGGING wins; the --logging flag
  // still outranks both. See docs/logging.md.
  if (const char* x = std::getenv("MOQX_LOGGING"); x && *x && !std::getenv("FOLLY_LOGGING")) {
    ::setenv("FOLLY_LOGGING", x, /*overwrite=*/0);
  }
  // Combine repeated --logging / --log-handler into one composite before
  // folly::Init — see docs/logging.md.
  combineLoggingArgs(argc, argv);
  // Before folly::Init parses the logging config, which can name these handler types.
  logging::registerLogHandlerFactories();
  folly::Init init(&argc, &argv, true);
  // Runs before folly::Init's destructor tears down the singletons that the exports use.
  SCOPE_EXIT {
    logging::shutdownOtlpLogHandlers();
  };

  // Attributes the log stream to an exact build.
  XLOG(INFO) << "moqx " << kVersion << " starting";

  std::string_view subcommand = kServeCommand;
  if (argc > 1) {
    subcommand = argv[1];
  }

  auto resolvedConfig =
      cfg::handleConfigSubcommand(subcommand, FLAGS_config, FLAGS_strict_config, argv[0]);
  if (resolvedConfig.hasError()) {
    return resolvedConfig.error();
  }

  const auto& config = resolvedConfig.value().config;
  // The text log's otlp handlers send nothing until they know the relay's identity.
  logging::setOtlpLogResource({
      .relayId = config.relayID,
      .vars = config.logging && config.logging->access ? config.logging->access->vars
                                                       : std::map<std::string, std::string>{},
  });

  for (const auto& w : resolvedConfig.value().warnings) {
    XLOG(WARNING) << w;
  }

  if (subcommand != kServeCommand) {
    std::cerr << "Unknown subcommand: " << subcommand << "\n";
    google::ShowUsageWithFlags(argv[0]);
    return 1;
  }

  // Joins stderr, crash dumps included, to the access log and the OTLP records of this run.
  XLOG(INFO) << "relay_id=" << config.relayID << " boot_id=" << logging::bootId();

  // === 2. Set up logging/observability ===
  // folly logging is initialized by folly::Init above using the
  // FOLLY_INIT_LOGGING_CONFIG default at file scope. Override with
  // --logging=<config> or the FOLLY_LOGGING env var.
  auto mlogResult = logging::setupMLog(config);
  if (!mlogResult) {
    return mlogResult.error();
  }
  auto mlog = std::move(*mlogResult);

  auto qlogResult = logging::setupQLog(config);
  if (!qlogResult) {
    return qlogResult.error();
  }
  const cfg::QLogConfig* qlogConfig = *qlogResult;
  auto qlogCapture = qlogConfig ? std::make_shared<logging::QLogCapture>() : nullptr;

  auto accessLogResult = logging::makeAccessLog(config);
  if (!accessLogResult) {
    std::cerr << "Error: failed to open the access log: " << accessLogResult.error() << "\n";
    return 1;
  }
  auto accessLog = std::move(*accessLogResult);
  accessLog->start();

  // === 3. Set up signal handling ===
  folly::EventBase evb;
  SignalHandler signalHandler(&evb, accessLog);

  // === 4. Initialize resources ===
  // Cluster or fabric, never both. moq-fabric starts with the peering backends, before the
  // servers accept, so a failure to bind its UDP port exits without accepting MoQT sessions.
  std::shared_ptr<FabricCore> fabricCore;
  if (config.fabric) {
    fabricCore = std::make_shared<FabricCore>(*config.fabric);
  }

  quicReuseportSetEnabled(config.mvfstBpfSteering);

  // waitForAll: workers loop at exit until the EVB is idle, so a closing QUIC
  // transport's drain timeout fires before the EVB is destroyed.
  auto ioExecutor = std::make_unique<folly::IOThreadPoolExecutor>(
      config.threads,
      std::make_shared<folly::NamedThreadFactory>("moqx-io"),
      folly::EventBaseManager::get(),
      folly::IOThreadPoolExecutor::Options().setWaitForAll(true)
  );

  // === 5. Initialize dependencies ===
  // TODO: TBD

  // === 6. Initialize services ===
  // Construct and configure the application's own services
  // (MoqxRelayContext, MoqxRelayServer, etc.)
  std::shared_ptr<MoqxRelayContext> context;
  try {
    context = std::make_shared<MoqxRelayContext>(
        config.services,
        config.relayID,
        config.useRelayThread,
        config.useLocalForwarders,
        config.cluster,
        fabricCore
    );
  } catch (const std::exception& e) {
    // An unreadable upstream CA throws here, before any thread starts.
    std::cerr << "Error: failed to initialize services: " << e.what() << "\n";
    return 1;
  }
  context->setAccessLog(accessLog);

  if (config.analytics && config.analytics->serve) {
    context->setSessionReports({
        .reporterId = analytics::makeReporterId(config.relayID),
        .interval = std::chrono::milliseconds(config.analytics->reportIntervalMs),
    });
  }

  // Runs on the main EventBase, off the I/O threads. Destroyed before the EventBase and after
  // the sessions, which hold a pointer to it.
  std::unique_ptr<analytics::AnalyticsCollector> analyticsCollector;
  if (config.analytics && config.analytics->otlp) {
    // The exporter's HTTP client takes the thread's EventBase from the manager.
    auto* evbManager = folly::EventBaseManager::get();
    if (!evbManager->getExistingEventBase()) {
      evbManager->setEventBase(&evb, /*takeOwnership=*/false);
    }
    XCHECK(evbManager->getExistingEventBase() == &evb);
    const auto& otlp = *config.analytics->otlp;
    logging::OtlpEnvelope envelope{
        .relayId = config.relayID,
        .bootId = logging::bootId(),
        .host = logging::hostName(),
        .version = std::string(kVersion),
    };
    if (config.logging && config.logging->access) {
      for (const auto& [name, value] : config.logging->access->vars) {
        envelope.attributes.emplace_back(name, value);
      }
    }
    auto made = analytics::AnalyticsCollector::make(
        evb,
        analytics::AnalyticsCollectorOptions{
            .exporter =
                {
                    .endpoint = otlp.endpoint,
                    .timeout = std::chrono::milliseconds(otlp.timeoutMs),
                    .headers = otlp.headers,
                    .caCert = otlp.caCertFile,
                },
            .envelope = std::move(envelope),
            .sessionUid = config.analytics->sessionUid,
        }
    );
    if (made.hasError()) {
      std::cerr << "Error: failed to set up the analytics export: " << made.error() << "\n";
      return 1;
    }
    analyticsCollector = std::move(*made);
    using Collect = cfg::AnalyticsConfig::Collect;
    using Mode = analytics::ClientReportSettings::Mode;
    if (config.analytics->collect != Collect::Off) {
      context->setClientReportSink(
          analyticsCollector.get(),
          analytics::ClientReportSettings{
              .mode = config.analytics->collect == Collect::Publish ? Mode::Publish
                      : config.analytics->collect == Collect::Subscribe
                          ? Mode::Subscribe
                          : Mode::PublishThenSubscribe,
              .interval = std::chrono::milliseconds(config.analytics->reportIntervalMs),
              .sets = config.analytics->clientSets,
          }
      );
    }
  }

  // === 6a. Stats registry ===
  auto statsRegistry = std::make_shared<stats::StatsRegistry>();

  std::vector<std::shared_ptr<moxygen::MoQServerBase>> servers;
  std::vector<reload::CertificateListener> certificateListeners;
  try {
    for (const auto& listenerCfg : config.listeners) {
      auto relay = makeRelayServer(
          listenerCfg,
          context,
          ioExecutor.get(),
          statsRegistry,
          mlog.factory,
          qlogConfig,
          qlogCapture
      );
      servers.push_back(std::move(relay.server));
      if (std::holds_alternative<cfg::TlsConfig>(listenerCfg.tlsMode)) {
        certificateListeners.push_back({listenerCfg.name, std::move(relay.certificateManager)});
      }
    }
  } catch (const std::exception& e) {
    // Listener setup (e.g. TLS cert loading) can throw. Report cleanly and exit
    // non-zero rather than letting it reach std::terminate / SIGABRT (#173).
    std::cerr << "Error: failed to initialize listener: " << e.what() << "\n";
    return 1;
  }

  if (!servers.empty()) {
    context->initThreadStatsCollectors(
        *ioExecutor,
        /*initTrackStats=*/!config.admin || config.admin->trackMetricsEnabled
    );
  }

  // === 7. Start health checks / admin endpoints ===
  // Declared before the admin server, whose /config handlers hold a reference to it.
  reload::CertificateReloader certificateReloader(std::move(certificateListeners));
  auto reloader = std::make_unique<reload::ConfigReloader>(
      reload::ConfigReloader::Deps{&evb, context.get(), &certificateReloader},
      resolvedConfig.value(),
      [path = FLAGS_config, strict = FLAGS_strict_config] {
        return cfg::loadAndResolveConfig(path, strict);
      }
  );
  admin::AdminServer adminServer(admin::makeAdminRequestLog(accessLog));
  admin::registerBuiltinRoutes(adminServer);
  admin::registerMetricsRoute(adminServer, statsRegistry);
  admin::registerCachePurgeRoute(adminServer, context);
  admin::registerStateRoute(adminServer, context);
  const DrainRequest drainDefaults{.timeout = config.drain.timeout, .policy = nullptr};
  admin::registerDrainRoutes(adminServer, context, &evb, drainDefaults);
  admin::TrackMetricsLimits trackLimits;
  if (config.admin) {
    trackLimits = {
        config.admin->trackMetricsEnabled,
        config.admin->trackMetricsLimit,
        config.admin->trackMetricsMaxLimit
    };
  }
  admin::registerTrackMetricsRoute(adminServer, context, trackLimits);
  admin::registerConfigRoute(adminServer, *reloader);
  admin::registerFabricRoutes(
      adminServer,
      config.fabric.has_value(),
      config.cluster ? std::optional<uint64_t>(config.cluster->hopID) : std::nullopt,
      context
  );
  admin::registerConnectionLogsRoutes(adminServer, config.logging);
  admin::registerQLogCaptureRoutes(adminServer, qlogCapture, qlogConfig ? qlogConfig->dir : "");
  admin::registerReopenLogsRoute(adminServer, accessLog);
  admin::registerConfigReloadRoute(adminServer, *reloader);

  // === 8. Start serving ===
  // The peering backends start before the servers accept, so a request does not see a backend
  // that is still starting. A failure skips the servers and the loop, and takes the normal
  // teardown path.
  int exitCode = 0;
  if (!servers.empty()) {
    try {
      context->installServiceViews(ioExecutor->getAllEventBases());
      context->initUpstreams(ioExecutor->getAllEventBases()[0].get());
    } catch (const std::exception& e) {
      std::cerr << "Error: failed to initialize upstreams: " << e.what() << "\n";
      exitCode = 1;
    }
  }
  if (exitCode == 0) {
    for (auto& server : servers) {
      // addr ignored — each server binds its own listenerCfg address
      server->start(folly::SocketAddress{});
    }
  }

  // A reload needs the I/O views and upstreams set up above. Without them, refuse every request.
  if (exitCode == 0 && !servers.empty()) {
    signalHandler.setReloader(reloader.get());
  } else {
    reloader->beginShutdown();
  }

  // Start admin after servers so every stats collector is registered before /metrics can read them.
  if (config.admin) {
    if (!adminServer.start(*config.admin)) {
      XLOG(FATAL) << "Failed to start admin server on " << config.admin->address.describe();
    }

    XLOG(INFO) << "Admin server listening on " << config.admin->address.describe();
  }

  // === 8a. Drain on the first signal ===
  if (drainDefaults.timeout.count() > 0) {
    signalHandler.setDrainCallback([&] {
      folly::coro::co_withExecutor(&evb, context->drainForShutdown(drainDefaults))
          .start()
          // Ends the loop even if an I/O thread cannot finish its part, or an earlier drain has a
          // later deadline.
          .within(drainDefaults.timeout + std::chrono::seconds(1))
          .via(&evb)
          .thenTry([&evb](folly::Try<folly::Unit> drained) {
            if (drained.hasException()) {
              XLOG(WARNING) << "Drain did not finish by its deadline, shutting down";
            } else {
              XLOG(INFO) << "Drain complete";
            }
            evb.terminateLoopSoon();
          });
    });
  }

  if (exitCode == 0) {
    evb.loopForever();
  }

  // Hard shutdown watchdog: if teardown hangs, force-exit after 10 seconds.
  std::thread([relayID = config.relayID] {
    std::this_thread::sleep_for(std::chrono::seconds(10));
    XLOG(ERR) << "Shutdown timed out after 10s (relay_id=" << relayID << "), forcing exit";
#ifdef __linux__
    // _Exit skips the exit-time profile write.
    if (__gcov_dump) {
      __gcov_dump();
    }
#endif
    std::_Exit(1);
  }).detach();

  // ============================================
  // Teardown (reverse order, on signal/shutdown)
  // ============================================
  // Before the context stops: a run in flight uses it.
  reloader->drain();
  signalHandler.setReloader(nullptr);

  // === 9. Stop accepting new connections ===
  accessLog->beginShutdown();
  // Signal upstreams to stop — cancels reconnect backoff so worker EVBs can
  // exit cleanly before servers drain them.
  context->stop();
  // TODO: close listeners

  // === 10. Drain in-flight requests ===
  // Done before the loop exits: see 8a.

  // === 11. Shut down dependencies ===
  // TODO: TBD

  // === 12. Flush telemetry/logs ===
  // TODO: ensure observability data is sent

  // === 13. Clean up resources ===
  // Stop admin last — allows a final metrics scrape during drain. The main loop runs meanwhile,
  // so that a /drain request waiting on it can finish.
  std::atomic<bool> adminStopped{false};
  std::thread adminStop([&] {
    adminServer.stop();
    adminStopped = true;
    evb.runInEventBaseThread([&evb] { evb.terminateLoopSoon(); });
  });
  // Something else on the loop can also end it, such as a drain that finishes now.
  while (!adminStopped) {
    evb.loopForever();
  }
  adminStop.join();
  // stop() already cleared the moq-fabric callback. Stop moq-fabric while the
  // context still holds the backend, so a callback that already entered can finish
  // and the peering threads join before the IO pool drains.
  if (fabricCore) {
    fabricCore->shutdown();
  }
  reloader.reset();

  // Stop servers before joining the IO pool — stop() needs worker EVBs alive,
  // and lingering shared_ptr refs could delay ~MoqxRelayServer past that point.
  for (auto& server : servers) {
    server->stop();
  }
  // Settle the cross-executor teardown cascade while every loop is still
  // healthy; ~MoQServer frees the per-thread MoQExecutors and ioExecutor.reset()
  // will terminate an IO thread when it reaches zero queued work without keepalives.
  context->drainExecs(ioExecutor->getAllEventBases());
  context->join();
  servers.clear();
  ioExecutor.reset();

  // No I/O thread is left to post reports, so the collector can send what it holds.
  if (analyticsCollector) {
    folly::coro::co_withExecutor(&evb, analyticsCollector->shutdown(std::chrono::seconds(2)))
        .start()
        .via(&evb)
        .getVia(&evb);
  }

  // The IO EventBases that submitted records are gone, so the log can stop.
  accessLog->stop(std::chrono::steady_clock::now() + std::chrono::seconds(2));

  // Join mlog write executor last: sessions are destroyed by the teardown above
  // (their outputLogs() calls schedule writes here), so we must not join until
  // after the IO pool drains.
  if (mlog.executor) {
    mlog.executor->join();
  }

  // === 14. Exit with appropriate code ===
  return exitCode;
}
