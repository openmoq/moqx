/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/DrainPolicy.h"

#include <algorithm>
#include <stdexcept>

#include <folly/Conv.h>
#include <folly/String.h>
#include <proxygen/lib/utils/ParseURL.h>

namespace openmoq::moqx {

namespace {

constexpr std::string_view kMoqtScheme = "moqt://";
constexpr std::string_view kHttpsScheme = "https://";

} // namespace

std::string drainDestinationUri(std::string_view destination, bool webTransport) {
  if (!webTransport && destination.starts_with(kHttpsScheme)) {
    return folly::to<std::string>(kMoqtScheme, destination.substr(kHttpsScheme.size()));
  }
  return std::string(destination);
}

std::optional<std::string> drainDestinationError(std::string_view uri) {
  const auto scheme = uri.starts_with(kHttpsScheme) ? kHttpsScheme : kMoqtScheme;
  if (!uri.starts_with(scheme)) {
    return "must start with moqt:// or https://";
  }
  if (uri.size() > kMaxNewSessionUriLength) {
    return "must be at most " + std::to_string(kMaxNewSessionUriLength) + " bytes";
  }
  // The URL parser accepts tabs and bytes above 0x7f outside the host.
  const bool printable = std::ranges::all_of(uri, [](char c) { return c > 0x20 && c < 0x7f; });
  const auto parsed = proxygen::ParseURL::parseURL(uri);
  bool validEscapes = true;
  try {
    folly::uriUnescape<std::string>(uri);
  } catch (const std::invalid_argument&) {
    validEscapes = false;
  }
  if (!printable || !parsed || !parsed->hasHost() || !validEscapes) {
    return "is not a valid URI";
  }
  if (uri.find('#') != std::string_view::npos) {
    return "must not have a fragment";
  }
  // The parser does not report userinfo, so look at the text.
  const auto rest = uri.substr(scheme.size());
  if (rest.substr(0, rest.find_first_of("/?")).find('@') != std::string_view::npos) {
    return "must not have userinfo";
  }
  return std::nullopt;
}

} // namespace openmoq::moqx
