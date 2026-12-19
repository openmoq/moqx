/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/SourcePlan.h"

#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>

namespace openmoq::moqx::mosh {

SourcePlan planSources(
    const std::vector<NodeRef>& reachable,
    const std::vector<FollowedSource>& followed,
    std::chrono::steady_clock::time_point now,
    std::chrono::milliseconds hold
) {
  SourcePlan plan;
  folly::F14FastMap<uint64_t, uint64_t> bootOf;
  for (const auto& node : reachable) {
    bootOf[node.nodeId] = node.bootId;
  }
  folly::F14FastSet<uint64_t> known;
  for (const auto& source : followed) {
    known.insert(source.node.nodeId);
    auto it = bootOf.find(source.node.nodeId);
    if (it != bootOf.end()) {
      if (it->second != source.node.bootId) {
        // The node restarted: its earlier run's Announcements are gone.
        plan.drop.push_back(source.node.nodeId);
        plan.follow.push_back({source.node.nodeId, it->second});
      } else if (source.unreachableSince) {
        plan.recovered.push_back(source.node.nodeId);
      }
      continue;
    }
    if (!source.unreachableSince) {
      plan.lost.push_back(source.node.nodeId);
    }
    if (now - source.unreachableSince.value_or(now) >= hold) {
      plan.drop.push_back(source.node.nodeId);
    } else {
      plan.holding = true;
    }
  }
  for (const auto& node : reachable) {
    if (!known.contains(node.nodeId)) {
      plan.follow.push_back(node);
    }
  }
  return plan;
}

} // namespace openmoq::moqx::mosh
