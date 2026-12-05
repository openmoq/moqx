/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <folly/Expected.h>
#include <folly/Synchronized.h>
#include <folly/coro/Task.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "MoqxRelayContext.h"
#include "config/ResolvedConfig.h"
#include "reload/ReloadResult.h"

namespace openmoq::moqx::reload {

// Re-reads the config file, reloads supported listener certificates and adds the services it
// contains that are not running yet. Runs on the main EventBase. Admin holds a reference, so
// destroy it only after the admin server stops.
class ConfigReloader {
public:
  using LoaderFn =
      std::function<folly::Expected<config::ResolvedConfig, std::vector<std::string>>()>;

  // Everything is borrowed and must outlive the reloader.
  struct Deps {
    folly::EventBase* mainEvb;
    MoqxRelayContext* context;
    CertificateReloader* certificates{nullptr};
  };

  // Keep the startup config's relayIdGenerated/hopIdGenerated flags, so a generated identity is
  // not reported as a change on every reload.
  ConfigReloader(Deps deps, config::ResolvedConfig running, LoaderFn loader)
      : deps_(std::move(deps)), state_{State{std::move(running), false}},
        loader_(std::move(loader)) {}

  // Any thread. Queues one run on mainEvb, or returns nullopt once shutdown has begun. A run that
  // finds another in flight ends as Busy without reading the file. The check and the post happen
  // under the read lock, so every accepted run is queued before drain() starts.
  std::optional<folly::SemiFuture<ReloadResult>> submit();

  // Any thread. Calls f with the running config under the read lock. f must not block.
  // Includes certificate sources a reload applied.
  template <typename F> auto withConfig(F&& f) const {
    auto locked = state_.rlock();
    return std::forward<F>(f)(locked->running.config);
  }

  // Shutdown, in this order: beginShutdown(), loop exit, drain(), admin stops, destroy.
  // beginShutdown() refuses new runs, and drain() waits for a run already in flight.
  void beginShutdown();
  void drain();

  // Any thread.
  ReloadStatus status() const {
    auto locked = state_.rlock();
    return {locked->inFlight, locked->shuttingDown, locked->lastResult};
  }

private:
  folly::coro::Task<ReloadResult> reload();
  folly::coro::Task<ReloadResult> runOnce();

  struct State {
    config::ResolvedConfig running;
    bool shuttingDown;
    bool inFlight{false};
    std::optional<ReloadResult> lastResult; // the last run; refusals do not replace it
  };

  Deps deps_;
  // Main writes it; admin reads it.
  folly::Synchronized<State> state_;
  LoaderFn loader_;
  uint64_t generation_{1}; // 1 is the startup config; advances only when a service is applied
};

} // namespace openmoq::moqx::reload
