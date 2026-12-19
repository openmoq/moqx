/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/SourcePlan.h"

#include <folly/portability/GTest.h>

using namespace openmoq::moqx::mosh;
using namespace std::chrono_literals;

namespace {

constexpr auto kHold = 800ms;
const auto kNow = std::chrono::steady_clock::time_point{} + 1h;

TEST(SourcePlan, FollowsANewlyReachableNode) {
  auto plan = planSources({{1, 5}}, {}, kNow, kHold);
  EXPECT_EQ(plan.follow, std::vector<NodeRef>({{1, 5}}));
  EXPECT_TRUE(plan.drop.empty());
  EXPECT_FALSE(plan.holding);
}

TEST(SourcePlan, ARestartedNodeIsFollowedUnderItsNewBootId) {
  auto plan = planSources({{1, 6}}, {{{1, 5}, std::nullopt}}, kNow, kHold);
  EXPECT_EQ(plan.drop, std::vector<uint64_t>({1}));
  EXPECT_EQ(plan.follow, std::vector<NodeRef>({{1, 6}}));
}

TEST(SourcePlan, AnUnreachableNodeIsHeldUntilTheHoldEnds) {
  auto lost = planSources({}, {{{1, 5}, std::nullopt}}, kNow, kHold);
  EXPECT_EQ(lost.lost, std::vector<uint64_t>({1}));
  EXPECT_TRUE(lost.drop.empty());
  EXPECT_TRUE(lost.holding);

  auto during = planSources({}, {{{1, 5}, kNow}}, kNow + 500ms, kHold);
  EXPECT_TRUE(during.lost.empty());
  EXPECT_TRUE(during.drop.empty());
  EXPECT_TRUE(during.holding);

  auto after = planSources({}, {{{1, 5}, kNow}}, kNow + kHold, kHold);
  EXPECT_EQ(after.drop, std::vector<uint64_t>({1}));
  EXPECT_FALSE(after.holding);
}

TEST(SourcePlan, ANodeThatReturnsWithinTheHoldIsKept) {
  auto plan = planSources({{1, 5}}, {{{1, 5}, kNow}}, kNow + 100ms, kHold);
  EXPECT_EQ(plan.recovered, std::vector<uint64_t>({1}));
  EXPECT_TRUE(plan.drop.empty());
  EXPECT_TRUE(plan.follow.empty());
}

} // namespace
