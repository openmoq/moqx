/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/DrainDestination.h"

#include <algorithm>
#include <cctype>

#include <folly/Uri.h>

namespace openmoq::moqx::config {

namespace {

// RFC 3986 reg-name without percent escapes, or an IP literal in brackets.
bool validHost(std::string_view host) {
  if (host.starts_with('[')) {
    return host.size() > 2 && host.ends_with(']') &&
           std::ranges::all_of(host.substr(1, host.size() - 2), [](char c) {
             return std::isxdigit(static_cast<unsigned char>(c)) || c == ':' || c == '.';
           });
  }
  return !host.empty() && std::ranges::all_of(host, [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '.' || c == '_' ||
           c == '~';
  });
}

// Every % starts a two-digit hex escape.
bool validEscapes(std::string_view text) {
  for (auto pos = text.find('%'); pos != std::string_view::npos; pos = text.find('%', pos + 1)) {
    if (pos + 2 >= text.size() || !std::isxdigit(static_cast<unsigned char>(text[pos + 1])) ||
        !std::isxdigit(static_cast<unsigned char>(text[pos + 2]))) {
      return false;
    }
  }
  return true;
}

} // namespace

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
  if (!printable || parsed.hasError() || !validHost(parsed->host()) || !validEscapes(uri)) {
    return "is not a valid URI";
  }
  if (uri.find('#') != std::string_view::npos) {
    return "must not have a fragment";
  }
  // folly drops empty userinfo, so look at the text.
  const auto rest = uri.substr(kDrainDestinationScheme.size());
  if (rest.substr(0, rest.find_first_of("/?")).find('@') != std::string_view::npos) {
    return "must not have userinfo";
  }
  return std::nullopt;
}

} // namespace openmoq::moqx::config
