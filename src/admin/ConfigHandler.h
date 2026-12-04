/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

namespace openmoq::moqx::reload {
class ConfigReloader;
} // namespace openmoq::moqx::reload

namespace openmoq::moqx::admin {

class AdminServer;

// Registers GET /config on the given admin server.
//
// Dumps the resolved, active configuration as JSON: listeners (with merged
// quic/mvfst tunables), services, admin, and top-level relay settings.
// HMAC signing secrets are redacted — key ids are shown, secret values are
// replaced with "<redacted>". It serves the running config held by `reloader`, which a reload
// extends when it applies services. `reloader` must outlive the server.
void registerConfigRoute(AdminServer& adminServer, const reload::ConfigReloader& reloader);

} // namespace openmoq::moqx::admin
