/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "auth/Action.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace openmoq::moqx::config {

// The namespace_match and track_match forms of local policy rules such as anonymous_claim. C4M
// token scopes use their own matching.

// Track names compare as bytes.
inline bool
matchesTrackName(std::string_view actual, auth::MatchRuleType mode, std::string_view value) {
  switch (mode) {
  case auth::MatchRuleType::Exact:
    return actual == value;
  case auth::MatchRuleType::Prefix:
    return actual.starts_with(value);
  case auth::MatchRuleType::Suffix:
    return actual.ends_with(value);
  case auth::MatchRuleType::Contains:
    return actual.find(value) != std::string_view::npos;
  }
  return false;
}

// Namespaces compare whole segments: prefix and suffix are leading and trailing segments, and
// contains is a run of consecutive segments.
inline bool matchesNamespace(
    const std::vector<std::string>& actual,
    auth::MatchRuleType mode,
    const std::vector<std::string>& value
) {
  switch (mode) {
  case auth::MatchRuleType::Exact:
    return actual == value;
  case auth::MatchRuleType::Prefix:
    return actual.size() >= value.size() && std::equal(value.begin(), value.end(), actual.begin());
  case auth::MatchRuleType::Suffix:
    return actual.size() >= value.size() &&
           std::equal(value.rbegin(), value.rend(), actual.rbegin());
  case auth::MatchRuleType::Contains:
    return value.empty() ||
           std::search(actual.begin(), actual.end(), value.begin(), value.end()) != actual.end();
  }
  return false;
}

} // namespace openmoq::moqx::config
