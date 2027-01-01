/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/PeerEndpoint.h"

#include "config/Authority.h"

#include <folly/Conv.h>
#include <folly/IPAddress.h>
#include <folly/String.h>

namespace openmoq::moqx::config {

namespace {

constexpr size_t kMaxHostnameLength = 253;

bool isHostnameChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
}

std::optional<std::string> hostnameProblem(std::string_view host) {
  if (host.empty() || host.size() > kMaxHostnameLength) {
    return std::string("peer host must be 1 to 253 characters");
  }
  for (char c : host) {
    if (!isHostnameChar(c)) {
      return std::string("peer host is not an IP address or a hostname");
    }
  }
  if (host.find("..") != std::string_view::npos) {
    return std::string("peer host contains '..'");
  }
  if (host.front() == '.' || host.back() == '.' || host.front() == '-' || host.back() == '-') {
    return std::string("peer host has an invalid leading or trailing character");
  }
  return std::nullopt;
}

} // namespace

std::string_view stripIpv6Brackets(std::string_view host) {
  if (host.size() > 1 && host.front() == '[' && host.back() == ']') {
    host.remove_prefix(1);
    host.remove_suffix(1);
  }
  return host;
}

folly::Expected<std::string, std::string> normalizePeerHost(std::string_view raw) {
  const auto host = stripIpv6Brackets(raw);
  const bool bracketed = host.size() != raw.size();
  if (auto ip = folly::IPAddress::tryFromString(host)) {
    if (bracketed && !ip->isV6()) {
      return folly::makeUnexpected(std::string("brackets are only for an IPv6 address"));
    }
    // Value and error are both std::string, so the success path is built explicitly.
    if (ip->isIPv4Mapped()) {
      return folly::makeExpected<std::string>(folly::IPAddress::createIPv4(*ip).str());
    }
    return folly::makeExpected<std::string>(ip->str());
  }
  if (bracketed) {
    return folly::makeUnexpected(std::string("brackets are only for an IPv6 address"));
  }
  std::string lower(host);
  folly::toLowerAscii(lower);
  if (auto problem = hostnameProblem(lower)) {
    return folly::makeUnexpected(std::move(*problem));
  }
  return folly::makeExpected<std::string>(std::move(lower));
}

bool isLoopbackHost(std::string_view normalizedHost) {
  if (normalizedHost == "localhost") {
    return true;
  }
  auto ip = folly::IPAddress::tryFromString(normalizedHost);
  return ip && ip->isLoopback();
}

folly::Expected<PeerEndpoint, std::string> parsePeerEndpoint(std::string_view hostPort) {
  auto split = splitHostPort(hostPort);
  if (!split) {
    return folly::makeUnexpected(std::move(split.error()));
  }
  if (!split->port) {
    auto expected = hostPort.starts_with('[') ? "expected [address]:port" : "expected host:port";
    return folly::makeUnexpected(std::string(expected));
  }
  auto port = folly::tryTo<uint16_t>(*split->port);
  if (!port || *port == 0) {
    return folly::makeUnexpected(std::string("peer port must be from 1 to 65535"));
  }
  auto normalized = normalizePeerHost(split->host);
  if (!normalized) {
    return folly::makeUnexpected(std::move(normalized.error()));
  }
  return PeerEndpoint{.host = std::move(*normalized), .port = *port};
}

std::optional<std::string> validateNodeId(std::string_view id) {
  if (id.empty() || id.size() > 128) {
    return std::string("node_id must be 1 to 128 characters");
  }
  for (unsigned char c : id) {
    if (c < 0x21 || c > 0x7E) {
      return std::string("node_id must be printable ASCII without spaces");
    }
  }
  return std::nullopt;
}

} // namespace openmoq::moqx::config
