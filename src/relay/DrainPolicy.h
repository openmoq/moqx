/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <folly/SocketAddress.h>
#include <folly/coro/Task.h>

namespace openmoq::moqx {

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

  // Returns a moqt:// URI, or nullopt when there is nowhere to send the session. Called once per
  // session, on the session's executor, so concurrently for sessions on different threads.
  // ServiceDrain cancels it after kPolicyTimeout. An error or a timeout counts as nullopt.
  virtual folly::coro::Task<std::optional<std::string>> destinationFor(DrainSession session) = 0;
};

// Sends every session to the same URI.
class StaticDrainPolicy : public DrainPolicy {
public:
  // destination must pass config::drainDestinationError().
  explicit StaticDrainPolicy(std::string destination) : destination_(std::move(destination)) {}

  folly::coro::Task<std::optional<std::string>> destinationFor(DrainSession /*session*/) override {
    co_return destination_;
  }

private:
  const std::string destination_;
};

// The New Session URI that sends a session to destination. A destination without a path and
// query takes the session's. Before draft 18 moqt:// means raw QUIC only, so a WebTransport
// session gets https://. Returns nullopt for a destination that is invalid, or too long for
// GOAWAY once the path is added.
std::optional<std::string> newSessionUri(
    std::string_view destination,
    std::string_view sessionPath,
    bool webTransport,
    uint64_t draftMajorVersion
);

} // namespace openmoq::moqx
