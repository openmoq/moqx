/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Resolved moq-fabric settings. Field names follow moq::fabric::Config.
// Certificate and key values are filesystem paths. The private key is never
// copied into this struct.
namespace openmoq::moqx::config {

inline constexpr uint16_t kFabricDefaultListenPort = 33434;
inline constexpr uint64_t kFabricDefaultNodeMetric = 100;
inline constexpr uint32_t kFabricDefaultObjectTtlMs = 5000;
inline constexpr uint64_t kFabricDefaultCheckIntervalMs = 5000;
inline constexpr uint64_t kFabricMinCheckIntervalMs = 2000;
// moq-fabric's shutdown waits up to half an interval, inside the 10 s shutdown watchdog.
inline constexpr uint64_t kFabricMaxCheckIntervalMs = 10000;
inline constexpr uint32_t kFabricDefaultInitQueueSize = 5000;
inline constexpr size_t kFabricMaxPeers = 128;

enum class FabricNodeType { Via, Edge, Stub };

struct FabricTlsConfig {
  std::string certFile;
  std::string keyFile;
  bool operator==(const FabricTlsConfig&) const = default;
};

struct FabricPeer {
  std::string host;
  uint16_t port{0};
  std::optional<uint64_t> metric;
  bool operator==(const FabricPeer&) const = default;
};

struct FabricConfig {
  std::string nodeId;
  FabricNodeType nodeType{FabricNodeType::Edge};
  uint64_t nodeMetric{kFabricDefaultNodeMetric};
  uint16_t listenPort{kFabricDefaultListenPort};
  std::vector<FabricPeer> peers;
  FabricTlsConfig tls;
  uint32_t objectTtlMs{kFabricDefaultObjectTtlMs};
  uint64_t checkIntervalMs{kFabricDefaultCheckIntervalMs};
  uint32_t initQueueSize{kFabricDefaultInitQueueSize};
  bool debug{false};
  bool operator==(const FabricConfig&) const = default;
};

} // namespace openmoq::moqx::config
