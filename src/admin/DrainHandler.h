/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>

namespace openmoq::moqx {
class MoqxRelayContext;

namespace admin {
class AdminServer;

// POST /drain closes admission for a service; GET /drain reads its status.
void registerDrainRoutes(AdminServer& server, std::shared_ptr<MoqxRelayContext> context);

} // namespace admin
} // namespace openmoq::moqx
