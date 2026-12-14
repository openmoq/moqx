/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/PublisherCrossExecFilter.h"

#include <folly/CancellationToken.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/ViaIfAsync.h>
#include <folly/coro/WithCancellation.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Baton.h>
#include <moxygen/test/Mocks.h>
#include <thread>

using namespace testing;
using namespace moxygen;
using namespace openmoq::moqx;

namespace {

class PublisherCrossExecFilterTest : public ::testing::Test {
protected:
  void SetUp() override {
    targetExec_ = std::make_shared<folly::CPUThreadPoolExecutor>(1);
    inner_ = std::make_shared<NiceMock<MockPublisher>>();
    filter_ = std::make_shared<PublisherCrossExecFilter>(targetExec_.get(), inner_);
  }

  // See SubscriberCrossExecFilterTest.
  void TearDown() override {
    filter_.reset();
    for (int i = 0; i < 2; ++i) {
      folly::Baton<> flushed;
      targetExec_->add([&flushed]() { flushed.post(); });
      flushed.wait();
    }
    targetExec_->join();
  }

  std::shared_ptr<folly::CPUThreadPoolExecutor> targetExec_;
  std::shared_ptr<NiceMock<MockPublisher>> inner_;
  std::shared_ptr<PublisherCrossExecFilter> filter_;
};

// ---- subscribe ----

TEST_F(PublisherCrossExecFilterTest, SubscribeForwardsToInner) {
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  EXPECT_CALL(*inner_, subscribe(_, _))
      .WillOnce(
          [handle](SubscribeRequest, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return folly::makeExpected<SubscribeError>(std::shared_ptr<SubscriptionHandle>(handle
            ));
          }
      );

  SubscribeRequest sub;
  sub.requestID = RequestID(1);
  auto result = folly::coro::blockingWait(filter_->subscribe(std::move(sub), nullptr));
  EXPECT_TRUE(result.hasValue());
}

TEST_F(PublisherCrossExecFilterTest, SubscribeCallsInnerOnTheTargetExecutor) {
  std::thread::id targetThread;
  folly::Baton<> recorded;
  targetExec_->add([&] {
    targetThread = std::this_thread::get_id();
    recorded.post();
  });
  recorded.wait();
  std::optional<std::thread::id> calledOn;
  EXPECT_CALL(*inner_, subscribe(_, _))
      .WillOnce([&](SubscribeRequest, std::shared_ptr<TrackConsumer>) {
        calledOn = std::this_thread::get_id();
        return folly::coro::makeTask<Publisher::SubscribeResult>(folly::makeUnexpected(
            SubscribeError{RequestID(1), SubscribeErrorCode::NOT_SUPPORTED, "nope"}
        ));
      });

  folly::coro::blockingWait(filter_->subscribe(SubscribeRequest{}, nullptr));
  EXPECT_EQ(calledOn, targetThread);
}

TEST_F(PublisherCrossExecFilterTest, SubscribeReturnsError) {
  EXPECT_CALL(*inner_, subscribe(_, _))
      .WillOnce(
          [](SubscribeRequest sub,
             std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return folly::makeUnexpected(
                SubscribeError{sub.requestID, SubscribeErrorCode::NOT_SUPPORTED, "nope"}
            );
          }
      );

  SubscribeRequest sub;
  sub.requestID = RequestID(2);
  auto result = folly::coro::blockingWait(filter_->subscribe(std::move(sub), nullptr));
  EXPECT_FALSE(result.hasValue());
  EXPECT_EQ(result.error().errorCode, SubscribeErrorCode::NOT_SUPPORTED);
}

// Same shape as FetchResumesAfterFilterDestroyed, on the subscribe path. The
// cancelled call returns the handle, which the caller ends; the inner handle is
// destroyed on targetExec_.
TEST_F(PublisherCrossExecFilterTest, SubscribeResumesAfterFilterDestroyed) {
  folly::EventBase evb;
  folly::Baton<> innerEntered;
  folly::Baton<> innerRelease;
  folly::CancellationSource cancelSource;
  std::thread::id targetThread;
  std::thread::id destroyedOn;
  EXPECT_CALL(*inner_, subscribe(_, _))
      .WillOnce(
          [&evb,
           &innerEntered,
           &innerRelease,
           &targetThread,
           &destroyedOn](SubscribeRequest, std::shared_ptr<TrackConsumer>)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            targetThread = std::this_thread::get_id();
            SubscribeOk ok;
            ok.requestID = RequestID(2);
            auto* mock = new NiceMock<MockSubscriptionHandle>(ok);
            EXPECT_CALL(*mock, unsubscribe(_));
            std::shared_ptr<SubscriptionHandle> handle(mock, [&destroyedOn](SubscriptionHandle* h) {
              destroyedOn = std::this_thread::get_id();
              delete h;
            });
            evb.runInEventBaseThread([&innerEntered]() { innerEntered.post(); });
            innerRelease.wait();
            co_return handle;
          }
      );

  SubscribeRequest sub;
  sub.requestID = RequestID(2);
  auto fut =
      folly::coro::co_withExecutor(
          folly::getKeepAliveToken(&evb),
          folly::coro::co_withCancellation(
              cancelSource.getToken(),
              filter_->subscribe(std::move(sub), std::make_shared<NiceMock<MockTrackConsumer>>())
          )
      )
          .start();

  while (!innerEntered.ready()) {
    evb.loopOnce();
  }

  cancelSource.requestCancellation();
  filter_.reset();
  innerRelease.post();

  auto result = std::move(fut).via(&evb).getVia(&evb);
  ASSERT_TRUE(result.hasValue());
  result.value()->unsubscribe(ResetStreamErrorCode::CANCELLED);
  result.value().reset();

  folly::Baton<> flushed;
  targetExec_->add([&flushed]() { flushed.post(); });
  flushed.wait();
  EXPECT_EQ(destroyedOn, targetThread);
}

// ---- trackStatus ----

TEST_F(PublisherCrossExecFilterTest, TrackStatusForwardsToInner) {
  EXPECT_CALL(*inner_, trackStatus(_))
      .WillOnce([](TrackStatus ts) -> folly::coro::Task<Publisher::TrackStatusResult> {
        TrackStatusOk ok;
        ok.requestID = ts.requestID;
        co_return folly::makeExpected<TrackStatusError>(std::move(ok));
      });

  TrackStatus ts;
  ts.requestID = RequestID(3);
  auto result = folly::coro::blockingWait(filter_->trackStatus(std::move(ts)));
  EXPECT_TRUE(result.hasValue());
}

TEST_F(PublisherCrossExecFilterTest, TrackStatusReturnsError) {
  EXPECT_CALL(*inner_, trackStatus(_))
      .WillOnce([](TrackStatus ts) -> folly::coro::Task<Publisher::TrackStatusResult> {
        co_return folly::makeUnexpected(
            TrackStatusError{ts.requestID, TrackStatusErrorCode::NOT_SUPPORTED, "nope"}
        );
      });

  TrackStatus ts;
  ts.requestID = RequestID(3);
  auto result = folly::coro::blockingWait(filter_->trackStatus(std::move(ts)));
  EXPECT_FALSE(result.hasValue());
  EXPECT_EQ(result.error().requestID, RequestID(3));
}

// ---- fetch ----

TEST_F(PublisherCrossExecFilterTest, FetchForwardsToInner) {
  EXPECT_CALL(*inner_, fetch(_, _))
      .WillOnce(
          [](Fetch, std::shared_ptr<FetchConsumer>) -> folly::coro::Task<Publisher::FetchResult> {
            co_return folly::makeUnexpected(
                FetchError{RequestID(4), FetchErrorCode::NOT_SUPPORTED, "nope"}
            );
          }
      );

  Fetch fetchReq;
  fetchReq.requestID = RequestID(4);
  auto result = folly::coro::blockingWait(filter_->fetch(std::move(fetchReq), nullptr));
  EXPECT_FALSE(result.hasValue());
  EXPECT_EQ(result.error().errorCode, FetchErrorCode::NOT_SUPPORTED);
}

TEST_F(PublisherCrossExecFilterTest, FetchErrorDoesNotCallEndOfFetch) {
  EXPECT_CALL(*inner_, fetch(_, _))
      .WillOnce(
          [](Fetch, std::shared_ptr<FetchConsumer>) -> folly::coro::Task<Publisher::FetchResult> {
            co_return folly::makeUnexpected(
                FetchError{RequestID(4), FetchErrorCode::NOT_SUPPORTED, "nope"}
            );
          }
      );

  auto fetchCallback = std::make_shared<StrictMock<MockFetchConsumer>>();
  // deactivate() releases selfGuard_ inline; endOfFetch must not be called.
  Fetch fetchReq;
  fetchReq.requestID = RequestID(4);
  auto result =
      folly::coro::blockingWait(filter_->fetch(std::move(fetchReq), std::move(fetchCallback)));
  EXPECT_FALSE(result.hasValue());
  EXPECT_EQ(result.error().errorCode, FetchErrorCode::NOT_SUPPORTED);
}

TEST_F(PublisherCrossExecFilterTest, FetchReturnsSuccess) {
  // Schedule on the EventBase so callerExec captured inside fetch() is the
  // EventBase (not blockingWait's internal ManualExecutor, which dies on return).
  // This keeps targetExec_ alive for the post-blockingWait endOfFetch drain.
  // Declared first so it outlives capturedConsumer, whose dtor posts to it.
  folly::EventBase evb;
  FetchOk ok;
  ok.requestID = RequestID(4);
  auto handle = std::make_shared<NiceMock<MockFetchHandle>>(ok);
  std::shared_ptr<FetchConsumer> capturedConsumer;
  EXPECT_CALL(*inner_, fetch(_, _))
      .WillOnce(
          [handle, &capturedConsumer](Fetch, std::shared_ptr<FetchConsumer> consumer)
              -> folly::coro::Task<Publisher::FetchResult> {
            capturedConsumer = std::move(consumer);
            co_return std::shared_ptr<Publisher::FetchHandle>(handle);
          }
      );

  auto fetchCallback = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchCallback, endOfFetch()).WillOnce([]() {
    return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
  });
  Fetch fetchReq;
  fetchReq.requestID = RequestID(4);
  auto result = folly::coro::blockingWait(
      folly::coro::co_withExecutor(
          folly::getKeepAliveToken(&evb),
          filter_->fetch(std::move(fetchReq), std::move(fetchCallback))
      ),
      &evb
  );
  ASSERT_TRUE(result.hasValue());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->fetchOk().requestID, RequestID(4));

  ASSERT_NE(capturedConsumer, nullptr);
  capturedConsumer->endOfFetch();
  evb.loopOnce();
}

// A closing session cancels, then drops the filter, while a fetch is still
// awaiting the inner publisher. The coroutine holds only a raw this, so ASan
// catches any member read after the await.
TEST_F(PublisherCrossExecFilterTest, FetchResumesAfterFilterDestroyed) {
  folly::EventBase evb;
  folly::Baton<> innerEntered;
  folly::Baton<> innerRelease;
  folly::CancellationSource cancelSource;
  FetchOk ok;
  ok.requestID = RequestID(4);
  auto handle = std::make_shared<NiceMock<MockFetchHandle>>(ok);
  std::shared_ptr<FetchConsumer> capturedConsumer;
  EXPECT_CALL(*inner_, fetch(_, _))
      .WillOnce(
          [handle, &evb, &innerEntered, &innerRelease, &capturedConsumer](
              Fetch,
              std::shared_ptr<FetchConsumer> consumer
          ) -> folly::coro::Task<Publisher::FetchResult> {
            capturedConsumer = std::move(consumer);
            // Wakes the loop below, so it never blocks on an empty EventBase.
            evb.runInEventBaseThread([&innerEntered]() { innerEntered.post(); });
            innerRelease.wait();
            co_return std::shared_ptr<Publisher::FetchHandle>(handle);
          }
      );

  auto fetchCallback = std::make_shared<NiceMock<MockFetchConsumer>>();
  EXPECT_CALL(*fetchCallback, endOfFetch()).WillOnce([]() {
    return folly::Expected<folly::Unit, MoQPublishError>(folly::unit);
  });

  Fetch fetchReq;
  fetchReq.requestID = RequestID(4);
  auto fut = folly::coro::co_withExecutor(
                 folly::getKeepAliveToken(&evb),
                 folly::coro::co_withCancellation(
                     cancelSource.getToken(),
                     filter_->fetch(std::move(fetchReq), fetchCallback)
                 )
  )
                 .start();

  // First pass starts the coroutine, which suspends on the inner fetch; the
  // next blocks until the inner reports it is running on targetExec_.
  while (!innerEntered.ready()) {
    evb.loopOnce();
  }

  // MoQSession::cleanup's order: request cancellation, then release the filter.
  cancelSource.requestCancellation();
  filter_.reset();
  innerRelease.post();

  auto result = std::move(fut).via(&evb).getVia(&evb);
  ASSERT_TRUE(result.hasValue());
  EXPECT_CALL(*handle, fetchCancel(_));
  result.value()->fetchCancel(ResetStreamErrorCode::CANCELLED);
  folly::Baton<> cancelled;
  targetExec_->add([&cancelled]() { cancelled.post(); });
  cancelled.wait();

  // The wrapper holds selfGuard_ until the fetch terminates; without this it
  // outlives the test and LeakSanitizer reports it.
  ASSERT_NE(capturedConsumer, nullptr);
  capturedConsumer->endOfFetch();
  evb.loopOnce();
}

// ---- subscribeNamespace ----

TEST_F(PublisherCrossExecFilterTest, SubscribeNamespaceForwardsToInner) {
  EXPECT_CALL(*inner_, subscribeNamespace(_, _))
      .WillOnce(
          [](SubscribeNamespace subAnn, std::shared_ptr<Publisher::NamespacePublishHandle>)
              -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            co_return folly::makeUnexpected(SubscribeNamespaceError{
                subAnn.requestID,
                SubscribeNamespaceErrorCode::NOT_SUPPORTED,
                "nope"
            });
          }
      );

  SubscribeNamespace subAnn;
  subAnn.requestID = RequestID(5);
  auto result = folly::coro::blockingWait(filter_->subscribeNamespace(std::move(subAnn), nullptr));
  EXPECT_FALSE(result.hasValue());
}

TEST_F(PublisherCrossExecFilterTest, SubscribeNamespaceReturnsSuccess) {
  auto handle = std::make_shared<NiceMock<MockSubscribeNamespaceHandle>>(
      SubscribeNamespaceOk{.requestID = RequestID(5)}
  );
  EXPECT_CALL(*inner_, subscribeNamespace(_, _))
      .WillOnce(
          [handle](SubscribeNamespace, std::shared_ptr<Publisher::NamespacePublishHandle>)
              -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            co_return folly::makeExpected<SubscribeNamespaceError>(
                std::shared_ptr<Publisher::SubscribeNamespaceHandle>(handle)
            );
          }
      );

  SubscribeNamespace subAnn;
  subAnn.requestID = RequestID(5);
  auto result = folly::coro::blockingWait(filter_->subscribeNamespace(std::move(subAnn), nullptr));
  ASSERT_TRUE(result.hasValue());
  ASSERT_NE(result.value(), nullptr);
  EXPECT_EQ(result.value()->subscribeNamespaceOk().requestID, RequestID(5));
}

TEST_F(PublisherCrossExecFilterTest, UnsubscribeNamespaceRunsOnTheTargetExecutor) {
  auto handle = std::make_shared<NiceMock<MockSubscribeNamespaceHandle>>(
      SubscribeNamespaceOk{.requestID = RequestID(5)}
  );
  EXPECT_CALL(*inner_, subscribeNamespace(_, _))
      .WillOnce(
          [handle](SubscribeNamespace, std::shared_ptr<Publisher::NamespacePublishHandle>)
              -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            co_return folly::makeExpected<SubscribeNamespaceError>(
                std::shared_ptr<Publisher::SubscribeNamespaceHandle>(handle)
            );
          }
      );
  std::thread::id targetThread;
  folly::Baton<> recorded;
  targetExec_->add([&] {
    targetThread = std::this_thread::get_id();
    recorded.post();
  });
  recorded.wait();
  std::optional<std::thread::id> unsubscribedOn;
  folly::Baton<> unsubscribed;
  EXPECT_CALL(*handle, unsubscribeNamespace(_)).WillOnce([&] {
    unsubscribedOn = std::this_thread::get_id();
    unsubscribed.post();
  });

  auto result =
      folly::coro::blockingWait(filter_->subscribeNamespace(SubscribeNamespace{}, nullptr));
  ASSERT_TRUE(result.hasValue());
  ASSERT_NE(result.value(), handle) << "the filter wraps the inner handle";
  EXPECT_EQ(result.value()->subscribeNamespaceOk().requestID, RequestID(5));
  result.value()->unsubscribeNamespace();
  ASSERT_TRUE(unsubscribed.try_wait_for(std::chrono::seconds(5)));
  EXPECT_EQ(unsubscribedOn, targetThread);
}

// ---- goaway ----

TEST_F(PublisherCrossExecFilterTest, GoawayEnqueued) {
  folly::ManualExecutor manualExec;
  auto filter = std::make_shared<PublisherCrossExecFilter>(&manualExec, inner_);

  EXPECT_CALL(*inner_, goaway(_)).Times(0);
  filter->goaway(Goaway{});

  EXPECT_CALL(*inner_, goaway(_)).Times(1);
  manualExec.drain();
}

} // namespace
