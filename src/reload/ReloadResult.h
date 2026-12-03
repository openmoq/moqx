/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "config/ConfigDiff.h"
#include "reload/CertificateReloader.h"

namespace openmoq::moqx::reload {

// `service` is empty for an error that is not about one service (a load failure).
struct ReloadError {
  std::string service;
  std::string message;
};

// How a reload request ended.
enum class Outcome {
  Completed,    // read, planned and applied; `applied`, `ignored` and `errors` say what happened
  LoadFailed,   // the candidate did not resolve; nothing was planned or applied
  Busy,         // another reload is in flight, so this request did not run
  ShuttingDown, // shutdown began, so this request did not run
};

// Paths, service names and reasons only, never configured values.
struct ReloadResult {
  std::vector<std::string> applied; // services now routable
  std::vector<config::IgnoredChange> ignored;
  std::vector<ReloadError> errors;
  std::vector<std::string> warnings; // non-strict config warnings
  uint64_t generation{0};            // the running generation after this reload
  Outcome outcome{Outcome::Completed};
  std::optional<CertificateReloadResult> certificates;
};

// One consistent snapshot for GET /config/reload. A refused request does not
// replace lastResult; it describes the most recent attempt that actually ran.
struct ReloadStatus {
  bool inProgress{false};
  bool shuttingDown{false};
  std::optional<ReloadResult> lastResult;
};

} // namespace openmoq::moqx::reload
