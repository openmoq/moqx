/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/Announcements.h"

#include <algorithm>

namespace openmoq::moqx::mosh {

namespace {

constexpr size_t kMinCompactionChanges = 16;

} // namespace

AnnouncementObject AnnouncementWriter::snapshotOf(uint64_t scopeId) {
  AnnouncementObject object{
      .group = *groupId_,
      .scopeId = scopeId,
      .object = nextObject_++,
      .snapshot = true,
  };
  for (const auto& [key, cost] : state_[scopeId]) {
    object.messages.emplace_back(Announce{key, cost});
  }
  snapshotSize_ += object.messages.size();
  openSubgroups_.insert(scopeId);
  return object;
}

std::vector<AnnouncementObject> AnnouncementWriter::startGroup() {
  groupId_ = groupId_ ? *groupId_ + 1 : 0;
  nextObject_ = 0;
  changes_ = 0;
  snapshotSize_ = 0;
  openSubgroups_.clear();
  std::vector<AnnouncementObject> objects;
  for (const auto& [scopeId, _] : state_) {
    objects.push_back(snapshotOf(scopeId));
  }
  return objects;
}

std::vector<AnnouncementObject> AnnouncementWriter::change(uint64_t scopeId, Message message) {
  if (!groupId_) {
    return {};
  }
  if (!openSubgroups_.contains(scopeId)) {
    // A Scope new to this group opens its Subgroup with a snapshot, which already holds the change.
    return {snapshotOf(scopeId)};
  }
  if (++changes_ > std::max(kMinCompactionChanges, snapshotSize_)) {
    return startGroup();
  }
  AnnouncementObject object{
      .group = *groupId_,
      .scopeId = scopeId,
      .object = nextObject_++,
  };
  object.messages.push_back(std::move(message));
  return {std::move(object)};
}

std::vector<AnnouncementObject>
AnnouncementWriter::announce(uint64_t scopeId, const AnnouncementKey& key, uint64_t sourceCost) {
  auto& scope = state_[scopeId];
  auto [it, inserted] = scope.try_emplace(key, sourceCost);
  if (!inserted) {
    if (it->second == sourceCost) {
      return {};
    }
    it->second = sourceCost;
  }
  return change(scopeId, Announce{key, sourceCost});
}

std::vector<AnnouncementObject>
AnnouncementWriter::withdraw(uint64_t scopeId, const AnnouncementKey& key) {
  auto scope = state_.find(scopeId);
  if (scope == state_.end() || scope->second.erase(key) == 0) {
    return {};
  }
  return change(scopeId, AnnounceDone{key});
}

AnnouncementMirror::Changes AnnouncementMirror::applyObject(const AnnouncementObject& object) {
  Changes changes;
  auto group = groups_.find(object.scopeId);
  if (object.snapshot) {
    if (group != groups_.end() && object.group < group->second) {
      return changes;
    }
    AnnouncementMap next;
    for (const auto& message : object.messages) {
      const auto* announce = std::get_if<Announce>(&message);
      if (!announce) {
        changes.malformed = true;
        return changes;
      }
      next.insert_or_assign(announce->key, announce->sourceCost);
    }
    auto& current = state_[object.scopeId];
    for (const auto& [key, cost] : current) {
      if (!next.contains(key)) {
        changes.removed.emplace_back(object.scopeId, key);
      }
    }
    for (const auto& [key, cost] : next) {
      auto it = current.find(key);
      if (it == current.end()) {
        changes.added.emplace_back(object.scopeId, key, cost);
      } else if (it->second != cost) {
        changes.recosted.emplace_back(object.scopeId, key, cost);
      }
    }
    current = std::move(next);
    groups_[object.scopeId] = object.group;
    return changes;
  }
  if (group == groups_.end() || object.group > group->second) {
    changes.resync = true;
    return changes;
  }
  if (object.group < group->second) {
    return changes;
  }
  auto& current = state_[object.scopeId];
  for (const auto& message : object.messages) {
    if (const auto* announce = std::get_if<Announce>(&message)) {
      auto [it, inserted] = current.try_emplace(announce->key, announce->sourceCost);
      if (inserted) {
        changes.added.emplace_back(object.scopeId, announce->key, announce->sourceCost);
      } else if (it->second != announce->sourceCost) {
        it->second = announce->sourceCost;
        changes.recosted.emplace_back(object.scopeId, announce->key, announce->sourceCost);
      }
    } else if (const auto* done = std::get_if<AnnounceDone>(&message)) {
      if (current.erase(done->key) > 0) {
        changes.removed.emplace_back(object.scopeId, done->key);
      }
    } else {
      changes.malformed = true;
    }
  }
  return changes;
}

AnnouncementMirror::Changes AnnouncementMirror::clear() {
  Changes changes;
  for (const auto& [scopeId, scope] : state_) {
    for (const auto& [key, _] : scope) {
      changes.removed.emplace_back(scopeId, key);
    }
  }
  state_.clear();
  groups_.clear();
  return changes;
}

} // namespace openmoq::moqx::mosh
