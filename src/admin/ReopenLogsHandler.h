/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>

namespace openmoq::moqx::logging {
class MoqxAccessLog;
} // namespace openmoq::moqx::logging

namespace openmoq::moqx::admin {

class AdminServer;

// Registers POST /reopen_logs, which reopens the access log's file sinks as SIGUSR1 does. The
// sinks reopen on the access log thread after the response.
void registerReopenLogsRoute(
    AdminServer& adminServer,
    std::shared_ptr<logging::MoqxAccessLog> accessLog
);

} // namespace openmoq::moqx::admin
