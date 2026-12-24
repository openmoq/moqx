/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <optional>
#include <string_view>

namespace openmoq::moqx::analytics {

// What a report's `reportRequest` member asks of the endpoint that receives the report.
struct ReportRequest {
  enum class Kind {
    // The report has no `reportRequest`: the one in effect stays.
    Absent,
    // Its value is not a JSON map: ignored.
    Invalid,
    // `{}`: the request in effect is withdrawn.
    Withdrawn,
    Present,
  };
  Kind kind{Kind::Absent};
  // `reportInterval`, when the request has one.
  std::optional<std::chrono::milliseconds> interval;
};

// Reads the `reportRequest` of a report without parsing the rest of it: only the value after
// the first `"reportRequest"` key is decoded.
ReportRequest findReportRequest(std::string_view report);

} // namespace openmoq::moqx::analytics
