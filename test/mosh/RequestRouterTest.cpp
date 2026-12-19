/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/RequestRouter.h"

#include <folly/portability/GTest.h>

using namespace openmoq::moqx::mosh;
using moxygen::FullTrackName;
using moxygen::TrackNamespace;
using moxygen::TrackRequestParameters;

namespace {

const NodeRef kSelf{9, 1};
const NodeRef kOne{1, 1};
const NodeRef kTwo{2, 1};
constexpr uint64_t kScope = 7;
const FullTrackName kTrack{TrackNamespace({"live", "room"}), "video"};

AnnouncementKey ns(std::vector<std::string> fields) {
  return {AnnounceKind::Namespace, TrackNamespace(std::move(fields)), ""};
}

AnnouncementKey track(const FullTrackName& ftn) {
  return {AnnounceKind::Track, ftn.trackNamespace, ftn.trackName};
}

// Node 9 with one session to each of nodes 1 and 2.
class RequestRouterTest : public ::testing::Test {
protected:
  RequestRouterTest() {
    link(1, kOne, 1);
    link(2, kTwo, 1);
  }

  void link(RouteTable::Neighbor neighbor, NodeRef peer, uint64_t cost) {
    routes.addNeighbor(neighbor, peer, cost);
    std::vector<Message> own{Route{.path = {Hop{peer.nodeId, peer.bootId, 0}}, .cost = 0}};
    routes.applyObject(
        neighbor,
        ReceivedObject{.kind = ReceivedObject::Kind::Snapshot, .payload = encodeObject(own)}
    );
  }

  std::vector<SourceView> views() const { return {{kOne, heldOne, &one}, {kTwo, false, &two}}; }

  static TrackRequestParameters none() {
    return TrackRequestParameters{moxygen::FrameType::SUBSCRIBE};
  }

  TrackRequestParameters naming(NodeRef node, uint64_t scope) const {
    auto params = none();
    (void)params.insertParam(moxygen::Parameter(kSourceParam, encodeSourceParam({{node}, scope})));
    return params;
  }

  RouteTable routes{kSelf};
  RequestRouter router{kSelf, kScope};
  AnnouncementMap one;
  AnnouncementMap two;
  bool heldOne{false};
};

TEST_F(RequestRouterTest, TheLongestMatchingNameWins) {
  one[ns({"live"})] = 0;
  two[ns({"live", "room"})] = 0;
  EXPECT_EQ(router.rank(kTrack, views(), routes), std::vector<NodeRef>({kTwo}));
  one[track(kTrack)] = 0;
  EXPECT_EQ(router.rank(kTrack, views(), routes), std::vector<NodeRef>({kOne}));
}

TEST_F(RequestRouterTest, ALowerTotalCostWins) {
  one[ns({"live"})] = 5;
  two[ns({"live"})] = 2;
  EXPECT_EQ(router.rank(kTrack, views(), routes), std::vector<NodeRef>({kTwo, kOne}));
}

TEST_F(RequestRouterTest, AHeldSourceRanksLast) {
  one[ns({"live"})] = 0;
  two[ns({"live"})] = 10;
  heldOne = true;
  EXPECT_EQ(router.rank(kTrack, views(), routes), std::vector<NodeRef>({kTwo, kOne}));
}

TEST_F(RequestRouterTest, EqualSourcesRankByRendezvousHash) {
  one[ns({"live"})] = 0;
  two[ns({"live"})] = 0;
  const bool oneFirst = rendezvousHash(kTrack, 1) < rendezvousHash(kTrack, 2);
  auto expected = oneFirst ? std::vector<NodeRef>{kOne, kTwo} : std::vector<NodeRef>{kTwo, kOne};
  EXPECT_EQ(router.rank(kTrack, views(), routes), expected);
}

// Every node has to compute the same value, so the encoding is fixed.
TEST(RendezvousHash, MatchesAFixedValue) {
  const FullTrackName ftn{TrackNamespace({"a", "b"}), "c"};
  EXPECT_EQ(rendezvousHash(ftn, 1), 0x2b73b9dd277faddcULL);
}

TEST_F(RequestRouterTest, ReservedNamesDoNotMatch) {
  one[ns({".session"})] = 0;
  const FullTrackName reserved{TrackNamespace({".session", "x"}), "y"};
  EXPECT_TRUE(router.rank(reserved, views(), routes).empty());
}

TEST_F(RequestRouterTest, ARequestWithoutMoshSourceGoesToTheBestSource) {
  one[ns({"live"})] = 3;
  two[ns({"live"})] = 0;
  EXPECT_EQ(router.choose(kTrack, none(), views(), routes).value(), kTwo);
}

TEST_F(RequestRouterTest, ANameWithoutAnAnnouncementFails) {
  EXPECT_EQ(router.choose(kTrack, none(), views(), routes).error(), "no source announced the name");
}

TEST_F(RequestRouterTest, MoshSourceIsFollowedWithoutResolving) {
  one[ns({"live"})] = 0;
  EXPECT_EQ(router.choose(kTrack, naming(kTwo, kScope), views(), routes).value(), kTwo);
}

TEST_F(RequestRouterTest, MoshSourceInAnotherScopeFails) {
  EXPECT_EQ(
      router.choose(kTrack, naming(kTwo, kScope + 1), views(), routes).error(),
      "MOSH_SOURCE names another Scope"
  );
}

TEST_F(RequestRouterTest, MoshSourceNamingThisNodeFails) {
  EXPECT_EQ(
      router.choose(kTrack, naming(kSelf, kScope), views(), routes).error(),
      "no local publisher"
  );
}

TEST_F(RequestRouterTest, MoshSourceWithAnEarlierBootIdFails) {
  EXPECT_EQ(
      router.choose(kTrack, naming(NodeRef{2, 0}, kScope), views(), routes).error(),
      "no Route to the source"
  );
}

} // namespace
