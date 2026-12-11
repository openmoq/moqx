/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The admin view of moq-fabric. Plain types, so relay and admin headers do not
// include moq-fabric's (which pull in spdlog).

namespace openmoq::moqx::fabric {

struct PeerInfo {
  uint64_t sessionId{0};
  std::string origin;
  std::string status;
  std::string host;
  uint16_t port{0};
  bool identified{false};
  std::string nodeId;
  std::string contact;
  std::string nodeType;
  uint64_t srttUs{0};
  uint64_t metric{0};
  uint64_t nodeMetric{0};
  uint64_t connectTimeUs{0};
  uint64_t subscribeTracks{0};
  uint64_t publishes{0};
  uint64_t activeStreams{0};
};

struct FabricStatus {
  std::string nodeId;
  std::string contact;
  std::string nodeType;
  uint64_t nodeMetric{0};
  uint16_t listenPort{0};
  std::vector<PeerInfo> peers;
};

} // namespace openmoq::moqx::fabric
