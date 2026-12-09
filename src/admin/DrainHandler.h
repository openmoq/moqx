/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include <folly/Expected.h>
#include <folly/io/async/EventBase.h>

#include "relay/ServiceDrain.h"

namespace openmoq::moqx {
class MoqxRelayContext;
}

namespace openmoq::moqx::admin {

class AdminServer;

struct DrainCommand {
  std::string service; // empty: every service
  DrainRequest request;
};

// Parses the body of POST /drain. Fields it leaves out come from defaults, and without a service
// it drains every one. The error is a message for the client.
folly::Expected<DrainCommand, std::string>
parseDrainCommand(std::string_view body, const DrainRequest& defaults);

// POST /drain starts a drain, and GET /drain reports every service. Both run the context's part on
// mainEvb. defaults.timeout may be 0, and then a request must set its own.
void registerDrainRoutes(
    AdminServer& adminServer,
    std::shared_ptr<MoqxRelayContext> context,
    folly::EventBase* mainEvb,
    DrainRequest defaults
);

} // namespace openmoq::moqx::admin
