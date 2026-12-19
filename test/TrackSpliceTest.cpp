/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/TrackSplice.h"

#include <folly/io/async/EventBase.h>
#include <folly/portability/GTest.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

using namespace moxygen;
using namespace openmoq::moqx;

namespace {

using Log = std::vector<std::string>;

std::string str(const Payload& p) {
  return p ? p->toString() : "";
}

Payload buf(const std::string& s) {
  return folly::IOBuf::copyBuffer(s);
}

class RecordingSubgroup : public SubgroupConsumer {
public:
  RecordingSubgroup(
      Log& log,
      std::string prefix,
      std::function<void()>& objectHook,
      const bool& failObjects
  )
      : log_(log), prefix_(std::move(prefix)), objectHook_(objectHook), failObjects_(failObjects) {}

  // Runs the hook before touching any member, so a hook that frees this object shows up under ASAN.
  folly::Expected<folly::Unit, MoQPublishError>
  object(uint64_t id, Payload payload, Extensions, bool fin) override {
    if (objectHook_) {
      std::exchange(objectHook_, nullptr)();
    }
    if (failObjects_) {
      return folly::makeUnexpected(MoQPublishError(MoQPublishError::CANCELLED, "refused"));
    }
    log_.push_back(
        prefix_ + "object " + std::to_string(id) + " " + str(payload) + (fin ? " fin" : "")
    );
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError>
  beginObject(uint64_t id, uint64_t length, Payload initial, Extensions) override {
    log_.push_back(
        prefix_ + "beginObject " + std::to_string(id) + " " + std::to_string(length) + " " +
        str(initial)
    );
    return folly::unit;
  }
  folly::Expected<ObjectPublishStatus, MoQPublishError>
  objectPayload(Payload payload, bool fin) override {
    log_.push_back(prefix_ + "payload " + str(payload) + (fin ? " fin" : ""));
    return ObjectPublishStatus::IN_PROGRESS;
  }
  folly::Expected<folly::Unit, MoQPublishError> endOfGroup(uint64_t id) override {
    log_.push_back(prefix_ + "endOfGroup " + std::to_string(id));
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError> endOfTrackAndGroup(uint64_t id) override {
    log_.push_back(prefix_ + "endOfTrackAndGroup " + std::to_string(id));
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError> endOfSubgroup() override {
    log_.push_back(prefix_ + "end");
    return folly::unit;
  }
  void reset(ResetStreamErrorCode) override { log_.push_back(prefix_ + "reset"); }

private:
  Log& log_;
  std::string prefix_;
  std::function<void()>& objectHook_;
  const bool& failObjects_;
};

class RecordingTrack : public TrackConsumer {
public:
  folly::Expected<folly::Unit, MoQPublishError> setTrackAlias(TrackAlias) override {
    return folly::unit;
  }
  folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError>
  beginSubgroup(uint64_t group, uint64_t subgroup, Priority, BeginSubgroupOptions) override {
    if (failSubgroups) {
      return folly::makeUnexpected(MoQPublishError(MoQPublishError::CANCELLED, "refused"));
    }
    auto prefix = std::to_string(group) + "." + std::to_string(subgroup) + " ";
    log.push_back(prefix + "begin");
    return std::make_shared<RecordingSubgroup>(log, prefix, objectHook, failObjects);
  }
  folly::Expected<folly::SemiFuture<folly::Unit>, MoQPublishError> awaitStreamCredit() override {
    return folly::makeSemiFuture(folly::unit);
  }
  folly::Expected<folly::Unit, MoQPublishError>
  objectStream(const ObjectHeader& h, Payload p, bool) override {
    log.push_back(
        "objectStream " + std::to_string(h.group) + "." + std::to_string(h.id) + " " + str(p)
    );
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError>
  datagram(const ObjectHeader& h, Payload p, bool) override {
    log.push_back(
        "datagram " + std::to_string(h.group) + "." + std::to_string(h.id) + " " + str(p)
    );
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError> publishDone(PublishDone) override {
    log.push_back("publishDone");
    return folly::unit;
  }

  Log log;
  bool failSubgroups{false};
  // Makes every subgroup's object() fail.
  bool failObjects{false};
  // Runs once, inside the next downstream object() call.
  std::function<void()> objectHook;
};

class TrackSpliceTest : public ::testing::Test {
protected:
  void SetUp() override { makeSplice(); }

  void makeSplice(TrackSplice::Options options = {}) {
    track_ = std::make_shared<RecordingTrack>();
    splice_ = TrackSplice::create(
        FullTrackName{TrackNamespace{{"test"}}, "track"},
        track_,
        exec_,
        options
    );
    primary_ = *splice_->addInput();
    backup_ = *splice_->addInput();
  }

  std::shared_ptr<SubgroupConsumer> beginStream(TrackSplice::Input& input, uint64_t group = 0) {
    auto subgroup = input.consumer->beginSubgroup(group, 0, kDefaultPriority);
    EXPECT_TRUE(subgroup.hasValue());
    return subgroup.hasValue() ? subgroup.value() : nullptr;
  }

  static void
  sendObject(const std::shared_ptr<SubgroupConsumer>& subgroup, uint64_t id, bool fin = false) {
    EXPECT_TRUE(subgroup->object(id, buf("o" + std::to_string(id)), noExtensions(), fin).hasValue()
    );
  }

  const Log& log() const { return track_->log; }

  folly::EventBase evb_;
  MoQFollyExecutorImpl exec_{&evb_};
  std::shared_ptr<RecordingTrack> track_;
  std::shared_ptr<TrackSplice> splice_;
  TrackSplice::Input primary_;
  TrackSplice::Input backup_;
};

TEST_F(TrackSpliceTest, OneSourcePassesThrough) {
  auto subgroup = beginStream(primary_);
  sendObject(subgroup, 0);
  EXPECT_TRUE(subgroup->beginObject(1, 4, buf("ab"), noExtensions()).hasValue());
  EXPECT_EQ(subgroup->objectPayload(buf("cd"), false).value(), ObjectPublishStatus::DONE);
  sendObject(subgroup, 2);
  EXPECT_TRUE(subgroup->endOfGroup(3).hasValue());
  EXPECT_EQ(
      log(),
      (
          Log{"0.0 begin",
              "0.0 object 0 o0",
              "0.0 beginObject 1 4 ab",
              "0.0 payload cd",
              "0.0 object 2 o2",
              "0.0 endOfGroup 3"}
      )
  );
}

TEST_F(TrackSpliceTest, OverlappingSourcesForwardEachObjectOnce) {
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  sendObject(primaryStream, 0);
  sendObject(backupStream, 0);
  sendObject(backupStream, 1);
  sendObject(primaryStream, 1);
  sendObject(primaryStream, 2, /*fin=*/true);
  auto late = backupStream->object(2, buf("o2"), noExtensions(), /*finSubgroup=*/true);
  ASSERT_TRUE(late.hasError());
  EXPECT_EQ(late.error().code, MoQPublishError::CANCELLED);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "0.0 object 1 o1", "0.0 object 2 o2 fin"}));
}

// Make-before-break: the old source stops mid-group and the new one, already
// caught up, carries on in place.
TEST_F(TrackSpliceTest, CaughtUpSourceTakesOverInPlace) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  sendObject(primaryStream, 1);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 0);
  sendObject(backupStream, 1);
  primaryStream->reset(ResetStreamErrorCode::SESSION_CLOSED);
  sendObject(backupStream, 2);
  EXPECT_TRUE(backupStream->endOfSubgroup().hasValue());
  EXPECT_EQ(
      log(),
      (Log{"0.0 begin", "0.0 object 0 o0", "0.0 object 1 o1", "0.0 object 2 o2", "0.0 end"})
  );
}

// The new source's previous object is the last one forwarded, so its jump
// shows the IDs in between do not exist.
TEST_F(TrackSpliceTest, JumpFromCaughtUpSourceIsForwarded) {
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  sendObject(primaryStream, 0);
  sendObject(backupStream, 0);
  sendObject(backupStream, 5);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "0.0 object 5 o5"}));
}

TEST_F(TrackSpliceTest, JumpWaitsForFollowedSourceToFillTheGap) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 2);
  sendObject(backupStream, 3);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0"}));
  sendObject(primaryStream, 1);
  EXPECT_EQ(
      log(),
      (Log{"0.0 begin", "0.0 object 0 o0", "0.0 object 1 o1", "0.0 object 2 o2", "0.0 object 3 o3"})
  );
}

// Make-after-break: the followed source ends before the gap is filled, so the
// subgroup reopens on a new stream carrying the other source's objects.
TEST_F(TrackSpliceTest, JumpReopensWhenFollowedSourceEnds) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 4);
  primaryStream->reset(ResetStreamErrorCode::SESSION_CLOSED);
  sendObject(backupStream, 5);
  EXPECT_EQ(
      log(),
      (
          Log{"0.0 begin",
              "0.0 object 0 o0",
              "0.0 reset",
              "0.0 begin",
              "0.0 object 4 o4",
              "0.0 object 5 o5"}
      )
  );
}

TEST_F(TrackSpliceTest, HoldTimeoutReopens) {
  makeSplice(TrackSplice::Options{.holdTimeout = std::chrono::milliseconds(1)});
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 4);
  EXPECT_EQ(log().size(), 2u);
  // Long enough for the 1 ms hold timer to fire.
  evb_.runAfterDelay([this] { evb_.terminateLoopSoon(); }, 50);
  evb_.loop();
  EXPECT_EQ(
      log(),
      (Log{"0.0 begin", "0.0 object 0 o0", "0.0 reset", "0.0 begin", "0.0 object 4 o4"})
  );
}

// The source sending an object dies part way. Another source finishes it
// with the bytes past what already went downstream.
TEST_F(TrackSpliceTest, ObjectContinuesFromAnotherSourceMidPayload) {
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  EXPECT_TRUE(primaryStream->beginObject(0, 6, buf("abcd"), noExtensions()).hasValue());
  EXPECT_TRUE(backupStream->beginObject(0, 6, buf("ab"), noExtensions()).hasValue());
  primaryStream->reset(ResetStreamErrorCode::SESSION_CLOSED);
  EXPECT_EQ(backupStream->objectPayload(buf("cdef"), false).value(), ObjectPublishStatus::DONE);
  sendObject(backupStream, 1);
  EXPECT_EQ(
      log(),
      (Log{"0.0 begin", "0.0 beginObject 0 6 abcd", "0.0 payload ef", "0.0 object 1 o1"})
  );
}

TEST_F(TrackSpliceTest, WholeObjectFinishesAPartialOne) {
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  EXPECT_TRUE(primaryStream->beginObject(0, 6, buf("abc"), noExtensions()).hasValue());
  EXPECT_TRUE(backupStream->object(0, buf("abcdef"), noExtensions(), false).hasValue());
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 beginObject 0 6 abc", "0.0 payload def"}));
}

// Covers a second copy that begins in pieces and one that arrives whole.
TEST_F(TrackSpliceTest, LengthMismatchIsMalformed) {
  auto third = *splice_->addInput();
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  auto thirdStream = beginStream(third);
  EXPECT_TRUE(primaryStream->beginObject(0, 6, buf("abc"), noExtensions()).hasValue());
  auto begun = backupStream->beginObject(0, 7, buf("ab"), noExtensions());
  ASSERT_TRUE(begun.hasError());
  EXPECT_EQ(begun.error().code, MoQPublishError::MALFORMED_TRACK);
  auto whole = thirdStream->object(0, buf("abcdefg"), noExtensions(), false);
  ASSERT_TRUE(whole.hasError());
  EXPECT_EQ(whole.error().code, MoQPublishError::MALFORMED_TRACK);
}

TEST_F(TrackSpliceTest, SubgroupResetsAfterEverySourceStream) {
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  sendObject(primaryStream, 0);
  primaryStream->reset(ResetStreamErrorCode::SESSION_CLOSED);
  EXPECT_EQ(log().back(), "0.0 object 0 o0");
  // The backup ends before the last object forwarded, so the splice does not have a stream to
  // continue it.
  EXPECT_TRUE(backupStream->endOfSubgroup().hasValue());
  EXPECT_EQ(log().back(), "0.0 reset");
}

TEST_F(TrackSpliceTest, EndedSubgroupRefusesALateStream) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0, /*fin=*/true);
  // The stream opens, so the source stays, and its first object is refused.
  auto late = backup_.consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(late.hasValue());
  auto refused = late.value()->object(0, buf("o0"), noExtensions(), /*finSubgroup=*/true);
  ASSERT_TRUE(refused.hasError());
  EXPECT_EQ(refused.error().code, MoQPublishError::CANCELLED);
  auto next = beginStream(backup_, 1);
  sendObject(next, 0);
  EXPECT_EQ(log().back(), "1.0 object 0 o0");
}

// A source that replaces another starts past the object the old one is on. The old source retires
// only once it has delivered the objects in between.
TEST_F(TrackSpliceTest, HandOverWaitsForTheOldSourceToCatchUp) {
  auto oldStream = beginStream(primary_);
  sendObject(oldStream, 0);
  sendObject(oldStream, 1);
  bool retired = false;
  splice_->handOver(primary_.id, backup_.id, AbsoluteLocation{0, 3}, [&] { retired = true; });
  auto newStream = beginStream(backup_);
  sendObject(newStream, 3);
  EXPECT_FALSE(retired);
  sendObject(oldStream, 2);
  EXPECT_TRUE(retired);
  EXPECT_EQ(splice_->liveInputs(), 1u);
  EXPECT_EQ(log().back(), "0.0 object 3 o3");
}

// The stream that opened a subgroup leads it. If it closes before sending an object, an object
// that another stream already sent goes downstream at once.
TEST_F(TrackSpliceTest, ObjectHeldBehindAClosedLeadGoesDownstream) {
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 0, /*fin=*/true);
  primaryStream->reset(ResetStreamErrorCode::SESSION_CLOSED);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0 fin"}));
}

TEST_F(TrackSpliceTest, ResetSubgroupReopensForALateStream) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  primaryStream->reset(ResetStreamErrorCode::SESSION_CLOSED);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 0);
  sendObject(backupStream, 1);
  EXPECT_EQ(
      log(),
      (
          Log{"0.0 begin",
              "0.0 object 0 o0",
              "0.0 reset",
              "0.0 begin",
              "0.0 object 0 o0",
              "0.0 object 1 o1"}
      )
  );
}

// A source that begins a subgroup again replaces its earlier stream, so the
// earlier consumer's late calls do not reach the new one.
TEST_F(TrackSpliceTest, RebegunStreamIgnoresTheReplacedConsumer) {
  auto first = beginStream(primary_);
  sendObject(first, 0);
  auto second = beginStream(primary_);
  EXPECT_TRUE(first->object(1, buf("o1"), noExtensions(), false).hasError());
  sendObject(second, 0);
  first.reset();
  sendObject(second, 1);
  EXPECT_EQ(
      log(),
      (
          Log{"0.0 begin",
              "0.0 object 0 o0",
              "0.0 reset",
              "0.0 begin",
              "0.0 object 0 o0",
              "0.0 object 1 o1"}
      )
  );
}

TEST_F(TrackSpliceTest, DownstreamRefusalReachesEverySource) {
  track_->failSubgroups = true;
  for (auto* source : {&primary_, &backup_}) {
    auto stream = source->consumer->beginSubgroup(0, 0, kDefaultPriority);
    ASSERT_TRUE(stream.hasValue());
    auto refused = stream.value()->object(0, buf("o0"), noExtensions(), false);
    ASSERT_TRUE(refused.hasError());
    EXPECT_EQ(refused.error().code, MoQPublishError::CANCELLED);
  }
}

TEST_F(TrackSpliceTest, HeldBytesOverTheBudgetReopenTheSubgroup) {
  makeSplice(TrackSplice::Options{.maxHeldBytes = 1000});
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  EXPECT_TRUE(backupStream->object(4, buf(std::string(2000, 'x')), noExtensions(), false));
  EXPECT_EQ(log().size(), 5u);
  EXPECT_EQ(log()[2], "0.0 reset");
  EXPECT_EQ(log()[3], "0.0 begin");
}

TEST_F(TrackSpliceTest, SourcePastTheLimitEvictsTheLongestIdle) {
  makeSplice(TrackSplice::Options{.maxInputs = 2});
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 0);
  ObjectHeader header{1, 0, 0};
  EXPECT_TRUE(primary_.consumer->datagram(header, buf("x"), false).hasValue());
  // The primary's datagram is newer, so the backup and its open stream are evicted.
  auto third = splice_->addInput();
  ASSERT_TRUE(third);
  EXPECT_EQ(third->evicted, backup_.id);
  EXPECT_EQ(splice_->liveInputs(), 2);
  EXPECT_TRUE(backupStream->object(1, buf("o1"), noExtensions(), false).hasError());
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "datagram 1.0 x", "0.0 reset"}));
}

TEST_F(TrackSpliceTest, NewSourceIsNotEvictedBeforeAnOlderSilentOne) {
  makeSplice(TrackSplice::Options{.maxInputs = 2});
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  sendObject(primaryStream, 1);
  // The backup has been silent longest, so it is evicted first.
  auto third = splice_->addInput();
  ASSERT_TRUE(third);
  EXPECT_EQ(third->evicted, backup_.id);
  // The new input's last-object mark starts at the current count.
  sendObject(primaryStream, 2);
  auto fourth = splice_->addInput();
  ASSERT_TRUE(fourth);
  EXPECT_EQ(fourth->evicted, third->id);
}

TEST_F(TrackSpliceTest, SilentNewInputIsEvictedFirst) {
  makeSplice(TrackSplice::Options{.maxInputs = 2});
  splice_->removeInput(backup_.id);
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto quiet = splice_->addInput();
  ASSERT_TRUE(quiet);
  auto third = splice_->addInput();
  ASSERT_TRUE(third);
  EXPECT_EQ(third->evicted, quiet->id);
}

TEST_F(TrackSpliceTest, FullSpliceRefusesInputWithoutEvict) {
  makeSplice(TrackSplice::Options{.maxInputs = 2});
  EXPECT_FALSE(splice_->addInput(/*evict=*/false));
  EXPECT_EQ(splice_->liveInputs(), 2);
}

TEST_F(TrackSpliceTest, EvictionIsNotNeededUnderTheLimit) {
  auto third = splice_->addInput();
  ASSERT_TRUE(third);
  EXPECT_FALSE(third->evicted);
  EXPECT_EQ(splice_->liveInputs(), 3);
}

TEST_F(TrackSpliceTest, RetiredSourceFinishesItsOpenSubgroup) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  splice_->retireInput(primary_.id);
  EXPECT_EQ(splice_->liveInputs(), 1);
  sendObject(primaryStream, 1, /*fin=*/true);
  EXPECT_TRUE(primary_.consumer->beginSubgroup(1, 0, kDefaultPriority).hasError());
  EXPECT_TRUE(primary_.consumer->datagram(ObjectHeader{1, 0, 0}, buf("x"), false).hasError());
  PublishDone pubDone;
  EXPECT_TRUE(primary_.consumer->publishDone(pubDone).hasValue());
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "0.0 object 1 o1 fin"}));
}

TEST_F(TrackSpliceTest, DatagramsDeduplicate) {
  ObjectHeader header{3, 0, 7};
  EXPECT_TRUE(primary_.consumer->datagram(header, buf("x"), false).hasValue());
  EXPECT_TRUE(backup_.consumer->datagram(header, buf("x"), false).hasValue());
  EXPECT_EQ(log(), (Log{"datagram 3.7 x"}));
}

TEST_F(TrackSpliceTest, PublishDoneWaitsForTheLastSource) {
  std::vector<TrackSplice::InputId> done;
  splice_->setInputDoneCallback([&](TrackSplice::InputId id, const PublishDone&) {
    done.push_back(id);
  });
  PublishDone pubDone;
  EXPECT_TRUE(primary_.consumer->publishDone(pubDone).hasValue());
  EXPECT_TRUE(log().empty());
  EXPECT_EQ(splice_->liveInputs(), 1);
  EXPECT_TRUE(backup_.consumer->publishDone(pubDone).hasValue());
  EXPECT_EQ(log(), (Log{"publishDone"}));
  EXPECT_EQ(done, (std::vector<TrackSplice::InputId>{primary_.id, backup_.id}));
}

TEST_F(TrackSpliceTest, RemovingTheLastSourceAfterAnotherEndedEndsTheTrack) {
  PublishDone pubDone;
  EXPECT_TRUE(primary_.consumer->publishDone(pubDone).hasValue());
  EXPECT_TRUE(log().empty());
  splice_->removeInput(backup_.id);
  EXPECT_EQ(log(), (Log{"publishDone"}));
}

TEST_F(TrackSpliceTest, RemovingEverySourceLeavesTheEndToTheCaller) {
  splice_->removeInput(primary_.id);
  splice_->retireInput(backup_.id);
  EXPECT_TRUE(log().empty());
}

TEST_F(TrackSpliceTest, RemovedSourceNoLongerHoldsTheSubgroup) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 3);
  splice_->removeInput(primary_.id);
  EXPECT_EQ(
      log(),
      (Log{"0.0 begin", "0.0 object 0 o0", "0.0 reset", "0.0 begin", "0.0 object 3 o3"})
  );
}

// Behind the window, a late subgroup still opens. The splice does not keep a record of it, so
// a replay of a pruned subgroup also goes downstream.
TEST_F(TrackSpliceTest, OldGroupsStillOpen) {
  makeSplice(TrackSplice::Options{.dedupGroups = 2});
  auto group1 = beginStream(primary_, 1);
  sendObject(group1, 0, /*fin=*/true);
  group1.reset();
  auto group5 = beginStream(primary_, 5);
  sendObject(group5, 0, /*fin=*/true);
  auto group6 = beginStream(primary_, 6);
  sendObject(group6, 0, /*fin=*/true);
  auto replay = beginStream(backup_, 1);
  sendObject(replay, 0);
  EXPECT_EQ(log().back(), "1.0 object 0 o0");
  EXPECT_EQ(std::count(log().begin(), log().end(), "1.0 begin"), 2);
}

// The window counts groups, so one huge group ID does not turn dedup off for
// the groups that follow.
TEST_F(TrackSpliceTest, LargeGroupIdKeepsDedup) {
  ObjectHeader huge{uint64_t(1) << 62, 0, 0};
  EXPECT_TRUE(primary_.consumer->datagram(huge, buf("x"), false).hasValue());
  for (uint64_t group = 1; group <= 20; ++group) {
    ObjectHeader header{group, 0, 0};
    EXPECT_TRUE(primary_.consumer->datagram(header, buf("x"), false).hasValue());
    EXPECT_TRUE(backup_.consumer->datagram(header, buf("x"), false).hasValue());
  }
  EXPECT_EQ(log().size(), 21u);
}

TEST_F(TrackSpliceTest, SparseGroupIdsKeepEndedSubgroups) {
  for (uint64_t group : {0, 1000, 2000}) {
    auto stream = beginStream(primary_, group);
    sendObject(stream, 0, /*fin=*/true);
  }
  auto replay = backup_.consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(replay.hasValue());
  EXPECT_TRUE(replay.value()->object(0, buf("o0"), noExtensions(), true).hasError());
}

TEST_F(TrackSpliceTest, EndedSubgroupsInOneGroupAreBounded) {
  for (uint64_t subgroup = 0; subgroup < 2000; ++subgroup) {
    auto stream = primary_.consumer->beginSubgroup(0, subgroup, kDefaultPriority);
    ASSERT_TRUE(stream.hasValue()) << subgroup;
    EXPECT_TRUE(stream.value()->object(0, buf("x"), noExtensions(), true).hasValue());
  }
  // Subgroups that stay open cannot be dropped, so past the limit a new one is refused.
  std::vector<std::shared_ptr<SubgroupConsumer>> open;
  for (uint64_t subgroup = 0; subgroup < 1024; ++subgroup) {
    open.push_back(primary_.consumer->beginSubgroup(1, subgroup, kDefaultPriority).value());
  }
  auto refused = primary_.consumer->beginSubgroup(1, 1024, kDefaultPriority);
  ASSERT_TRUE(refused.hasValue());
  EXPECT_TRUE(refused.value()->object(0, buf("x"), noExtensions(), true).hasError());
}

TEST_F(TrackSpliceTest, EndedSourcesAreRefused) {
  PublishDone pubDone;
  EXPECT_TRUE(primary_.consumer->publishDone(pubDone).hasValue());
  EXPECT_TRUE(primary_.consumer->beginSubgroup(0, 0, kDefaultPriority).hasError());
  EXPECT_TRUE(primary_.consumer->datagram(ObjectHeader{0, 0, 0}, buf("x"), false).hasError());
  splice_->removeInput(backup_.id);
  EXPECT_TRUE(backup_.consumer->beginSubgroup(0, 0, kDefaultPriority).hasError());
}

TEST_F(TrackSpliceTest, AddInputFailsAfterTheTrackEnds) {
  PublishDone pubDone;
  EXPECT_TRUE(primary_.consumer->publishDone(pubDone).hasValue());
  EXPECT_TRUE(backup_.consumer->publishDone(pubDone).hasValue());
  EXPECT_FALSE(splice_->addInput());
}

TEST_F(TrackSpliceTest, StreamOfARemovedSourceIsCancelled) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  splice_->removeInput(primary_.id);
  auto late = primaryStream->object(1, buf("o1"), noExtensions(), false);
  ASSERT_TRUE(late.hasError());
  EXPECT_EQ(late.error().code, MoQPublishError::CANCELLED);
}

// Over the budget, the subgroup holding the most bytes reopens, not the one
// that held last.
TEST_F(TrackSpliceTest, BudgetReopensTheLargestHolder) {
  makeSplice(TrackSplice::Options{.maxHeldBytes = 1000});
  auto primary0 = primary_.consumer->beginSubgroup(0, 0, kDefaultPriority).value();
  sendObject(primary0, 0);
  auto backup0 = backup_.consumer->beginSubgroup(0, 0, kDefaultPriority).value();
  EXPECT_TRUE(backup0->object(4, buf(std::string(800, 'a')), noExtensions(), false));
  auto primary1 = primary_.consumer->beginSubgroup(0, 1, kDefaultPriority).value();
  sendObject(primary1, 0);
  auto backup1 = backup_.consumer->beginSubgroup(0, 1, kDefaultPriority).value();
  EXPECT_TRUE(backup1->object(4, buf(std::string(200, 'b')), noExtensions(), false));
  EXPECT_EQ(std::count(log().begin(), log().end(), "0.0 reset"), 1);
  EXPECT_EQ(std::count(log().begin(), log().end(), "0.1 reset"), 0);
}

// A third stream that is caught up can still fill the gap, so the followed
// stream's reset does not reopen the subgroup.
TEST_F(TrackSpliceTest, CaughtUpStreamPreventsAReopen) {
  auto third = *splice_->addInput();
  auto a = beginStream(primary_);
  for (uint64_t id = 0; id <= 3; ++id) {
    sendObject(a, id);
  }
  auto b = beginStream(backup_);
  sendObject(b, 5);
  auto c = beginStream(third);
  for (uint64_t id = 0; id <= 3; ++id) {
    sendObject(c, id);
  }
  a->reset(ResetStreamErrorCode::SESSION_CLOSED);
  sendObject(c, 4);
  EXPECT_EQ(std::count(log().begin(), log().end(), "0.0 reset"), 0);
  EXPECT_EQ(log().back(), "0.0 object 5 o5");
}

TEST_F(TrackSpliceTest, ReopenFollowsTheLowestHeldObject) {
  auto third = *splice_->addInput();
  auto a = beginStream(primary_);
  for (uint64_t id = 0; id <= 2; ++id) {
    sendObject(a, id);
  }
  auto b = beginStream(backup_);
  sendObject(b, 5);
  auto c = beginStream(third);
  sendObject(c, 4);
  a->reset(ResetStreamErrorCode::SESSION_CLOSED);
  EXPECT_EQ(
      log(),
      (
          Log{"0.0 begin",
              "0.0 object 0 o0",
              "0.0 object 1 o1",
              "0.0 object 2 o2",
              "0.0 reset",
              "0.0 begin",
              "0.0 object 4 o4",
              "0.0 object 5 o5"}
      )
  );
}

TEST_F(TrackSpliceTest, StatusWhereAnotherSourceSentAnObjectIsMalformed) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  sendObject(primaryStream, 1);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 0);
  auto result = backupStream->endOfGroup(1);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code, MoQPublishError::MALFORMED_TRACK);
  sendObject(primaryStream, 2);
  EXPECT_EQ(log().back(), "0.0 object 2 o2");
}

// A group that leaves the window while one of its subgroups is open keeps that
// subgroup. Once the subgroup ends, the next new group prunes it.
TEST_F(TrackSpliceTest, GroupOutsideTheWindowIsPrunedAfterItsSubgroupEnds) {
  makeSplice(TrackSplice::Options{.dedupGroups = 2});
  auto group1 = beginStream(primary_, 1);
  sendObject(group1, 0);
  for (uint64_t group : {2, 3}) {
    auto stream = beginStream(primary_, group);
    sendObject(stream, 0, /*fin=*/true);
  }
  // Group 1 is outside the window now, but its open subgroup still dedups.
  auto backup1 = beginStream(backup_, 1);
  sendObject(backup1, 0);
  sendObject(group1, 1, /*fin=*/true);
  EXPECT_EQ(std::count(log().begin(), log().end(), "1.0 object 0 o0"), 1);
  group1.reset();
  backup1.reset();
  auto group4 = beginStream(primary_, 4);
  sendObject(group4, 0, /*fin=*/true);
  auto replay = beginStream(backup_, 1);
  sendObject(replay, 0);
  EXPECT_EQ(std::count(log().begin(), log().end(), "1.0 begin"), 2);
}

TEST_F(TrackSpliceTest, EventsQueueBehindAHeldOne) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  EXPECT_TRUE(backupStream->beginObject(2, 4, buf("ab"), noExtensions()).hasValue());
  EXPECT_TRUE(backupStream->objectPayload(buf("cd"), false).hasValue());
  sendObject(backupStream, 3);
  EXPECT_TRUE(backupStream->endOfGroup(4).hasValue());
  EXPECT_EQ(log().size(), 2u);
  sendObject(primaryStream, 1);
  EXPECT_EQ(
      log(),
      (
          Log{"0.0 begin",
              "0.0 object 0 o0",
              "0.0 object 1 o1",
              "0.0 beginObject 2 4 ab",
              "0.0 payload cd",
              "0.0 object 3 o3",
              "0.0 endOfGroup 4"}
      )
  );
}

TEST_F(TrackSpliceTest, HeldEndOfSubgroupEndsItOnceReplayed) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 2);
  EXPECT_TRUE(backupStream->endOfSubgroup().hasValue());
  sendObject(primaryStream, 1);
  EXPECT_EQ(
      log(),
      (Log{"0.0 begin", "0.0 object 0 o0", "0.0 object 1 o1", "0.0 object 2 o2", "0.0 end"})
  );
}

TEST_F(TrackSpliceTest, DownstreamErrorEndsTheSubgroup) {
  auto primaryStream = beginStream(primary_);
  track_->failObjects = true;
  auto result = primaryStream->object(0, buf("o0"), noExtensions(), false);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code, MoQPublishError::CANCELLED);
  auto late = backup_.consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(late.hasValue());
  auto refused = late.value()->object(0, buf("o0"), noExtensions(), false);
  ASSERT_TRUE(refused.hasError());
  EXPECT_EQ(refused.error().msg, "refused");
}

TEST_F(TrackSpliceTest, RefusedReopenEndsTheSubgroup) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 4);
  track_->failSubgroups = true;
  primaryStream->reset(ResetStreamErrorCode::SESSION_CLOSED);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "0.0 reset"}));
  EXPECT_TRUE(backupStream->object(5, buf("o5"), noExtensions(), false).hasError());
}

TEST_F(TrackSpliceTest, ObjectCompletedByAFinalChunkEndsTheSubgroup) {
  auto stream = beginStream(primary_);
  EXPECT_TRUE(stream->beginObject(0, 4, buf("ab"), noExtensions()).hasValue());
  EXPECT_EQ(
      stream->objectPayload(buf("cd"), /*finSubgroup=*/true).value(),
      ObjectPublishStatus::DONE
  );
  EXPECT_EQ(log().back(), "0.0 payload cd fin");
  auto late = backup_.consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(late.hasValue());
  EXPECT_TRUE(late.value()->object(0, buf("o0"), noExtensions(), false).hasError());
}

TEST_F(TrackSpliceTest, WholeObjectInTheFirstChunk) {
  auto stream = beginStream(primary_);
  EXPECT_TRUE(stream->beginObject(0, 2, buf("ab"), noExtensions()).hasValue());
  sendObject(stream, 1);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 beginObject 0 2 ab", "0.0 object 1 o1"}));
}

TEST_F(TrackSpliceTest, DuplicateWhileAnotherObjectIsPartWay) {
  auto primaryStream = beginStream(primary_);
  sendObject(primaryStream, 0);
  EXPECT_TRUE(primaryStream->beginObject(1, 4, buf("ab"), noExtensions()).hasValue());
  auto backupStream = beginStream(backup_);
  sendObject(backupStream, 0);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "0.0 beginObject 1 4 ab"}));
}

TEST_F(TrackSpliceTest, PayloadOutsideAnObjectIsMalformed) {
  auto stream = beginStream(primary_);
  auto result = stream->objectPayload(buf("x"), false);
  ASSERT_TRUE(result.hasError());
}

TEST_F(TrackSpliceTest, PayloadPastTheObjectLengthIsMalformed) {
  auto stream = beginStream(primary_);
  EXPECT_TRUE(stream->beginObject(0, 2, buf("a"), noExtensions()).hasValue());
  auto result = stream->objectPayload(buf("bcd"), false);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code, MoQPublishError::MALFORMED_TRACK);
}

TEST_F(TrackSpliceTest, EmptySubgroupEndsCleanly) {
  auto stream = beginStream(primary_);
  EXPECT_TRUE(stream->endOfSubgroup().hasValue());
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 end"}));
}

TEST_F(TrackSpliceTest, EmptyStreamDoesNotEndAfterAnotherForwarded) {
  auto primaryStream = beginStream(primary_);
  auto backupStream = beginStream(backup_);
  sendObject(primaryStream, 0);
  EXPECT_TRUE(backupStream->endOfSubgroup().hasValue());
  sendObject(primaryStream, 1, /*fin=*/true);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "0.0 object 1 o1 fin"}));
}

TEST_F(TrackSpliceTest, EndOfTrackIsForwarded) {
  auto stream = beginStream(primary_);
  sendObject(stream, 0);
  EXPECT_TRUE(stream->endOfTrackAndGroup(1).hasValue());
  EXPECT_EQ(log().back(), "0.0 endOfTrackAndGroup 1");
}

TEST_F(TrackSpliceTest, SingleObjectStreamsDeduplicate) {
  ObjectHeader header{2, 0, 5};
  EXPECT_TRUE(primary_.consumer->objectStream(header, buf("x"), false).hasValue());
  EXPECT_TRUE(backup_.consumer->objectStream(header, buf("x"), false).hasValue());
  EXPECT_EQ(log(), (Log{"objectStream 2.5 x"}));
}

TEST_F(TrackSpliceTest, InitialPayloadLongerThanTheObjectIsMalformed) {
  auto stream = beginStream(primary_);
  auto result = stream->beginObject(0, 2, buf("abcd"), noExtensions());
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code, MoQPublishError::MALFORMED_TRACK);
}

TEST_F(TrackSpliceTest, DatagramDedupForgetsTheOldestFirst) {
  for (uint64_t id = 0; id <= 4096; ++id) {
    EXPECT_TRUE(primary_.consumer->datagram(ObjectHeader{0, 0, id}, buf("x"), false).hasValue());
  }
  EXPECT_TRUE(backup_.consumer->datagram(ObjectHeader{0, 0, 1}, buf("x"), false).hasValue());
  EXPECT_EQ(log().size(), 4097u);
  EXPECT_TRUE(backup_.consumer->datagram(ObjectHeader{0, 0, 0}, buf("x"), false).hasValue());
  EXPECT_EQ(log().size(), 4098u);
}

// A reset from inside a downstream call waits until the call returns.
TEST_F(TrackSpliceTest, ResetDuringADownstreamCallIsDeferred) {
  auto primaryStream = beginStream(primary_);
  track_->objectHook = [&] { primaryStream->reset(ResetStreamErrorCode::CANCELLED); };
  sendObject(primaryStream, 0);
  EXPECT_EQ(log(), (Log{"0.0 begin", "0.0 object 0 o0", "0.0 reset"}));
}

} // namespace
