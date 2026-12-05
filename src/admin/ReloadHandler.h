/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/CancellationToken.h>
#include <folly/coro/Task.h>
#include <proxygen/httpserver/ResponseHandler.h>

namespace openmoq::moqx::reload {
class ConfigReloader;
} // namespace openmoq::moqx::reload

namespace openmoq::moqx::admin {

class AdminServer;

// GET and POST /config/reload. `reloader` must outlive the server.
void registerConfigReloadRoute(AdminServer& adminServer, reload::ConfigReloader& reloader);

// POST, as the route runs it. Exposed so tests can drive it with a fake `downstream`.
// Run it on the admin EventBase.
folly::coro::Task<void> respondToReload(
    reload::ConfigReloader& reloader,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken
);

// GET: 200 with the reload state and the last run's result. Run it on the admin EventBase.
void respondToReloadStatus(
    const reload::ConfigReloader& reloader,
    proxygen::ResponseHandler* downstream
);

} // namespace openmoq::moqx::admin
