/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxCache.h"
#include "relay/NullConsumers.h"
#include <folly/io/IOBufQueue.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <moxygen/MoQTrackProperties.h>

// Maxmimum cache size / per track? Number of groups
// Fancy: handle streaming incomplete objects (forwarder?)

namespace {
using namespace moxygen;

// Cap on prior-gap validation scans to avoid O(n) work for huge gaps.
constexpr uint64_t kMaxGapValidation = 100;

// On the wire an end object of 0 asks for all of the end group; every other
// value is already one past the last object.  Everything inside the cache
// works in the plain exclusive form this returns.
AbsoluteLocation toExclusiveEnd(AbsoluteLocation wireEnd) {
  if (wireEnd.object != 0) {
    return wireEnd;
  }
  // nextGroup() wraps to group 0 here.
  // TODO: remove when kLocationMax.group goes from 2^62-1 to 2^64-1.
  constexpr auto kMaxUint64 = std::numeric_limits<uint64_t>::max();
  if (wireEnd.group == kMaxUint64) {
    return {kMaxUint64, kMaxUint64};
  }
  auto nextGroup = wireEnd.nextGroup();
  if (!nextGroup) {
    XLOG(ERR) << "Fetch end group=" << wireEnd.group
              << " at max, using kLocationMax as exclusive end";
  }
  return nextGroup.value_or(kLocationMax);
}

// Compute the next iterator position after a gap when iterating descending
// (NewestFirst). Groups iterate high-to-low, but objects within a group go
// low-to-high. Returns std::nullopt if the gap extends past the iteration
// boundary.
std::optional<AbsoluteLocation> computeDescendingAfterGap(
    const AbsoluteLocation& current,
    const AbsoluteLocation& gapStart,
    const AbsoluteLocation& minLocation
) {
  // Gap starts mid-group in a DIFFERENT group: there may be valid objects
  // before the gap in that group, so jump to the start of it.
  if (gapStart.object > 0 && gapStart.group != current.group) {
    AbsoluteLocation afterGap{gapStart.group, 0};
    if (afterGap.group == minLocation.group) {
      afterGap.object = minLocation.object;
    }
    return afterGap;
  }
  // Either gap starts at object 0, OR gap starts in the current group. If gap
  // starts in the current group, we've already served objects before the gap
  // (since objects iterate low-to-high). Skip to the previous group.
  auto afterGap = gapStart.prevGroup();
  if (afterGap && afterGap->group == minLocation.group) {
    afterGap->object = minLocation.object;
  }
  return afterGap;
}

// Splits one contiguous cache miss region into multiple intervals
// Depending on whether we are fetching asc or desc
// For asc, no split. Desc cases may or may not need splitting
std::vector<std::pair<AbsoluteLocation, AbsoluteLocation>> getFetchIntervals(
    AbsoluteLocation start,
    AbsoluteLocation end,
    AbsoluteLocation missLocation,
    AbsoluteLocation hitLocation,
    GroupOrder order,
    bool isTail
) {
  std::vector<std::pair<AbsoluteLocation, AbsoluteLocation>> intervals;

  // Return one interval for asc case
  if (order != GroupOrder::NewestFirst) {
    if (!isTail) {
      intervals.emplace_back(missLocation, hitLocation);
    } else {
      intervals.emplace_back(missLocation, end);
    }
    return intervals;
  }

  // Desc cases
  // The end of the fetch if it is in the miss group, else the end of the group
  const auto missGroupEnd =
      missLocation.group == end.group ? end : missLocation.nextGroup().value_or(end);

  // A tail has no hit. Everything from the miss down to start is missing.
  if (isTail) {
    if (missLocation.group == start.group) {
      intervals.emplace_back(missLocation, missGroupEnd);
    } else if (missLocation.object == 0) {
      intervals.emplace_back(start, missGroupEnd);
    } else {
      intervals.emplace_back(missLocation, missGroupEnd);
      intervals.emplace_back(start, AbsoluteLocation{missLocation.group, 0});
    }
    return intervals;
  }

  // Within the same group the interval is straightforward
  if (missLocation.group == hitLocation.group) {
    intervals.emplace_back(missLocation, hitLocation);
    return intervals;
  }

  // Since this is the desc case
  // We will start finding the last interval first
  // and then evaulate intermediate if any
  // and then find the start interval
  intervals.emplace_back(missLocation, missGroupEnd);

  uint64_t numIntermediateGroups = missLocation.group - hitLocation.group - 1;
  if (numIntermediateGroups > 0) {
    const AbsoluteLocation intStart = {hitLocation.group + 1, 0};
    if (missLocation.object == 0) {
      // Coalesce with existing intervals
      intervals.back().first = intStart;
    } else {
      // create a new interval with intermediate groups
      intervals.emplace_back(intStart, AbsoluteLocation{missLocation.group, 0});
    }
  }

  if (hitLocation.object != 0) {
    // Fetch the beginning of the hit group, up to the first cached object.
    // Clamp to the fetch start if the hit is in the first group.
    AbsoluteLocation lastStart = {hitLocation.group, 0};
    if (start.group == hitLocation.group) {
      lastStart = start;
    }
    // Skip if start is already at the cache hit (no gap to fill).
    if (lastStart < hitLocation) {
      intervals.emplace_back(lastStart, hitLocation);
    }
  }

  return intervals;
}

bool isEndOfTrack(ObjectStatus status) {
  return status == ObjectStatus::END_OF_TRACK;
}

bool exists(ObjectStatus status) {
  // With NOT_EXIST statuses removed, all valid statuses represent real objects
  return status == ObjectStatus::NORMAL || status == ObjectStatus::END_OF_GROUP ||
         status == ObjectStatus::END_OF_TRACK;
}

// Returns the last Location of a gap that ends just before next.
//
// A recorded gap that ends at kLocationMax.object means that the rest of the
// group is absent. When next is the Object after that, the gap ends one lower.
// Object kLocationMax.object is then a cache miss, even though it is known to be
// absent, and a FETCH of it goes upstream.
// TODO: use next.prev() when kLocationMax.object goes from 2^62-1 to 2^64-1.
AbsoluteLocation gapEndBefore(AbsoluteLocation next) {
  auto end = next.prev();
  XCHECK(end) << "a gap cannot end before {0,0}";
  if (next.object > kLocationMax.object && end->object == kLocationMax.object) {
    --end->object;
  }
  return *end;
}

// Helper to compute gap ranges for markNonExistentTo.
// Returns vector of (start, end) intervals to mark as gaps.
// Handles both ascending and descending iteration orders.
//
// fetchStart/fetchEnd are the user's original fetch range (inclusive start,
// exclusive end), used to clamp DESC top-group and bottom-group ranges so we
// never mark positions outside the requested range as non-existent.
std::vector<std::pair<AbsoluteLocation, AbsoluteLocation>> getGapRanges(
    AbsoluteLocation start,
    AbsoluteLocation end,
    GroupOrder order,
    AbsoluteLocation fetchStart,
    AbsoluteLocation fetchEnd
) {
  std::vector<std::pair<AbsoluteLocation, AbsoluteLocation>> ranges;

  // Check if range is empty based on iteration order
  // Ascending: start should be < end
  // Descending: groups go high-to-low, but objects within groups go low-to-high
  //   so start.group > end.group OR (same group with start.object < end.object)
  bool isEmpty =
      (order != GroupOrder::NewestFirst)
          ? (start >= end)
          : (start.group < end.group || (start.group == end.group && start.object >= end.object));
  if (isEmpty) {
    return ranges;
  }

  if (start.group == end.group) {
    // Same group - simple range from start to end-1
    ranges.emplace_back(start, gapEndBefore(end));
    return ranges;
  }

  // For ascending: straightforward contiguous range
  if (order != GroupOrder::NewestFirst) {
    ranges.emplace_back(start, gapEndBefore(end));
    return ranges;
  }

  // Descending: groups are iterated in reverse, but objects within groups
  // are still ascending. This may require up to 3 ranges.

  // 1. Rest of start.group, clamped to fetchEnd when start.group is the
  // fetch's top group. start <= startGroupEnd is guaranteed by the
  // same-group early return above and the invariant start <= fetchEnd-1.
  AbsoluteLocation startGroupEnd = (start.group == fetchEnd.group)
                                       ? gapEndBefore(fetchEnd)
                                       : AbsoluteLocation{start.group, kLocationMax.object};
  ranges.emplace_back(start, startGroupEnd);

  // 2. Intermediate groups (between start.group-1 and end.group+1)
  // start.group > end.group guaranteed (descending, different groups),
  // so end.group < MAX and start.group > 0.
  auto endNextGroup = end.nextGroup();
  auto startPrevGroupEnd = start.prevGroupEnd();
  XCHECK(endNextGroup && startPrevGroupEnd);
  if (startPrevGroupEnd->group >= endNextGroup->group) {
    ranges.emplace_back(*endNextGroup, *startPrevGroupEnd);
  } // else the groups were consecutive

  // 3. Partial end.group, clamped to fetchStart when end.group is the fetch's
  // bottom group. endGroupStart < end skips both end.object == 0 (no partial
  // group) and end == fetchStart (iterator at its terminal position), and
  // proves end.prevInGroup() is non-empty.
  AbsoluteLocation endGroupStart =
      (end.group == fetchStart.group) ? fetchStart : AbsoluteLocation{end.group, 0};
  if (endGroupStart < end) {
    ranges.emplace_back(endGroupStart, gapEndBefore(end));
  }

  return ranges;
}

// Check if a group is known to be entirely nonexistent (all locations in
// [{groupID, 0}, {groupID, MAX}] are in gaps).
bool isGroupNonExistent(const LocationIntervalSet& gaps, uint64_t groupID) {
  auto end = gaps.findIntervalEnd({groupID, 0});
  return end &&
         (end->group > groupID || (end->group == groupID && end->object == kLocationMax.object));
}

folly::Expected<folly::Unit, MoQPublishError> publishObject(
    ObjectStatus status,
    std::shared_ptr<FetchConsumer> consumer,
    const AbsoluteLocation& current,
    const openmoq::moqx::MoqxCache::CacheEntry& object,
    bool lastObject
) {
  switch (status) {
  case ObjectStatus::NORMAL:
    return consumer->object(
        current.group,
        object.subgroup,
        current.object,
        object.payload ? object.payload->clone() : nullptr,
        object.extensions,
        lastObject,
        object.forwardingPreferenceIsDatagram,
        object.priority
    );
  case ObjectStatus::END_OF_GROUP:
    return consumer->endOfGroup(current.group, object.subgroup, current.object, lastObject);
  case ObjectStatus::END_OF_TRACK:
    return consumer->endOfTrackAndGroup(current.group, object.subgroup, current.object);
  }
  return folly::makeUnexpected(MoQPublishError{MoQPublishError::API_ERROR, "Unknown status"});
}

} // namespace

namespace openmoq::moqx {

folly::Expected<folly::Unit, MoQPublishError> MoqxCache::CacheGroup::cacheObject(
    CacheTrack& track,
    uint64_t groupID,
    uint64_t subgroup,
    uint64_t objectID,
    ObjectStatus status,
    const Extensions& extensions,
    Payload payload,
    bool complete,
    bool forwardingPreferenceIsDatagram,
    std::optional<uint8_t> priority,
    TimePoint now,
    std::optional<uint64_t> continueAt
) {
  XLOG(DBG1) << "caching group=" << groupID << " objID=" << objectID
             << " status=" << (uint32_t)status << " complete=" << uint32_t(complete);

  // Reject caching into a known gap
  if (track.gaps.contains({groupID, objectID})) {
    XLOG(ERR) << "Attempting to cache object in known gap; group=" << groupID
              << " objID=" << objectID;
    return folly::makeUnexpected(
        MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Object in known gap")
    );
  }

  // Process gap extensions first
  auto gapRes = track.processGapExtensions(groupID, objectID, extensions);
  if (gapRes.hasError()) {
    return gapRes;
  }

  // Handle END_OF_GROUP and END_OF_TRACK - mark remaining objects/groups as
  // gaps. TODO: we could skip caching EOG/EOT entirely by including objectID
  // in the gap range (start at objectID instead of objectID+1), then infer
  // end-of-group/track from gap data when serving.
  if (status == ObjectStatus::END_OF_GROUP || status == ObjectStatus::END_OF_TRACK) {
    auto endRes = markEndOfGroup(track, groupID, objectID);
    if (endRes.hasError()) {
      return endRes;
    }
    if (status == ObjectStatus::END_OF_TRACK) {
      if (auto nextGrp = AbsoluteLocation{groupID, 0}.nextGroup()) {
        track.insertGap(*nextGrp, kLocationMax);
      }
    }
  }

  // Cache the object (including END_OF_GROUP/END_OF_TRACK status)
  // Compute new payload size once before the move
  size_t newPayloadSize = payload ? payload->computeChainDataLength() : 0;
  const uint64_t offset = continueAt.value_or(0);
  auto it = objects.find(objectID);
  if (it == objects.end() && continueAt) {
    // The entry was dropped mid-object; a copy can't resume at a hole.
    return folly::unit;
  }
  if (it != objects.end()) {
    auto& cachedObject = it->second;
    if (status != cachedObject->status) {
      XLOG(ERR) << "Invalid cache status change; objID=" << objectID
                << " status=" << (uint32_t)status << " already exists with different status";
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Invalid status change")
      );
    }
    if (status == ObjectStatus::NORMAL && offset == 0 && complete && cachedObject->complete &&
        ((!payload && cachedObject->payload) || (payload && !cachedObject->payload) ||
         (payload && cachedObject->payload && newPayloadSize != cachedObject->payloadSize))) {
      XLOG(ERR) << "Payload mismatch; objID=" << objectID;
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "payload mismatch")
      );
    }
    if (cachedObject->forwardingPreferenceIsDatagram != forwardingPreferenceIsDatagram) {
      XLOG(ERR) << "forwardingPreferenceIsDatagram mismatch; objID=" << objectID;
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "forwardingPreference mismatch")
      );
    }

    // TODO: Consider removing status from CacheEntry. For fetch streams, we
    // could only publish NORMAL objects and let END_OF_GROUP/END_OF_TRACK be
    // implicit from the gap information.
    cachedObject->status = status;
    if (!continueAt) {
      // The most recent copy's properties win; its bytes only fill what is missing.
      cachedObject->extensions = extensions;
      cachedObject->priority = priority;
      cachedObject->cachedAt = now;
    }

    if (cachedObject->complete) {
      return folly::unit;
    }
    // Every copy carries the same bytes, so only the part past the cached
    // frontier is new.
    uint64_t frontier = cachedObject->payloadSize;
    uint64_t end = offset + newPayloadSize;
    if (offset <= frontier && end > frontier) {
      folly::IOBufQueue tail{folly::IOBufQueue::cacheChainLength()};
      tail.append(std::move(payload));
      tail.trimStart(frontier - offset);
      if (cachedObject->payload) {
        cachedObject->payload->appendToChain(tail.move());
      } else {
        cachedObject->payload = tail.move();
      }
      totalBytes += end - frontier;
      cachedObject->payloadSize = end;
    }
    if (!complete || cachedObject->payloadSize != end) {
      return folly::unit;
    }
    cachedObject->complete = true;
    if (cachedObject->receivers > 0) {
      notifyArrival();
    }
  } else {
    auto entry = std::make_unique<CacheEntry>(
        subgroup,
        status,
        extensions,
        std::move(payload),
        newPayloadSize,
        complete,
        forwardingPreferenceIsDatagram,
        priority,
        now
    );
    totalBytes += newPayloadSize;
    objects[objectID] = std::move(entry);
  }
  if (complete) {
    track.cachedContent.insert({groupID, objectID});
  }
  if (objectID >= maxCachedObject) {
    maxCachedObject = objectID;
  }
  return folly::unit;
}

folly::Expected<folly::Unit, MoQPublishError>
MoqxCache::CacheGroup::markEndOfGroup(CacheTrack& track, uint64_t groupID, uint64_t lastObjectID) {
  if (maxCachedObject > lastObjectID || track.gaps.contains({groupID, lastObjectID})) {
    XLOG(DBG4) << "End of group before a cached object or in a gap; group=" << groupID
               << " end=" << lastObjectID << " maxCached=" << maxCachedObject;
    return folly::makeUnexpected(
        MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Object past end of group")
    );
  }
  if (auto next = AbsoluteLocation{groupID, lastObjectID}.nextInGroup()) {
    track.insertGap(*next, {groupID, kLocationMax.object});
  }
  endOfGroup = true;
  // FETCH reads the group's end from maxCachedObject, and the last object may be uncached.
  maxCachedObject = lastObjectID;
  return folly::unit;
}

class MoqxCache::FetchHandle : public Publisher::FetchHandle {
public:
  explicit FetchHandle(FetchOk ok) : Publisher::FetchHandle(std::move(ok)) {}
  FetchHandle() = delete;
  FetchHandle(const FetchHandle&) = delete;
  FetchHandle& operator=(const FetchHandle&) = delete;
  FetchHandle(FetchHandle&&) = delete;
  FetchHandle& operator=(FetchHandle&&) = delete;

  void fetchCancel(moxygen::ResetStreamErrorCode code) override {
    XLOG(DBG1) << __func__;
    source_.requestCancellation();
    if (upstreamFetchHandle_) {
      XLOG(DBG1) << __func__ << " cancel upstream";
      upstreamFetchHandle_->fetchCancel(code);
    }
  }

  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate reqUpdate) override {
    co_return folly::makeUnexpected(RequestError{
        reqUpdate.requestID,
        RequestErrorCode::NOT_SUPPORTED,
        "REQUEST_UPDATE not supported for cached FETCH"
    });
  }

  folly::CancellationToken getToken() { return source_.getToken(); }

  void setUpstreamFetchHandle(std::shared_ptr<Publisher::FetchHandle> handle) {
    upstreamFetchHandle_ = handle;
  }

private:
  folly::CancellationSource source_;
  std::shared_ptr<Publisher::FetchHandle> upstreamFetchHandle_;
};

folly::Expected<folly::Unit, MoQPublishError>
MoqxCache::CacheTrack::updateLargest(AbsoluteLocation current, bool eot) {
  // Check for a new largest object past the old endOfTrack
  if (!largestGroupAndObject || current > *largestGroupAndObject) {
    if (endOfTrack) {
      XLOG(ERR) << "Malformed track, end of track set, but new largest object";
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Malformed track")
      );
    } else {
      endOfTrack = eot;
    }
    largestGroupAndObject = current;
  } else if (eot) {
    if (current != *largestGroupAndObject) {
      // End of track is not the largest
      XLOG(ERR) << "Malformed track, eot is not the largest object";
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Malformed track")
      );
    }
    endOfTrack = true;
  }
  return folly::unit;
}

MoqxCache::FetchOkEnd
MoqxCache::CacheTrack::fetchOkEnd(AbsoluteLocation start, AbsoluteLocation exclusiveEnd) const {
  if (!largestGroupAndObject) {
    return {exclusiveEnd, false};
  }
  auto trackEnd = largestGroupAndObject->next().value_or(kLocationMax);
  if (exclusiveEnd < trackEnd) {
    return {exclusiveEnd, false};
  }
  if (trackEnd <= start) {
    // The whole range is past the track. An End Location below the fetch
    // start is a session error at the receiver.
    return {start, false};
  }
  if (!endOfTrack && liveWritebackCount == 0) {
    // Nothing is holding largestGroupAndObject at the track's Largest, so it
    // is only the high-water mark of what has been cached.  Reporting the
    // requested end is what tells the subscriber the objects between the last
    // one served and the end do not exist.
    return {exclusiveEnd, false};
  }
  return {trackEnd, endOfTrack};
}

MoqxCache::CacheGroup& MoqxCache::CacheTrack::getOrCreateGroup(uint64_t groupID) {
  auto it = groups.find(groupID);
  if (it == groups.end()) {
    it = groups.emplace(groupID, std::make_shared<CacheGroup>()).first;
  }
  return *it->second;
}

MoqxCache::CacheGroup& MoqxCache::CacheTrack::getOrCreateGroupWithEviction(
    uint64_t groupID,
    MoqxCache& cache,
    const FullTrackName& ftn
) {
  auto it = groups.find(groupID);
  if (it == groups.end()) {
    cache.evictOldestGroupsIfNeeded(*this, /*incoming=*/1);
    it = groups.emplace(groupID, std::make_shared<CacheGroup>()).first;
    // New group starts in LRU (evictable)
    cache.addGroupToLRU(ftn, groupID, *it->second, *this);
  }
  return *it->second;
}

folly::Expected<folly::Unit, MoQPublishError> MoqxCache::CacheTrack::processGapExtensions(
    uint64_t groupID,
    uint64_t objectID,
    const Extensions& objectExtensions
) {
  // Process Prior Group ID Gap extension (0x3C)
  auto priorGroupGap = objectExtensions.getIntExtension(kPriorGroupIdGapExtensionType);
  if (priorGroupGap) {
    uint64_t gap = *priorGroupGap;

    // Validate: gap must not be larger than groupID
    if (gap > groupID) {
      XLOG(ERR) << "Prior Group ID Gap " << gap << " is larger than Group ID " << groupID;
      return folly::makeUnexpected(MoQPublishError(
          MoQPublishError::MALFORMED_TRACK,
          "Prior Group ID Gap larger than Group ID"
      ));
    }

    // Check if we've already seen a Prior Group ID Gap for this group
    auto& currentGroup = getOrCreateGroup(groupID);
    if (currentGroup.seenPriorGroupIdGap) {
      if (*currentGroup.seenPriorGroupIdGap != gap) {
        XLOG(ERR) << "Prior Group ID Gap mismatch in group " << groupID << ": previously saw "
                  << *currentGroup.seenPriorGroupIdGap << ", now got " << gap;
        return folly::makeUnexpected(MoQPublishError(
            MoQPublishError::MALFORMED_TRACK,
            "Inconsistent Prior Group ID Gap values in group"
        ));
      }
      // Same value, already processed - skip
    } else {
      // First time seeing Prior Group ID Gap for this group
      currentGroup.seenPriorGroupIdGap = gap;

      if (gap > 0) {
        // Check for conflicts with existing real objects in the gap
        // Only check up to kMaxGapValidation items to avoid O(n) for huge gaps
        uint64_t checkCount = std::min(gap, kMaxGapValidation);
        for (uint64_t g = groupID - checkCount; g < groupID; ++g) {
          auto groupIt = groups.find(g);
          if (groupIt != groups.end() && !groupIt->second->objects.empty()) {
            XLOG(ERR) << "Prior Group ID Gap covers existing object in group " << g;
            return folly::makeUnexpected(MoQPublishError(
                MoQPublishError::MALFORMED_TRACK,
                "Prior Group ID Gap covers existing object"
            ));
          }
        }

        // Mark groups in the gap as known (non-existent) via
        // LocationIntervalSet
        insertGap({groupID - gap, 0}, {groupID - 1, kLocationMax.object});
      }
    }
  }

  // Process Prior Object ID Gap extension (0x3E)
  // Unlike Prior Group ID Gap, different values across objects in a group are
  // valid (each object can independently indicate which prior objects don't
  // exist). We allow redundant marking of already-not-existing objects.
  auto priorObjectGap = objectExtensions.getIntExtension(kPriorObjectIdGapExtensionType);
  if (priorObjectGap) {
    uint64_t gap = *priorObjectGap;

    // Validate: gap must not be larger than objectID
    if (gap > objectID) {
      XLOG(ERR) << "Prior Object ID Gap " << gap << " is larger than Object ID " << objectID;
      return folly::makeUnexpected(MoQPublishError(
          MoQPublishError::MALFORMED_TRACK,
          "Prior Object ID Gap larger than Object ID"
      ));
    }

    if (gap > 0) {
      // Check for conflicts with existing real objects in the gap
      // Only check up to kMaxGapValidation items to avoid O(n) for huge gaps
      uint64_t checkCount = std::min(gap, kMaxGapValidation);
      auto& group = getOrCreateGroup(groupID);
      for (uint64_t o = objectID - checkCount; o < objectID; ++o) {
        auto it = group.objects.find(o);
        if (it != group.objects.end()) {
          XLOG(ERR) << "Prior Object ID Gap covers existing object " << o << " in group "
                    << groupID;
          return folly::makeUnexpected(MoQPublishError(
              MoQPublishError::MALFORMED_TRACK,
              "Prior Object ID Gap covers existing object"
          ));
        }
      }

      // Mark objects in the gap as known (non-existent) via LocationIntervalSet
      insertGap({groupID, objectID - gap}, gapEndBefore({groupID, objectID}));
    }
  }

  return folly::unit;
}

class MoqxCache::SubgroupWriteback : public SubgroupConsumer {
public:
  SubgroupWriteback(
      uint64_t group,
      uint64_t subgroup,
      Priority priority,
      std::shared_ptr<SubgroupConsumer> consumer,
      std::shared_ptr<CacheTrack> cacheTrackPtr,
      std::shared_ptr<CacheGroup> cacheGroupPtr,
      MoqxCache& cache,
      FullTrackName ftn,
      bool containsLastInGroup
  )
      : group_(group), subgroup_(subgroup), priority_(priority), consumer_(std::move(consumer)),
        cacheTrackPtr_(std::move(cacheTrackPtr)), cacheTrack_(*cacheTrackPtr_),
        cacheGroupPtr_(std::move(cacheGroupPtr)), cacheGroup_(*cacheGroupPtr_), cache_(cache),
        ftn_(std::move(ftn)), containsLastInGroup_(containsLastInGroup) {
    cache_.pinGroup(cacheGroup_, cacheTrack_);
  }
  SubgroupWriteback() = delete;
  SubgroupWriteback(const SubgroupWriteback&) = delete;
  SubgroupWriteback& operator=(const SubgroupWriteback&) = delete;
  SubgroupWriteback(SubgroupWriteback&&) = delete;
  SubgroupWriteback& operator=(SubgroupWriteback&&) = delete;

  ~SubgroupWriteback() override {
    // TODO: If the publisher writes many groups concurrently, all are pinned
    // and none can be evicted, potentially using a lot of memory.
    stopReceiving();
    cache_.unpinGroup(ftn_, group_, cacheGroup_, cacheTrack_);
  }

  folly::Expected<folly::Unit, MoQPublishError>
  object(uint64_t objID, Payload payload, Extensions ext, bool finSub) override {
    stopReceiving();
    lastObject_ = objID;
    if (cacheTrack_.shouldSkipCaching()) {
      return consumer_->object(objID, std::move(payload), std::move(ext), finSub);
    }
    auto res = cacheTrack_.updateLargest({group_, objID});
    if (!res) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return res;
    }
    auto cPayload = payload ? payload->clone() : nullptr;
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        cacheGroup_,
        cacheTrack_,
        group_,
        subgroup_,
        objID,
        ObjectStatus::NORMAL,
        ext,
        std::move(cPayload),
        true /* complete */,
        false /* forwardingPreferenceIsDatagram */,
        priority_,
        cache_.now()
    );
    if (cacheRes.hasError()) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return cacheRes;
    }
    if (finSub) {
      auto endRes = endGroupIfLastInGroup();
      if (endRes.hasError()) {
        return endRes;
      }
    }
    return consumer_->object(objID, std::move(payload), std::move(ext), finSub);
  }

  void checkpoint() override { return consumer_->checkpoint(); }

  folly::Expected<folly::Unit, MoQPublishError>
  beginObject(uint64_t objectID, uint64_t length, Payload initialPayload, Extensions extensions)
      override {
    stopReceiving();
    lastObject_ = objectID;
    cachingCurrentObject_ = !cacheTrack_.shouldSkipCaching();
    if (!cachingCurrentObject_) {
      return consumer_
          ->beginObject(objectID, length, std::move(initialPayload), std::move(extensions));
    }
    auto res = cacheTrack_.updateLargest({group_, objectID});
    if (!res) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return res;
    }
    size_t initBytes = initialPayload ? initialPayload->computeChainDataLength() : 0;
    XCHECK_LE(initBytes, length);
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        cacheGroup_,
        cacheTrack_,
        group_,
        subgroup_,
        objectID,
        ObjectStatus::NORMAL,
        extensions,
        initialPayload ? initialPayload->clone() : nullptr,
        /*complete=*/initBytes == length,
        false,
        priority_,
        cache_.now()
    );
    if (cacheRes.hasError()) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return cacheRes;
    }
    auto& entry = cacheGroup_.objects.at(objectID);
    if (!entry->complete) {
      receiving_ = entry.get();
      receiving_->receivers++;
    }
    currentObject_ = objectID;
    currentLength_ = length;
    currentOffset_ = initBytes;
    return consumer_
        ->beginObject(objectID, length, std::move(initialPayload), std::move(extensions));
  }

  folly::Expected<ObjectPublishStatus, MoQPublishError>
  objectPayload(Payload payload, bool finSubgroup) override {
    // Duration changes apply from the next object; eviction stops caching immediately.
    if (!cachingCurrentObject_ || cacheTrack_.evicted) {
      stopReceiving();
      if (finSubgroup) {
        auto endRes = endGroupIfLastInGroup();
        if (endRes.hasError()) {
          return folly::makeUnexpected(endRes.error());
        }
      }
      return consumer_->objectPayload(std::move(payload), finSubgroup);
    }
    size_t addedBytes = payload->computeChainDataLength();
    if (currentOffset_ + addedBytes > currentLength_) {
      XLOG(ERR) << "Payload past cached object length; group=" << group_
                << " objID=" << currentObject_;
      reset(ResetStreamErrorCode::MALFORMED_TRACK);
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Payload past object length")
      );
    }
    const bool complete = currentOffset_ + addedBytes == currentLength_;
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        cacheGroup_,
        cacheTrack_,
        group_,
        subgroup_,
        currentObject_,
        ObjectStatus::NORMAL,
        noExtensions(),
        payload->clone(),
        complete,
        false,
        priority_,
        cache_.now(),
        currentOffset_
    );
    if (complete || cacheRes.hasError()) {
      stopReceiving();
    }
    if (cacheRes.hasError()) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return folly::makeUnexpected(cacheRes.error());
    }
    currentOffset_ += addedBytes;
    if (finSubgroup) {
      auto endRes = endGroupIfLastInGroup();
      if (endRes.hasError()) {
        return folly::makeUnexpected(endRes.error());
      }
    }
    return consumer_->objectPayload(std::move(payload), finSubgroup);
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfGroup(uint64_t endOfGroupObjectID) override {
    if (cacheTrack_.shouldSkipCaching()) {
      return consumer_->endOfGroup(endOfGroupObjectID);
    }
    auto res = cacheTrack_.updateLargest({group_, endOfGroupObjectID});
    if (!res) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return res;
    }
    // TODO: END_OF_GROUP doesn't need to be cached as an object — just insert
    // the gap. Requires removing status from CacheEntry and inferring
    // end-of-group from gap data in publishObject.
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        cacheGroup_,
        cacheTrack_,
        group_,
        subgroup_,
        endOfGroupObjectID,
        ObjectStatus::END_OF_GROUP,
        noExtensions(),
        nullptr,
        true,
        false,
        priority_,
        cache_.now()
    );
    if (cacheRes.hasError()) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return cacheRes;
    }
    return consumer_->endOfGroup(endOfGroupObjectID);
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfTrackAndGroup(uint64_t endOfTrackObjectID
  ) override {
    if (cacheTrack_.shouldSkipCaching()) {
      return consumer_->endOfTrackAndGroup(endOfTrackObjectID);
    }
    auto res = cacheTrack_.updateLargest({group_, endOfTrackObjectID}, true);
    if (!res) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return res;
    }
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        cacheGroup_,
        cacheTrack_,
        group_,
        subgroup_,
        endOfTrackObjectID,
        ObjectStatus::END_OF_TRACK,
        noExtensions(),
        nullptr,
        true,
        false,
        priority_,
        cache_.now()
    );
    if (cacheRes.hasError()) {
      consumer_->reset(ResetStreamErrorCode::INTERNAL_ERROR);
      return cacheRes;
    }
    return consumer_->endOfTrackAndGroup(endOfTrackObjectID);
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfSubgroup() override {
    auto endRes = endGroupIfLastInGroup();
    if (endRes.hasError()) {
      return endRes;
    }
    return consumer_->endOfSubgroup();
  }

  void reset(ResetStreamErrorCode error) override {
    stopReceiving();
    return consumer_->reset(error);
  }

private:
  // Wakes fetches waiting in this group so they look at the object again.
  void stopReceiving() {
    if (!receiving_) {
      return;
    }
    XCHECK_GT(receiving_->receivers, 0u);
    receiving_->receivers--;
    receiving_ = nullptr;
    cacheGroup_.notifyArrival();
  }

  // Only a FIN proves the end of the group, so a malformed end resets the subgroup.
  folly::Expected<folly::Unit, MoQPublishError> endGroupIfLastInGroup() {
    if (!containsLastInGroup_ || !lastObject_ || cacheTrack_.shouldSkipCaching()) {
      return folly::unit;
    }
    auto res = cacheGroup_.markEndOfGroup(cacheTrack_, group_, *lastObject_);
    if (res.hasError()) {
      consumer_->reset(ResetStreamErrorCode::MALFORMED_TRACK);
    }
    return res;
  }

  uint64_t group_;
  uint64_t subgroup_;
  Priority priority_;
  std::shared_ptr<SubgroupConsumer> consumer_;
  std::shared_ptr<CacheTrack> cacheTrackPtr_; // Prevent UAF if cache cleared
  CacheTrack& cacheTrack_;
  std::shared_ptr<CacheGroup> cacheGroupPtr_; // Prevent UAF if cache cleared
  CacheGroup& cacheGroup_;
  MoqxCache& cache_;
  FullTrackName ftn_;
  bool containsLastInGroup_;
  std::optional<uint64_t> lastObject_;
  uint64_t currentObject_{0};
  uint64_t currentLength_{0};        // Total length of the current object
  uint64_t currentOffset_{0};        // Payload length received so far
  bool cachingCurrentObject_{false}; // Snapshot taken at beginObject()
  // Incomplete entry that this subgroup is writing. TTL expiry is the only
  // erase from a group, and it skips entries with receivers.
  CacheEntry* receiving_{nullptr};
};

// Caches incoming objects from a subscription and forwards to the consumer.
// Also maintains the "live" bit for tracks in the cache.
class MoqxCache::SubscribeWriteback : public TrackConsumer {
public:
  SubscribeWriteback(
      std::shared_ptr<TrackConsumer> consumer,
      std::shared_ptr<CacheTrack> trackPtr,
      MoqxCache& cache,
      const FullTrackName& ftn
  )
      : consumer_(std::move(consumer)), trackPtr_(std::move(trackPtr)), track_(*trackPtr_),
        cache_(cache), ftn_(ftn) {
    // Track becomes non-evictable (remove from LRU)
    cache_.removeTrackFromLRU(track_);
    track_.liveWritebackCount++;
  }
  SubscribeWriteback() = delete;
  SubscribeWriteback(const SubscribeWriteback&) = delete;
  SubscribeWriteback& operator=(const SubscribeWriteback&) = delete;
  SubscribeWriteback(SubscribeWriteback&&) = delete;
  SubscribeWriteback& operator=(SubscribeWriteback&&) = delete;

  ~SubscribeWriteback() override {
    XCHECK_GT(track_.liveWritebackCount, 0u);
    track_.liveWritebackCount--;
    // Track may become evictable (add back to LRU if still in cache)
    cache_.onTrackBecameEvictable(ftn_);
  }

  folly::Expected<folly::Unit, MoQPublishError> setTrackAlias(TrackAlias alias) override {
    return consumer_->setTrackAlias(std::move(alias));
  }

  folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError> beginSubgroup(
      uint64_t groupID,
      uint64_t subgroupID,
      Priority priority,
      BeginSubgroupOptions options = {}
  ) override {
    // TODO: Handle BeginSubgroupOptions::beginsWithFirstObject when caching
    // Check if the group is known to not exist
    if (isGroupNonExistent(track_.gaps, groupID)) {
      XLOG(ERR) << "Attempting to begin subgroup in group already marked as "
                   "not existing; group="
                << groupID;
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Invalid status change")
      );
    }
    auto res = consumer_->beginSubgroup(groupID, subgroupID, priority, options);
    if (res.hasValue() && !track_.shouldSkipCaching()) {
      track_.getOrCreateGroupWithEviction(groupID, cache_, ftn_);
      return std::make_shared<SubgroupWriteback>(
          groupID,
          subgroupID,
          priority,
          std::move(res.value()),
          trackPtr_,
          trackPtr_->groups[groupID],
          cache_,
          ftn_,
          options.containsLastInGroup
      );
    } else {
      return res;
    }
  }

  folly::Expected<folly::SemiFuture<folly::Unit>, MoQPublishError> awaitStreamCredit() override {
    return consumer_->awaitStreamCredit();
  }

  folly::Expected<folly::Unit, MoQPublishError>
  objectStream(const ObjectHeader& header, Payload payload, bool /*lastInGroup*/ = false) override {
    if (track_.shouldSkipCaching()) {
      return consumer_->objectStream(header, std::move(payload));
    }
    // TODO: Handle lastInGroup parameter when caching
    auto res = track_.updateLargest({header.group, header.id}, isEndOfTrack(header.status));
    if (!res) {
      return res;
    }
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        track_.getOrCreateGroupWithEviction(header.group, cache_, ftn_),
        track_,
        header.group,
        header.subgroup,
        header.id,
        header.status,
        header.extensions,
        payload ? payload->clone() : nullptr,
        true,
        false,
        header.priority,
        cache_.now()
    );
    if (cacheRes.hasError()) {
      return cacheRes;
    }
    return consumer_->objectStream(header, std::move(payload));
  }

  folly::Expected<folly::Unit, MoQPublishError>
  datagram(const ObjectHeader& header, Payload payload, bool lastInGroup = false) override {
    if (track_.shouldSkipCaching()) {
      return consumer_->datagram(header, std::move(payload), lastInGroup);
    }
    auto res = track_.updateLargest({header.group, header.id}, isEndOfTrack(header.status));
    if (!res) {
      return res;
    }
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        track_.getOrCreateGroupWithEviction(header.group, cache_, ftn_),
        track_,
        header.group,
        header.subgroup,
        header.id,
        header.status,
        header.extensions,
        payload ? payload->clone() : nullptr,
        true,
        true /* forwardingPreferenceIsDatagram */,
        header.priority,
        cache_.now()
    );
    if (cacheRes.hasError()) {
      return cacheRes;
    }
    if (lastInGroup) {
      // The byte limit can evict the group once the object is cached.
      auto groupIt = track_.groups.find(header.group);
      if (groupIt != track_.groups.end()) {
        auto endRes = groupIt->second->markEndOfGroup(track_, header.group, header.id);
        if (endRes.hasError()) {
          return endRes;
        }
      }
    }
    return consumer_->datagram(header, std::move(payload), lastInGroup);
  }

  folly::Expected<folly::Unit, MoQPublishError> publishDone(PublishDone pubDone) override {
    return consumer_->publishDone(std::move(pubDone));
  }

private:
  std::shared_ptr<TrackConsumer> consumer_;
  std::shared_ptr<CacheTrack> trackPtr_; // Prevent UAF if cache cleared
  CacheTrack& track_;
  MoqxCache& cache_;
  FullTrackName ftn_;
};

// Caches incoming objects and forwards them to the consumer. Handles gaps in
// the range by marking NonExistent objects.
class MoqxCache::FetchWriteback : public FetchConsumer {
public:
  FetchWriteback(
      bool proxyFin,
      std::shared_ptr<FetchConsumer> consumer,
      FetchRangeIterator fetchRangeIt,
      MoqxCache& cache,
      const FullTrackName& ftn
  )
      : proxyFin_(proxyFin), consumer_(std::move(consumer)), fetchRangeIt_(std::move(fetchRangeIt)),
        cache_(cache), ftn_(ftn), cachingEnabled_(!fetchRangeIt_.track->shouldSkipCaching()) {
    // Track becomes non-evictable (remove from LRU)
    cache_.removeTrackFromLRU(*fetchRangeIt_.track);

    fetchInProgressIt_ = fetchRangeIt_.track->fetchesInProgress.end();
    // Nothing will be cached, so no other fetch should wait on this one.
    if (cachingEnabled_) {
      auto start = fetchRangeIt_.minLocation;
      emplaceAndPinGroup(start, FetchInProgressEntry{fetchRangeIt_.maxLocation, start, this});
    }
  }

  ~FetchWriteback() override {
    XLOG(DBG1) << "FetchWriteback destructing";
    inProgress_.post();
    eraseAndMakeGroupEvictable();
    cancelSource_.requestCancellation();

    // Track may become evictable (add back to LRU if still in cache)
    cache_.onTrackBecameEvictable(ftn_);
  }

  void updateInProgress() {
    inProgress_.post();
    if (fetchRangeIt_.isValid()) {
      auto current = *fetchRangeIt_;
      // A group-boundary crossing at the range end may already have retired the entry.
      if (fetchInProgressIt_ != fetchRangeIt_.track->fetchesInProgress.end()) {
        fetchInProgressIt_->second.progress = current;
        // Re-key the entry when crossing a group boundary so the fetch pins
        // the group it is writing.
        if (current.group > fetchInProgressIt_->first.group) {
          if (current < fetchRangeIt_.maxLocation) {
            auto entry = fetchInProgressIt_->second;
            eraseAndMakeGroupEvictable();
            emplaceAndPinGroup(current, entry);
          } else {
            eraseAndMakeGroupEvictable();
          }
        }
      }
      inProgress_.reset();
    } else {
      if (fetchInProgressIt_ != fetchRangeIt_.track->fetchesInProgress.end()) {
        eraseAndMakeGroupEvictable();
      }
    }
  }

  folly::coro::Task<void> waitFor(AbsoluteLocation loc) {
    if (loc >= fetchRangeIt_.maxLocation) {
      co_return;
    }
    auto token = cancelSource_.getToken();
    while (!token.isCancellationRequested() && fetchRangeIt_.isValid() && loc >= *fetchRangeIt_) {
      co_await inProgress_;
    }
  }

  folly::Expected<folly::Unit, MoQPublishError> object(
      uint64_t gID,
      uint64_t sgID,
      uint64_t objID,
      Payload payload,
      Extensions ext,
      bool fin,
      bool forwardingPreferenceIsDatagram = false,
      std::optional<uint8_t> priority = std::nullopt
  ) override {
    if (auto res = checkInRange({gID, objID}); !res) {
      return res;
    }
    if (skipCaching()) {
      if (fin) {
        onFetchStreamEnd();
      }
      return consumer_->object(
          gID,
          sgID,
          objID,
          std::move(payload),
          std::move(ext),
          fin && proxyFin_,
          forwardingPreferenceIsDatagram,
          priority
      );
    }
    constexpr auto kNormal = ObjectStatus::NORMAL;
    auto res = cacheImpl(
        gID,
        sgID,
        objID,
        kNormal,
        ext,
        payload ? payload->clone() : nullptr,
        true,
        fin,
        forwardingPreferenceIsDatagram,
        priority
    );
    if (!res) {
      return res;
    }
    XLOG(DBG1) << "forward object " << AbsoluteLocation(gID, objID);
    return consumer_->object(
        gID,
        sgID,
        objID,
        std::move(payload),
        std::move(ext),
        fin && proxyFin_,
        forwardingPreferenceIsDatagram,
        priority
    );
  }

  void checkpoint() override { consumer_->checkpoint(); }

  folly::Expected<folly::Unit, MoQPublishError> beginObject(
      uint64_t gID,
      uint64_t sgID,
      uint64_t objID,
      uint64_t len,
      Payload initPayload,
      Extensions ext,
      std::optional<uint8_t> priority = std::nullopt
  ) override {
    auto inRange = checkInRange({gID, objID});
    beginObjectAccepted_ = inRange.hasValue();
    if (!inRange) {
      return inRange;
    }
    if (skipCaching()) {
      return consumer_
          ->beginObject(gID, sgID, objID, len, std::move(initPayload), std::move(ext), priority);
    }
    constexpr auto kNormal = ObjectStatus::NORMAL;
    size_t initBytes = initPayload ? initPayload->computeChainDataLength() : 0;
    XCHECK_LE(initBytes, len);
    auto payload = initPayload ? initPayload->clone() : nullptr;
    auto res = cacheImpl(
        gID,
        sgID,
        objID,
        kNormal,
        ext,
        std::move(payload),
        /*complete=*/initBytes == len,
        /*finFetch=*/false,
        /*forwardingPreferenceIsDatagram=*/false,
        priority
    );
    if (!res) {
      return res;
    }
    currentSubgroup_ = sgID;
    currentPriority_ = priority;
    currentLength_ = len;
    currentOffset_ = initBytes;
    return consumer_
        ->beginObject(gID, sgID, objID, len, std::move(initPayload), std::move(ext), priority);
  }

  folly::Expected<ObjectPublishStatus, MoQPublishError>
  objectPayload(Payload payload, bool finFetch) override {
    // beginObject can be rejected (out of range), and the payload for the
    // object it refused belongs nowhere, cached or forwarded.
    if (!beginObjectAccepted_) {
      XLOG(ERR) << "objectPayload without beginObject";
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Payload without beginObject")
      );
    }
    if (skipCaching()) {
      if (finFetch) {
        onFetchStreamEnd();
      }
      return consumer_->objectPayload(std::move(payload), finFetch && proxyFin_);
    }
    size_t addedBytes = payload->computeChainDataLength();
    if (currentOffset_ + addedBytes > currentLength_) {
      XLOG(ERR) << "Payload past cached object length at " << *fetchRangeIt_;
      reset(ResetStreamErrorCode::MALFORMED_TRACK);
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Payload past object length")
      );
    }
    const bool objectComplete = currentOffset_ + addedBytes == currentLength_;
    auto& track = *fetchRangeIt_.track;
    // Only the fetch's first group is pinned, so a later one can be evicted
    // out from under an object in progress; its remaining bytes are not cached.
    auto groupIt = track.groups.find(fetchRangeIt_->group);
    if (groupIt != track.groups.end()) {
      auto cacheRes = cache_.cacheObjectAndUpdateBytes(
          *groupIt->second,
          track,
          fetchRangeIt_->group,
          currentSubgroup_,
          fetchRangeIt_->object,
          ObjectStatus::NORMAL,
          noExtensions(),
          payload->clone(),
          objectComplete,
          false,
          currentPriority_,
          cache_.now(),
          currentOffset_
      );
      if (cacheRes.hasError()) {
        return folly::makeUnexpected(cacheRes.error());
      }
    }
    currentOffset_ += addedBytes;
    if (objectComplete || finFetch) {
      // A cursor left on a completed object makes the next object's
      // markNonExistentTo() record this one as a gap.
      fetchRangeIt_.next();
      if (finFetch) {
        finishRange();
      }
      updateInProgress();
    }
    return consumer_->objectPayload(std::move(payload), finFetch && proxyFin_);
  }

  folly::Expected<folly::Unit, MoQPublishError>
  endOfGroup(uint64_t gID, uint64_t sgID, uint64_t objID, bool fin) override {
    if (auto res = checkInRange({gID, objID}); !res) {
      return res;
    }
    if (skipCaching()) {
      if (fin) {
        onFetchStreamEnd();
      }
      return consumer_->endOfGroup(gID, sgID, objID, fin && proxyFin_);
    }
    // cacheImpl -> cacheObject inserts gap for remaining objects in this group
    constexpr auto kEndOfGroup = ObjectStatus::END_OF_GROUP;
    auto res = cacheImpl(gID, sgID, objID, kEndOfGroup, noExtensions(), nullptr, true, fin);
    if (!res) {
      return res;
    }
    return consumer_->endOfGroup(gID, sgID, objID, fin && proxyFin_);
  }

  folly::Expected<folly::Unit, MoQPublishError>
  endOfTrackAndGroup(uint64_t gID, uint64_t sgID, uint64_t objID) override {
    if (auto res = checkInRange({gID, objID}); !res) {
      return res;
    }
    if (skipCaching()) {
      onFetchStreamEnd();
      return consumer_->endOfTrackAndGroup(gID, sgID, objID);
    }
    // cacheImpl -> cacheObject inserts gaps for remaining objects and groups
    constexpr auto kEndOfTrack = ObjectStatus::END_OF_TRACK;
    auto res = cacheImpl(gID, sgID, objID, kEndOfTrack, noExtensions(), nullptr, true, true);
    if (!res) {
      return res;
    }
    return consumer_->endOfTrackAndGroup(gID, sgID, objID);
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfFetch() override {
    onFetchStreamEnd();
    if (proxyFin_) {
      XLOG(DBG1) << "Forward End of Fetch";
      return consumer_->endOfFetch();
    }
    return folly::unit;
  }

  void reset(ResetStreamErrorCode error) override {
    XLOG(DBG1) << "FetchWriteback reset=" << uint32_t(error);
    consumer_->reset(error);
    wasReset_ = true;
    complete_.post();
    fetchRangeIt_.invalidate();
    updateInProgress();
  }

  folly::Expected<folly::SemiFuture<uint64_t>, MoQPublishError> awaitReadyToConsume() override {
    // Currently we fill at the consumer's rate.  We could also allow some
    // buffering here and fill at a higher rate.
    return consumer_->awaitReadyToConsume();
  }

  folly::Expected<folly::Unit, MoQPublishError>
  endOfUnknownRange(uint64_t groupId, uint64_t objectId, bool finFetch) override {
    // Skip iterator forward WITHOUT marking objects as missing.
    // This allows the cache to potentially serve these objects later
    // if they become available from another source.
    AbsoluteLocation target{groupId, objectId};
    fetchRangeIt_.advanceTo(target);
    // Advance past target
    fetchRangeIt_.next();

    // Record that this upstream fetch has made progress (or finished) so any
    // other concurrent fetches waiting on the same range can continue.
    updateInProgress();

    if (finFetch) {
      complete_.post();
    }

    // Forward to downstream consumer
    return consumer_->endOfUnknownRange(groupId, objectId, finFetch && proxyFin_);
  }

  // A short fetch proves non-existence only below the FETCH_OK End Location.
  void setUpstreamEnd(AbsoluteLocation end) {
    upstreamEnd_ = end;
    for (const auto& [start, gapEnd] : std::exchange(pendingGaps_, {})) {
      insertGap(start, gapEnd);
    }
  }

  folly::coro::Task<void> complete() { co_await complete_; }

  bool wasReset() const { return wasReset_; }

private:
  // A later change in cache duration must not flip caching mid-fetch.
  bool skipCaching() const { return !cachingEnabled_ || fetchRangeIt_.track->evicted; }

  // An uncached fetch's cursor never moved, so it proves nothing about the range.
  void onFetchStreamEnd() {
    if (skipCaching()) {
      fetchRangeIt_.invalidate();
    } else {
      finishRange();
    }
    updateInProgress();
    complete_.post();
  }

  // Upstream may only send what it was asked for, markers included: a marker
  // takes an object ID like any object.  Anything else would be cached and
  // forwarded to a consumer that never requested it, and the gap marking would
  // run against positions this fetch does not own.
  folly::Expected<folly::Unit, MoQPublishError> checkInRange(AbsoluteLocation loc) const {
    if (loc < fetchRangeIt_.minLocation || loc >= fetchRangeIt_.maxLocation) {
      XLOG(ERR) << "Upstream sent " << loc << " outside fetch range [" << fetchRangeIt_.minLocation
                << ", " << fetchRangeIt_.maxLocation << ")";
      return folly::makeUnexpected(
          MoQPublishError(MoQPublishError::MALFORMED_TRACK, "Object outside fetch range")
      );
    }
    return folly::unit;
  }

  void emplaceAndPinGroup(AbsoluteLocation loc, FetchInProgressEntry entry) {
    fetchInProgressIt_ = fetchRangeIt_.track->fetchesInProgress.emplace(loc, entry);
    // Eagerly create the group if it doesn't exist so we can pin it before
    // any object lands. Otherwise getOrCreateGroupWithEviction would put
    // it in the LRU and a concurrent eviction could free the group while
    // this fetch is actively writing into it.
    auto& groupMap = fetchRangeIt_.track->groups;
    auto groupIt = groupMap.find(loc.group);
    if (groupIt == groupMap.end()) {
      cache_.evictOldestGroupsIfNeeded(*fetchRangeIt_.track, /*incoming=*/1);
      groupIt = groupMap.emplace(loc.group, std::make_shared<CacheGroup>()).first;
    }
    pinnedGroup_ = groupIt->second;
    cache_.pinGroup(*pinnedGroup_, *fetchRangeIt_.track);
  }

  void eraseAndMakeGroupEvictable() {
    // Idempotent: a reset, a cancellation or an upstream error retires the
    // entry through updateInProgress(), then the destructor calls this again.
    if (fetchInProgressIt_ == fetchRangeIt_.track->fetchesInProgress.end()) {
      return;
    }
    auto groupID = fetchInProgressIt_->first.group;
    fetchRangeIt_.track->fetchesInProgress.erase(fetchInProgressIt_);
    fetchInProgressIt_ = fetchRangeIt_.track->fetchesInProgress.end();
    if (pinnedGroup_) {
      cache_.unpinGroup(ftn_, groupID, *pinnedGroup_, *fetchRangeIt_.track);
      pinnedGroup_.reset();
    }
  }

  FetchesInProgressMap::iterator fetchInProgressIt_;
  std::shared_ptr<CacheGroup> pinnedGroup_;
  bool proxyFin_{false};
  std::shared_ptr<FetchConsumer> consumer_;
  folly::coro::Baton inProgress_;
  folly::coro::Baton complete_;
  uint64_t currentSubgroup_{0};
  std::optional<uint8_t> currentPriority_;
  uint64_t currentLength_{0}; // Total length of the current object
  uint64_t currentOffset_{0}; // Payload length received so far
  bool beginObjectAccepted_{false};
  bool wasReset_{false};
  folly::CancellationSource cancelSource_;
  FetchRangeIterator fetchRangeIt_;
  MoqxCache& cache_;
  FullTrackName ftn_;
  const bool cachingEnabled_;
  std::optional<AbsoluteLocation> upstreamEnd_;
  std::optional<AbsoluteLocation> largestReceived_;
  std::vector<std::pair<AbsoluteLocation, AbsoluteLocation>> pendingGaps_;

  void markNonExistentTo(AbsoluteLocation target) {
    // Mark all positions from current iterator position up to (but not
    // including) target as nonexistent, using range inserts for efficiency.
    if (*fetchRangeIt_ == target) {
      return;
    }

    auto ranges = getGapRanges(
        *fetchRangeIt_,
        target,
        fetchRangeIt_.order,
        fetchRangeIt_.minLocation,
        fetchRangeIt_.maxLocation
    );
    for (const auto& [start, end] : ranges) {
      insertGap(start, end);
    }

    // Advance iterator directly to target
    fetchRangeIt_.advanceTo(target);
  }

  // A DESC cursor ends at the lowest position and stays valid. Invalidate it so
  // lookups above it do not wait on a finished fetch.
  void finishRange() {
    markNonExistentTo(fetchRangeIt_.end());
    fetchRangeIt_.invalidate();
  }

  // Inclusive [start, end]. Every received object is below the FETCH_OK End
  // Location, so the part below a received object is recorded now. The rest is
  // held until FETCH_OK, which can arrive after the fetch stream FINs.
  void insertGap(AbsoluteLocation start, AbsoluteLocation end) {
    if (!upstreamEnd_) {
      if (largestReceived_ && start < *largestReceived_) {
        auto finalEnd = std::min(end, gapEndBefore(*largestReceived_));
        fetchRangeIt_.track->insertGap(start, finalEnd);
        if (finalEnd == end) {
          return;
        }
        start = *finalEnd.next();
      }
      pendingGaps_.emplace_back(start, end);
      return;
    }
    if (start >= *upstreamEnd_) {
      return;
    }
    fetchRangeIt_.track->insertGap(start, std::min(end, gapEndBefore(*upstreamEnd_)));
  }

  folly::Expected<folly::Unit, MoQPublishError> cacheImpl(
      uint64_t groupID,
      uint64_t subgroupID,
      uint64_t objectID,
      ObjectStatus status,
      const Extensions& extensions,
      Payload payload,
      bool complete,
      bool finFetch,
      bool forwardingPreferenceIsDatagram = false,
      std::optional<uint8_t> priority = std::nullopt
  ) {
    auto& group = fetchRangeIt_.track->getOrCreateGroupWithEviction(groupID, cache_, ftn_);
    auto cacheRes = cache_.cacheObjectAndUpdateBytes(
        group,
        *fetchRangeIt_.track,
        groupID,
        subgroupID,
        objectID,
        status,
        extensions,
        std::move(payload),
        complete,
        forwardingPreferenceIsDatagram,
        priority,
        cache_.now()
    );
    AbsoluteLocation loc{groupID, objectID};
    if (!largestReceived_ || loc > *largestReceived_) {
      largestReceived_ = loc;
    }
    // In a fetch, positions between received objects are known to not exist
    // (fetch is ordered, gaps indicate non-existence)
    markNonExistentTo(loc);
    if (cacheRes.hasError()) {
      updateInProgress();
      return cacheRes;
    }
    auto res = fetchRangeIt_.track->updateLargest({groupID, objectID}, isEndOfTrack(status));
    if (!res) {
      updateInProgress();
      return res;
    }
    if (complete) {
      fetchRangeIt_.next();
      updateInProgress();
      if (finFetch) {
        finishRange();
        updateInProgress();
        complete_.post();
      }
    }
    return folly::unit;
  }
};

MoqxCache::FetchWriteback* MoqxCache::CacheTrack::findFetchInProgress(AbsoluteLocation loc) {
  for (auto it = fetchesInProgress.upper_bound(loc); it != fetchesInProgress.begin();) {
    const auto& entry = (--it)->second;
    if (loc < entry.end && loc >= entry.progress) {
      return entry.writeback;
    }
  }
  return nullptr;
}

std::shared_ptr<MoqxCache::CacheGroup>
MoqxCache::findReceivingGroup(const CacheTrack& track, AbsoluteLocation loc, TimePoint now) const {
  auto groupIt = track.groups.find(loc.group);
  if (groupIt == track.groups.end()) {
    return nullptr;
  }
  auto objIt = groupIt->second->objects.find(loc.object);
  if (objIt == groupIt->second->objects.end() || objIt->second->receivers == 0 ||
      isExpired(track, *objIt->second, now)) {
    return nullptr;
  }
  return groupIt->second;
}

std::shared_ptr<TrackConsumer> MoqxCache::makePassiveConsumer(const FullTrackName& ftn) {
  return getSubscribeWriteback(ftn, std::make_shared<moxygen::NullTrackConsumer>());
}

std::shared_ptr<TrackConsumer> MoqxCache::getSubscribeWriteback(
    const FullTrackName& ftn,
    std::shared_ptr<TrackConsumer> consumer
) {
  auto trackIt = cache_.find(ftn);
  if (trackIt == cache_.end()) {
    // New track - try to evict if over limit
    if (cache_.size() >= maxCachedTracks_) {
      evictOldestTrackIfNeeded();
      // Note: eviction may fail if all tracks have active operations,
      // in which case we temporarily exceed maxCachedTracks_
    }
    trackIt = cache_.emplace(ftn, std::make_shared<CacheTrack>()).first;
  }
  return std::make_shared<SubscribeWriteback>(std::move(consumer), trackIt->second, *this, ftn);
}

folly::coro::Task<Publisher::FetchResult> MoqxCache::fetch(
    Fetch fetch,
    std::shared_ptr<FetchConsumer> consumer,
    std::shared_ptr<Publisher> upstream
) {
  auto standalone = std::get_if<StandaloneFetch>(&fetch.args);
  XCHECK(standalone);
  auto emplaceResult = cache_.emplace(fetch.fullTrackName, std::make_shared<CacheTrack>());
  auto trackIt = emplaceResult.first;
  auto track = trackIt->second;
  if (emplaceResult.second) {
    // New track - try to evict if over limit
    if (cache_.size() >= maxCachedTracks_) {
      evictOldestTrackIfNeeded();
      // Note: eviction may fail if all tracks have active operations,
      // in which case we temporarily exceed maxCachedTracks_
    }
    // New track starts in LRU (evictable)
    addTrackToLRU(fetch.fullTrackName, *track);

    // track is new (not cached), forward upstream, with writeback
    XLOG(DBG1) << "Cache miss, upstream fetch";
    // standalone aliases fetch.args, so the end can't be normalized in place
    // here: the request forwarded upstream has to keep the wire form.
    FetchRangeIterator
        fetchRangeIt(standalone->start, toExclusiveEnd(standalone->end), fetch.groupOrder, track);
    auto writeback = std::make_shared<FetchWriteback>(
        true,
        std::move(consumer),
        fetchRangeIt,
        *this,
        fetch.fullTrackName
    );
    auto res = co_await upstream->fetch(fetch, writeback);
    if (res.hasValue()) {
      writeback->setUpstreamEnd(res.value()->fetchOk().endLocation);
    }
    recordUpstreamEndOfTrack(*track, res);
    co_return res;
  }
  // Nothing is forwarded verbatim from here on, so normalize in place and let
  // fetchUpstream put the wire form back when it talks to upstream.
  // TODO: handle case where track.largestGroupAndObject is an END_OF_GROUP
  // or END_OF_TRACK
  standalone->end = toExclusiveEnd(standalone->end);
  auto lastMaybe = standalone->end.prev();
  XCHECK(lastMaybe) << "exclusive end must be > {0, 0}";
  AbsoluteLocation last = *lastMaybe;
  // The cached Largest Object is final only after END_OF_TRACK. A live track is
  // checked against the forwarder in MoqxRelay::fetchImpl.
  if (track->endOfTrack && track->largestGroupAndObject &&
      *track->largestGroupAndObject < standalone->start) {
    co_return folly::makeUnexpected(FetchError{
        fetch.requestID,
        FetchErrorCode::INVALID_RANGE,
        "Fetch starts after the Largest Object"
    });
  }
  if (track->largestGroupAndObject &&
      (track->liveWritebackCount > 0 || last <= *track->largestGroupAndObject)) {
    // we can immediately return fetch OK
    XLOG(DBG1) << "Live track or known past data, return FetchOK";
    auto okEnd = track->fetchOkEnd(standalone->start, standalone->end);
    // fetchImpl's range end is exclusive too, so it can reuse End Location.
    standalone->end = okEnd.endLocation;
    auto fetchHandle = std::make_shared<FetchHandle>(FetchOk{
        fetch.requestID,
        fetch.groupOrder,
        okEnd.endOfTrack,
        okEnd.endLocation,
        track->extensions
    });
    co_withExecutor(
        co_await folly::coro::co_current_executor,
        folly::coro::co_withCancellation(
            fetchHandle->getToken(),
            fetchImpl(
                fetchHandle,
                std::move(fetch),
                track,
                std::move(consumer),
                std::move(upstream)
            )
        )
    )
        .start();
    co_return fetchHandle;
  } else {
    XLOG(DBG1) << "No objects, or end > lastest and not live, fetchImpl";
    co_return co_await fetchImpl(
        nullptr,
        std::move(fetch),
        track,
        std::move(consumer),
        std::move(upstream)
    );
  }
}

folly::coro::Task<Publisher::FetchResult> MoqxCache::fetchImpl(
    std::shared_ptr<FetchHandle> fetchHandle,
    Fetch fetch,
    std::shared_ptr<CacheTrack> track,
    std::shared_ptr<FetchConsumer> consumer,
    std::shared_ptr<Publisher> upstream
) {
  auto standalone = std::get_if<StandaloneFetch>(&fetch.args);
  XLOG(DBG1) << "fetchImpl for {" << standalone->start.group << "," << standalone->start.object
             << "}, {" << standalone->end.group << "," << standalone->end.object << "}";
  XCHECK(standalone);
  auto token = co_await folly::coro::co_current_cancellation_token;
  std::optional<AbsoluteLocation> fetchStart;
  FetchBounds bounds;
  // Keeps End Location at or above the start when nothing is served.
  bounds.servedEnd = standalone->start;
  // After a refusal, End Location stops after what this FETCH covered; the rest
  // below the refused start is known absent. Not the track's Largest: a
  // subscription can raise it meanwhile.
  auto responseEnd = [&] {
    auto end = standalone->end;
    if (bounds.emptyFrom) {
      end = std::min({end, *bounds.emptyFrom, bounds.servedEnd});
    }
    return track->fetchOkEnd(standalone->start, end);
  };
  bool servedOneObject = false;
  folly::CancellationCallback cancelCallback(token, [consumer] {
    XLOG(DBG1) << "Fetch cancelled";
    consumer->reset(ResetStreamErrorCode::CANCELLED);
  });
  auto lastObject = false;
  auto cachedNow = now();
  FetchRangeIterator fetchRangeIt(standalone->start, standalone->end, fetch.groupOrder, track);
  while (!token.isCancellationRequested() && (*fetchRangeIt) != fetchRangeIt.end()) {
    auto current = *fetchRangeIt;
    auto* blockingWriteback = track->findFetchInProgress(current);
    // A pending miss run goes upstream before the wait, so a later fetch of
    // the same range waits on it.
    const bool flushBeforeWait = blockingWriteback && fetchStart;
    if (blockingWriteback && !fetchStart) {
      XLOG(DBG1) << "fetchInProgress for {" << current.group << "," << current.object << "}";
      co_await blockingWriteback->waitFor(current);
      cachedNow = now();
      // The in-progress fetch may have inserted new gap info
      fetchRangeIt.skipGaps();
      if (*fetchRangeIt != current) {
        // Gap was inserted at this position; restart loop
        continue;
      }
    }

    // Call getCachedObjectMaybe first: it realizes TTL by clearing
    // expired entries from cachedContent, avoiding a phantom flush.
    auto* cachedObject =
        flushBeforeWait ? nullptr : getCachedObjectMaybe(*track, current, cachedNow);
    if (!cachedObject && !fetchStart) {
      if (auto group = findReceivingGroup(*track, current, cachedNow)) {
        XLOG(DBG1) << "waiting for arriving {" << current.group << "," << current.object << "}";
        folly::coro::Baton arrived;
        group->arrivalWaiters.push_back(&arrived);
        {
          folly::CancellationCallback onCancel(token, [&arrived] { arrived.post(); });
          co_await arrived;
        }
        std::erase(group->arrivalWaiters, &arrived);
        // cachedNow is not updated, so an object that expired during the wait is served.
        continue;
      }
    }
    if (!flushBeforeWait && !cachedObject && !track->findGap(current)) {
      if (!fetchStart) {
        fetchStart = current;
      }
      // Jump to the next known boundary (cached object or gap) so the
      // upstream fetch range stays bounded without O(n) iteration.
      // Known dedup limitation: the jump does not stop at another fetch's
      // in-progress range, so this run requests that range upstream again.
      fetchRangeIt.skipUncached();
      continue;
    }

    // For hits, pin the group so evictOldestGroupsIfNeeded (triggered
    // by FetchWriteback's cacheImpl during the await below) can't free
    // the CacheEntry* we're about to publish. Skip for gap boundaries:
    // no object to keep alive, and the gap's group may not exist, so
    // groups[current.group] would auto-insert a null entry.
    auto pin = cachedObject ? track->groups[current.group] : nullptr;
    // Boundary (hit, gap or fetch in progress): flush any accumulated
    // upstream miss range so the upstream fetch doesn't span the boundary.
    // A well-formed upstream cannot transition this position from
    // exists -> not-exists during the await (writeback rejects out-of-range
    // data and gap/EOG over a served object), so the pre-await hit/gap
    // decision stays authoritative.
    if (fetchStart) {
      XLOG(DBG1) << "flushing accumulated upstream miss at boundary {" << current.group << ","
                 << current.object << "} ("
                 << (flushBeforeWait ? "in progress" : (cachedObject ? "hit" : "gap")) << ")";
      auto intervals = getFetchIntervals(
          fetchRangeIt.minLocation,
          fetchRangeIt.maxLocation,
          fetchStart.value(),
          current,
          fetchRangeIt.order,
          false
      );
      for (auto& interval : intervals) {
        auto res = co_await fetchUpstream(
            fetchHandle,
            interval.first,
            interval.second,
            /*lastObject=*/false,
            fetch,
            track,
            consumer,
            upstream,
            bounds
        );
        cachedNow = now();
        if (res.hasError()) {
          co_return folly::makeUnexpected(res.error());
        } // else success but only returns FetchOk on lastObject
      }
      fetchStart.reset();
    }
    if (flushBeforeWait) {
      // The flush's await may have destroyed blockingWriteback, so look it up again.
      continue;
    }

    if (!cachedObject) {
      // Gap boundary: skip past it and keep going.
      fetchRangeIt.skipGaps();
      continue;
    }

    XLOG(DBG1) << "publish HIT for {" << current.group << "," << current.object << "}";
    auto* object = cachedObject;
    fetchRangeIt.next();
    lastObject = (*fetchRangeIt) == fetchRangeIt.end();
    auto res = publishObject(object->status, consumer, current, *object, lastObject);
    if (res.hasError()) {
      if (res.error().code == MoQPublishError::BLOCKED) {
        XLOG(DBG1) << "Fetch blocked, waiting";
        auto blockedRes = co_await handleBlocked(consumer, fetch);
        cachedNow = now();
        if (blockedRes.hasError()) {
          co_return folly::makeUnexpected(blockedRes.error());
        }
      } else {
        XLOG(ERR) << "Consumer error=" << res.error().msg;
        auto resetCode = res.error().code == MoQPublishError::MALFORMED_TRACK
                             ? ResetStreamErrorCode::MALFORMED_TRACK
                             : ResetStreamErrorCode::INTERNAL_ERROR;
        consumer->reset(resetCode);
        co_return folly::makeUnexpected(FetchError{
            fetch.requestID,
            FetchErrorCode::INTERNAL_ERROR,
            folly::to<std::string>("Consumer error on object=", res.error().msg)
        });
      }
    } // else publish success
    servedOneObject |= exists(object->status);
    bounds.servedEnd = std::max(bounds.servedEnd, current.next().value_or(kLocationMax));
  }
  if (fetchStart) {
    auto intervals = getFetchIntervals(
        fetchRangeIt.minLocation,
        fetchRangeIt.maxLocation,
        fetchStart.value(),
        *fetchRangeIt,
        fetchRangeIt.order,
        true
    );
    XLOG(DBG1) << "Fetching missing tail";
    Publisher::FetchResult res;
    for (auto& interval : intervals) {
      res = co_await fetchUpstream(
          fetchHandle,
          interval.first,
          interval.second,
          /*lastObject=*/(&interval == &intervals.back()),
          fetch,
          track,
          consumer,
          upstream,
          bounds
      );
      if (res.hasError()) {
        co_return folly::makeUnexpected(res.error());
      }
    }
    // A null handle: upstream had nothing in the last range, so finish below.
    if (res.value() && !fetchHandle) {
      if (fetch.groupOrder != GroupOrder::NewestFirst) {
        co_return std::move(res.value());
      } else {
        auto okEnd = responseEnd();
        fetchHandle = std::make_shared<FetchHandle>(FetchOk{
            fetch.requestID,
            fetch.groupOrder,
            okEnd.endOfTrack,
            okEnd.endLocation,
            track->extensions
        });
        fetchHandle->setUpstreamFetchHandle(res.value());
        co_return fetchHandle;
      }
    } else if (res.value()) {
      co_return nullptr;
    }
  }
  // Call endOfFetch if we didn't serve an object with fin=true
  if (!(lastObject && servedOneObject)) {
    consumer->endOfFetch();
  }
  if (!fetchHandle) {
    XLOG(DBG1) << "Fetch completed entirely from cache";
    auto okEnd = responseEnd();
    co_return std::make_shared<FetchHandle>(FetchOk{
        fetch.requestID,
        fetch.groupOrder,
        okEnd.endOfTrack,
        okEnd.endLocation,
        track->extensions
    });
  }
  co_return nullptr;
}

bool MoqxCache::isExpired(const CacheTrack& track, const CacheEntry& entry, TimePoint now) const {
  const auto& duration = track.maxCacheDuration ? track.maxCacheDuration : defaultMaxCacheDuration_;
  return duration && now - entry.cachedAt > *duration;
}

// Returns valid CacheEntry* on cache hit, nullptr on miss.
// Gap-skipping is handled by FetchRangeIterator before this is called.
MoqxCache::CacheEntry*
MoqxCache::getCachedObjectMaybe(CacheTrack& track, AbsoluteLocation current, TimePoint now) {
  auto groupIt = track.groups.find(current.group);
  if (groupIt == track.groups.end()) {
    XLOG(DBG1) << "group cache miss for {" << current.group << "}";
    return nullptr;
  }

  auto& group = groupIt->second;
  auto objIt = group->objects.find(current.object);
  if (objIt == group->objects.end()) {
    XLOG(DBG1) << "object cache miss for {" << current.group << "," << current.object << "}";
    return nullptr;
  }

  if (isExpired(track, *objIt->second, now)) {
    XLOG(DBG1) << "object expired for {" << current.group << "," << current.object << "}";
    if (objIt->second->receivers > 0) {
      return nullptr;
    }
    auto expiredBytes = objIt->second->payloadSize;
    group->totalBytes -= expiredBytes;
    track.totalBytes -= expiredBytes;
    totalCachedBytes_ -= expiredBytes;
    track.cachedContent.remove(current, current);
    group->objects.erase(objIt);
    return nullptr;
  }

  if (!objIt->second->complete) {
    XLOG(DBG1) << "object incomplete for {" << current.group << "," << current.object << "}";
    return nullptr;
  }

  return objIt->second.get();
}

folly::coro::Task<Publisher::FetchResult> MoqxCache::fetchUpstream(
    std::shared_ptr<MoqxCache::FetchHandle> fetchHandle,
    const AbsoluteLocation& fetchStart,
    const AbsoluteLocation& fetchEnd,
    bool lastObject,
    Fetch fetch,
    std::shared_ptr<CacheTrack> track,
    std::shared_ptr<FetchConsumer> consumer,
    std::shared_ptr<Publisher> upstream,
    FetchBounds& bounds
) {
  XLOG(DBG1) << "Fetching upstream for {" << fetchStart.group << "," << fetchStart.object << "}, {"
             << fetchEnd.group << "," << fetchEnd.object << "}";
  // Put the wire form back for the request itself: an exclusive end sitting on
  // a group boundary is "all of the previous group" to the peer.
  auto adjFetchEnd = fetchEnd;
  if (adjFetchEnd.object == 0) {
    auto pg = adjFetchEnd.prevGroup();
    XCHECK(pg) << "fetchEnd={0,0} should not reach fetchUpstream";
    adjFetchEnd = *pg;
  }
  FetchRangeIterator fetchRangeIt(fetchStart, fetchEnd, fetch.groupOrder, track);
  // TODO: shrink the fetchInProgress range to a smaller upstream
  // FetchOk.endLocation. Until then, lookups past it wait until endOfFetch.
  auto writeback = std::make_shared<FetchWriteback>(
      lastObject,
      consumer,
      fetchRangeIt,
      *this,
      fetch.fullTrackName
  );
  auto res = co_await upstream->fetch(
      Fetch(0, fetch.fullTrackName, fetchStart, adjFetchEnd, fetch.priority, fetch.groupOrder),
      writeback
  );
  if (res.hasError()) {
    // The requested start is not past the publisher's Largest, so a refusal
    // past every cached Object means this range is empty for now.
    const auto& requestedStart = std::get<StandaloneFetch>(fetch.args).start;
    const auto& largest = track->largestGroupAndObject;
    if (res.error().errorCode == FetchErrorCode::INVALID_RANGE && largest &&
        requestedStart <= *largest && *largest < fetchStart) {
      XLOG(DBG1) << "upstream has nothing from {" << fetchStart.group << "," << fetchStart.object
                 << "}";
      bounds.emptyFrom = std::min(bounds.emptyFrom.value_or(fetchStart), fetchStart);
      co_return nullptr;
    }
    XLOG(ERR) << "upstream fetch failed err=" << res.error().reasonPhrase;
    consumer->reset(ResetStreamErrorCode::CANCELLED);
    co_return folly::makeUnexpected(
        FetchError{fetch.requestID, res.error().errorCode, res.error().reasonPhrase}
    );
  }

  XLOG(DBG1) << "upstream success";
  writeback->setUpstreamEnd(res.value()->fetchOk().endLocation);
  bounds.servedEnd = std::max(bounds.servedEnd, res.value()->fetchOk().endLocation);
  track->extensions = res.value()->fetchOk().extensions;
  recordUpstreamEndOfTrack(*track, res);
  if (lastObject) {
    if (!fetchHandle) {
      XLOG(DBG1) << "no fetchHandle and last object";
      fetchHandle = std::make_shared<FetchHandle>(FetchOk(
          fetch.requestID,
          fetch.groupOrder,
          res.value()->fetchOk().endOfTrack,
          res.value()->fetchOk().endLocation,
          res.value()->fetchOk().extensions,
          res.value()->fetchOk().params
      ));
    }
    fetchHandle->setUpstreamFetchHandle(res.value());
    co_return fetchHandle;
  } else if (fetchHandle) {
    XLOG(DBG1) << "fetchHandle and not last object";
    fetchHandle->setUpstreamFetchHandle(res.value());
  }
  // not the last object, wait for writeback
  co_await writeback->complete();
  if (writeback->wasReset()) {
    // FetchOk but fetch stream was reset, can't continue
    XLOG(ERR) << "Fetch was reset, returning error";
    co_return folly::makeUnexpected(FetchError{
        fetch.requestID,
        FetchErrorCode::INTERNAL_ERROR,
        folly::to<std::string>("Upstream fetch reset")
    });
  }
  // completed successfully, ready for next object
  co_return nullptr;
}

void MoqxCache::recordUpstreamEndOfTrack(
    CacheTrack& track,
    const Publisher::FetchResult& upstreamResult
) {
  if (upstreamResult.hasError() || !upstreamResult.value()) {
    return;
  }
  const auto& fetchOk = upstreamResult.value()->fetchOk();
  if (!fetchOk.endOfTrack) {
    return;
  }
  auto last = fetchOk.endLocation.prev();
  if (!last) {
    return;
  }
  auto res = track.updateLargest(*last, /*eot=*/true);
  if (res.hasError()) {
    XLOG(ERR) << "Upstream end of track at {" << last->group << "," << last->object
              << "} conflicts with cached data";
  }
}

folly::coro::Task<folly::Expected<folly::Unit, FetchError>>
MoqxCache::handleBlocked(std::shared_ptr<FetchConsumer> consumer, const Fetch& fetch) {
  auto awaitRes = consumer->awaitReadyToConsume();
  if (!awaitRes) {
    XLOG(ERR) << "awaitReadyToConsume error: " << awaitRes.error().what();
    consumer->reset(ResetStreamErrorCode::INTERNAL_ERROR);
    co_return folly::makeUnexpected(FetchError{
        fetch.requestID,
        FetchErrorCode::INTERNAL_ERROR,
        folly::to<std::string>("Consumer error awaiting ready=", awaitRes.error().msg)
    });
  }
  co_await std::move(awaitRes.value());
  co_return folly::unit;
}

void MoqxCache::setMaxCacheDuration(const FullTrackName& ftn, std::chrono::milliseconds duration) {
  auto it = cache_.find(ftn);
  if (it == cache_.end()) {
    it = cache_.emplace(ftn, std::make_shared<CacheTrack>()).first;
    addTrackToLRU(ftn, *it->second);
  }
  it->second->maxCacheDuration = duration;
}

void MoqxCache::clearMaxCacheDuration(const FullTrackName& ftn) {
  auto it = cache_.find(ftn);
  if (it != cache_.end()) {
    it->second->maxCacheDuration.reset();
  }
}

std::optional<std::chrono::milliseconds>
MoqxCache::getEffectiveCacheDuration(const Extensions& extensions) const {
  if (auto ms = moxygen::detail::getIntExtension(extensions, kMaxCacheDurationExtensionType)) {
    auto dur = std::chrono::milliseconds(*ms);
    if (maxAllowedCacheDuration_) {
      dur = std::min(dur, *maxAllowedCacheDuration_);
    }
    return dur;
  }
  return defaultMaxCacheDuration_;
}

MoqxCache::CacheTrack& MoqxCache::getOrCreateTrack(const FullTrackName& ftn) {
  auto it = cache_.find(ftn);
  if (it == cache_.end()) {
    it = cache_.emplace(ftn, std::make_shared<CacheTrack>()).first;
    addTrackToLRU(ftn, *it->second);
  }
  return *it->second;
}

void MoqxCache::setTrackState(
    const FullTrackName& ftn,
    std::optional<AbsoluteLocation> largest,
    Extensions extensions
) {
  if (auto dur = getEffectiveCacheDuration(extensions)) {
    setMaxCacheDuration(ftn, *dur);
  } else {
    clearMaxCacheDuration(ftn);
  }
  getOrCreateTrack(ftn).extensions = std::move(extensions);
  if (largest) {
    updateLargest(ftn, *largest);
  }
}

void MoqxCache::updateLargest(const FullTrackName& ftn, AbsoluteLocation largest) {
  auto res = getOrCreateTrack(ftn).updateLargest(largest);
  if (res.hasError()) {
    // Upstream's Largest is past the cached end of track.
    XLOG(ERR) << "updateLargest ftn=" << ftn << " err=" << res.error().msg;
  }
}

MoqxCache::FetchRangeIterator::FetchRangeIterator(
    AbsoluteLocation start,
    AbsoluteLocation end,
    GroupOrder order,
    std::shared_ptr<CacheTrack> track
)
    : minLocation(start), maxLocation(end), order(order), track(track), current_(start), end_(end) {
  if (order == GroupOrder::NewestFirst) {
    // Newest first order iterates over groups in reverse order
    // But objects are iterarted in ascending order

    // Same group, objs ascending.
    if (start.group != end.group) {
      // --- set iterator start ---
      // If the last group object == 0, current needs to be
      // one group down, and the object starts at:
      //  0 if its not the start group
      //  start.object if it is
      if (end_.object == 0) {
        current_.group = end_.group - 1;
        if (current_.group == start.group) {
          current_.object = start.object;
        } else {
          current_.object = 0;
        }
      } else {
        // Set current to first obj of last group
        current_ = end_;
        current_.object = 0;
      }

      // --- set iterator end ---
      // Set end to the last object of the first group + 1
      // This could be endOfGroup if known, or max_int
      auto groupIt = track->groups.find(start.group);
      end_ = start;
      if (groupIt != track->groups.end()) {
        auto& group = groupIt->second;
        end_.object = kLocationMax.object;
        if (group->endOfGroup && group->maxCachedObject < kLocationMax.object) {
          end_.object = group->maxCachedObject + 1;
        }
      } else {
        // No group found, so we set it to max for now
        // Track update at callback will signal endOfGroup
        end_.object = kLocationMax.object;
      }
    }
  }
  // Skip any gaps at initial position
  skipGaps();
}

bool MoqxCache::FetchRangeIterator::isValid() const {
  return isValid_;
}

void MoqxCache::FetchRangeIterator::invalidate() {
  current_ = maxLocation;
  isValid_ = false;
}

void MoqxCache::FetchRangeIterator::advanceTo(const AbsoluteLocation& loc) {
  current_ = loc;
  // Check if we've passed the valid range based on iteration direction
  // Note: use strict inequality - the loop condition handles reaching exactly
  // the end
  if (order != GroupOrder::NewestFirst) {
    // Ascending: invalid if current > maxLocation (passed the end)
    if (current_ > maxLocation) {
      isValid_ = false;
      return;
    }
  } else {
    // Descending: invalid if current < minLocation (passed the minimum)
    if (current_ < minLocation) {
      isValid_ = false;
      return;
    }
  }
  // Skip any gaps at new position
  skipGaps();
}

const AbsoluteLocation& MoqxCache::FetchRangeIterator::operator*() const {
  return current_;
}

const AbsoluteLocation* MoqxCache::FetchRangeIterator::operator->() const {
  return &current_;
}

void MoqxCache::FetchRangeIterator::next() {
  if (!isValid_) {
    return;
  }
  advanceOne();
  skipGaps();
}

void MoqxCache::FetchRangeIterator::advanceOne() {
  if (!isValid_) {
    return;
  }
  if (current_ == end_) {
    XLOG(DBG2) << "advanceOne: current_ == end_, staying at end";
    return;
  }

  auto groupEndMaybe = findGroupEndMaybe(current_.group, cachedGroupId_, cachedGroupPtr_);
  XLOG(DBG2) << "advanceOne: current={" << current_.group << "," << current_.object
             << "} groupEndMaybe=" << (groupEndMaybe ? std::to_string(*groupEndMaybe) : "nullopt");
  if (groupEndMaybe && current_.object < groupEndMaybe.value()) {
    // Found group end, we can increment object till that
    current_.object++;
  } else {
    if (order == GroupOrder::NewestFirst) {
      // desc
      if (current_.group == 0) {
        XLOG(DBG2) << "advanceOne: at group 0, invalidating iterator";
        isValid_ = false;
        return;
      }
      current_.group--;
      current_.object = 0;
      if (current_.group == minLocation.group) {
        current_.object = minLocation.object;
      }
    } else {
      // asc
      if (current_.group == maxLocation.group) {
        XLOG(DBG2) << "advanceOne: at maxLocation.group, clamping to end";
        current_ = end_;
        return;
      }
      current_.group++;
      current_.object = 0;
    }
  }
  XLOG(DBG2) << "advanceOne: new current={" << current_.group << "," << current_.object << "}";
}

void MoqxCache::FetchRangeIterator::skipGaps() {
  while (isValid_) {
    auto gap = track->findGap(current_);
    if (!gap) {
      return;
    }
    XLOG(DBG2) << "skipGaps: current={" << current_.group << "," << current_.object
               << "} is in gap";
    auto [gapStart, gapEnd] = *gap;
    XLOG(DBG2) << "skipGaps: gap=[{" << gapStart.group << "," << gapStart.object << "}, {"
               << gapEnd.group << "," << gapEnd.object << "}]";
    std::optional<AbsoluteLocation> afterGap;

    if (order != GroupOrder::NewestFirst) {
      // Ascending: skip to position after gap end
      afterGap = gapEnd.next();
    } else {
      afterGap = computeDescendingAfterGap(current_, gapStart, minLocation);
    }

    if (afterGap) {
      XLOG(DBG2) << "skipGaps: afterGap={" << afterGap->group << "," << afterGap->object << "}";
      // Check bounds and clamp to end if needed
      // For ascending: afterGap must be < end_ (before exclusive end)
      // For descending: afterGap must be >= minLocation (within fetch range)
      bool inRange =
          (order != GroupOrder::NewestFirst) ? (*afterGap < end_) : (*afterGap >= minLocation);
      if (inRange) {
        current_ = *afterGap;
        XLOG(DBG2) << "skipGaps: moved to {" << current_.group << "," << current_.object << "}";
      } else {
        // Gap extends to or past end - clamp to end
        XLOG(DBG2) << "skipGaps: clamping to end {" << end_.group << "," << end_.object << "}";
        current_ = end_;
        return; // No point continuing the loop
      }
    } else {
      // Gap extends to boundary - clamp to end
      XLOG(DBG2) << "skipGaps: no afterGap, clamping to end";
      current_ = end_;
      return;
    }
  }
}

void MoqxCache::FetchRangeIterator::skipUncached() {
  if (!isValid_ || current_ == end_) {
    return;
  }

  // cachedContent can contain a miss above kLocationMax.object, which is 2^62-1
  // now and will go to 2^64-1. Move on from it too.
  if (order != GroupOrder::NewestFirst) {
    // Ascending: find next cached interval after current position
    auto nextInt = track->cachedContent.findNextInterval(current_);
    if (!nextInt || nextInt->first >= end_) {
      current_ = end_;
      return;
    }
    current_ = nextInt->first;
  } else {
    // Descending: groups iterate high-to-low, objects within groups
    // low-to-high. First check if there's more cached content later in
    // the current group, before the end of the fetch.
    auto nextInGroup = track->cachedContent.findNextInterval(current_);
    if (nextInGroup && nextInGroup->first.group == current_.group &&
        nextInGroup->first < maxLocation) {
      current_ = nextInGroup->first;
      return;
    }
    // Otherwise jump to a lower group with cached content.
    std::optional<AbsoluteLocation> target;
    if (current_.group > minLocation.group) {
      target = findPrevGroupCachedPosition();
    }
    if (!target) {
      current_ = {0, 0};
      isValid_ = false;
      return;
    }
    current_ = *target;
  }
}

std::optional<AbsoluteLocation> MoqxCache::FetchRangeIterator::findPrevGroupCachedPosition() const {
  // Query from the end of the previous group. This avoids finding
  // intervals in the current group (already consumed) or cross-group
  // intervals whose end is in the current group.
  auto prevGE = current_.prevGroupEnd();
  if (!prevGE) {
    return std::nullopt;
  }
  auto prev = track->cachedContent.findInterval(*prevGE);
  if (!prev) {
    prev = track->cachedContent.findPrevInterval(*prevGE);
  }
  // prev->second < minLocation rejects the case where the only cached
  // content in minLocation.group sits below minLocation — without this,
  // target gets clamped to minLocation, contains() returns false, and
  // findNextInterval(target) returns nullopt, tripping the XCHECK below.
  if (!prev || prev->second < minLocation) {
    return std::nullopt;
  }
  // prev->second.group can exceed prevGE->group when findInterval returned
  // a cross-group interval (e.g. {2,MAX}-{3,0}). Clamp to the previous
  // group so we don't revisit the current group.
  auto targetGroup = std::min(prev->second.group, prevGE->group);
  AbsoluteLocation target = {targetGroup, 0};
  if (target < minLocation) {
    target = minLocation;
  }
  // Find the first cached object in this group.
  if (!track->cachedContent.contains(target)) {
    auto nextInt = track->cachedContent.findNextInterval(target);
    XCHECK(nextInt && nextInt->first.group == targetGroup);
    target = nextInt->first;
  }
  return target;
}

/*
Semantics of finding group end are tricky becasue they depend of whether we are
asc or desc and also on, if this is some intermediate group, fetchEnd group (for
asc), fetchStart group (for desc), or if EOG is known or not.
For each group being traversed, FetchRangeIterator will iterate to the
value returned by this functon before moving to the next group
*/
std::optional<uint64_t> MoqxCache::FetchRangeIterator::findGroupEndMaybe(
    uint64_t currGroup,
    uint64_t& cachedGroupId,
    std::shared_ptr<CacheGroup>& cachedGroupPtr
) const {
  const bool isFirstGroup = currGroup == minLocation.group;
  const bool isLastGroup = currGroup == maxLocation.group;
  const bool isDescending = order == GroupOrder::NewestFirst;

  // Special case: last group in iteration range
  if (isLastGroup) {
    if (isDescending && !isFirstGroup) {
      return std::make_optional(maxLocation.object - 1);
    }
    return std::make_optional(maxLocation.object);
  }

  // Update cached group pointer if needed
  if (cachedGroupId != currGroup) {
    auto groupIt = track->groups.find(currGroup);
    cachedGroupPtr = (groupIt != track->groups.end()) ? groupIt->second : nullptr;
    cachedGroupId = currGroup;
  }

  if (cachedGroupPtr == nullptr) {
    return std::nullopt;
  }

  // Extract group information
  const auto& group = cachedGroupPtr;
  const bool isEndKnown = group->endOfGroup;
  const uint64_t maxObjectInGroup = group->maxCachedObject;

  // Calculate object boundaries (with overflow protection)
  const uint64_t endIncludingMaxCached =
      (maxObjectInGroup < kLocationMax.object) ? maxObjectInGroup + 1 : maxObjectInGroup;
  const uint64_t firstUncachedObject = (endIncludingMaxCached < kLocationMax.object)
                                           ? endIncludingMaxCached + 1
                                           : endIncludingMaxCached;

  // Handle first group
  if (isFirstGroup) {
    if (isDescending) {
      // Descending: this is where iteration ends
      return isEndKnown ? std::make_optional(endIncludingMaxCached)
                        : std::make_optional(firstUncachedObject);
    } else {
      // Ascending: this is the first group of iteration
      return isEndKnown ? std::make_optional(maxObjectInGroup)
                        : std::make_optional(endIncludingMaxCached);
    }
  }

  // Handle intermediate groups
  return isEndKnown ? std::make_optional(maxObjectInGroup)
                    : std::make_optional(endIncludingMaxCached);
}

AbsoluteLocation MoqxCache::FetchRangeIterator::end() {
  if ((track->endOfTrack && current_ > track->largestGroupAndObject.value()) || !isValid_) {
    end_ = current_;
    return end_;
  }

  // asc
  if (order != GroupOrder::NewestFirst) {
    return end_;
  }

  // desc
  auto endGroupLastObjMaybe = findGroupEndMaybe(end_.group, cachedEndGroupId_, cachedEndGroupPtr_);
  if (endGroupLastObjMaybe) {
    end_.object = endGroupLastObjMaybe.value();
  }
  return end_;
}

// ============================================================================
// Track LRU Management Helpers
// ============================================================================

void MoqxCache::addTrackToLRU(const FullTrackName& ftn, CacheTrack& track) {
  if (track.lruIter_.hasValue()) {
    // Already in LRU
    return;
  }
  trackLRU_.push_front(ftn);
  track.lruIter_ = trackLRU_.begin();
  XLOG(DBG2) << "Added track to LRU: " << ftn;
}

void MoqxCache::removeTrackFromLRU(CacheTrack& track) {
  if (!track.lruIter_.hasValue()) {
    // Not in LRU
    return;
  }
  trackLRU_.erase(*track.lruIter_);
  track.lruIter_.reset();
  XLOG(DBG2) << "Removed track from LRU";
}

void MoqxCache::onTrackBecameEvictable(const FullTrackName& ftn) {
  auto it = cache_.find(ftn);
  if (it == cache_.end()) {
    // Track was already evicted from cache
    return;
  }
  auto& track = *it->second;
  if (track.canEvict()) {
    addTrackToLRU(ftn, track);
  }
}

// ============================================================================
// Group LRU Management Helpers
// ============================================================================

void MoqxCache::addGroupToLRU(
    const FullTrackName& ftn,
    uint64_t groupID,
    CacheGroup& group,
    CacheTrack& track
) {
  if (group.lruIter_.hasValue()) {
    // Already in per-track LRU
    return;
  }
  // A writeback outlives eviction of the group it was writing. An LRU entry for
  // a group the track no longer holds can never be satisfied.
  auto it = track.groups.find(groupID);
  if (track.evicted || it == track.groups.end() || it->second.get() != &group) {
    return;
  }
  track.groupLRU.push_front(groupID);
  group.lruIter_ = track.groupLRU.begin();
  globalGroupLRU_.push_front({ftn, groupID});
  group.globalLruIter_ = globalGroupLRU_.begin();
  XLOG(DBG2) << "Added group " << groupID << " to LRU";
}

void MoqxCache::removeGroupFromLRU(CacheGroup& group, CacheTrack& track) {
  if (!group.lruIter_.hasValue()) {
    // Not in LRU
    return;
  }
  track.groupLRU.erase(*group.lruIter_);
  group.lruIter_.reset();
  if (group.globalLruIter_.hasValue()) {
    globalGroupLRU_.erase(*group.globalLruIter_);
    group.globalLruIter_.reset();
  }
  XLOG(DBG2) << "Removed group from LRU";
}

void MoqxCache::pinGroup(CacheGroup& group, CacheTrack& track) {
  if (group.pinCount_++ == 0) {
    removeGroupFromLRU(group, track);
  }
}

void MoqxCache::unpinGroup(
    const FullTrackName& ftn,
    uint64_t groupID,
    CacheGroup& group,
    CacheTrack& track
) {
  XCHECK_GT(group.pinCount_, 0u);
  if (--group.pinCount_ == 0) {
    addGroupToLRU(ftn, groupID, group, track);
  }
}

// ============================================================================
// Eviction Methods
// ============================================================================

bool MoqxCache::evictOldestTrackIfNeeded() {
  if (maxCachedTracks_ == 0 || cache_.size() < maxCachedTracks_) {
    return true;
  }

  if (trackLRU_.empty()) {
    // All tracks are non-evictable (have active operations)
    XLOG(DBG1) << "Cannot evict any track, all have active operations. "
               << "Cache size: " << cache_.size() << ", limit: " << maxCachedTracks_;
    return false;
  }

  // Take oldest evictable track from back of LRU
  const FullTrackName& oldestTrack = trackLRU_.back();
  XLOG(DBG1) << "Evicting oldest track: " << oldestTrack << " (cache size: " << cache_.size()
             << ")";
  evictTrack(oldestTrack);
  return true;
}

size_t MoqxCache::evictTrack(const FullTrackName& ftn) {
  auto it = cache_.find(ftn);
  if (it == cache_.end()) {
    return 0;
  }

  XLOG(DBG1) << "Evicting track: " << ftn;
  auto& track = *it->second;
  // Stamp evicted before erasing so any in-flight SubscribeWriteback/
  // FetchReadback objects discover the flag and stop caching.
  track.evicted = true;
  // Remove from LRU if present. A track held by an in-flight fetch outlives
  // this erase, so its iterator must not be left dangling.
  if (track.lruIter_.hasValue()) {
    trackLRU_.erase(*track.lruIter_);
    track.lruIter_.reset();
  }

  // Evict each group to clean up per-track and global LRUs and byte accounting.
  // evictGroup() erases from track.groups, so re-read begin() each iteration.
  while (!track.groups.empty()) {
    evictGroup(track, track.groups.begin()->first);
  }

  // Remove from cache
  cache_.erase(it);
  return 1;
}

size_t MoqxCache::purge(const TrackNamespace& ns) {
  // Snapshot to avoid iterator invalidation when evictTrack() modifies cache_.
  std::vector<FullTrackName> matching;
  for (auto& [ftn, _] : cache_) {
    if (ftn.trackNamespace == ns) {
      matching.push_back(ftn);
    }
  }
  size_t count = 0;
  for (auto& trackName : matching) {
    count += evictTrack(trackName);
  }
  return count;
}

size_t MoqxCache::purge() {
  // Snapshot keys to avoid iterator invalidation during eviction.
  std::vector<FullTrackName> all;
  all.reserve(cache_.size());
  for (auto& [ftn, _] : cache_) {
    all.push_back(ftn);
  }
  for (auto& trackName : all) {
    evictTrack(trackName);
  }
  return all.size();
}

void MoqxCache::evictOldestGroupsIfNeeded(CacheTrack& track, size_t incoming) {
  if (maxCachedGroupsPerTrack_ == 0) {
    return; // Unlimited groups
  }

  auto overLimit = [&] { return track.groups.size() + incoming > maxCachedGroupsPerTrack_; };
  while (overLimit() && !track.groupLRU.empty()) {
    uint64_t oldestGroupID = track.groupLRU.back();
    if (!track.groups.contains(oldestGroupID)) {
      XLOG(DFATAL) << "groupLRU has stale entry for evicted group: " << oldestGroupID;
      track.groupLRU.pop_back();
      continue;
    }
    XLOG(DBG1) << "Evicting oldest group: " << oldestGroupID << " (track has "
               << track.groups.size() << " groups)";
    evictGroup(track, oldestGroupID);
  }

  if (overLimit()) {
    XLOG(DBG1) << "Cannot evict groups, all have active fetches. "
               << "Track has " << track.groups.size()
               << " groups, limit: " << maxCachedGroupsPerTrack_;
  }
}

void MoqxCache::evictGroup(CacheTrack& track, uint64_t groupID) {
  auto it = track.groups.find(groupID);
  if (it == track.groups.end()) {
    return;
  }

  auto& group = *it->second;
  // Remove from per-track and global LRUs if present. A pinned group outlives
  // this erase, so its iterators must not be left dangling.
  if (group.lruIter_.hasValue()) {
    track.groupLRU.erase(*group.lruIter_);
    group.lruIter_.reset();
  }
  if (group.globalLruIter_.hasValue()) {
    globalGroupLRU_.erase(*group.globalLruIter_);
    group.globalLruIter_.reset();
  }

  track.forgetRange({groupID, 0}, {groupID, kLocationMax.object});
  // Groups that the Prior Group ID Gap marks absent do not have a CacheGroup.
  if (group.seenPriorGroupIdGap.value_or(0) > 0) {
    track.forgetRange(
        {groupID - *group.seenPriorGroupIdGap, 0},
        {groupID - 1, kLocationMax.object}
    );
  }

  // Subtract group's bytes from the track and cache totals
  XCHECK_GE(track.totalBytes, group.totalBytes);
  XCHECK_GE(totalCachedBytes_, group.totalBytes);
  track.totalBytes -= group.totalBytes;
  totalCachedBytes_ -= group.totalBytes;

  group.notifyArrival();
  // Remove from groups map
  track.groups.erase(it);
  XLOG(DBG1) << "Evicted group: " << groupID;
}

bool MoqxCache::evictForByteLimitIfNeeded() {
  if (maxCachedBytes_ == 0 || totalCachedBytes_ <= maxCachedBytes_) {
    return true;
  }
  // Evict down to the low watermark to avoid thrashing
  size_t targetBytes =
      minEvictionBytes_ < maxCachedBytes_ ? maxCachedBytes_ - minEvictionBytes_ : 0;

  // Evict oldest evictable groups globally (covers both live and non-live
  // tracks), skipping each live track's join point. After evicting the last
  // group of a non-live track, also evict the empty track shell. One pass:
  // every step erases the entry or moves past it, so the loop cannot spin.
  auto it = globalGroupLRU_.end();
  while (totalCachedBytes_ > targetBytes && it != globalGroupLRU_.begin()) {
    --it;
    auto trackIt = cache_.find(it->first);
    if (trackIt == cache_.end()) {
      // Stale entry — should not happen since evictTrack now calls evictGroup
      // for every group, but guard defensively against future code paths.
      XLOG(DFATAL) << "globalGroupLRU_ has stale entry for evicted track: " << it->first;
      it = globalGroupLRU_.erase(it);
      continue;
    }
    auto& track = *trackIt->second;
    uint64_t groupID = it->second;
    if (!track.groups.contains(groupID)) {
      XLOG(DFATAL) << "globalGroupLRU_ has stale entry for evicted group " << groupID
                   << " in track " << trackIt->first;
      it = globalGroupLRU_.erase(it);
      continue;
    }
    if (track.isJoinPoint(groupID)) {
      continue;
    }
    XLOG(DBG1) << "Evicting group " << groupID << " from track " << trackIt->first
               << " for byte limit (bytes: " << totalCachedBytes_ << " > limit: " << maxCachedBytes_
               << ")";
    // evictGroup() erases this node; step off it first.
    ++it;
    evictGroup(track, groupID);
    if (track.groups.empty() && track.canEvict()) {
      evictTrack(trackIt->first);
    }
  }

  if (totalCachedBytes_ > maxCachedBytes_) {
    XLOG(DBG1) << "Cannot reduce cache below byte limit: every remaining group is "
                  "being written or is a live track's join point. Bytes: "
               << totalCachedBytes_ << ", limit: " << maxCachedBytes_;
    return false;
  }
  return true;
}

folly::Expected<folly::Unit, MoQPublishError> MoqxCache::cacheObjectAndUpdateBytes(
    CacheGroup& group,
    CacheTrack& track,
    uint64_t groupID,
    uint64_t subgroup,
    uint64_t objectID,
    ObjectStatus status,
    const Extensions& extensions,
    Payload payload,
    bool complete,
    bool forwardingPreferenceIsDatagram,
    std::optional<uint8_t> priority,
    TimePoint now,
    std::optional<uint64_t> continueAt
) {
  size_t oldGroupBytes = group.totalBytes;
  auto res = group.cacheObject(
      track,
      groupID,
      subgroup,
      objectID,
      status,
      extensions,
      std::move(payload),
      complete,
      forwardingPreferenceIsDatagram,
      priority,
      now,
      continueAt
  );
  if (res.hasValue()) {
    if (group.totalBytes >= oldGroupBytes) {
      const size_t added = group.totalBytes - oldGroupBytes;
      track.totalBytes += added;
      totalCachedBytes_ += added;
    } else {
      const size_t removed = oldGroupBytes - group.totalBytes;
      XCHECK_GE(track.totalBytes, removed);
      XCHECK_GE(totalCachedBytes_, removed);
      track.totalBytes -= removed;
      totalCachedBytes_ -= removed;
    }
    track.lastWrite = now;
    evictForByteLimitIfNeeded();
  }
  return res;
}

size_t MoqxCache::cachedBytes(const moxygen::FullTrackName& ftn) const {
  auto it = cache_.find(ftn);
  return it == cache_.end() ? 0 : it->second->totalBytes;
}

void MoqxCache::forEachTrackStats(folly::FunctionRef<bool(const TrackStatsView&)> fn) const {
  std::vector<GroupStats> groups; // reused across tracks; reserve only grows
  for (const auto& [ftn, track] : cache_) {
    groups.clear();
    groups.reserve(track->groups.size());
    for (const auto& [groupId, group] : track->groups) {
      groups.push_back({groupId, group->objects.size()});
    }
    std::sort(groups.begin(), groups.end(), [](const GroupStats& a, const GroupStats& b) {
      return a.groupId < b.groupId;
    });
    if (!fn(TrackStatsView{ftn, track->endOfTrack, track->lastWrite, groups})) {
      return;
    }
  }
}

std::vector<MoqxCache::TrackStats> MoqxCache::getTrackStats() const {
  std::vector<TrackStats> result;
  result.reserve(cache_.size());
  forEachTrackStats([&](const TrackStatsView& t) {
    result.push_back({t.name, t.endOfTrack, t.lastWrite, t.groups});
    return true;
  });
  return result;
}

} // namespace openmoq::moqx
