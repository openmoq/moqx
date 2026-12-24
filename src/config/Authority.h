/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Expected.h>

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>

namespace openmoq::moqx::config {

struct HostPort {
  std::string_view host; // an IPv6 address keeps its brackets
  std::optional<std::string_view> port;
};

// Splits "host", "host:port", "[v6]" or "[v6]:port" without resolving the host. The port is the
// text after the colon, which may be empty. An IPv6 address needs brackets.
inline folly::Expected<HostPort, std::string> splitHostPort(std::string_view hostPort) {
  if (hostPort.starts_with('[')) {
    auto close = hostPort.find(']');
    if (close == std::string_view::npos) {
      return folly::makeUnexpected(std::string("an IPv6 address needs a closing ']'"));
    }
    HostPort split{.host = hostPort.substr(0, close + 1)};
    auto rest = hostPort.substr(close + 1);
    if (rest.empty()) {
      return split;
    }
    if (rest.front() != ':') {
      return folly::makeUnexpected(std::string("expected ':' after ']'"));
    }
    split.port = rest.substr(1);
    return split;
  }
  auto colon = hostPort.find(':');
  if (colon == std::string_view::npos) {
    return HostPort{.host = hostPort};
  }
  if (hostPort.find(':', colon + 1) != std::string_view::npos) {
    return folly::makeUnexpected(std::string("an IPv6 address needs brackets"));
  }
  return HostPort{.host = hostPort.substr(0, colon), .port = hostPort.substr(colon + 1)};
}

// RFC 3986 allows an empty port.
inline bool isPortDigits(std::string_view port) {
  return std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; });
}

// Drops the port, keeping IPv6 brackets: "[::1]:443" becomes "[::1]". Returns the authority
// unchanged when it does not split into a host and a numeric port.
inline std::string_view withoutPort(std::string_view authority) {
  auto split = splitHostPort(authority);
  if (!split || (split->port && !isPortDigits(*split->port))) {
    return authority;
  }
  return split->host;
}

} // namespace openmoq::moqx::config
