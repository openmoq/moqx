/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <moxygen/MoQFramer.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace openmoq::moqx {

// Which copy of a track a relay row holds. View 0 merges every source. A peering backend that
// keeps sources apart names the rest, and tags each participant with the view that it feeds
// (ParticipantRouting::view).
//
// A view row is keyed by the track's name under a reserved leading element, so the relay's maps
// and per-thread forwarders find it like any track. The key does not leave the relay.
inline constexpr std::string_view kViewElement{"\0view", 5};

inline moxygen::TrackNamespace viewNamespace(const moxygen::TrackNamespace& ns, uint64_t view) {
  if (view == 0) {
    return ns;
  }
  std::vector<std::string> fields{std::string(kViewElement), std::to_string(view)};
  fields.insert(fields.end(), ns.trackNamespace.begin(), ns.trackNamespace.end());
  return moxygen::TrackNamespace(std::move(fields));
}

inline moxygen::FullTrackName viewKey(const moxygen::FullTrackName& ftn, uint64_t view) {
  return {viewNamespace(ftn.trackNamespace, view), ftn.trackName};
}

inline bool isViewNamespace(const moxygen::TrackNamespace& ns) {
  return ns.size() >= 2 && ns[0] == kViewElement;
}

// The namespace a view row routes by, and its view; view 0 for any other namespace.
inline std::pair<moxygen::TrackNamespace, uint64_t>
splitViewNamespace(const moxygen::TrackNamespace& ns) {
  if (!isViewNamespace(ns)) {
    return {ns, 0};
  }
  uint64_t view = 0;
  for (char c : ns[1]) {
    view = view * 10 + static_cast<uint64_t>(c - '0');
  }
  return {
      moxygen::TrackNamespace(
          std::vector<std::string>(ns.trackNamespace.begin() + 2, ns.trackNamespace.end())
      ),
      view
  };
}

// The name that a view row's upstream requests carry.
inline moxygen::FullTrackName wireName(const moxygen::FullTrackName& key) {
  return {splitViewNamespace(key.trackNamespace).first, key.trackName};
}

} // namespace openmoq::moqx
