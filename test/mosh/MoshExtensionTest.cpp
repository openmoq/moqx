/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/MoshExtension.h"

#include <folly/portability/GTest.h>
#include <moxygen/MoQVersions.h>

using namespace openmoq::moqx::mosh;
using namespace moxygen;

namespace {

SetupParameters setupWith(std::vector<SetupParameter> options) {
  SetupParameters params(FrameType::CLIENT_SETUP);
  for (auto& option : options) {
    EXPECT_TRUE(params.insertParam(std::move(option)).hasValue());
  }
  return params;
}

SetupParameter nodeId(uint64_t node, uint64_t boot = 7, uint64_t cost = 1) {
  return SetupParameter(kNodeIdOption, encodeNodeIdOption({node, boot, cost}));
}

} // namespace

TEST(MoshExtensionTest, OffersNodeIdOnDraft22Only) {
  MoshExtension mosh({1, 7, 3});
  auto options = mosh.getSetupOptions(kVersionDraft22);
  ASSERT_EQ(options.size(), 1u);
  EXPECT_EQ(options[0].key, kNodeIdOption);
  EXPECT_EQ(decodeNodeIdOption(options[0].asString), (NodeIdOption{1, 7, 3}));
  EXPECT_TRUE(mosh.getSetupOptions(kVersionDraft18).empty());
}

TEST(MoshExtensionTest, BothNodeIdsAllowMoshSource) {
  MoshExtension mosh({1, 7, 1});
  auto rules = mosh.negotiate(kVersionDraft22, setupWith({nodeId(1)}), setupWith({nodeId(2)}));
  ASSERT_TRUE(rules.hasValue());
  ASSERT_TRUE(rules->contains(kSourceParam));
  const auto& rule = rules->at(kSourceParam);
  EXPECT_EQ(
      rule.allowedFrames,
      (std::vector<FrameType>{FrameType::SUBSCRIBE, FrameType::FETCH, FrameType::TRACK_STATUS})
  );
}

TEST(MoshExtensionTest, OneSidedNodeIdLeavesMoshOff) {
  MoshExtension mosh({1, 7, 1});
  EXPECT_TRUE(mosh.negotiate(kVersionDraft22, setupWith({nodeId(1)}), setupWith({}))->empty());
  EXPECT_TRUE(mosh.negotiate(kVersionDraft22, setupWith({}), setupWith({nodeId(2)}))->empty());
  EXPECT_TRUE(
      mosh.negotiate(kVersionDraft18, setupWith({nodeId(1)}), setupWith({nodeId(2)}))->empty()
  );
}

TEST(MoshExtensionTest, ABadPeerNodeIdClosesTheSession) {
  MoshExtension mosh({1, 7, 1});
  auto local = setupWith({nodeId(1)});
  EXPECT_TRUE(mosh.negotiate(kVersionDraft22, local, setupWith({nodeId(1, 9)})).hasError())
      << "the peer claims this node's Node ID";
  EXPECT_TRUE(mosh.negotiate(kVersionDraft22, local, setupWith({nodeId(2, 7, 0)})).hasError())
      << "a Link Cost of 0";
  EXPECT_TRUE(mosh.negotiate(kVersionDraft22, local, setupWith({nodeId(2), nodeId(3)})).hasError())
      << "two NODE_ID options";
}
