/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/GroupWindow.h"

#include <folly/logging/xlog.h>

#include <algorithm>

namespace openmoq::moqx {

namespace {

// The oldest object ID is forgotten past this.
constexpr size_t kMaxForwardedObjectsPerGroup = 4096;
// A new subgroup is refused past this.
constexpr size_t kMaxSubgroupsPerGroup = 1024;

} // namespace

bool GroupWindow::isOutsideWindow(uint64_t group) const {
  if (groupsOutsideWindow_ > 0 && group < groups_[groupsOutsideWindow_ - 1].id) {
    return true;
  }
  return groupsInWindow() >= windowSize_ && groupsInWindow() > 0 &&
         group < groups_[groupsOutsideWindow_].id;
}

GroupWindow::Group* GroupWindow::findGroup(uint64_t group) {
  for (auto it = groups_.rbegin(); it != groups_.rend() && it->id >= group; ++it) {
    if (it->id == group) {
      return &*it;
    }
  }
  return nullptr;
}

GroupWindow::Group& GroupWindow::findOrAdd(uint64_t group) {
  if (auto* found = findGroup(group)) {
    return *found;
  }
  pruneOutsideWindow();
  const bool outside = isOutsideWindow(group);
  if (!outside && groupsInWindow() >= windowSize_) {
    moveOldestOutOfWindow();
  }
  auto it = groups_.end();
  while (it != groups_.begin() && std::prev(it)->id > group) {
    --it;
  }
  auto& added = *groups_.emplace(it, group);
  if (outside) {
    added.outsideWindow = true;
    ++groupsOutsideWindow_;
  }
  return added;
}

bool GroupWindow::recordObject(uint64_t group, uint64_t objectId) {
  if (isOutsideWindow(group)) {
    return true;
  }
  auto& added = findOrAdd(group);
  if (added.outsideWindow) {
    return true;
  }
  if (!added.forwardedObjects.insert(objectId).second) {
    return false;
  }
  added.forwardedOrder.push_back(objectId);
  if (added.forwardedOrder.size() > kMaxForwardedObjectsPerGroup) {
    added.forwardedObjects.erase(added.forwardedOrder.front());
    added.forwardedOrder.pop_front();
  }
  return true;
}

bool GroupWindow::makeRoomForSubgroup(Group& group) {
  if (group.subgroups.size() < kMaxSubgroupsPerGroup) {
    return true;
  }
  folly::erase_if(group.subgroups, [](const auto& entry) { return entry.second.removable(); });
  return group.subgroups.size() < kMaxSubgroupsPerGroup;
}

void GroupWindow::noteRemovable(const SubgroupSplice::Key& key) {
  removableOutside_.push_back(key);
}

void GroupWindow::moveOldestOutOfWindow() {
  auto it = groups_.begin() + groupsOutsideWindow_;
  folly::erase_if(it->subgroups, [](const auto& entry) { return entry.second.removable(); });
  it->forwardedObjects.clear();
  it->forwardedOrder.clear();
  if (it->subgroups.empty()) {
    groups_.erase(it);
    return;
  }
  XLOG(DBG4) << "GroupWindow " << track_ << ": group " << it->id << " leaves the window with "
             << it->subgroups.size() << " subgroups in use";
  it->outsideWindow = true;
  for (auto& [_, subgroup] : it->subgroups) {
    subgroup.setOutsideWindow();
  }
  ++groupsOutsideWindow_;
}

// Visits only the subgroups that became removable.
void GroupWindow::pruneOutsideWindow() {
  for (const auto& key : std::exchange(removableOutside_, {})) {
    auto end = groups_.begin() + groupsOutsideWindow_;
    auto it = std::find_if(groups_.begin(), end, [&](const Group& g) { return g.id == key.first; });
    if (it == end) {
      continue;
    }
    auto found = it->subgroups.find(key.second);
    if (found != it->subgroups.end() && found->second.removable()) {
      it->subgroups.erase(found);
    }
    if (it->subgroups.empty()) {
      XLOG(DBG4) << "GroupWindow " << track_ << ": pruned group " << it->id;
      groups_.erase(it);
      --groupsOutsideWindow_;
    }
  }
}

} // namespace openmoq::moqx
