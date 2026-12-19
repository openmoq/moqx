/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/Announcements.h"

#include <folly/portability/GTest.h>

#include <algorithm>

using namespace openmoq::moqx::mosh;
using moxygen::TrackNamespace;

namespace {

AnnouncementKey ns(std::string name) {
  return {AnnounceKind::Namespace, TrackNamespace({std::move(name)}), ""};
}

AnnouncementMirror::Changes
feed(AnnouncementMirror& mirror, const std::vector<AnnouncementObject>& objects) {
  AnnouncementMirror::Changes all;
  for (const auto& object : objects) {
    auto changes = mirror.applyObject(object);
    all.added.insert(all.added.end(), changes.added.begin(), changes.added.end());
    all.recosted.insert(all.recosted.end(), changes.recosted.begin(), changes.recosted.end());
    all.removed.insert(all.removed.end(), changes.removed.begin(), changes.removed.end());
    all.resync |= changes.resync;
    all.malformed |= changes.malformed;
  }
  return all;
}

bool sameState(const std::map<uint64_t, AnnouncementMap>& a, const AnnouncementWriter& p) {
  const auto& b = p.state();
  auto nonEmpty = [](const auto& m) {
    return std::count_if(m.begin(), m.end(), [](const auto& e) { return !e.second.empty(); });
  };
  if (nonEmpty(a) != nonEmpty(b)) {
    return false;
  }
  for (const auto& [scope, entries] : b) {
    auto it = a.find(scope);
    const size_t size = it == a.end() ? 0 : it->second.size();
    if (size != entries.size()) {
      return false;
    }
    for (const auto& [key, cost] : entries) {
      auto found = it->second.find(key);
      if (found == it->second.end() || found->second != cost) {
        return false;
      }
    }
  }
  return true;
}

} // namespace

TEST(AnnouncementsTest, NothingIsSentBeforeTheFirstGroup) {
  AnnouncementWriter publisher;
  EXPECT_TRUE(publisher.announce(1, ns("a"), 0).empty());
  auto group = publisher.startGroup();
  ASSERT_EQ(group.size(), 1u);
  EXPECT_EQ(group[0].group, 0u);
  EXPECT_EQ(group[0].scopeId, 1u);
  EXPECT_EQ(group[0].object, 0u);
  EXPECT_TRUE(group[0].snapshot);
  EXPECT_EQ(group[0].messages, (std::vector<Message>{Announce{ns("a"), 0}}));
}

TEST(AnnouncementsTest, ChangesFollowTheSnapshotInItsSubgroup) {
  AnnouncementWriter publisher;
  publisher.startGroup();
  auto snapshot = publisher.announce(1, ns("a"), 0);
  ASSERT_EQ(snapshot.size(), 1u);
  EXPECT_TRUE(snapshot[0].snapshot) << "a Scope new to the group opens with a snapshot";

  auto recosted = publisher.announce(1, ns("a"), 3);
  ASSERT_EQ(recosted.size(), 1u);
  EXPECT_FALSE(recosted[0].snapshot);
  EXPECT_EQ(recosted[0].object, 1u);
  EXPECT_EQ(recosted[0].messages, (std::vector<Message>{Announce{ns("a"), 3}}));
  EXPECT_TRUE(publisher.announce(1, ns("a"), 3).empty());

  auto withdrawn = publisher.withdraw(1, ns("a"));
  ASSERT_EQ(withdrawn.size(), 1u);
  EXPECT_EQ(withdrawn[0].messages, (std::vector<Message>{AnnounceDone{ns("a")}}));
  EXPECT_TRUE(publisher.withdraw(1, ns("a")).empty());
}

TEST(AnnouncementsTest, ObjectIdsIncreaseAcrossScopes) {
  AnnouncementWriter publisher;
  publisher.announce(1, ns("a"), 0);
  publisher.announce(2, ns("b"), 0);
  auto group = publisher.startGroup();
  ASSERT_EQ(group.size(), 2u);
  EXPECT_EQ(group[0].object, 0u);
  EXPECT_EQ(group[1].object, 1u);
  auto change = publisher.announce(1, ns("c"), 0);
  ASSERT_EQ(change.size(), 1u);
  EXPECT_EQ(change[0].object, 2u);
  EXPECT_EQ(change[0].scopeId, 1u);
}

TEST(AnnouncementsTest, AnEmptiedScopeKeepsItsSubgroup) {
  AnnouncementWriter publisher;
  publisher.announce(1, ns("a"), 0);
  publisher.startGroup();
  publisher.withdraw(1, ns("a"));
  auto group = publisher.startGroup();
  ASSERT_EQ(group.size(), 1u);
  EXPECT_TRUE(group[0].snapshot);
  EXPECT_TRUE(group[0].messages.empty());
}

TEST(AnnouncementsTest, CompactionStartsANewGroup) {
  AnnouncementWriter publisher;
  publisher.startGroup();
  std::vector<AnnouncementObject> last;
  for (int i = 0; i < 40; ++i) {
    last = publisher.announce(1, ns("a"), i % 2 + 1);
  }
  EXPECT_GE(*publisher.groupId(), 1u);
  AnnouncementMirror mirror;
  feed(mirror, publisher.startGroup());
  EXPECT_TRUE(sameState(mirror.state(), publisher));
}

TEST(AnnouncementsTest, MirrorFollowsThePublisher) {
  AnnouncementWriter publisher;
  AnnouncementMirror mirror;
  publisher.announce(1, ns("a"), 0);
  auto added = feed(mirror, publisher.startGroup());
  ASSERT_EQ(added.added.size(), 1u);
  EXPECT_EQ(std::get<0>(added.added[0]), 1u);

  feed(mirror, publisher.announce(1, ns("b"), 2));
  feed(mirror, publisher.announce(2, ns("c"), 0));
  auto removed = feed(mirror, publisher.withdraw(1, ns("a")));
  ASSERT_EQ(removed.removed.size(), 1u);
  EXPECT_EQ(removed.removed[0], std::pair(uint64_t(1), ns("a")));
  EXPECT_TRUE(sameState(mirror.state(), publisher));
}

TEST(AnnouncementsTest, ASourceCostChangeIsNotANewAnnouncement) {
  AnnouncementWriter publisher;
  AnnouncementMirror mirror;
  publisher.announce(1, ns("a"), 0);
  feed(mirror, publisher.startGroup());

  auto change = feed(mirror, publisher.announce(1, ns("a"), 5));
  EXPECT_TRUE(change.added.empty());
  ASSERT_EQ(change.recosted.size(), 1u);
  EXPECT_EQ(std::get<2>(change.recosted[0]), 5u);

  publisher.announce(1, ns("a"), 7);
  auto snapshot = feed(mirror, publisher.startGroup());
  EXPECT_TRUE(snapshot.added.empty());
  EXPECT_TRUE(snapshot.removed.empty());
  ASSERT_EQ(snapshot.recosted.size(), 1u);
  EXPECT_EQ(std::get<2>(snapshot.recosted[0]), 7u);
}

TEST(AnnouncementsTest, ANewSnapshotReplacesTheScope) {
  AnnouncementWriter publisher;
  AnnouncementMirror mirror;
  publisher.announce(1, ns("a"), 0);
  feed(mirror, publisher.startGroup());
  // The mirror misses these changes, then rejoins at the next group.
  publisher.withdraw(1, ns("a"));
  publisher.announce(1, ns("b"), 0);
  auto changes = feed(mirror, publisher.startGroup());
  EXPECT_FALSE(changes.resync);
  ASSERT_EQ(changes.removed.size(), 1u);
  ASSERT_EQ(changes.added.size(), 1u);
  EXPECT_TRUE(sameState(mirror.state(), publisher));
}

TEST(AnnouncementsTest, AChangeWithoutItsSnapshotNeedsANewGroup) {
  AnnouncementWriter publisher;
  AnnouncementMirror mirror;
  publisher.startGroup();
  publisher.announce(1, ns("a"), 0);
  auto changes = feed(mirror, publisher.announce(1, ns("a"), 4));
  EXPECT_TRUE(changes.resync);
  EXPECT_TRUE(changes.added.empty());
}

TEST(AnnouncementsTest, ARouteInAnAnnouncementsObjectIsMalformed) {
  AnnouncementMirror mirror;
  auto changes = mirror.applyObject(AnnouncementObject{
      .group = 0,
      .scopeId = 1,
      .object = 0,
      .snapshot = true,
      .messages = {RouteDone{7}},
  });
  EXPECT_TRUE(changes.malformed);
  EXPECT_FALSE(changes.resync);
}

TEST(AnnouncementsTest, MirrorIgnoresAnOlderGroup) {
  AnnouncementWriter publisher;
  AnnouncementMirror mirror;
  publisher.announce(1, ns("a"), 0);
  auto old = publisher.startGroup();
  publisher.announce(1, ns("b"), 0);
  feed(mirror, publisher.startGroup());
  auto changes = feed(mirror, old);
  EXPECT_TRUE(changes.empty());
  EXPECT_TRUE(sameState(mirror.state(), publisher));
}

TEST(AnnouncementsTest, ClearRemovesEverything) {
  AnnouncementWriter publisher;
  AnnouncementMirror mirror;
  publisher.announce(1, ns("a"), 0);
  publisher.announce(2, ns("b"), 0);
  feed(mirror, publisher.startGroup());
  auto changes = mirror.clear();
  EXPECT_EQ(changes.removed.size(), 2u);
  EXPECT_TRUE(mirror.state().empty());
}
