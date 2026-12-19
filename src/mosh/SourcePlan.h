/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/MoshWire.h"

#include <chrono>
#include <optional>
#include <vector>

namespace openmoq::moqx::mosh {

// A Source Node whose Announcements this node follows.
struct FollowedSource {
  NodeRef node;
  std::optional<std::chrono::steady_clock::time_point> unreachableSince;
};

struct SourcePlan {
  // Nodes to start following: new ones, and restarted ones under their new Boot ID.
  std::vector<NodeRef> follow;
  // Followed nodes to drop: restarted, or unreachable past the hold.
  std::vector<uint64_t> drop;
  // Followed nodes that the Routes stopped reaching now.
  std::vector<uint64_t> lost;
  // Followed nodes that the Routes reach again within the hold.
  std::vector<uint64_t> recovered;
  // A followed node is within its hold, so the plan changes when the hold ends.
  bool holding{false};
};

// Which Source Nodes to follow, given the nodes that the Routes reach other than this one. A
// node stays followed until hold has passed after the Routes stop reaching it.
SourcePlan planSources(
    const std::vector<NodeRef>& reachable,
    const std::vector<FollowedSource>& followed,
    std::chrono::steady_clock::time_point now,
    std::chrono::milliseconds hold
);

} // namespace openmoq::moqx::mosh
