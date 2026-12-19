/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/MoshWire.h"

#include <folly/io/IOBufQueue.h>
#include <folly/portability/GTest.h>
#include <moxygen/MoQVarint.h>

using namespace openmoq::moqx::mosh;
using moxygen::FullTrackName;
using moxygen::TrackNamespace;

namespace {

std::unique_ptr<folly::IOBuf> raw(std::vector<uint64_t> varints, std::string tail = "") {
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  folly::io::QueueAppender appender(&queue, 16);
  for (auto v : varints) {
    (void)moxygen::encodeMoQVarint(v, appender);
  }
  appender.push(reinterpret_cast<const uint8_t*>(tail.data()), tail.size());
  return queue.move();
}

AnnouncementKey trackKey() {
  return {AnnounceKind::Track, TrackNamespace({"live", "room1"}), "video"};
}

} // namespace

TEST(MoshWireTest, AnObjectHoldsMessagesBackToBack) {
  const std::vector<Message> messages{
      Route{{{10, 1000, 0}, {20, 2000, 3}, {30, 3000, 300}}, 12345, true},
      RouteDone{42},
      TopologyChange{{
          {TopologyEntry::Status::LinkDown, 20, 2000, 7},
          {TopologyEntry::Status::Draining, 30, 3000, 0},
      }},
      Announce{trackKey(), 5},
      Announce{{AnnounceKind::Namespace, TrackNamespace({"a"}), ""}, 0},
      AnnounceDone{trackKey()},
  };
  auto encoded = encodeObject(messages);
  auto decoded = decodeObject(encoded.get());
  ASSERT_TRUE(decoded.hasValue()) << decoded.error();
  EXPECT_EQ(decoded.value(), messages);

  for (const auto& message : messages) {
    auto one = encodeObject({message});
    auto back = decodeObject(one.get());
    ASSERT_TRUE(back.hasValue()) << back.error();
    EXPECT_EQ(back.value(), std::vector<Message>{message});
  }
}

TEST(MoshWireTest, AnEmptyObjectHasNoMessages) {
  EXPECT_EQ(encodeObject({}), nullptr);
  auto decoded = decodeObject(nullptr);
  ASSERT_TRUE(decoded.hasValue());
  EXPECT_TRUE(decoded->empty());
}

TEST(MoshWireTest, RejectsMalformedObjects) {
  EXPECT_TRUE(decodeObject(raw({0x7f}).get()).hasError());
  // ROUTE_DONE without its Node ID.
  EXPECT_TRUE(decodeObject(raw({0x2}).get()).hasError());
  // A valid ROUTE_DONE followed by a truncated one.
  EXPECT_TRUE(decodeObject(raw({0x2, 5, 0x2}).get()).hasError());
  // ROUTE without Hops, and with 33.
  EXPECT_TRUE(decodeObject(raw({0x1, 0, 0}, std::string(1, '\0')).get()).hasError());
  EXPECT_TRUE(decodeObject(raw({0x1, 33}).get()).hasError());
  // ROUTE with an unknown flag.
  EXPECT_TRUE(decodeObject(raw({0x1, 1, 1, 1, 0, 0}, std::string(1, '\x02')).get()).hasError());
  // ANNOUNCE with an empty namespace field.
  EXPECT_TRUE(decodeObject(raw({0x10}, std::string("\x00\x01\x00\x00", 4)).get()).hasError());
  // A Kind past Track.
  EXPECT_TRUE(decodeObject(raw({0x11}, std::string("\x02\x00", 2)).get()).hasError());
}

TEST(MoshWireTest, NodeIdOption) {
  NodeIdOption option{0x1234567890, 1700000000000, 10};
  EXPECT_EQ(decodeNodeIdOption(encodeNodeIdOption(option)), option);
  EXPECT_FALSE(decodeNodeIdOption(encodeNodeIdOption({0, 1, 1})));
  EXPECT_FALSE(decodeNodeIdOption(encodeNodeIdOption({1, 1, 0})));
  EXPECT_FALSE(decodeNodeIdOption(encodeNodeIdOption(option) + "x"));
  EXPECT_FALSE(decodeNodeIdOption(""));
}

TEST(MoshWireTest, SourceParameterNamesTheNodeAndTheScope) {
  SourceParam source{{99, 123}, 7};
  EXPECT_EQ(decodeSourceParam(encodeSourceParam(source)), source);
  EXPECT_FALSE(decodeSourceParam(encodeSourceParam({{0, 1}, 7})));
  EXPECT_FALSE(decodeSourceParam(encodeSourceParam(source) + "x"));
}

TEST(MoshWireTest, Names) {
  EXPECT_EQ(routesTrack(), (FullTrackName{TrackNamespace({".session", "mosh"}), "routes"}));

  auto announcements = announcementsTrack({15, 1700});
  EXPECT_EQ(
      announcements,
      (FullTrackName{
          TrackNamespace(
              {".mosh", std::string("\0\0\0\0\0\0\0\x0f", 8), std::string("\0\0\0\0\0\0\x06\xa4", 8)
              }
          ),
          "announcements"
      })
  );
  EXPECT_TRUE(isMoshNamespace(announcements.trackNamespace));
  EXPECT_EQ(parseAnnouncementsNamespace(announcements.trackNamespace), (NodeRef{15, 1700}));
  EXPECT_FALSE(parseAnnouncementsNamespace(TrackNamespace({".mosh", idField(15)})));
  EXPECT_FALSE(parseAnnouncementsNamespace(TrackNamespace({".mosh", idField(0), idField(1)})));
  EXPECT_FALSE(parseAnnouncementsNamespace(TrackNamespace({".mosh", "15", idField(1)})));
}

TEST(MoshWireTest, SourceTrackNamesTheSourceAndKeepsTheTrack) {
  const SourceParam source{.node = {15, 1700}, .scopeId = 3};
  const FullTrackName ftn{TrackNamespace({"live", "cam"}), "video"};
  auto named = sourceTrack(source, ftn);
  EXPECT_TRUE(named.trackNamespace.startsWith(sourceNamespace(source.node)));
  EXPECT_TRUE(isMoshNamespace(named.trackNamespace));
  // An Announcements route of the same node does not cover it.
  EXPECT_FALSE(named.trackNamespace.startsWith(announcementsTrack(source.node).trackNamespace));
  auto parsed = parseSourceTrack(named);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->source, source);
  EXPECT_EQ(parsed->ftn, ftn);

  EXPECT_FALSE(parseSourceTrack(ftn));
  EXPECT_FALSE(parseSourceTrack(announcementsTrack(source.node)));
  EXPECT_FALSE(parseSourceTrack(sourceTrack({.node = {0, 1}, .scopeId = 3}, ftn)));
}

TEST(MoshWireTest, IdFields) {
  EXPECT_EQ(idField(0x0102030405060708), "\x01\x02\x03\x04\x05\x06\x07\x08");
  EXPECT_EQ(parseIdField(idField(UINT64_MAX)), UINT64_MAX);
  EXPECT_EQ(parseIdField(idField(0)), 0u);
  EXPECT_FALSE(parseIdField(""));
  EXPECT_FALSE(parseIdField(std::string(7, '\0')));
  EXPECT_FALSE(parseIdField(std::string(9, '\0')));
}
