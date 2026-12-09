/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Expected.h>

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace openmoq::moqx::config {

// Host and node-id checks for fabric config and the admin add/remove/restart
// calls. A host is a hostname or an IP literal, never a URL, and neither value
// can carry a newline into a log line. Private and loopback addresses are
// allowed because a relay mesh dials them on purpose.

struct PeerEndpoint {
  std::string host;
  uint16_t port{0};
  auto operator<=>(const PeerEndpoint&) const = default;
};

// "[::1]" becomes "::1". Any other value is returned unchanged.
std::string_view stripIpv6Brackets(std::string_view host);

// An IP literal, with or without IPv6 brackets, becomes its canonical text, and an
// IPv4-mapped IPv6 address becomes IPv4. A hostname is lowercased. Two spellings
// of one peer therefore normalize to the same string.
folly::Expected<std::string, std::string> normalizePeerHost(std::string_view raw);

// True for "localhost" and loopback addresses. Takes a normalized host.
bool isLoopbackHost(std::string_view normalizedHost);

// Splits "host:port" or "[v6]:port" without resolving the host, then normalizes
// the host. Port 0 is rejected.
folly::Expected<PeerEndpoint, std::string> parsePeerEndpoint(std::string_view hostPort);

std::optional<std::string> validateNodeId(std::string_view id);

} // namespace openmoq::moqx::config
