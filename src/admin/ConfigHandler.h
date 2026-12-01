/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

namespace openmoq::moqx::admin {

class AdminReloadState;
class AdminServer;

// Registers GET /config on the given admin server.
//
// Dumps the resolved, active configuration as JSON: listeners (with merged
// quic/mvfst tunables), services, admin, and top-level relay settings.
// HMAC signing secrets are redacted — key ids are shown, secret values are
// replaced with "<redacted>". It serves the copy held in `state`, which
// reload replaces on the admin thread, so it shows the running config.
// `state` must outlive the server.
void registerConfigRoute(AdminServer& adminServer, const AdminReloadState& state);

} // namespace openmoq::moqx::admin
