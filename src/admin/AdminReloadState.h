/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>

#include <folly/io/async/EventBase.h>
#include <folly/logging/xlog.h>

#include "config/Config.h"

namespace openmoq::moqx::reload {
class ConfigReloader;
}

namespace openmoq::moqx::admin {

// State the admin handlers read, owned by the admin EventBase. Read and written only on the admin
// thread, except that main may set the initial config before AdminServer::start(), when that
// thread does not exist yet. No locks and no atomics.
class AdminReloadState {
public:
  void setConfig(std::unique_ptr<const config::Config> config) { config_ = std::move(config); }
  const config::Config* config() const { return config_.get(); }

  bool shuttingDown() const { return shuttingDown_; }

  // Main thread. Sets the flag on the admin thread and waits for it, so once this returns every
  // admin callback that runs afterwards sees it, and any hop to main queued earlier is already in
  // main's queue. Must not be called from the admin thread.
  void beginShutdown(folly::EventBase& adminEvb) {
    XCHECK(!adminEvb.isInEventBaseThread());
    adminEvb.runInEventBaseThreadAndWait([this] {
      shuttingDown_ = true;
      reloader_ = nullptr;
    });
  }

  // Admin thread only. Null until main publishes it, and null again once shutdown begins.
  reload::ConfigReloader* reloader() const { return reloader_; }

  void setReloader(folly::EventBase& adminEvb, reload::ConfigReloader* reloader) {
    XCHECK(!adminEvb.isInEventBaseThread());
    adminEvb.runInEventBaseThreadAndWait([this, reloader] { reloader_ = reloader; });
  }

private:
  std::unique_ptr<const config::Config> config_;
  bool shuttingDown_{false};
  reload::ConfigReloader* reloader_{nullptr};
};

} // namespace openmoq::moqx::admin
