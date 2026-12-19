/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/RouteTable.h"

#include <folly/portability/GTest.h>

#include <map>
#include <memory>

using namespace openmoq::moqx::mosh;

namespace {

ReceivedObject
object(ReceivedObject::Kind kind, uint64_t group, const std::vector<Message>& messages) {
  return ReceivedObject{.kind = kind, .group = group, .payload = encodeObject(messages)};
}

ReceivedObject snapshot(uint64_t group, const std::vector<Message>& messages) {
  return object(ReceivedObject::Kind::Snapshot, group, messages);
}

ReceivedObject change(uint64_t group, const std::vector<Message>& messages) {
  return object(ReceivedObject::Kind::Change, group, messages);
}

// Nodes wired by sessions. pump() delivers every pending Routes-track message until the
// tables stop changing, the way the Routes track would.
class Mesh {
public:
  RouteTable& add(uint64_t nodeId, uint64_t bootId = 1) {
    auto& table = tables_[nodeId];
    table = std::make_unique<RouteTable>(NodeRef{nodeId, bootId});
    return *table;
  }
  RouteTable& at(uint64_t nodeId) { return *tables_.at(nodeId); }

  // Returns the Link Generation that each side gave the session.
  std::pair<uint64_t, uint64_t>
  link(uint64_t a, uint64_t b, uint64_t costAB = 1, uint64_t costBA = 1) {
    const uint64_t genA = ++generation_;
    const uint64_t genB = ++generation_;
    at(a).addNeighbor(genA, at(b).self(), costBA);
    at(b).addNeighbor(genB, at(a).self(), costAB);
    links_.push_back({a, genA, b, genB});
    sendSnapshot(a, genA, b, genB);
    sendSnapshot(b, genB, a, genA);
    pump();
    return {genA, genB};
  }

  // Closes the session between a and b. Each side tells its other neighbours.
  void unlink(uint64_t a, uint64_t b) {
    for (auto it = links_.begin(); it != links_.end(); ++it) {
      if ((it->a == a && it->b == b) || (it->a == b && it->b == a)) {
        auto link = *it;
        links_.erase(it);
        auto downA = at(link.a).removeNeighbor(link.genA);
        auto downB = at(link.b).removeNeighbor(link.genB);
        flood(link.a, std::nullopt, {downA});
        flood(link.b, std::nullopt, {downB});
        pump();
        return;
      }
    }
    FAIL() << "no link " << a << "-" << b;
  }

  // Delivers a Link Down entry to node from its neighbour on generation, as if it arrived
  // first on that path.
  void deliverTopology(uint64_t node, uint64_t generation, TopologyEntry entry) {
    auto result = at(node).applyObject(generation, change(0, {TopologyChange{{entry}}}));
    flood(node, generation, result.flood);
  }

  void pump() {
    for (bool moved = true; moved;) {
      moved = false;
      for (const auto& link : links_) {
        moved |= deliver(link.a, link.genA, link.b, link.genB);
        moved |= deliver(link.b, link.genB, link.a, link.genA);
      }
    }
  }

private:
  struct Link {
    uint64_t a, genA, b, genB;
  };

  void sendSnapshot(uint64_t from, uint64_t fromGen, uint64_t to, uint64_t toGen) {
    auto routes = at(from).snapshotFor(fromGen);
    std::vector<Message> messages(routes.begin(), routes.end());
    EXPECT_TRUE(at(to).applyObject(toGen, snapshot(0, messages)).errors.empty());
  }

  bool deliver(uint64_t from, uint64_t fromGen, uint64_t to, uint64_t toGen) {
    auto updates = at(from).takeUpdates(fromGen);
    if (updates.empty()) {
      return false;
    }
    EXPECT_TRUE(at(to).applyObject(toGen, change(0, updates)).errors.empty());
    return true;
  }

  void flood(uint64_t node, std::optional<uint64_t> except, std::vector<TopologyEntry> entries) {
    if (entries.empty()) {
      return;
    }
    for (const auto& link : links_) {
      auto send = [&](uint64_t from, uint64_t fromGen, uint64_t to, uint64_t toGen) {
        if (from == node && fromGen != except) {
          deliverTopology(to, toGen, entries.front());
          for (size_t i = 1; i < entries.size(); ++i) {
            deliverTopology(to, toGen, entries[i]);
          }
        }
      };
      send(link.a, link.genA, link.b, link.genB);
      send(link.b, link.genB, link.a, link.genA);
    }
  }

  std::map<uint64_t, std::unique_ptr<RouteTable>> tables_;
  std::vector<Link> links_;
  uint64_t generation_{0};
};

std::vector<uint64_t> nodesOf(const Route& route) {
  std::vector<uint64_t> out;
  for (const auto& hop : route.path) {
    out.push_back(hop.nodeId);
  }
  return out;
}

} // namespace

TEST(RouteTableTest, HoldsARouteToItself) {
  RouteTable table({5, 9});
  auto best = table.bestRoute(5);
  ASSERT_TRUE(best);
  EXPECT_FALSE(best->nextHop);
  EXPECT_EQ(best->route.cost, 0u);
  EXPECT_EQ(best->route.path, (std::vector<Hop>{{5, 9, 0}}));
}

TEST(RouteTableTest, LearnsRoutesAcrossAChain) {
  Mesh mesh;
  mesh.add(1);
  mesh.add(2);
  mesh.add(3);
  auto [gen12, gen21] = mesh.link(1, 2);
  // 3 charges 4 for what it sends 2.
  mesh.link(2, 3, 1, 4);

  auto best = mesh.at(1).bestRoute(3);
  ASSERT_TRUE(best);
  EXPECT_EQ(best->nextHop, gen12);
  EXPECT_EQ(nodesOf(best->route), (std::vector<uint64_t>{3, 2, 1}));
  EXPECT_EQ(best->route.cost, 5u);
  EXPECT_EQ(mesh.at(2).bestRoute(3)->route.cost, 4u);
  EXPECT_EQ(mesh.at(3).bestRoute(1)->route.cost, 2u);
  EXPECT_EQ(mesh.at(1).reachableNodes().size(), 3u);
  (void)gen21;
}

TEST(RouteTableTest, PicksTheCheapestPathAndBreaksTiesByNeighbourNodeId) {
  Mesh mesh;
  for (uint64_t n : {1, 2, 3, 4}) {
    mesh.add(n);
  }
  // 1-2-4 and 1-3-4, equal cost.
  mesh.link(1, 2);
  mesh.link(1, 3);
  mesh.link(2, 4);
  mesh.link(3, 4);
  EXPECT_EQ(nodesOf(mesh.at(1).bestRoute(4)->route), (std::vector<uint64_t>{4, 2, 1}));

  // 4 now charges 5 for what it sends 2, so 1 goes through 3.
  mesh.unlink(2, 4);
  mesh.link(2, 4, 1, 5);
  EXPECT_EQ(nodesOf(mesh.at(1).bestRoute(4)->route), (std::vector<uint64_t>{4, 3, 1}));
  EXPECT_EQ(mesh.at(1).bestRoute(4)->route.cost, 2u);
}

TEST(RouteTableTest, ReroutesWhenALinkCloses) {
  Mesh mesh;
  for (uint64_t n : {1, 2, 3, 4}) {
    mesh.add(n);
  }
  mesh.link(1, 2);
  mesh.link(2, 4);
  mesh.link(1, 3);
  mesh.link(3, 4, 1, 3);
  EXPECT_EQ(nodesOf(mesh.at(1).bestRoute(4)->route), (std::vector<uint64_t>{4, 2, 1}));

  mesh.unlink(2, 4);
  auto best = mesh.at(1).bestRoute(4);
  ASSERT_TRUE(best);
  EXPECT_EQ(nodesOf(best->route), (std::vector<uint64_t>{4, 3, 1}));
  EXPECT_EQ(best->route.cost, 4u);

  mesh.unlink(3, 4);
  EXPECT_FALSE(mesh.at(1).bestRoute(4));
  EXPECT_EQ(mesh.at(1).reachableNodes().size(), 3u);
}

TEST(RouteTableTest, LinkDownDropsRoutesFromEveryNeighbour) {
  RouteTable table({1, 1});
  table.addNeighbor(10, {2, 1}, 1);
  table.addNeighbor(11, {3, 1}, 1);
  // Both neighbours reach 4 through the link 4-2, which 2 numbers 7.
  table.applyObject(10, snapshot(0, {Route{{{4, 1, 0}, {2, 1, 7}}, 1}}));
  table.applyObject(11, snapshot(0, {Route{{{4, 1, 0}, {2, 1, 7}, {3, 1, 2}}, 2}}));
  ASSERT_TRUE(table.bestRoute(4));

  const TopologyChange down{{{TopologyEntry::Status::LinkDown, 2, 1, 7}}};
  EXPECT_EQ(table.applyObject(11, change(0, {down})).flood.size(), 1u);
  EXPECT_FALSE(table.bestRoute(4));
  // Seen already: not forwarded again.
  EXPECT_TRUE(table.applyObject(10, change(0, {down})).flood.empty());
  // A delayed Route through the closed link stays unused.
  table.applyObject(10, change(0, {Route{{{4, 1, 0}, {2, 1, 7}}, 1}}));
  EXPECT_FALSE(table.bestRoute(4));
  // A Route over the reconnected link is used.
  table.applyObject(10, change(0, {Route{{{4, 1, 0}, {2, 1, 8}}, 1}}));
  EXPECT_TRUE(table.bestRoute(4));
}

TEST(RouteTableTest, RejectsARouteThatDoesNotEndAtTheSender) {
  RouteTable table({1, 1});
  table.addNeighbor(10, {2, 1}, 1);
  // The wrong node, and the right node with a stale boot.
  auto result = table.applyObject(
      10,
      snapshot(0, {Route{{{4, 1, 0}, {3, 1, 2}}, 1}, Route{{{4, 1, 0}, {2, 0, 2}}, 1}})
  );
  EXPECT_EQ(result.errors.size(), 2u);
  EXPECT_FALSE(table.bestRoute(4));
}

TEST(RouteTableTest, IgnoresRoutesThroughItself) {
  RouteTable table({1, 1});
  table.addNeighbor(10, {2, 1}, 1);
  auto result = table.applyObject(10, snapshot(0, {Route{{{4, 1, 0}, {1, 1, 3}, {2, 1, 4}}, 2}}));
  EXPECT_TRUE(result.errors.empty());
  EXPECT_FALSE(table.bestRoute(4));
}

TEST(RouteTableTest, ANewSnapshotReplacesTheNeighboursRoutes) {
  RouteTable table({1, 1});
  table.addNeighbor(10, {2, 1}, 1);
  table.applyObject(10, snapshot(0, {Route{{{2, 1, 0}}, 0}, Route{{{3, 1, 0}, {2, 1, 5}}, 1}}));
  ASSERT_TRUE(table.bestRoute(3));

  table.applyObject(10, snapshot(1, {Route{{{2, 1, 0}}, 0}}));
  EXPECT_FALSE(table.bestRoute(3));
  EXPECT_TRUE(table.bestRoute(2));
}

TEST(RouteTableTest, PrefersTheNewestBoot) {
  RouteTable table({1, 1});
  table.addNeighbor(10, {2, 1}, 1);
  table.addNeighbor(11, {3, 1}, 1);
  table.applyObject(10, snapshot(0, {Route{{{4, 100, 0}, {2, 1, 5}}, 1}}));
  table.applyObject(11, snapshot(0, {Route{{{4, 200, 0}, {3, 1, 5}}, 9}}));
  EXPECT_EQ(table.bestRoute(4)->route.destination(), (NodeRef{4, 200}));
}

TEST(RouteTableTest, DoesNotSendANeighbourRoutesThroughIt) {
  Mesh mesh;
  mesh.add(1);
  mesh.add(2);
  mesh.add(3);
  auto [gen12, gen21] = mesh.link(1, 2);
  mesh.link(2, 3);
  // 1's only Route to 3 runs through 2, so 1 does not offer it back to 2.
  for (const auto& route : mesh.at(1).snapshotFor(gen12)) {
    EXPECT_NE(route.destination().nodeId, 3u);
    EXPECT_NE(route.destination().nodeId, 2u);
  }
  (void)gen21;
}

TEST(RouteTableTest, WithdrawsARouteThatStartsToPassThroughTheNeighbour) {
  RouteTable table({1, 1});
  table.addNeighbor(10, {2, 1}, 1);
  table.addNeighbor(11, {3, 1}, 1);
  table.applyObject(11, snapshot(0, {Route{{{4, 1, 0}, {3, 1, 5}}, 1}}));
  table.applyObject(10, snapshot(0, {}));
  (void)table.snapshotFor(10);
  table.applyObject(10, change(0, {Route{{{2, 1, 0}}, 0}}));
  (void)table.takeUpdates(10);

  // 2 offers a cheaper way to 4, so 1's best Route now passes through 2.
  table.applyObject(10, change(0, {Route{{{4, 1, 0}, {2, 1, 6}}, 0}}));
  auto updates = table.takeUpdates(10);
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates[0], Message(RouteDone{4}));
}

namespace {

constexpr RouteTable::Neighbor kNeighbor = 1;
const NodeRef kSelf{3, 1};
const NodeRef kPeer{1, 1};

// The neighbor's own Route, and its Route to node 2.
Route toPeer() {
  return Route{.path = {Hop{kPeer.nodeId, kPeer.bootId, 0}}, .cost = 0};
}
Route toNode2() {
  return Route{.path = {Hop{2, 1, 0}, Hop{kPeer.nodeId, kPeer.bootId, 7}}, .cost = 1};
}

// One neighbor's Routes track, as MoshNode delivers it.
class RouteTableObjectTest : public ::testing::Test {
protected:
  RouteTableObjectTest() { routes.addNeighbor(kNeighbor, kPeer, 1); }

  RouteTable routes{kSelf};
};

TEST_F(RouteTableObjectTest, ASnapshotSetsTheNeighborsRoutes) {
  auto result = routes.applyObject(kNeighbor, snapshot(0, {toPeer(), toNode2()}));
  EXPECT_TRUE(result.errors.empty());
  EXPECT_FALSE(result.newGroupRequest);
  auto best = routes.bestRoute(2);
  ASSERT_TRUE(best);
  EXPECT_EQ(best->nextHop, kNeighbor);
}

TEST_F(RouteTableObjectTest, AChangeBeforeAnySnapshotAsksForANewGroupOnce) {
  auto first = routes.applyObject(kNeighbor, change(0, {toPeer()}));
  EXPECT_EQ(first.newGroupRequest, 0u);
  auto second = routes.applyObject(kNeighbor, change(0, {toNode2()}));
  EXPECT_FALSE(second.newGroupRequest);
  EXPECT_FALSE(routes.bestRoute(kPeer.nodeId));
}

TEST_F(RouteTableObjectTest, AfterALossChangesWaitForTheNextSnapshot) {
  routes.applyObject(kNeighbor, snapshot(4, {toPeer()}));
  auto lost = routes.applyObject(kNeighbor, ReceivedObject{.kind = ReceivedObject::Kind::Reset});
  EXPECT_EQ(lost.newGroupRequest, 5u);

  routes.applyObject(kNeighbor, change(4, {RouteDone{kPeer.nodeId}}));
  EXPECT_TRUE(routes.bestRoute(kPeer.nodeId));

  routes.applyObject(kNeighbor, snapshot(5, {toPeer(), toNode2()}));
  EXPECT_TRUE(routes.bestRoute(2));
  routes.applyObject(kNeighbor, change(5, {RouteDone{2}}));
  EXPECT_FALSE(routes.bestRoute(2));
}

TEST_F(RouteTableObjectTest, AMalformedObjectAsksForANewGroup) {
  routes.applyObject(kNeighbor, snapshot(0, {toPeer()}));
  ReceivedObject garbage{
      .kind = ReceivedObject::Kind::Change,
      .group = 0,
      .payload = folly::IOBuf::copyBuffer("\x7f\x7f")
  };
  auto result = routes.applyObject(kNeighbor, garbage);
  EXPECT_EQ(result.newGroupRequest, 1u);
  ASSERT_EQ(result.errors.size(), 1u);
  EXPECT_NE(result.errors[0].find("malformed"), std::string::npos);
}

TEST_F(RouteTableObjectTest, ANewLinkDownEntryComesBackToFlood) {
  routes.applyObject(kNeighbor, snapshot(0, {toPeer(), toNode2()}));
  TopologyEntry down{TopologyEntry::Status::LinkDown, 2, 1, 7};
  auto result = routes.applyObject(kNeighbor, change(0, {TopologyChange{{down}}}));
  EXPECT_EQ(result.flood, std::vector<TopologyEntry>({down}));
  auto again = routes.applyObject(kNeighbor, change(0, {TopologyChange{{down}}}));
  EXPECT_TRUE(again.flood.empty());
}

} // namespace
