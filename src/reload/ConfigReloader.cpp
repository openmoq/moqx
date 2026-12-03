/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "reload/ConfigReloader.h"
#include "config/Config.h"

#include <folly/String.h>
#include <folly/container/F14Map.h>
#include <folly/logging/xlog.h>

#include <algorithm>

namespace openmoq::moqx::reload {

namespace {

void logResult(const ReloadResult& r) {
  if (r.certificates) {
    XLOG(INFO) << "TLS certificate reload attempt " << r.certificates->attempt << ": "
               << r.certificates->status;
    for (const auto& listener : r.certificates->listeners) {
      XLOG(INFO) << "TLS certificate listener " << listener.listener << " (" << listener.backend
                 << "): " << listener.status
                 << (listener.error.empty() ? "" : ", reason=" + listener.error);
      if (listener.applied) {
        XLOG(INFO) << "TLS certificate listener " << listener.listener
                   << " applied generation=" << listener.applied->generation
                   << " fingerprint_sha256=" << listener.applied->fingerprintSha256
                   << " expires_at=" << listener.applied->expiresAt;
      }
    }
  }
  // Service/configuration result, separate from certificate generations.
  switch (r.outcome) {
  case Outcome::LoadFailed:
    for (const auto& e : r.errors) {
      XLOG(ERR) << "Config reload failed to load: " << e.message;
    }
    return; // nothing was planned, so there are no details to add
  case Outcome::Busy:
  case Outcome::ShuttingDown:
    return; // refused before a run, so it never reaches here
  case Outcome::Completed:
    if (!r.applied.empty()) {
      XLOG(INFO) << "Config reload applied: generation " << r.generation << ", added "
                 << folly::join(", ", r.applied);
    } else if (r.certificates && r.certificates->status != "unchanged" &&
               r.certificates->status != "not_applicable") {
      XLOG(INFO) << "Config reload certificates: " << r.certificates->status << " (attempt "
                 << r.certificates->attempt << ")";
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

constexpr const char* kSignalDropped =
    "Config reload dropped: another reload is running; send the signal again once it has finished";

} // namespace

void ConfigReloader::requestReload() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  // Read unlocked: main is the only writer.
  if (shared_.unsafeGetUnlocked().shuttingDown) {
    XLOG(INFO) << "Config reload ignored: shutting down";
    return;
  }
  // start() queues the run, so reload()'s own check happens a loop turn later. Checked here too,
  // so a signal that arrives during a run is dropped now and cannot start a second run if the
  // first ends before this one would have run.
  if (shared_.unsafeGetUnlocked().inFlight) {
    XLOG(ERR) << kSignalDropped;
    return;
  }
  // Two signals can arrive before either run starts, so reload() still refuses the second. Nobody
  // awaits this run, so a busy refusal has no caller to report to and is logged here.
  folly::coro::co_withExecutor(deps_.mainEvb, reload())
      .start()
      .toUnsafeFuture()
      .thenValue([](ReloadResult&& r) {
        if (r.outcome == Outcome::Busy) {
          XLOG(ERR) << kSignalDropped;
        }
      });
}

folly::coro::Task<ReloadResult> ConfigReloader::reload() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  {
    auto locked = shared_.wlock();
    if (locked->shuttingDown || locked->inFlight) {
      // Refusals are not attempts and do not overwrite the retained result.
      ReloadResult refused;
      refused.generation = generation_;
      refused.outcome = locked->shuttingDown ? Outcome::ShuttingDown : Outcome::Busy;
      co_return refused;
    }
    locked->inFlight = true;
  }
  XLOG(INFO) << "Config reload requested";
  auto result = co_await runOnce();
  logResult(result);
  {
    auto locked = shared_.wlock();
    locked->lastResult = result;
    locked->inFlight = false;
  }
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
      if (deps_.certificates) {
        out.certificates = deps_.certificates->loadFailed();
      }
      for (auto& line : loaded.error()) {
        out.errors.push_back({"", std::move(line)});
      }
      co_return out;
    }
    auto candidate = std::move(*loaded);
    out.warnings = std::move(candidate.warnings);

    if (deps_.certificates) {
      out.certificates = deps_.certificates->reload(candidate.config);
      auto locked = shared_.wlock();
      deps_.certificates->applyConfig(locked->current.config, candidate.config, *out.certificates);
    }

    // Compare against the updated running TLS fields, so successfully applied
    // certificate changes are not also described as ignored listener changes.
    // New services can then be applied; remaining differences are ignored.
    // Read unlocked: main is the only writer.
    auto plan = config::planReload(shared_.unsafeGetUnlocked().current, candidate);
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

    auto added = co_await deps_.context->addServicesAsync(std::move(newServices));
    for (auto& e : added.errors) {
      out.errors.push_back({std::move(e.service), std::move(e.message)});
    }

    if (added.applied.empty()) {
      co_return out;
    }

    // The map's iteration order is unspecified; keep the log line and response stable.
    std::sort(added.applied.begin(), added.applied.end());
    {
      // One write lock for the whole batch, so /config shows all of it or none of it. It is taken
      // before the result is reported, so a client that has the response sees these services.
      auto locked = shared_.wlock();
      for (const auto& name : added.applied) {
        locked->current.config.services.emplace(name, std::move(plan.effective.services.at(name)));
      }
    }
    out.applied = std::move(added.applied);
    out.generation = ++generation_;
    co_return out;
  } catch (const std::exception& ex) {
    XLOG(FATAL) << "Config reload invariant failure: " << ex.what();
  }
}

void ConfigReloader::beginShutdown() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  // The write lock waits for any submit() inside its read-locked section, so every request is
  // either already posted to main or sees the flag.
  shared_.wlock()->shuttingDown = true;
}

std::optional<folly::SemiFuture<ReloadResult>> ConfigReloader::submit() {
  auto locked = shared_.rlock();
  if (locked->shuttingDown) {
    return std::nullopt;
  }
  // start() posts to mainEvb without running anything here, so nothing suspends under the lock.
  return folly::coro::co_withExecutor(deps_.mainEvb, reload()).start();
}

void ConfigReloader::drain() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  // The queue is FIFO, so once the sentinel has run, every callback queued before drain() has too.
  bool sentinel = false;
  deps_.mainEvb->runInEventBaseThread([&sentinel]() { sentinel = true; });
  while (!sentinel || inFlight()) {
    deps_.mainEvb->loopOnce();
  }
}

} // namespace openmoq::moqx::reload
