/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <folly/SocketAddress.h>

namespace openmoq::moqx {

// GOAWAY's limit on the New Session URI, in bytes.
inline constexpr size_t kMaxNewSessionUriLength = 8192;

// Why a destination cannot be used, or nullopt when it can. A destination is a moqt:// or https://
// URI, or the same without the scheme. It has a host, and no userinfo or fragment.
std::optional<std::string> drainDestinationError(std::string_view destination);

// The New Session URI for a destination that passed drainDestinationError(). WebTransport clients
// get the destination's own scheme, or https:// when it has none; all others get moqt://.
std::string drainDestinationUri(std::string_view destination, bool webTransport);

// A session on a draining service.
struct DrainSession {
  std::string service;
  std::string authority;
  std::string path;
  folly::SocketAddress peer;
  bool isRelayPeer{false}; // negotiated MoQ Cluster
  bool isNew{false};       // arrived after the drain started
};

// Chooses where a draining service sends its clients.
class DrainPolicy {
public:
  virtual ~DrainPolicy() = default;

  // A destination for the session, or nullopt when there is nowhere to send it. Called once per
  // session, on the session's executor, so concurrently for sessions on different threads. Must
  // not block.
  virtual std::optional<std::string> destinationFor(const DrainSession& session) = 0;
};

// Sends every session to the same destination.
class StaticDrainPolicy : public DrainPolicy {
public:
  // destination must pass drainDestinationError().
  explicit StaticDrainPolicy(std::string destination) : destination_(std::move(destination)) {}

  std::optional<std::string> destinationFor(const DrainSession& /*session*/) override {
    return destination_;
  }

private:
  const std::string destination_;
};

} // namespace openmoq::moqx
