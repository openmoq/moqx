/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <string>

namespace openmoq::moqx::analytics {

// One report object from a client's `.session/analytics` track.
struct ClientReport {
  // The object's payload as received.
  std::string body;
  // The relay's number for the session, the access log's `session`.
  uint64_t sessionId{0};
  uint64_t sessionUid{0};
  std::chrono::system_clock::time_point arrival;
};

// Takes what the relay collects. Calls come from the I/O threads and must not block.
class AnalyticsSink {
public:
  virtual ~AnalyticsSink() = default;

  virtual void clientReport(ClientReport report) = 0;
};

} // namespace openmoq::moqx::analytics
