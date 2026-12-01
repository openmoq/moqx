/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "reload/ConfigReloader.h"
#include "admin/AdminReloadState.h"
#include "config/Config.h"

#include <folly/String.h>
#include <folly/container/F14Map.h>
#include <folly/coro/WithCancellation.h>
#include <folly/logging/xlog.h>

#include <algorithm>

namespace openmoq::moqx::reload {

namespace {

// co-routine to set config on admin
folly::coro::Task<void> applyAdminConfig(
    admin::AdminReloadState* adminReloadState,
    std::unique_ptr<const config::Config> config
) {
  adminReloadState->setConfig(std::move(config));
  co_return;
}

void logResult(const ReloadResult& r) {
  // The headline comes first: how the reload ended.
  switch (r.outcome) {
  case Outcome::LoadFailed:
    for (const auto& e : r.errors) {
      XLOG(ERR) << "Config reload failed to load: " << e.message;
    }
    return; // nothing was planned, so there are no details to add
  case Outcome::Busy:
    return; // refused before a run, so it never reaches here
  case Outcome::ShuttingDown:
    XLOG(INFO) << "Config reload aborted: shutting down";
    break;
  case Outcome::Completed:
    if (!r.applied.empty()) {
      XLOG(INFO) << "Config reload applied: generation " << r.generation << ", added "
                 << folly::join(", ", r.applied);
    } else if (r.ignored.empty() && r.errors.empty()) {
      XLOG(INFO) << "Config reload: no changes (generation " << r.generation << ")";
    } else {
      XLOG(INFO) << "Config reload: nothing applied (generation " << r.generation << ")";
    }
    break;
  }

  // Then the details behind it.
  for (const auto& w : r.warnings) {
    XLOG(WARNING) << "Config reload warning: " << w;
  }
  for (const auto& c : r.ignored) {
    XLOG(WARNING) << "Config reload ignored " << c.path << ": " << c.reason;
  }
  for (const auto& e : r.errors) {
    if (!e.service.empty()) { // the abort error has no service and is covered by the headline
      XLOG(ERR) << "Config reload skipped service " << e.service << ": " << e.message;
    }
  }
}

} // namespace

void ConfigReloader::requestReload() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  if (cancel_.isCancellationRequested()) {
    XLOG(INFO) << "Config reload ignored: shutting down";
    return;
  }
  // Nobody awaits this run, so a busy refusal has no caller to report to and is logged here.
  folly::coro::co_withExecutor(deps_.mainEvb, reload())
      .start()
      .toUnsafeFuture()
      .thenValue([](ReloadResult&& r) {
        if (r.outcome == Outcome::Busy) {
          XLOG(ERR) << "Config reload dropped: another reload is running; send the signal again "
                       "once it has finished";
        }
      });
}

folly::coro::Task<ReloadResult> ConfigReloader::reload() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  const bool shuttingDown = cancel_.isCancellationRequested();
  if (shuttingDown || inFlight_) {
    // Refused before anything ran, so this result is not logged as a run.
    ReloadResult refused;
    refused.generation = generation_;
    refused.outcome = shuttingDown ? Outcome::ShuttingDown : Outcome::Busy;
    co_return refused;
  }
  inFlight_ = true;
  XLOG(INFO) << "Config reload requested";
  auto result = co_await runOnce();
  logResult(result);
  inFlight_ = false;
  co_return std::move(result);
}

folly::coro::Task<ReloadResult> ConfigReloader::runOnce() {
  ReloadResult out;
  out.generation = generation_;
  // Anything thrown past the stages below can leave a batch half-added, so it is fatal instead of
  // an error result. It also keeps state_ from ever being stuck at Running.
  try {
    // Reads on main. A blocking read here holds up the signal handler, so the config path must
    // be a local file.
    auto loaded = [&]() -> folly::Expected<config::ResolvedConfig, std::vector<std::string>> {
      try {
        return loader_();
      } catch (const std::exception& ex) {
        return folly::makeUnexpected(std::vector<std::string>{ex.what()});
      }
    }();

    if (loaded.hasError()) {
      out.outcome = Outcome::LoadFailed;
      for (auto& line : loaded.error()) {
        out.errors.push_back({"", std::move(line)});
      }
      co_return out;
    }
    auto candidate = std::move(*loaded);
    out.warnings = std::move(candidate.warnings);

    // Compare against what is running; Only new services are applied; every
    // other difference is reported in `ignored`.
    auto plan = config::planReload(currentConfig_, candidate);
    out.ignored = std::move(plan.ignored);
    if (plan.addedServices.empty()) {
      co_return out;
    }

    // plan.effective holds each new service with its bindings already narrowed to running
    // listeners, so what runs and what /config reports cannot differ.
    folly::F14FastMap<std::string, config::ServiceConfig> newServices;
    newServices.reserve(plan.addedServices.size());
    for (const auto& name : plan.addedServices) {
      newServices.emplace(name, plan.effective.services.at(name));
    }

    auto added = co_await folly::coro::co_withCancellation(
        cancel_.getToken(),
        deps_.context->addServicesAsync(std::move(newServices), deps_.targets)
    );
    for (auto& e : added.errors) {
      out.errors.push_back({std::move(e.service), std::move(e.message)});
    }

    if (added.applied.empty()) {
      if (cancel_.isCancellationRequested()) {
        out.outcome = Outcome::ShuttingDown;
        out.errors.push_back({"", "reload aborted: shutting down"});
      }
      co_return out;
    }

    // The map's iteration order is unspecified; keep the log line and response stable.
    std::sort(added.applied.begin(), added.applied.end());
    for (const auto& name : added.applied) {
      currentConfig_.config.services.emplace(name, std::move(plan.effective.services.at(name)));
    }
    out.applied = std::move(added.applied);
    out.generation = ++generation_;

    // The copy is built here and swapped on the admin thread, so main never blocks on it.
    if (deps_.adminReloadState) {
      co_await folly::coro::co_withExecutor(
          folly::getKeepAliveToken(deps_.targets.admin),
          applyAdminConfig(
              deps_.adminReloadState,
              std::make_unique<const config::Config>(currentConfig_.config)
          )
      );
    }
    co_return out;
  } catch (const std::exception& ex) {
    XLOG(FATAL) << "Config reload invariant failure: " << ex.what();
  }
}

void ConfigReloader::beginShutdown() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  if (cancel_.isCancellationRequested()) {
    return;
  }
  cancel_.requestCancellation();
  if (deps_.adminReloadState && deps_.targets.admin) {
    deps_.adminReloadState->beginShutdown(*deps_.targets.admin);
  }
}

void ConfigReloader::drain() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  // The queue is FIFO, so once the sentinel has run, every callback queued before drain() has too.
  bool sentinel = false;
  deps_.mainEvb->runInEventBaseThread([&sentinel]() { sentinel = true; });
  while (!sentinel || inFlight_) {
    deps_.mainEvb->loopOnce();
  }
}

} // namespace openmoq::moqx::reload
