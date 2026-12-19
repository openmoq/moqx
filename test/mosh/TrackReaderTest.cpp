/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/TrackReader.h"

#include <folly/executors/InlineExecutor.h>
#include <folly/portability/GTest.h>

using namespace moxygen;
using namespace openmoq::moqx::mosh;
using Kind = ReceivedObject::Kind;

namespace {

std::shared_ptr<SubgroupConsumer>
open(TrackConsumer& reader, uint64_t group, bool fromFirstObject) {
  BeginSubgroupOptions options;
  options.beginsWithFirstObject = fromFirstObject;
  return reader.beginSubgroup(group, 0, 0, options).value();
}

void send(SubgroupConsumer& subgroup, uint64_t object) {
  ASSERT_TRUE(subgroup.object(object, folly::IOBuf::copyBuffer("x")).hasValue());
}

class TrackReaderTest : public ::testing::Test {
protected:
  std::vector<Kind> kinds;
  int ended{0};
  std::shared_ptr<TrackReader> reader = makeReader(false);

  std::shared_ptr<TrackReader> makeReader(bool awaitFill) {
    return makeTrackReader(
        &folly::InlineExecutor::instance(),
        [this](ReceivedObject object) { kinds.push_back(object.kind); },
        [this] { ++ended; },
        awaitFill
    );
  }
};

// The fill reads the current group from its start, while live Objects of that group arrive
// on a stream that joined it midway.
class TrackReaderFillTest : public TrackReaderTest {
protected:
  TrackReaderFillTest() { reader = makeReader(true); }

  std::shared_ptr<FetchConsumer> fill() { return reader->beginFill(RequestID(1)).value(); }
};

TEST_F(TrackReaderTest, TheFirstObjectOfAStreamFromTheStartIsTheSnapshot) {
  auto subgroup = open(*reader, 4, true);
  send(*subgroup, 0);
  send(*subgroup, 1);
  send(*subgroup, 2);
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot, Kind::Change, Kind::Change}));
}

TEST_F(TrackReaderTest, AStreamThatStartsMidSubgroupCarriesChanges) {
  send(*open(*reader, 4, false), 7);
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Change}));
}

TEST_F(TrackReaderTest, AStreamResetIsReportedAndTheSubscriptionGoesOn) {
  auto subgroup = open(*reader, 4, true);
  send(*subgroup, 0);
  subgroup->reset(ResetStreamErrorCode::CANCELLED);
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot, Kind::Reset}));
  EXPECT_EQ(ended, 0);
}

TEST_F(TrackReaderTest, AResetNamesItsSubgroup) {
  std::vector<std::pair<uint64_t, uint64_t>> resets;
  auto reader = makeTrackReader(
      &folly::InlineExecutor::instance(),
      [&](ReceivedObject object) {
        if (object.kind == Kind::Reset) {
          resets.emplace_back(object.group, object.subgroup);
        }
      },
      [] {}
  );
  reader->beginSubgroup(4, 7, 0, {}).value()->reset(ResetStreamErrorCode::CANCELLED);
  EXPECT_EQ(resets, (std::vector<std::pair<uint64_t, uint64_t>>{{4, 7}}));
}

TEST_F(TrackReaderTest, AnObjectInPartsArrivesWhole) {
  std::vector<std::string> payloads;
  auto reader = makeTrackReader(
      &folly::InlineExecutor::instance(),
      [&](ReceivedObject object) { payloads.push_back(object.payload->to<std::string>()); },
      [] {}
  );
  auto subgroup = reader->beginSubgroup(4, 0, 0, {}).value();
  ASSERT_TRUE(subgroup->beginObject(0, 5, folly::IOBuf::copyBuffer("ab"), {}).hasValue());
  EXPECT_TRUE(payloads.empty());
  EXPECT_EQ(
      subgroup->objectPayload(folly::IOBuf::copyBuffer("cde"), false).value(),
      ObjectPublishStatus::DONE
  );
  EXPECT_EQ(payloads, std::vector<std::string>({"abcde"}));
}

TEST_F(TrackReaderFillTest, LiveObjectsWaitForTheFill) {
  send(*open(*reader, 4, false), 3);
  EXPECT_TRUE(kinds.empty());
  auto filled = fill();
  ASSERT_TRUE(filled->object(4, 0, 0, folly::IOBuf::copyBuffer("x"), {}, false, false).hasValue());
  ASSERT_TRUE(filled->object(4, 0, 1, folly::IOBuf::copyBuffer("x"), {}, false, false).hasValue());
  ASSERT_TRUE(filled->object(4, 1, 2, folly::IOBuf::copyBuffer("x"), {}, false, false).hasValue());
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot, Kind::Change, Kind::Snapshot}));
  ASSERT_TRUE(filled->endOfFetch().hasValue());
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot, Kind::Change, Kind::Snapshot, Kind::Change}));
}

TEST_F(TrackReaderFillTest, AFailedFillIsReportedAsAReset) {
  send(*open(*reader, 4, false), 3);
  auto filled = fill();
  ASSERT_TRUE(filled->object(4, 0, 0, folly::IOBuf::copyBuffer("x"), {}, false, false).hasValue());
  filled->reset(ResetStreamErrorCode::CANCELLED);
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot, Kind::Change, Kind::Reset}));
}

TEST_F(TrackReaderFillTest, ADroppedFillIsReportedAsAReset) {
  send(*open(*reader, 4, false), 3);
  fill();
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Change, Kind::Reset}));
}

TEST_F(TrackReaderFillTest, ReleaseLetsLiveObjectsThroughWithoutAFill) {
  send(*open(*reader, 4, true), 0);
  EXPECT_TRUE(kinds.empty());
  reader->release();
  send(*open(*reader, 5, true), 0);
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot, Kind::Snapshot}));
}

// After a loss, a REQUEST_UPDATE asks for the current group again.
TEST_F(TrackReaderFillTest, ARefillHoldsLiveObjectsUntilItEnds) {
  reader->release();
  send(*open(*reader, 4, true), 0);
  reader->awaitFill();
  send(*open(*reader, 4, false), 5);
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot}));
  auto filled = fill();
  ASSERT_TRUE(filled->object(4, 0, 0, folly::IOBuf::copyBuffer("x"), {}, false, false).hasValue());
  ASSERT_TRUE(filled->endOfFetch().hasValue());
  EXPECT_EQ(kinds, std::vector<Kind>({Kind::Snapshot, Kind::Snapshot, Kind::Change}));
  EXPECT_FALSE(reader->awaitingFill());
}

TEST_F(TrackReaderTest, TheEndRunsOnce) {
  PublishDone done{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "test"};
  EXPECT_TRUE(reader->publishDone(done).hasValue());
  EXPECT_TRUE(reader->publishDone(done).hasValue());
  EXPECT_EQ(ended, 1);
}

} // namespace
