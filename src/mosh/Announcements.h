/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/MoshWire.h"

#include <folly/container/F14Map.h>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace openmoq::moqx::mosh {

using AnnouncementMap = folly::F14NodeMap<AnnouncementKey, uint64_t, AnnouncementKey::Hash>;

// One Object of an Announcements track. The Subgroup ID is the Scope ID.
struct AnnouncementObject {
  uint64_t group{0};
  uint64_t scopeId{0};
  uint64_t object{0};
  // The first Object of its Subgroup: a snapshot of the Scope.
  bool snapshot{false};
  std::vector<Message> messages;
};

// This node's Announcements, laid out as its Announcements track. Each group has a Subgroup for
// every Scope announced in since the node started. A new group starts once the changes outgrow
// the snapshots.
class AnnouncementWriter {
public:
  // Each returns the Objects to send. Empty when the state did not change, or before the first
  // startGroup().
  std::vector<AnnouncementObject>
  announce(uint64_t scopeId, const AnnouncementKey& key, uint64_t sourceCost);
  std::vector<AnnouncementObject> withdraw(uint64_t scopeId, const AnnouncementKey& key);
  std::vector<AnnouncementObject> startGroup();

  // Unset until the first startGroup().
  std::optional<uint64_t> groupId() const { return groupId_; }
  const std::map<uint64_t, AnnouncementMap>& state() const { return state_; }

private:
  AnnouncementObject snapshotOf(uint64_t scopeId);
  std::vector<AnnouncementObject> change(uint64_t scopeId, Message message);

  std::map<uint64_t, AnnouncementMap> state_;
  std::optional<uint64_t> groupId_;
  uint64_t nextObject_{0};
  size_t changes_{0};
  size_t snapshotSize_{0};
  // Scopes with a Subgroup in the current group.
  std::set<uint64_t> openSubgroups_;
};

// A copy of another node's Announcements, built from its track's Objects in the order each
// Subgroup delivers them.
class AnnouncementMirror {
public:
  struct Changes {
    std::vector<std::tuple<uint64_t, AnnouncementKey, uint64_t>> added;
    // Announcements already held whose Source Cost changed.
    std::vector<std::tuple<uint64_t, AnnouncementKey, uint64_t>> recosted;
    std::vector<std::pair<uint64_t, AnnouncementKey>> removed;
    // A change arrived without its group's snapshot. The subscriber needs the group's start.
    bool resync{false};
    // An Object carried a message that does not belong in it. Reading it again does not help.
    bool malformed{false};
    bool empty() const {
      return added.empty() && recosted.empty() && removed.empty() && !resync && !malformed;
    }
  };

  Changes applyObject(const AnnouncementObject& object);
  // Removes everything, as when the source is gone.
  Changes clear();
  const std::map<uint64_t, AnnouncementMap>& state() const { return state_; }

private:
  std::map<uint64_t, AnnouncementMap> state_;
  // The group of the snapshot that state_ holds for each Scope.
  std::map<uint64_t, uint64_t> groups_;
};

} // namespace openmoq::moqx::mosh
