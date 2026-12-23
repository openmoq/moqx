/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/CrossExecFilter.h"

#include <folly/executors/ManualExecutor.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/relay/MoQForwarder.h>
#include <moxygen/test/Mocks.h>
#include <thread>

using namespace testing;
using namespace moxygen;
using namespace openmoq::moqx;

namespace {

const TrackAlias kAlias{42};

ObjectHeader makeHeader(uint64_t group = 1, uint64_t subgroup = 0, uint64_t id = 0) {
  return ObjectHeader{group, subgroup, id};
}

class CrossExecFilterTest : public ::testing::Test {
protected:
  void SetUp() override {
    innerTrack_ = std::make_shared<NiceMock<MockTrackConsumer>>();
    innerSubgroup_ = std::make_shared<NiceMock<MockSubgroupConsumer>>();

    ON_CALL(*innerTrack_, setTrackAlias(_))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*innerTrack_, beginSubgroup(_, _, _, _))
        .WillByDefault(Return(
            folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(innerSubgroup_)
        ));
    ON_CALL(*innerTrack_, objectStream(_, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*innerTrack_, datagram(_, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*innerTrack_, publishDone(_))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));

    ON_CALL(*innerSubgroup_, object(_, _, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*innerSubgroup_, beginObject(_, _, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*innerSubgroup_, objectPayload(_, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(ObjectPublishStatus::IN_PROGRESS)
        ));
    ON_CALL(*innerSubgroup_, endOfGroup(_))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*innerSubgroup_, endOfTrackAndGroup(_))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*innerSubgroup_, endOfSubgroup())
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));

    filter_ = CrossExecFilter::create(&exec_, innerTrack_);
  }

  folly::ManualExecutor exec_;
  std::shared_ptr<NiceMock<MockTrackConsumer>> innerTrack_;
  std::shared_ptr<NiceMock<MockSubgroupConsumer>> innerSubgroup_;
  std::shared_ptr<CrossExecFilter> filter_;
};

// ---- setTrackAlias ----

TEST_F(CrossExecFilterTest, SetTrackAliasEnqueued) {
  EXPECT_CALL(*innerTrack_, setTrackAlias(_)).Times(0);
  auto result = filter_->setTrackAlias(kAlias);
  EXPECT_TRUE(result.hasValue());

  EXPECT_CALL(*innerTrack_, setTrackAlias(kAlias)).Times(1);
  exec_.drain();
}

// ---- objectStream ----

TEST_F(CrossExecFilterTest, ObjectStreamEnqueued) {
  auto hdr = makeHeader(2, 0, 5);
  EXPECT_CALL(*innerTrack_, objectStream(_, _, _)).Times(0);
  auto result = filter_->objectStream(hdr, nullptr, false);
  EXPECT_TRUE(result.hasValue());

  EXPECT_CALL(*innerTrack_, objectStream(hdr, _, false)).Times(1);
  exec_.drain();
}

// ---- datagram ----

TEST_F(CrossExecFilterTest, DatagramEnqueued) {
  auto hdr = makeHeader(3, 0, 1);
  EXPECT_CALL(*innerTrack_, datagram(_, _, _)).Times(0);
  auto result = filter_->datagram(hdr, nullptr, true);
  EXPECT_TRUE(result.hasValue());

  EXPECT_CALL(*innerTrack_, datagram(hdr, _, true)).Times(1);
  exec_.drain();
}

// ---- publishDone ----

TEST_F(CrossExecFilterTest, PublishDoneEnqueued) {
  PublishDone done;
  done.statusCode = PublishDoneStatusCode::SUBSCRIPTION_ENDED;

  EXPECT_CALL(*innerTrack_, publishDone(_)).Times(0);
  auto result = filter_->publishDone(std::move(done));
  EXPECT_TRUE(result.hasValue());

  EXPECT_CALL(*innerTrack_, publishDone(_)).Times(1);
  exec_.drain();
}

// ---- awaitStreamCredit ----

TEST_F(CrossExecFilterTest, AwaitStreamCreditReturnsReady) {
  auto result = filter_->awaitStreamCredit();
  EXPECT_TRUE(result.hasValue());
  EXPECT_TRUE(result.value().isReady());
}

// ---- beginSubgroup + subgroup methods ----

TEST_F(CrossExecFilterTest, BeginSubgroupReturnsSubgroupImmediately) {
  // beginSubgroup returns a cross-exec wrapper immediately; the inner's
  // beginSubgroup runs only when the target executor is drained.
  auto result = filter_->beginSubgroup(1, 0, 128, {});
  EXPECT_TRUE(result.hasValue());
  ASSERT_NE(result.value(), nullptr);
  // The returned consumer is the cross-exec wrapper, not the inner subgroup
  EXPECT_NE(result.value().get(), static_cast<moxygen::SubgroupConsumer*>(innerSubgroup_.get()));
  auto subFilter = result.value();
  subFilter->reset(ResetStreamErrorCode::CANCELLED);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, BeginSubgroupRunsOnTargetExecutor) {
  EXPECT_CALL(*innerTrack_, beginSubgroup(1, 0, 128, _)).Times(1);
  auto result = filter_->beginSubgroup(1, 0, 128, {});
  EXPECT_TRUE(result.hasValue());
  auto subFilter = result.value();
  subFilter->reset(ResetStreamErrorCode::CANCELLED);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, SubgroupObjectEnqueuedAfterBeginSubgroup) {
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  auto objResult = subFilter->object(0, nullptr, noExtensions(), false);
  EXPECT_TRUE(objResult.hasValue());
  subFilter->checkpoint();

  // Before drain: inner not called
  EXPECT_CALL(*innerSubgroup_, object(_, _, _, _)).Times(0);
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(0);

  // After drain: beginSubgroup runs first, then object, then checkpoint
  {
    InSequence seq;
    EXPECT_CALL(*innerTrack_, beginSubgroup(1, 0, 128, _)).Times(1);
    EXPECT_CALL(*innerSubgroup_, object(0, _, _, false)).Times(1);
    EXPECT_CALL(*innerSubgroup_, checkpoint()).Times(1);
  }
  subFilter->reset(ResetStreamErrorCode::CANCELLED);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, SubgroupEndOfSubgroupEnqueued) {
  auto subResult = filter_->beginSubgroup(2, 1, 64, {true});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  subFilter->endOfSubgroup();

  InSequence seq;
  EXPECT_CALL(*innerTrack_, beginSubgroup(2, 1, 64, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, endOfSubgroup()).Times(1);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, SubgroupEndOfGroupEnqueued) {
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  subFilter->endOfGroup(5);

  InSequence seq;
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, endOfGroup(5)).Times(1);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, SubgroupEndOfTrackAndGroupEnqueued) {
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  subFilter->endOfTrackAndGroup(7);

  InSequence seq;
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, endOfTrackAndGroup(7)).Times(1);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, SubgroupResetEnqueued) {
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  subFilter->reset(ResetStreamErrorCode::CANCELLED);

  InSequence seq;
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, reset(ResetStreamErrorCode::CANCELLED)).Times(1);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, SubgroupBeginObjectEnqueued) {
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  subFilter->beginObject(3, 100, nullptr, noExtensions());

  InSequence seq;
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, beginObject(3, 100, _, _)).Times(1);
  subFilter->reset(ResetStreamErrorCode::CANCELLED);
  exec_.drain();
}

TEST_F(CrossExecFilterTest, SubgroupObjectPayloadEnqueued) {
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  // beginObject must precede objectPayload so the byte tracker knows the length.
  subFilter->beginObject(0, 10, nullptr);

  auto payloadResult = subFilter->objectPayload(nullptr, true);
  EXPECT_TRUE(payloadResult.hasValue());
  EXPECT_EQ(payloadResult.value(), ObjectPublishStatus::IN_PROGRESS);

  InSequence seq;
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, beginObject(0, 10, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, objectPayload(_, true)).Times(1);
  exec_.drain();
}

// Verify FIFO ordering: multiple track-level calls arrive in order
TEST_F(CrossExecFilterTest, MultipleCallsDeliveredInOrder) {
  auto hdr1 = makeHeader(1, 0, 0);
  auto hdr2 = makeHeader(1, 0, 1);

  filter_->objectStream(hdr1, nullptr, false);
  filter_->objectStream(hdr2, nullptr, false);
  filter_->publishDone(PublishDone{});

  InSequence seq;
  EXPECT_CALL(*innerTrack_, objectStream(hdr1, _, false)).Times(1);
  EXPECT_CALL(*innerTrack_, objectStream(hdr2, _, false)).Times(1);
  EXPECT_CALL(*innerTrack_, publishDone(_)).Times(1);
  exec_.drain();
}

// objectStream failure bumps the counter but does NOT gate the track.
TEST_F(CrossExecFilterTest, ObjectStreamErrorBumpsCounterDoesNotGateTrack) {
  EXPECT_CALL(*innerTrack_, objectStream(_, _, _))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::Code::WRITE_ERROR))));

  filter_->objectStream(makeHeader(), nullptr);
  EXPECT_EQ(filter_->objectStreamErrors(), 0u); // counter updated on target exec, not yet

  exec_.drain(); // lambda runs; inner returns error; counter bumped
  EXPECT_EQ(filter_->objectStreamErrors(), 1u);

  // Track-level gate is NOT set — beginSubgroup still works.
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  subResult.value()->reset(ResetStreamErrorCode::CANCELLED);
  exec_.drain();
}

// datagram failure bumps the counter but does NOT gate objectStream or beginSubgroup.
TEST_F(CrossExecFilterTest, DatagramErrorBumpsCounterDoesNotGateTrack) {
  EXPECT_CALL(*innerTrack_, datagram(_, _, _))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::Code::WRITE_ERROR))));

  filter_->datagram(makeHeader(3, 0, 1), nullptr, false);
  exec_.drain();
  EXPECT_EQ(filter_->datagramErrors(), 1u);
  EXPECT_EQ(filter_->objectStreamErrors(), 0u);

  // objectStream and beginSubgroup are unaffected.
  EXPECT_CALL(*innerTrack_, objectStream(_, _, _)).Times(1);
  EXPECT_TRUE(filter_->objectStream(makeHeader(3, 0, 2), nullptr, false).hasValue());

  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  subResult.value()->reset(ResetStreamErrorCode::CANCELLED);

  exec_.drain();
}

// beginSubgroup failure stores the error on the subgroup, not the track.
// Subsequent subgroup calls fail immediately; other track calls still work.
TEST_F(CrossExecFilterTest, BeginSubgroupFailureGatesSubgroupNotTrack) {
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::Code::WRITE_ERROR))));

  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  exec_.drain(); // inner beginSubgroup fails; error stored on subFilter

  // Subsequent subgroup call fails immediately from the deferred error.
  auto objResult = subFilter->object(0, nullptr, noExtensions(), false);
  EXPECT_TRUE(objResult.hasError());

  // Track-level gate is NOT set — a new beginSubgroup still works.
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  auto subResult2 = filter_->beginSubgroup(2, 0, 128, {});
  ASSERT_TRUE(subResult2.hasValue());
  subResult2.value()->reset(ResetStreamErrorCode::CANCELLED);
  exec_.drain();
}

// ---- FetchCrossExecFilter ----

class FetchCrossExecFilterTest : public ::testing::Test {
protected:
  void SetUp() override {
    inner_ = std::make_shared<NiceMock<MockFetchConsumer>>();
    ON_CALL(*inner_, object(_, _, _, _, _, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*inner_, endOfGroup(_, _, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*inner_, endOfTrackAndGroup(_, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*inner_, endOfFetch())
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*inner_, endOfUnknownRange(_, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    filter_ = FetchCrossExecFilter::create(&exec_, inner_);
  }

  folly::ManualExecutor exec_;
  std::shared_ptr<NiceMock<MockFetchConsumer>> inner_;
  std::shared_ptr<FetchCrossExecFilter> filter_;
};

TEST_F(FetchCrossExecFilterTest, MultipleCallsDeliveredInOrder) {
  filter_->object(1, 0, 0, nullptr, noExtensions(), false, false);
  filter_->checkpoint();
  filter_->object(1, 0, 1, nullptr, noExtensions(), false, false);
  filter_->endOfFetch();

  InSequence seq;
  EXPECT_CALL(*inner_, object(1, 0, 0, _, _, false, false)).Times(1);
  EXPECT_CALL(*inner_, checkpoint()).Times(1);
  EXPECT_CALL(*inner_, object(1, 0, 1, _, _, false, false)).Times(1);
  EXPECT_CALL(*inner_, endOfFetch()).Times(1);
  exec_.drain();
}

TEST_F(FetchCrossExecFilterTest, ForwardsPriority) {
  EXPECT_CALL(*inner_, beginObject(_, _, _, _, _, _)).WillOnce(Return(folly::unit));
  filter_->object(1, 0, 0, nullptr, noExtensions(), false, false, /*priority=*/5);
  filter_->beginObject(1, 0, 1, 100, nullptr, noExtensions(), /*priority=*/6);
  exec_.drain();
  EXPECT_EQ(inner_->priorities, (std::vector<std::optional<uint8_t>>{5, 6}));
  filter_->reset(ResetStreamErrorCode::CANCELLED);
  exec_.drain();
}

std::unique_ptr<folly::IOBuf> makeHalfWindow() {
  auto buf = folly::IOBuf::create(FetchCrossExecFilter::kWindowBytes / 2);
  buf->append(FetchCrossExecFilter::kWindowBytes / 2);
  return buf;
}

TEST_F(FetchCrossExecFilterTest, ReadyWithoutAskingDownstreamUnderWindow) {
  EXPECT_CALL(*inner_, awaitReadyToConsume()).Times(0);
  EXPECT_TRUE(filter_->object(1, 0, 0, makeHalfWindow(), noExtensions()).hasValue());
  exec_.drain();

  auto ready = filter_->awaitReadyToConsume();
  ASSERT_TRUE(ready.hasValue());
  EXPECT_TRUE(ready.value().isReady());
  filter_->endOfFetch();
  exec_.drain();
}

// A full window reports BLOCKED. Readiness waits for the downstream and then
// reopens the window.
TEST_F(FetchCrossExecFilterTest, FullWindowBlocksUntilDownstreamReady) {
  EXPECT_TRUE(filter_->object(1, 0, 0, makeHalfWindow(), noExtensions()).hasValue());
  auto blocked = filter_->object(1, 0, 1, makeHalfWindow(), noExtensions());
  ASSERT_TRUE(blocked.hasError());
  EXPECT_EQ(blocked.error().code, MoQPublishError::BLOCKED);

  auto [downstreamPromise, downstreamReady] = folly::makePromiseContract<uint64_t>();
  EXPECT_CALL(*inner_, awaitReadyToConsume())
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(std::move(downstreamReady))));
  auto ready = filter_->awaitReadyToConsume();
  ASSERT_TRUE(ready.hasValue());
  auto readyFuture = std::move(ready.value()).via(&exec_);
  exec_.drain();
  EXPECT_FALSE(readyFuture.isReady());

  downstreamPromise.setValue(0);
  exec_.drain();
  EXPECT_TRUE(readyFuture.isReady());
  EXPECT_TRUE(filter_->object(1, 0, 2, makeHalfWindow(), noExtensions()).hasValue());
  filter_->endOfFetch();
  exec_.drain();
}

// Two overlapping waits on a full window reopen it.
TEST_F(FetchCrossExecFilterTest, OverlappingWaitsReopenTheWindow) {
  EXPECT_TRUE(filter_->object(1, 0, 0, makeHalfWindow(), noExtensions()).hasValue());
  EXPECT_TRUE(filter_->object(1, 0, 1, makeHalfWindow(), noExtensions()).hasError());

  auto [firstPromise, firstReady] = folly::makePromiseContract<uint64_t>();
  auto [secondPromise, secondReady] = folly::makePromiseContract<uint64_t>();
  EXPECT_CALL(*inner_, awaitReadyToConsume())
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(std::move(firstReady))))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(std::move(secondReady))));
  auto first = filter_->awaitReadyToConsume();
  auto second = filter_->awaitReadyToConsume();
  ASSERT_TRUE(first.hasValue());
  ASSERT_TRUE(second.hasValue());
  auto firstFuture = std::move(first.value()).via(&exec_);
  auto secondFuture = std::move(second.value()).via(&exec_);
  exec_.drain();

  secondPromise.setValue(0);
  firstPromise.setValue(0);
  exec_.drain();
  EXPECT_TRUE(firstFuture.isReady());
  EXPECT_TRUE(secondFuture.isReady());
  EXPECT_TRUE(filter_->object(1, 0, 2, makeHalfWindow(), noExtensions()).hasValue());
  filter_->endOfFetch();
  exec_.drain();
}

TEST_F(FetchCrossExecFilterTest, PartialObjectBytesCountTowardWindow) {
  ON_CALL(*inner_, beginObject(_, _, _, _, _, _))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*inner_, objectPayload(_, _))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(ObjectPublishStatus::DONE)));
  EXPECT_TRUE(filter_
                  ->beginObject(
                      1,
                      0,
                      0,
                      FetchCrossExecFilter::kWindowBytes,
                      makeHalfWindow(),
                      noExtensions()
                  )
                  .hasValue());
  auto blocked = filter_->objectPayload(makeHalfWindow(), false);
  ASSERT_TRUE(blocked.hasError());
  EXPECT_EQ(blocked.error().code, MoQPublishError::BLOCKED);
  filter_->endOfFetch();
  exec_.drain();
}

// A downstream that returns BLOCKED has accepted the object, so the fetch stays open.
TEST_F(FetchCrossExecFilterTest, DownstreamBlockedKeepsFetchOpen) {
  EXPECT_CALL(*inner_, object(1, 0, 0, _, _, false, false))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::BLOCKED))));
  EXPECT_CALL(*inner_, object(1, 0, 1, _, _, false, false)).Times(1);
  EXPECT_TRUE(filter_->object(1, 0, 0, nullptr, noExtensions()).hasValue());
  exec_.drain();
  EXPECT_TRUE(filter_->object(1, 0, 1, nullptr, noExtensions()).hasValue());
  filter_->endOfFetch();
  exec_.drain();
}

// A downstream readiness error resolves the wait, and the next call reports it.
TEST_F(FetchCrossExecFilterTest, DownstreamReadinessErrorReportedOnNextCall) {
  EXPECT_TRUE(filter_->object(1, 0, 0, makeHalfWindow(), noExtensions()).hasValue());
  EXPECT_TRUE(filter_->object(1, 0, 1, makeHalfWindow(), noExtensions()).hasError());
  EXPECT_CALL(*inner_, awaitReadyToConsume())
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::WRITE_ERROR))));

  auto ready = filter_->awaitReadyToConsume();
  ASSERT_TRUE(ready.hasValue());
  auto readyFuture = std::move(ready.value()).via(&exec_);
  exec_.drain();
  EXPECT_TRUE(readyFuture.isReady());

  auto next = filter_->object(1, 0, 2, makeHalfWindow(), noExtensions());
  ASSERT_TRUE(next.hasError());
  EXPECT_EQ(next.error().code, MoQPublishError::WRITE_ERROR);
  exec_.drain();
}

TEST_F(FetchCrossExecFilterTest, EndOfUnknownRangeEnqueued) {
  filter_->object(1, 0, 0, nullptr, noExtensions(), false, false);
  filter_->endOfUnknownRange(1, 1, false);
  filter_->endOfFetch();

  InSequence seq;
  EXPECT_CALL(*inner_, object(1, 0, 0, _, _, false, false)).Times(1);
  EXPECT_CALL(*inner_, endOfUnknownRange(1, 1, false)).Times(1);
  EXPECT_CALL(*inner_, endOfFetch()).Times(1);
  exec_.drain();
}

// finSubgroup=true is the terminal signal: the subgroup must clean up without
// a separate reset() even if the caller drops its ref immediately after.
// Run under ASan to catch use-after-free in the [this] lambda path.
TEST_F(CrossExecFilterTest, SubgroupObjectFinSubgroupIsTerminal) {
  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  subFilter->object(0, nullptr, noExtensions(), true);
  subFilter.reset(); // drop external ref; selfGuard_ keeps it alive until drain

  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, object(0, _, _, true)).Times(1);
  exec_.drain();
}

// If the inner's beginSubgroup fails, queued data lambdas see !downstream_
// and clean up via deactivate(). The error is scoped to the subgroup; the
// parent CrossExecFilter remains open for new beginSubgroup/objectStream calls.
TEST_F(CrossExecFilterTest, BeginSubgroupInnerFailureCleansUp) {
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::Code::WRITE_ERROR))));

  auto subResult = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(subResult.hasValue());
  auto subFilter = subResult.value();

  // Queue a data call before the setup lambda runs; it will see !downstream_.
  EXPECT_CALL(*innerSubgroup_, object(_, _, _, _)).Times(0);
  subFilter->object(0, nullptr, noExtensions(), false);
  subFilter->reset(ResetStreamErrorCode::CANCELLED); // required terminal call
  subFilter.reset();

  exec_.drain();

  // Failure is scoped to the subgroup; the parent track is still open.
  EXPECT_CALL(*innerTrack_, objectStream(_, _, _)).Times(1);
  auto result = filter_->objectStream(makeHeader(), nullptr);
  EXPECT_TRUE(result.hasValue());
  exec_.drain(); // drain the objectStream lambda before filter_ is destroyed
}

// UAF regression test: when beginSubgroup inner fails, closeWithError() on
// the subFilter drops selfGuard_ immediately while multiple [this]-capturing
// lambdas are still queued. Without the deferred-release fix, accessing
// this->downstream_ in the object and checkpoint lambdas is heap-use-after-free.
// Run under ASan to catch the UAF.
TEST_F(CrossExecFilterTest, SubgroupSetupFailureUAFOnMultipleQueuedLambdas) {
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::Code::WRITE_ERROR))));

  auto r = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(r.hasValue());
  auto subFilter = std::move(r.value()); // move out so r holds null — no extra ref

  // Two lambdas queued that capture [this]. Both see !downstream_ after setup
  // fails; neither should be called on inner.
  EXPECT_CALL(*innerSubgroup_, object(_, _, _, _)).Times(0);
  EXPECT_CALL(*innerSubgroup_, checkpoint()).Times(0);
  subFilter->object(0, nullptr, noExtensions(), false);
  subFilter->checkpoint();
  subFilter->reset(ResetStreamErrorCode::CANCELLED); // required terminal call
  subFilter.reset(); // drop external ref; selfGuard_ keeps object alive until reset lambda runs

  exec_.drain();
}

// UAF regression test: a non-terminal beginObject error calls closeWithError(),
// dropping selfGuard_ immediately while the queued objectPayload lambda still
// captures [this]. Without the fix, objectPayload accesses freed memory.
// Run under ASan to catch the UAF.
TEST_F(CrossExecFilterTest, SubgroupBeginObjectErrorUAFOnQueuedObjectPayload) {
  EXPECT_CALL(*innerTrack_, beginSubgroup(_, _, _, _)).Times(1);
  EXPECT_CALL(*innerSubgroup_, beginObject(0, 10, _, _))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::Code::WRITE_ERROR))));
  EXPECT_CALL(*innerSubgroup_, objectPayload(_, _)).Times(0);

  auto r = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(r.hasValue());
  auto subFilter = std::move(r.value()); // move out so r holds null — no extra ref

  subFilter->beginObject(0, 10, nullptr, noExtensions());
  subFilter->objectPayload(nullptr, true); // lambda captures [this]; will UAF without fix
  subFilter.reset(); // drop external ref; only selfGuard_ + setup-lambda-capture keep object alive

  // Buggy: beginObject lambda errors → closeWithError() → deactivate() →
  // selfGuard_.reset() → freed. The objectPayload lambda then accesses
  // this->downstream_ on freed memory.
  exec_.drain();
}

// UAF regression test: a non-terminal object() error calls closeWithError(),
// dropping selfGuard_ immediately while the queued terminal object lambda still
// captures [this]. Without the fix, the second lambda accesses freed memory.
// Run under ASan to catch the UAF.
TEST_F(FetchCrossExecFilterTest, NonTerminalObjectErrorUAFOnQueuedTerminalLambda) {
  EXPECT_CALL(*inner_, object(1, 0, 0, _, _, false, false))
      .WillOnce(Return(folly::makeUnexpected(MoQPublishError(MoQPublishError::Code::WRITE_ERROR))));
  EXPECT_CALL(*inner_, object(1, 0, 1, _, _, true, false)).Times(0);

  filter_->object(1, 0, 0, nullptr, noExtensions(), false, false);
  filter_->object(1, 0, 1, nullptr, noExtensions(), true, false);
  filter_.reset(); // drop external ref; only selfGuard_ keeps object alive

  // Buggy: first object lambda errors → closeWithError() → deactivate() →
  // selfGuard_.reset() → freed. The second object lambda then accesses
  // this->downstream_ on freed memory.
  exec_.drain();
}

// ~FetchWriteback (MoqxCache.cpp:939) erases from fetchesInProgress, unpins the
// group and touches the LRU, so it has to be released on the executor that owns
// the cache. selfGuard_ does not give that: the filter has a second, independent
// owner in the upstream session's fetch state (MoQSession.cpp:2334), dropped on
// the session's io thread with no ordering against deactivate(). Whichever drop
// is last runs ~FetchCrossExecFilter, and downstream_ is released there.
TEST(FetchCrossExecFilterLifetimeTest, DownstreamReleasedOnTargetExecutor) {
  folly::ManualExecutor relayExec;
  std::thread::id releaseThread;

  auto downstream = std::shared_ptr<NiceMock<MockFetchConsumer>>(
      new NiceMock<MockFetchConsumer>(),
      [&releaseThread](NiceMock<MockFetchConsumer>* p) {
        releaseThread = std::this_thread::get_id();
        delete p;
      }
  );

  auto filter = FetchCrossExecFilter::create(&relayExec, downstream);
  auto sessionRef = filter; // the ref MoQSession keeps in its fetch state
  filter.reset();
  downstream.reset(); // filter->downstream_ is now the only owner

  // Terminal call: its lambda runs on relayExec and releases selfGuard_,
  // leaving the session holding the last ref.
  sessionRef->reset(ResetStreamErrorCode::CANCELLED);
  relayExec.drain();

  std::thread sessionThread([&sessionRef] { sessionRef.reset(); });
  sessionThread.join();
  relayExec.drain();

  EXPECT_EQ(releaseThread, std::this_thread::get_id());
}

// The subgroup counterpart of the test above (#787, #789). The session calls
// endOfSubgroup() and then drops its ref on its io thread. If the relay runs the
// endOfSubgroup lambda first, the session's drop is the last one. downstream_
// must still be released on the relay, because ~SubgroupWriteback edits the
// cache LRU.
TEST(CrossExecSubgroupFilterLifetimeTest, DownstreamReleasedOnTargetExecutor) {
  folly::ManualExecutor relayExec;
  std::thread::id releaseThread;

  auto innerSubgroup = std::shared_ptr<NiceMock<MockSubgroupConsumer>>(
      new NiceMock<MockSubgroupConsumer>(),
      [&releaseThread](NiceMock<MockSubgroupConsumer>* p) {
        releaseThread = std::this_thread::get_id();
        delete p;
      }
  );
  ON_CALL(*innerSubgroup, endOfSubgroup())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  auto innerTrack = std::make_shared<NiceMock<MockTrackConsumer>>();
  // Return() would keep a copy; moving out leaves downstream_ the only owner.
  EXPECT_CALL(*innerTrack, beginSubgroup(_, _, _, _)).WillOnce([&innerSubgroup](auto&&...) {
    return folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(
        std::move(innerSubgroup)
    );
  });

  auto filter = CrossExecFilter::create(&relayExec, innerTrack);
  auto r = filter->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(r.hasValue());
  auto sessionRef = std::move(r.value()); // the session's subgroupCallback_
  relayExec.drain();

  // The relay runs the endOfSubgroup lambda, releasing selfGuard_, before the
  // session drops its ref.
  ASSERT_TRUE(sessionRef->endOfSubgroup().hasValue());
  relayExec.drain();

  std::thread sessionThread([&sessionRef] { sessionRef.reset(); });
  sessionThread.join();
  relayExec.drain();

  EXPECT_EQ(releaseThread, std::this_thread::get_id());
}

// ---- CrossExecFilter lifetime ----

// UAF regression tests: unlike its siblings, CrossExecFilter has no selfGuard_,
// so the owner's ref is all that keeps it alive — and the owner may drop it from
// an executor other than targetExec_, which the FIFO deferred-release protocol
// does not cover. MoQForwarder::removeSubscriberOnError() does exactly that to
// the relay-chain filter (MoqxRelay.cpp:2034) while a beginSubgroup lambda is
// still queued, leaving CrossExecFilter.cpp:239 reading freed memory.
// Times(1) states the contract a fix must keep: a call accepted before the last
// ref dropped still reaches the inner consumer. Run under ASan to catch the UAF.
TEST_F(CrossExecFilterTest, FilterDestroyedWithQueuedBeginSubgroupUAF) {
  auto r = filter_->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(r.hasValue());
  auto subFilter = std::move(r.value()); // move out so r holds null — no extra ref

  // The owner drops its ref from another executor; nothing defers the
  // destruction to exec_, so the queued lambda is left with a dangling `this`.
  filter_.reset();

  EXPECT_CALL(*innerTrack_, beginSubgroup(1, 0, 128, _)).Times(1);
  subFilter->reset(ResetStreamErrorCode::CANCELLED); // required terminal call
  exec_.drain();
}

TEST_F(CrossExecFilterTest, FilterDestroyedWithQueuedObjectStreamUAF) {
  auto hdr = makeHeader(2, 0, 5);
  auto result = filter_->objectStream(hdr, nullptr, false);
  EXPECT_TRUE(result.hasValue());

  filter_.reset();

  EXPECT_CALL(*innerTrack_, objectStream(hdr, _, false)).Times(1);
  exec_.drain();
}

// The same defect driven entirely through the real MoQForwarder API, no manual
// reset(): removing the channel subscriber without a PublishDone makes
// removeSubscriberIt skip the publishDone that would have anchored the filter
// via shared_from_this() and erases the subscriber map entry — dropping the
// forwarder's only ref inline, on the publisher's executor, while the
// beginSubgroup lambda is still queued on the filter's target executor.
TEST(CrossExecFilterForwarderTest, ChannelSubscriberRemovedWithQueuedBeginSubgroupUAF) {
  folly::ManualExecutor exec;
  auto inner = std::make_shared<NiceMock<MockTrackConsumer>>();
  auto innerSubgroup = std::make_shared<NiceMock<MockSubgroupConsumer>>();
  ON_CALL(*inner, beginSubgroup(_, _, _, _))
      .WillByDefault(Return(
          folly::makeExpected<MoQPublishError, std::shared_ptr<SubgroupConsumer>>(innerSubgroup)
      ));

  auto fwd = std::make_shared<MoQForwarder>(FullTrackName{TrackNamespace{{"ns"}}, "track"});
  auto channelId = MoQSession::makeSessionId();
  fwd->addSubscriber(channelId, /*forward=*/true, CrossExecFilter::create(&exec, inner));

  auto sub = fwd->beginSubgroup(1, 0, 128, {});
  ASSERT_TRUE(sub.hasValue());

  fwd->removeSubscriber(channelId, std::nullopt, "test");

  exec.drain();
}

} // namespace
