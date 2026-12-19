/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/MoshWire.h"

#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>

#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace openmoq::moqx::mosh {

// A node's path-vector state: the Routes that its neighbours sent, the best Route to each node,
// and what it last sent each neighbour. It does not do I/O. A neighbour is named by this node's
// Link Generation for the session.
class RouteTable {
public:
  using Neighbor = uint64_t;

  explicit RouteTable(NodeRef self);

  const NodeRef& self() const { return self_; }

  void addNeighbor(Neighbor neighbor, NodeRef peer, uint64_t peerLinkCost);
  // Returns the Link Down entry for the closed session, to send to every other neighbour.
  TopologyEntry removeNeighbor(Neighbor neighbor);
  bool hasNeighbor(Neighbor neighbor) const { return neighbors_.contains(neighbor); }
  std::optional<NodeRef> peerOf(Neighbor neighbor) const;
  std::vector<Neighbor> neighbors() const;

  struct ObjectResult {
    // Ask the neighbour for a new group with this NEW_GROUP_REQUEST value.
    std::optional<uint64_t> newGroupRequest;
    // Entries that this node had not seen, for its other neighbours.
    std::vector<TopologyEntry> flood;
    std::vector<std::string> errors;
  };
  // One Object of the neighbour's Routes track. A snapshot replaces the Routes that the neighbour
  // sent before. The table returns one NEW_GROUP_REQUEST after a loss of continuity, and drops
  // changes until that group's snapshot arrives.
  ObjectResult applyObject(Neighbor neighbor, const ReceivedObject& object);

  struct BestRoute {
    // Unset for this node's own Route.
    std::optional<Neighbor> nextHop;
    Route route;
  };
  std::optional<BestRoute> bestRoute(uint64_t nodeId) const;
  // Every node with a Route, this node included.
  std::vector<NodeRef> reachableNodes() const;

  // The full set of Routes for a new group to neighbor. Marks them as sent.
  std::vector<Route> snapshotFor(Neighbor neighbor);
  // ROUTE and ROUTE_DONE for neighbor since the last snapshotFor() or takeUpdates().
  std::vector<Message> takeUpdates(Neighbor neighbor);

private:
  struct NeighborState {
    NodeRef peer;
    uint64_t linkCost{1};
    // Routes in force, by destination Node ID.
    std::map<uint64_t, Route> routes;
    // What this node last sent the neighbour, by destination Node ID.
    std::map<uint64_t, Route> sent;
    // The group of the last snapshot applied from the neighbour's Routes track.
    std::optional<uint64_t> group;
    // Set from a loss of continuity until the next snapshot.
    bool resync{false};
  };

  void recomputeBestRoutes();
  bool usable(const Route& route) const;
  std::map<uint64_t, Route> routesToSend(const NeighborState& state) const;
  void rememberClosed(const Hop& hop);

  NodeRef self_;
  folly::F14FastMap<Neighbor, NeighborState> neighbors_;
  std::map<uint64_t, BestRoute> bestRoutes_;
  std::set<Hop> closedLinks_;
  std::deque<Hop> closedOrder_;
};

} // namespace openmoq::moqx::mosh
