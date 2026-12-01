/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <folly/CancellationToken.h>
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

// Re-reads the config file and adds the services it contains that are not running yet.
// Owned by main and driven from the main EventBase; the running config and the shutdown flag are
// the only state other threads touch, behind one lock that only main writes.
// Admin holds a reference for as long as it serves, so destroy it after the admin server stops
// (and after drain()).
class ConfigReloader {
public:
  using LoaderFn =
      std::function<folly::Expected<config::ResolvedConfig, std::vector<std::string>>()>;

  // Everything is borrowed and must outlive the reloader.
  struct Deps {
    folly::EventBase* mainEvb;
    MoqxRelayContext* context;
  };

  // `current` is the startup ResolvedConfig. Keep its relayIdGenerated/hopIdGenerated flags, which
  // stop a generated identity from being reported as a changed setting on every reload.
  ConfigReloader(Deps deps, config::ResolvedConfig current, LoaderFn loader)
      : deps_(std::move(deps)), shared_{Shared{std::move(current), false}},
        loader_(std::move(loader)) {}

  // SIGHUP. Returns at once; the result is only logged. Same rule as reload(): a request that
  // arrives while a run is in flight is dropped and logged, never queued.
  void requestReload();

  // POST /config/reload. Does not queue: if a run is in flight the outcome is Busy, and once
  // shutdown has begun it is ShuttingDown. Run it on mainEvb.
  folly::coro::Task<ReloadResult> reload();

  // reload() for any other thread (admin). Returns nullopt once beginShutdown() has run.
  // Otherwise the run is already posted to mainEvb when this returns. The check and the post
  // happen under the read lock, so a run is either refused here or queued before drain()'s
  // sentinel, which waits for it: nothing reaches main after drain(). Await the future after
  // this returns, never inside the lock.
  std::optional<folly::SemiFuture<ReloadResult>> submit();

  // Any thread. Calls f with the running config under the read lock and returns its result.
  // f must not block or suspend. Main replaces the config only when a reload applies services,
  // under the write lock, before that reload's result is reported.
  template <typename F> auto withConfig(F&& f) const {
    auto locked = shared_.rlock();
    return std::forward<F>(f)(locked->current.config);
  }

  // Shutdown, in this order: beginShutdown(), loop exit, drain(), (admin stops), destroy.
  // beginShutdown() refuses new requests and cancels a run that can still be undone. After
  // drain() only withConfig(), submit() and reload() may be called, and none of them touch
  // `context`, so the reloader may outlive it.
  void beginShutdown();
  void drain();
  // A run is in flight.
  bool inFlight() const { return inFlight_; }

  folly::EventBase* mainEvb() const { return deps_.mainEvb; }

private:
  // The transaction. Turns every expected failure into a ReloadResult;
  folly::coro::Task<ReloadResult> runOnce();

  struct Shared {
    config::ResolvedConfig current; // the currently running config
    bool shuttingDown;              // set by beginShutdown(); read by submit()
  };

  Deps deps_;
  // Only main writes it. Main reads `current` unlocked (it is the only writer); admin reads it
  // under the read lock and never holds the lock across a suspension.
  folly::Synchronized<Shared> shared_;
  // Reads, parses and resolves the candidate config. Runs on the main EventBase
  LoaderFn loader_;
  uint64_t generation_{1}; // 1 is the startup config; advances only when a service is applied
  bool inFlight_{false};
  // Cancelled by beginShutdown(). It carries the cancellation into addServicesAsync.
  folly::CancellationSource cancel_;
};

} // namespace openmoq::moqx::reload
