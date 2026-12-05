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
#include <utility>

namespace openmoq::moqx::reload {

namespace {

void logCertificates(const CertificateReloadResult& c) {
  XLOG(INFO) << "TLS certificate reload attempt " << c.attempt << ": " << c.status;
  for (const auto& l : c.listeners) {
    XLOG(INFO) << "TLS certificate listener " << l.listener << " (" << l.backend
               << "): " << l.status << (l.error.empty() ? "" : ", reason=" + l.error);
    if (l.applied) {
      XLOG(INFO) << "TLS certificate listener " << l.listener
                 << " serving generation=" << l.applied->generation
                 << " fingerprint_sha256=" << l.applied->fingerprintSha256
                 << " expires_at=" << l.applied->expiresAt;
    }
  }
}

// A listener installed a new certificate or rejected one. Unsupported backends report every run.
bool certificatesChanged(const ReloadResult& r) {
  return r.certificates && std::ranges::any_of(r.certificates->listeners, [](const auto& l) {
           return l.status == "applied" || l.status == "rejected";
         });
}

void logResult(const ReloadResult& r) {
  if (r.certificates) {
    logCertificates(*r.certificates);
  }
  switch (r.outcome) {
  case Outcome::LoadFailed:
    for (const auto& e : r.errors) {
      XLOG(ERR) << "Config reload failed to load: " << e.message;
    }
    return;
  case Outcome::Busy:
    XLOG(ERR) << "Config reload refused: another reload is running";
    return;
  case Outcome::ShuttingDown:
    XLOG(INFO) << "Config reload refused: shutting down";
    return;
  case Outcome::Completed:
    if (!r.applied.empty()) {
      XLOG(INFO) << "Config reload applied: generation " << r.generation << ", added "
                 << folly::join(", ", r.applied);
    } else if (certificatesChanged(r)) {
      XLOG(INFO) << "Config reload: certificates " << r.certificates->status
                 << ", no services added (generation " << r.generation << ")";
    } else if (r.ignored.empty() && r.errors.empty()) {
      XLOG(INFO) << "Config reload: no changes (generation " << r.generation << ")";
    } else {
      XLOG(INFO) << "Config reload: nothing applied (generation " << r.generation << ")";
    }
    break;
  }

  for (const auto& w : r.warnings) {
    XLOG(WARNING) << "Config reload warning: " << w;
  }
  for (const auto& c : r.ignored) {
    XLOG(WARNING) << "Config reload ignored " << c.path << ": " << c.reason;
  }
  for (const auto& e : r.errors) {
    XLOG(ERR) << "Config reload skipped service " << e.service << ": " << e.message;
  }
}

} // namespace

folly::coro::Task<ReloadResult> ConfigReloader::reload() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  ReloadResult result;
  result.generation = generation_;
  auto [shuttingDown, inFlight] =
      state_.withRLock([](const State& s) { return std::pair{s.shuttingDown, s.inFlight}; });
  if (shuttingDown) {
    result.outcome = Outcome::ShuttingDown;
  } else if (inFlight) {
    result.outcome = Outcome::Busy;
  } else {
    state_.wlock()->inFlight = true;
    XLOG(INFO) << "Config reload requested";
    result = co_await runOnce();
    auto locked = state_.wlock();
    locked->inFlight = false;
    locked->lastResult = result;
  }
  logResult(result);
  co_return result;
}

folly::coro::Task<ReloadResult> ConfigReloader::runOnce() {
  ReloadResult out;
  out.generation = generation_;
  // A throw after the backends start could leave a batch partly applied, so any throw is fatal.
  try {
    // A slow read blocks main, including signal handling.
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
      out.certificates = co_await deps_.certificates->reload(candidate.config);
      // Before planning, so an applied certificate source is not reported as ignored.
      auto locked = state_.wlock();
      deps_.certificates->applyConfig(locked->running.config, candidate.config, *out.certificates);
    }

    // Only new services and certificates are applied. Every other difference is reported in
    // `ignored`.
    auto plan = config::planReload(state_.rlock()->running, candidate);
    out.ignored = std::move(plan.ignored);
    if (plan.addedServices.empty()) {
      co_return out;
    }

    // plan.effective has each new service's bindings narrowed to the running listeners, so /config
    // reports what runs.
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

    std::sort(added.applied.begin(), added.applied.end());
    {
      // One write lock for the whole batch, so /config shows all of it or none of it.
      auto locked = state_.wlock();
      for (const auto& name : added.applied) {
        locked->running.config.services.emplace(name, std::move(plan.effective.services.at(name)));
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
  // Waits for any submit() holding the read lock, so each one either posted its run or sees the
  // flag.
  state_.wlock()->shuttingDown = true;
}

std::optional<folly::SemiFuture<ReloadResult>> ConfigReloader::submit() {
  auto locked = state_.rlock();
  if (locked->shuttingDown) {
    return std::nullopt;
  }
  // start() only posts to mainEvb, so nothing runs under the lock.
  return folly::coro::co_withExecutor(deps_.mainEvb, reload()).start();
}

void ConfigReloader::drain() {
  XDCHECK(deps_.mainEvb->isInEventBaseThread());
  // The queue is FIFO, so once the sentinel has run, every callback queued before drain() has too.
  bool sentinel = false;
  deps_.mainEvb->runInEventBaseThread([&sentinel]() { sentinel = true; });
  while (!sentinel || state_.rlock()->inFlight) {
    deps_.mainEvb->loopOnce();
  }
}

} // namespace openmoq::moqx::reload
