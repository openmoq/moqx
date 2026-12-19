/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/RouteTable.h"

#include <algorithm>
#include <tuple>
#include <variant>

namespace openmoq::moqx::mosh {

namespace {

// Bounds the memory of closed links. A delayed Route through an older one could return.
constexpr size_t kMaxClosedLinks = 4096;

bool pathContains(const Route& route, uint64_t nodeId) {
  return std::any_of(route.path.begin(), route.path.end(), [&](const Hop& hop) {
    return hop.nodeId == nodeId;
  });
}

uint64_t addCost(uint64_t a, uint64_t b) {
  return std::min(kMaxCost, a > kMaxCost - b ? kMaxCost : a + b);
}

} // namespace

RouteTable::RouteTable(NodeRef self) : self_(self) {
  recomputeBestRoutes();
}

void RouteTable::addNeighbor(Neighbor neighbor, NodeRef peer, uint64_t peerLinkCost) {
  auto& state = neighbors_[neighbor];
  state.peer = peer;
  state.linkCost = std::max<uint64_t>(1, peerLinkCost);
}

TopologyEntry RouteTable::removeNeighbor(Neighbor neighbor) {
  neighbors_.erase(neighbor);
  rememberClosed({self_.nodeId, self_.bootId, neighbor});
  recomputeBestRoutes();
  return {TopologyEntry::Status::LinkDown, self_.nodeId, self_.bootId, neighbor};
}

std::optional<NodeRef> RouteTable::peerOf(Neighbor neighbor) const {
  auto it = neighbors_.find(neighbor);
  return it == neighbors_.end() ? std::nullopt : std::optional(it->second.peer);
}

std::vector<RouteTable::Neighbor> RouteTable::neighbors() const {
  std::vector<Neighbor> out;
  out.reserve(neighbors_.size());
  for (const auto& [neighbor, _] : neighbors_) {
    out.push_back(neighbor);
  }
  std::sort(out.begin(), out.end());
  return out;
}

RouteTable::ObjectResult RouteTable::applyObject(Neighbor neighbor, const ReceivedObject& object) {
  ObjectResult result;
  auto it = neighbors_.find(neighbor);
  if (it == neighbors_.end()) {
    return result;
  }
  auto& state = it->second;
  const bool snapshot = object.kind == ReceivedObject::Kind::Snapshot;
  const bool lost =
      object.kind == ReceivedObject::Kind::Reset || (!snapshot && state.group != object.group);
  auto messages = lost ? folly::Expected<std::vector<Message>, std::string>{}
                       : decodeObject(object.payload.get());
  if (lost) {
    result.errors.emplace_back("lost continuity");
  } else if (messages.hasError()) {
    result.errors.push_back("malformed object: " + messages.error());
  }
  if (lost || messages.hasError()) {
    if (!std::exchange(state.resync, true)) {
      result.newGroupRequest = state.group ? *state.group + 1 : 0;
    }
    return result;
  }
  if (!snapshot && state.resync) {
    return result;
  }
  if (snapshot) {
    state.resync = false;
    state.group = object.group;
    state.routes.clear();
  }
  for (auto& message : messages.value()) {
    if (auto* route = std::get_if<Route>(&message)) {
      const auto& last = route->path.back();
      if (last.nodeId != state.peer.nodeId || last.bootId != state.peer.bootId) {
        result.errors.emplace_back("a Route that does not end at the sender");
        continue;
      }
      const auto destination = route->path.front().nodeId;
      state.routes[destination] = std::move(*route);
    } else if (snapshot) {
      continue;
    } else if (auto* done = std::get_if<RouteDone>(&message)) {
      state.routes.erase(done->nodeId);
    } else if (auto* change = std::get_if<TopologyChange>(&message)) {
      for (const auto& entry : change->entries) {
        Hop hop{entry.nodeId, entry.bootId, entry.linkGeneration};
        if (entry.status == TopologyEntry::Status::LinkDown && !closedLinks_.contains(hop)) {
          rememberClosed(hop);
          result.flood.push_back(entry);
        }
      }
    }
  }
  recomputeBestRoutes();
  return result;
}

std::optional<RouteTable::BestRoute> RouteTable::bestRoute(uint64_t nodeId) const {
  auto it = bestRoutes_.find(nodeId);
  return it == bestRoutes_.end() ? std::nullopt : std::optional(it->second);
}

std::vector<NodeRef> RouteTable::reachableNodes() const {
  std::vector<NodeRef> out;
  out.reserve(bestRoutes_.size());
  for (const auto& [_, best] : bestRoutes_) {
    out.push_back(best.route.destination());
  }
  return out;
}

std::vector<Route> RouteTable::snapshotFor(Neighbor neighbor) {
  auto it = neighbors_.find(neighbor);
  if (it == neighbors_.end()) {
    return {};
  }
  it->second.sent = routesToSend(it->second);
  std::vector<Route> out;
  out.reserve(it->second.sent.size());
  for (const auto& [_, route] : it->second.sent) {
    out.push_back(route);
  }
  return out;
}

std::vector<Message> RouteTable::takeUpdates(Neighbor neighbor) {
  auto it = neighbors_.find(neighbor);
  if (it == neighbors_.end()) {
    return {};
  }
  auto& state = it->second;
  auto exports = routesToSend(state);
  std::vector<Message> out;
  for (const auto& [destination, route] : exports) {
    auto sent = state.sent.find(destination);
    if (sent == state.sent.end() || sent->second != route) {
      out.emplace_back(route);
    }
  }
  for (const auto& [destination, _] : state.sent) {
    if (!exports.contains(destination)) {
      out.emplace_back(RouteDone{destination});
    }
  }
  state.sent = std::move(exports);
  return out;
}

bool RouteTable::usable(const Route& route) const {
  if (route.path.size() >= kMaxHops || pathContains(route, self_.nodeId)) {
    return false;
  }
  return std::none_of(route.path.begin(), route.path.end(), [&](const Hop& hop) {
    return closedLinks_.contains(hop);
  });
}

void RouteTable::recomputeBestRoutes() {
  bestRoutes_.clear();
  bestRoutes_[self_.nodeId] =
      BestRoute{std::nullopt, Route{{{self_.nodeId, self_.bootId, 0}}, 0, false}};

  // Highest destination Boot ID, then not draining, then lowest cost, then fewest Hops, then
  // lowest neighbour Node ID.
  auto rank = [](const Route& route, const NodeRef& peer) {
    return std::tuple(
        ~route.path.front().bootId,
        route.draining,
        route.cost,
        route.path.size(),
        peer.nodeId
    );
  };
  std::map<uint64_t, NodeRef> bestPeer;
  for (const auto& [neighbor, state] : neighbors_) {
    for (const auto& [destination, route] : state.routes) {
      if (destination == self_.nodeId || !usable(route)) {
        continue;
      }
      Route candidate{route.path, addCost(route.cost, state.linkCost), route.draining};
      candidate.path.push_back({self_.nodeId, self_.bootId, neighbor});
      auto current = bestRoutes_.find(destination);
      if (current == bestRoutes_.end() ||
          rank(candidate, state.peer) < rank(current->second.route, bestPeer[destination])) {
        bestRoutes_[destination] = BestRoute{neighbor, std::move(candidate)};
        bestPeer[destination] = state.peer;
      }
    }
  }
}

std::map<uint64_t, Route> RouteTable::routesToSend(const NeighborState& state) const {
  std::map<uint64_t, Route> out;
  for (const auto& [destination, best] : bestRoutes_) {
    if (!pathContains(best.route, state.peer.nodeId)) {
      out.emplace(destination, best.route);
    }
  }
  return out;
}

void RouteTable::rememberClosed(const Hop& hop) {
  if (!closedLinks_.insert(hop).second) {
    return;
  }
  closedOrder_.push_back(hop);
  if (closedOrder_.size() > kMaxClosedLinks) {
    closedLinks_.erase(closedOrder_.front());
    closedOrder_.pop_front();
  }
}

} // namespace openmoq::moqx::mosh
