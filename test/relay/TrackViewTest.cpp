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
  EXPECT_EQ(viewKey(kTrack, 0), kTrack);
  EXPECT_FALSE(isViewNamespace(kTrack.trackNamespace));
  EXPECT_EQ(splitViewNamespace(kTrack.trackNamespace).second, 0u);
  EXPECT_EQ(wireName(kTrack), kTrack);
}

TEST(TrackViewTest, ViewKeySplitsBackToTheTrackAndView) {
  auto key = viewKey(kTrack, 1234567);
  EXPECT_NE(key, kTrack);
  EXPECT_TRUE(isViewNamespace(key.trackNamespace));
  auto [ns, view] = splitViewNamespace(key.trackNamespace);
  EXPECT_EQ(ns, kTrack.trackNamespace);
  EXPECT_EQ(view, 1234567u);
  EXPECT_EQ(wireName(key), kTrack);
}

TEST(TrackViewTest, ViewKeysOfOneTrackDiffer) {
  EXPECT_NE(viewKey(kTrack, 1), viewKey(kTrack, 2));
  // A view row's namespace does not fall under the track's own namespace.
  EXPECT_FALSE(viewKey(kTrack, 1).trackNamespace.startsWith(kTrack.trackNamespace));
}

} // namespace
