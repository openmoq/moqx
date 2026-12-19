/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/TrackWriter.h"

#include "mosh/TrackReader.h"
#include "relay/Participant.h"

#include <folly/executors/InlineExecutor.h>
#include <folly/portability/GTest.h>

using namespace moxygen;
using namespace openmoq::moqx;
using namespace openmoq::moqx::mosh;
using Kind = ReceivedObject::Kind;

namespace {

struct Seen {
  Kind kind;
  uint64_t group;
  uint64_t subgroup;
  uint64_t object;
  bool operator==(const Seen&) const = default;
};

// A TrackReader subscribes to the writer, so each test checks what a subscriber receives.
class TrackWriterTest : public ::testing::Test {
protected:
  std::shared_ptr<MoQForwarder::Subscriber> subscribe(TrackWriter& to) {
    auto reader = makeTrackReader(
        &folly::InlineExecutor::instance(),
        [this](ReceivedObject object) {
          seen.push_back({object.kind, object.group, object.subgroup, object.object});
        },
        [this] { ++ended; }
    );
    auto sub = SubscribeRequest::make(
        routesTrack(),
        kMoshPriority,
        std::nullopt,
        true,
        LocationFilter::none()
    );
    return to.addSubscriber(makeSessionId(), sub, std::move(reader));
  }

  void write(uint64_t group, uint64_t subgroup, uint64_t object, bool snapshot) {
    writer.write(group, subgroup, object, snapshot, folly::IOBuf::copyBuffer("x"));
  }

  // A fill of the whole group, read by a TrackReader that awaits it.
  Publisher::FetchResult fill(TrackWriter& from, uint64_t group) {
    auto reader = makeTrackReader(
        &folly::InlineExecutor::instance(),
        [this](ReceivedObject object) {
          seen.push_back({object.kind, object.group, object.subgroup, object.object});
        },
        [] {},
        /*awaitFill=*/true
    );
    Fetch fetch(RequestID(1), routesTrack(), {group, 0}, {group, 0});
    return from.fetch(
        std::move(fetch),
        reader->beginFill(RequestID(1)).value(),
        &folly::InlineExecutor::instance()
    );
  }

  std::vector<Seen> seen;
  int ended{0};
  TrackWriter writer{routesTrack(), TrackWriter::History::CurrentGroup, [] {}};
};

TEST_F(TrackWriterTest, AFetchReadsTheCurrentGroup) {
  write(0, 0, 0, true);
  write(1, 1, 0, true);
  write(1, 2, 1, true);
  write(1, 1, 2, false);
  ASSERT_TRUE(fill(writer, 1).hasValue());
  EXPECT_EQ(
      seen,
      std::vector<Seen>({
          {Kind::Snapshot, 1, 1, 0},
          {Kind::Snapshot, 1, 2, 1},
          {Kind::Change, 1, 1, 2},
      })
  );
}

TEST_F(TrackWriterTest, AFetchOfAnEarlierGroupIsRefused) {
  write(0, 0, 0, true);
  write(1, 0, 0, true);
  auto result = fill(writer, 0);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().errorCode, FetchErrorCode::INVALID_RANGE);
}

// The writer gets a clone of the payload, so the payload is shared only while the writer keeps that
// clone.
TEST_F(TrackWriterTest, AWriterWithoutHistoryDoesNotKeepPayloadsOrAnswerAFetch) {
  TrackWriter track(routesTrack(), TrackWriter::History::None, [] {});
  subscribe(track);
  auto payload = folly::IOBuf::copyBuffer("x");
  track.write(0, 0, 0, true, payload->clone());
  EXPECT_FALSE(payload->isShared());
  auto result = fill(track, 0);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().errorCode, FetchErrorCode::NOT_SUPPORTED);
}

TEST_F(TrackWriterTest, AWriterWithHistoryKeepsPayloadsUntilTheNextGroup) {
  subscribe(writer);
  auto payload = folly::IOBuf::copyBuffer("x");
  writer.write(0, 0, 0, true, payload->clone());
  EXPECT_TRUE(payload->isShared());
  writer.write(1, 0, 0, true, folly::IOBuf::copyBuffer("y"));
  EXPECT_FALSE(payload->isShared());
}

// The relay subscribes to a node's own track after the node has written to it.
TEST_F(TrackWriterTest, ALaterSubscriberGetsTheRestOfAnOpenSubgroup) {
  write(0, 1, 0, true);
  write(0, 1, 1, false);
  EXPECT_EQ(writer.forwarder()->largest(), (AbsoluteLocation{0, 1}));
  subscribe(writer);
  write(0, 1, 2, false);
  EXPECT_EQ(seen, std::vector<Seen>({{Kind::Change, 0, 1, 2}}));
}

TEST_F(TrackWriterTest, ASubscriberAfterTheLastOneLeftGetsTheOpenSubgroup) {
  auto first = subscribe(writer);
  write(0, 1, 0, true);
  first->unsubscribe();
  write(0, 1, 1, false);
  seen.clear();
  subscribe(writer);
  write(0, 1, 2, false);
  EXPECT_EQ(seen, std::vector<Seen>({{Kind::Change, 0, 1, 2}}));
}

TEST_F(TrackWriterTest, EachSubgroupOpensWithItsSnapshot) {
  subscribe(writer);
  write(0, 1, 0, true);
  write(0, 2, 1, true);
  write(0, 1, 2, false);
  EXPECT_EQ(
      seen,
      std::vector<Seen>({
          {Kind::Snapshot, 0, 1, 0},
          {Kind::Snapshot, 0, 2, 1},
          {Kind::Change, 0, 1, 2},
      })
  );
}

TEST_F(TrackWriterTest, ANewGroupOpensNewSubgroups) {
  subscribe(writer);
  write(0, 0, 0, true);
  write(0, 0, 1, false);
  write(1, 0, 0, true);
  write(1, 0, 1, false);
  EXPECT_EQ(writer.group(), 1u);
  EXPECT_EQ(
      seen,
      std::vector<Seen>({
          {Kind::Snapshot, 0, 0, 0},
          {Kind::Change, 0, 0, 1},
          {Kind::Snapshot, 1, 0, 0},
          {Kind::Change, 1, 0, 1},
      })
  );
}

TEST_F(TrackWriterTest, EndEndsTheSubscription) {
  subscribe(writer);
  write(0, 0, 0, true);
  writer.end("done");
  EXPECT_EQ(ended, 1);
}

TEST_F(TrackWriterTest, TheLastSubscriberLeavingRunsOnEmpty) {
  int empty = 0;
  TrackWriter track(routesTrack(), TrackWriter::History::None, [] {}, [&] { ++empty; });
  auto first = subscribe(track);
  auto second = subscribe(track);
  first->unsubscribe();
  EXPECT_EQ(empty, 0);
  second->unsubscribe();
  EXPECT_EQ(empty, 1);
}

} // namespace
