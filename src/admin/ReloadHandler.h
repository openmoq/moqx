/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

#include <folly/CancellationToken.h>
#include <folly/coro/Task.h>
#include <folly/io/IOBuf.h>
#include <proxygen/httpserver/ResponseHandler.h>

#include "reload/ReloadResult.h"

namespace openmoq::moqx::reload {
class ConfigReloader;
} // namespace openmoq::moqx::reload

namespace openmoq::moqx::admin {

class AdminServer;

struct ReloadHttpResponse {
  uint16_t status{500};               // a path that forgets to set it fails safe
  std::unique_ptr<folly::IOBuf> body; // always JSON, newline-terminated
};

// Completed -> 200 (including certificate rejection/partial/unsupported results
// and per-service errors), LoadFailed -> 400, Busy -> 409, ShuttingDown -> 503.
ReloadHttpResponse reloadResponse(const reload::ReloadResult& result);

// GET always returns 200 with the current state and last completed attempt.
ReloadHttpResponse reloadStatusResponse(const reload::ReloadStatus& status);

// 503 from the admin side, where there is no ReloadResult: "shutting down".
ReloadHttpResponse reloadUnavailable(std::string_view reason);

// 500 for an exception that escaped the hop or the reload.
ReloadHttpResponse reloadInternalError();

// GET and POST /config/reload. `reloader` must outlive the server.
void registerConfigReloadRoute(AdminServer& adminServer, reload::ConfigReloader& reloader);

// The whole request, driven by the route and by tests with a fake `downstream`. Run it on the
// admin EventBase.
folly::coro::Task<void> respondToReload(
    reload::ConfigReloader& reloader,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken
);

} // namespace openmoq::moqx::admin
