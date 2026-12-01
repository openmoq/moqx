/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <folly/CancellationToken.h>
#include <folly/Expected.h>
#include <folly/coro/Task.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "MoqxRelayContext.h"
#include "config/ResolvedConfig.h"
#include "reload/ReloadResult.h"

namespace openmoq::moqx::admin {
class AdminReloadState;
}
namespace openmoq::moqx::reload {

// Re-reads the config file and adds the services it contains that are not running yet.
// Owned by main and driven entirely from the main EventBase, so
// its state needs no locking. Destroy it after drain().
class ConfigReloader {
public:
  using LoaderFn =
      std::function<folly::Expected<config::ResolvedConfig, std::vector<std::string>>()>;

  // Everything is borrowed and must outlive the reloader.
  struct Deps {
    folly::EventBase* mainEvb;
    MoqxRelayContext* context;
    MoqxRelayContext::ReloadTargets targets;
    admin::AdminReloadState* adminReloadState; // null exactly when targets.admin is null
  };

  // `current` is the startup ResolvedConfig. Keep its relayIdGenerated/hopIdGenerated flags, which
  // stop a generated identity from being reported as a changed setting on every reload.
  ConfigReloader(Deps deps, config::ResolvedConfig current, LoaderFn loader)
      : deps_(std::move(deps)), currentConfig_(std::move(current)), loader_(std::move(loader)) {
    XCHECK_EQ(deps_.adminReloadState != nullptr, deps_.targets.admin != nullptr);
  }

  // SIGHUP. Returns at once; the result is only logged. Same rule as reload(): a request that
  // arrives while a run is in flight is dropped and logged, never queued.
  void requestReload();

  // POST /config/reload. Does not queue: if a run is in flight the outcome is Busy, and once
  // shutdown has begun it is ShuttingDown. Run it on mainEvb.
  folly::coro::Task<ReloadResult> reload();

  // Shutdown, in this order: beginShutdown(), loop exit, drain(), destroy.
  // beginShutdown() refuses new requests, cancels a run that can still be undone, and tells the
  // admin thread to stop forwarding requests here.
  void beginShutdown();
  void drain();
  // A run is in flight.
  bool inFlight() const { return inFlight_; }

  folly::EventBase* mainEvb() const { return deps_.mainEvb; }

private:
  // The transaction. Turns every expected failure into a ReloadResult;
  folly::coro::Task<ReloadResult> runOnce();

  Deps deps_;
  config::ResolvedConfig currentConfig_; // the currently running config
  // Reads, parses and resolves the candidate config. Runs on the main EventBase
  LoaderFn loader_;
  uint64_t generation_{1}; // 1 is the startup config; advances only when a service is applied
  bool inFlight_{false};
  // Cancelled by beginShutdown(). It carries the cancellation into addServicesAsync.
  folly::CancellationSource cancel_;
};

} // namespace openmoq::moqx::reload
