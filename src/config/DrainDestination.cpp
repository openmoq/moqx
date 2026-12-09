/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/DrainDestination.h"

#include <algorithm>

#include <folly/Uri.h>

namespace openmoq::moqx::config {

std::optional<std::string> drainDestinationError(std::string_view uri) {
  if (!uri.starts_with(kDrainDestinationScheme)) {
    return "must start with moqt://";
  }
  if (uri.size() > kMaxNewSessionUriLength) {
    return "must be at most " + std::to_string(kMaxNewSessionUriLength) + " bytes";
  }
  // folly::Uri accepts spaces and control characters.
  const bool printable = std::ranges::all_of(uri, [](char c) { return c > 0x20 && c < 0x7f; });
  const auto parsed = folly::Uri::tryFromString(uri);
  if (!printable || parsed.hasError() || parsed->host().empty()) {
    return "is not a valid URI";
  }
  if (uri.find('#') != std::string_view::npos) {
    return "must not have a fragment";
  }
  if (parsed->authority().find('@') != std::string::npos) {
    return "must not have userinfo";
  }
  return std::nullopt;
}

} // namespace openmoq::moqx::config
