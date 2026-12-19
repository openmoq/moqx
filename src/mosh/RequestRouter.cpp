/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/RequestRouter.h"

#include <folly/hash/FnvHash.h>
#include <folly/lang/Bits.h>

#include <algorithm>
#include <tuple>

using namespace moxygen;

namespace openmoq::moqx::mosh {

uint64_t rendezvousHash(const FullTrackName& ftn, uint64_t nodeId) {
  uint64_t hash = folly::hash::fnva64_hash_start;
  for (const auto& field : ftn.trackNamespace.trackNamespace) {
    hash = folly::hash::fnva64_append_byte(folly::hash::fnva64(field, hash), 0);
  }
  hash = folly::hash::fnva64(ftn.trackName, hash);
  const uint64_t node = folly::Endian::big(nodeId);
  return folly::hash::fnva64_buf(&node, sizeof(node), hash);
}

std::vector<NodeRef> RequestRouter::rank(
    const FullTrackName& ftn,
    const std::vector<SourceView>& sources,
    const RouteTable& routes
) const {
  struct Candidate {
    std::tuple<bool, bool, uint64_t, uint64_t> rank;
    NodeRef node;
  };
  size_t bestDepth = 0;
  std::vector<std::pair<size_t, Candidate>> candidates;
  for (const auto& source : sources) {
    if (!source.announcements) {
      continue;
    }
    for (const auto& [key, sourceCost] : *source.announcements) {
      if (isReservedNamespace(key.trackNamespace)) {
        continue;
      }
      size_t depth = 0;
      if (key.kind == AnnounceKind::Track) {
        if (key.trackNamespace != ftn.trackNamespace || key.trackName != ftn.trackName) {
          continue;
        }
        depth = ftn.trackNamespace.size() + 1;
      } else {
        if (!ftn.trackNamespace.startsWith(key.trackNamespace)) {
          continue;
        }
        depth = key.trackNamespace.size();
      }
      auto best = routes.bestRoute(source.node.nodeId);
      const bool reachable =
          best && best->route.destination().bootId == source.node.bootId && !source.held;
      const bool draining = best && best->route.draining;
      const uint64_t cost = best ? std::min(kMaxCost, best->route.cost + sourceCost) : kMaxCost;
      candidates.push_back(
          {depth,
           Candidate{
               {!reachable, draining, cost, rendezvousHash(ftn, source.node.nodeId)},
               source.node,
           }}
      );
      bestDepth = std::max(bestDepth, depth);
    }
  }
  std::vector<const Candidate*> longest;
  for (const auto& [depth, candidate] : candidates) {
    if (depth == bestDepth) {
      longest.push_back(&candidate);
    }
  }
  std::sort(longest.begin(), longest.end(), [](const Candidate* a, const Candidate* b) {
    return a->rank < b->rank;
  });
  std::vector<NodeRef> ranked;
  ranked.reserve(longest.size());
  for (const auto* candidate : longest) {
    ranked.push_back(candidate->node);
  }
  return ranked;
}

folly::Expected<NodeRef, std::string> RequestRouter::choose(
    const FullTrackName& ftn,
    const TrackRequestParameters& params,
    const std::vector<SourceView>& sources,
    const RouteTable& routes
) const {
  NodeRef source;
  if (const auto* param = params.getFirstParam(kSourceParam)) {
    auto requested = decodeSourceParam(param->asString);
    if (!requested) {
      return folly::makeUnexpected(std::string("malformed MOSH_SOURCE"));
    }
    if (requested->scopeId != scopeId_) {
      return folly::makeUnexpected(std::string("MOSH_SOURCE names another Scope"));
    }
    if (requested->nodes.size() != 1) {
      return folly::makeUnexpected(std::string("MOSH_SOURCE names more than one node"));
    }
    if (requested->nodes[0].nodeId == self_.nodeId) {
      return folly::makeUnexpected(std::string("no local publisher"));
    }
    source = requested->nodes[0];
  } else {
    auto ranked = rank(ftn, sources, routes);
    if (ranked.empty()) {
      return folly::makeUnexpected(std::string("no source announced the name"));
    }
    source = ranked.front();
  }
  auto best = routes.bestRoute(source.nodeId);
  if (!best || best->route.destination().bootId != source.bootId) {
    return folly::makeUnexpected(std::string("no Route to the source"));
  }
  return source;
}

} // namespace openmoq::moqx::mosh
