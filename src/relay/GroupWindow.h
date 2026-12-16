/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "relay/SubgroupSplice.h"

#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <quic/common/CircularDeque.h>

#include <vector>

namespace openmoq::moqx {

// A track's groups, sorted by ID, with the subgroups and single objects seen in
// each. The newest groups form the dedup window, which remembers ended subgroups
// and object IDs so that a lagging source cannot replay them. A group outside the
// window keeps only the subgroups that are open or in use.
class GroupWindow {
public:
  struct Group {
    explicit Group(uint64_t groupId) : id(groupId) {}
    Group(Group&&) noexcept = default;
    Group& operator=(Group&&) noexcept = default;
    Group(const Group&) = delete;
    Group& operator=(const Group&) = delete;

    uint64_t id;
    bool outsideWindow{false};
    // A node map, so each subgroup keeps its address when the deque moves groups.
    folly::F14NodeMap<uint64_t, SubgroupSplice> subgroups;
    // Object IDs from datagrams and single-object streams, and their arrival order.
    folly::F14FastSet<uint64_t> forwardedObjects;
    quic::CircularDeque<uint64_t> forwardedOrder;
  };

  GroupWindow(const moxygen::FullTrackName& track, size_t windowSize)
      : track_(track), windowSize_(windowSize) {
    XCHECK_GE(windowSize_, 1u);
  }

  // A new group goes outside a full window if it is older than every group in it.
  Group& findOrAdd(uint64_t group);
  // False if the object was already seen in the window.
  bool recordObject(uint64_t group, uint64_t objectId);
  // False if the group is full of subgroups that are open or in use.
  bool makeRoomForSubgroup(Group& group);
  void noteRemovable(const SubgroupSplice::Key& key);

  template <typename Fn> void forEachSubgroup(Fn&& fn) {
    for (auto& group : groups_) {
      for (auto& [_, subgroup] : group.subgroups) {
        fn(subgroup);
      }
    }
  }

private:
  size_t groupsInWindow() const { return groups_.size() - groupsOutsideWindow_; }
  bool isOutsideWindow(uint64_t group) const;
  Group* findGroup(uint64_t group);
  void moveOldestOutOfWindow();
  void pruneOutsideWindow();

  const moxygen::FullTrackName& track_;
  size_t windowSize_;
  // Groups outside the window come first.
  quic::CircularDeque<Group> groups_;
  size_t groupsOutsideWindow_{0};
  // Subgroups outside the window that became removable since the last prune.
  std::vector<SubgroupSplice::Key> removableOutside_;
};

} // namespace openmoq::moqx
