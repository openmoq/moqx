/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/ReportRequest.h"

#include <folly/json.h>

namespace openmoq::moqx::analytics {

namespace {

constexpr std::string_view kKey = "\"reportRequest\"";
// A request is a few members. A longer value is not decoded.
constexpr size_t kMaxRequestBytes = 4096;

size_t skipSpace(std::string_view text, size_t pos) {
  while (pos < text.size() &&
         (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) {
    ++pos;
  }
  return pos;
}

// The map that starts at text[0], or empty when it does not close within kMaxRequestBytes.
std::string_view mapAt(std::string_view text) {
  size_t depth = 0;
  bool inString = false;
  const size_t end = std::min(text.size(), kMaxRequestBytes);
  for (size_t i = 0; i < end; ++i) {
    const char c = text[i];
    if (inString) {
      if (c == '\\') {
        ++i;
      } else if (c == '"') {
        inString = false;
      }
    } else if (c == '"') {
      inString = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}' && --depth == 0) {
      return text.substr(0, i + 1);
    }
  }
  return {};
}

} // namespace

ReportRequest findReportRequest(std::string_view report) {
  const size_t key = report.find(kKey);
  if (key == std::string_view::npos) {
    return {};
  }
  size_t pos = skipSpace(report, key + kKey.size());
  if (pos >= report.size() || report[pos] != ':') {
    return {};
  }
  pos = skipSpace(report, pos + 1);
  if (pos >= report.size() || report[pos] != '{') {
    return {.kind = ReportRequest::Kind::Invalid};
  }
  const auto text = mapAt(report.substr(pos));
  if (text.empty()) {
    return {.kind = ReportRequest::Kind::Invalid};
  }
  folly::dynamic map;
  try {
    map = folly::parseJson(text);
  } catch (const std::exception&) {
    return {.kind = ReportRequest::Kind::Invalid};
  }
  if (map.empty()) {
    return {.kind = ReportRequest::Kind::Withdrawn};
  }
  ReportRequest request{.kind = ReportRequest::Kind::Present};
  if (const auto* interval = map.get_ptr("reportInterval");
      interval && interval->isNumber() && interval->asDouble() > 0) {
    // Bounded, so that a huge value cannot overflow a timer.
    request.interval = std::chrono::milliseconds(
        static_cast<int64_t>(std::min(interval->asDouble(), 24.0 * 60 * 60 * 1000))
    );
  }
  return request;
}

} // namespace openmoq::moqx::analytics
