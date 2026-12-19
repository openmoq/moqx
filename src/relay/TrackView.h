/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <moxygen/MoQFramer.h>

#include <folly/Conv.h>
#include <folly/String.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace openmoq::moqx {

// Which copy of a track a relay row holds: a sorted set of source IDs that a peering backend
// assigns. The empty set merges every source. A participant is tagged with the sources that its
// routes reach (ParticipantRouting::views).
//
// A view row is keyed by the track's name under a reserved leading element, so the relay's maps
// and per-thread forwarders find it like any track. The key leaves the relay only toward a
// participant that reads it (ParticipantRouting::readsViewKeys).
using TrackView = std::vector<uint64_t>;

inline constexpr std::string_view kViewElement{"\0view", 5};

inline moxygen::TrackNamespace
viewNamespace(const moxygen::TrackNamespace& ns, const TrackView& view) {
  if (view.empty()) {
    return ns;
  }
  std::vector<std::string> fields{std::string(kViewElement), folly::join(',', view)};
  fields.insert(fields.end(), ns.trackNamespace.begin(), ns.trackNamespace.end());
  return moxygen::TrackNamespace(std::move(fields));
}

inline moxygen::FullTrackName viewKey(const moxygen::FullTrackName& ftn, const TrackView& view) {
  return {viewNamespace(ftn.trackNamespace, view), ftn.trackName};
}

inline bool isViewNamespace(const moxygen::TrackNamespace& ns) {
  return ns.size() >= 2 && ns[0] == kViewElement;
}

// The namespace a view row routes by, and its view; the empty view for any other namespace.
inline std::pair<moxygen::TrackNamespace, TrackView>
splitViewNamespace(const moxygen::TrackNamespace& ns) {
  if (!isViewNamespace(ns)) {
    return {ns, {}};
  }
  std::vector<folly::StringPiece> parts;
  folly::split(',', ns[1], parts);
  TrackView view;
  for (auto part : parts) {
    view.push_back(folly::to<uint64_t>(part));
  }
  return {
      moxygen::TrackNamespace(
          std::vector<std::string>(ns.trackNamespace.begin() + 2, ns.trackNamespace.end())
      ),
      std::move(view)
  };
}

// The name that a view row's upstream requests carry.
inline moxygen::FullTrackName wireName(const moxygen::FullTrackName& key) {
  return {splitViewNamespace(key.trackNamespace).first, key.trackName};
}

inline TrackView intersect(const TrackView& a, const TrackView& b) {
  TrackView out;
  std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
  return out;
}

} // namespace openmoq::moqx
