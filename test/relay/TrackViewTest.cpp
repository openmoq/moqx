/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/TrackView.h"

#include <gtest/gtest.h>

using namespace moxygen;
using namespace openmoq::moqx;

namespace {

const FullTrackName kTrack{TrackNamespace({"live", "cam"}), "video"};

TEST(TrackViewTest, MergedViewIsTheTrackItself) {
  EXPECT_EQ(viewKey(kTrack, {}), kTrack);
  EXPECT_FALSE(isViewNamespace(kTrack.trackNamespace));
  EXPECT_TRUE(splitViewNamespace(kTrack.trackNamespace).second.empty());
  EXPECT_EQ(wireName(kTrack), kTrack);
}

TEST(TrackViewTest, ViewKeySplitsBackToTheTrackAndView) {
  const TrackView view{3, 1234567};
  auto key = viewKey(kTrack, view);
  EXPECT_NE(key, kTrack);
  EXPECT_TRUE(isViewNamespace(key.trackNamespace));
  auto [ns, split] = splitViewNamespace(key.trackNamespace);
  EXPECT_EQ(ns, kTrack.trackNamespace);
  EXPECT_EQ(split, view);
  EXPECT_EQ(wireName(key), kTrack);
}

TEST(TrackViewTest, ViewKeysOfOneTrackDiffer) {
  EXPECT_NE(viewKey(kTrack, {1}), viewKey(kTrack, {2}));
  EXPECT_NE(viewKey(kTrack, {1}), viewKey(kTrack, {1, 2}));
  // A view row's namespace does not fall under the track's own namespace.
  EXPECT_FALSE(viewKey(kTrack, {1}).trackNamespace.startsWith(kTrack.trackNamespace));
}

TEST(TrackViewTest, IntersectKeepsTheCommonSources) {
  EXPECT_EQ(intersect({1, 3, 5}, {3, 4, 5}), (TrackView{3, 5}));
  EXPECT_TRUE(intersect({1}, {2}).empty());
}

} // namespace
