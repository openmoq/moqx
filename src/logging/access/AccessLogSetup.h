/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>
#include <string>

#include <folly/Expected.h>

#include "config/Config.h"
#include "logging/access/MoqxAccessLog.h"

namespace openmoq::moqx::logging {

// Builds the access log from the resolved config. Without a configured sink, the log is
// disabled. Fails when a sink's file cannot be opened. The access log is not started.
folly::Expected<std::shared_ptr<MoqxAccessLog>, std::string>
makeAccessLog(const config::Config& config);

// Class names in the events list expand to their events. An empty list takes every class but
// admin.
// sink is the selected sink's index in logging.access_log.sinks.
AccessLogSinkSelection
makeAccessLogSinkSelection(const config::AccessLogSinkSelectionConfig& selection, size_t sink);

// Every service's sink selections, with sinks numbered in logging.access_log.sinks order.
AccessLogServices makeAccessLogServices(const config::Config& config);

} // namespace openmoq::moqx::logging
