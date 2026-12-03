/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/ServiceAdmission.h"

#include <folly/coro/BlockingWait.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/test/Mocks.h>

#include <barrier>
#include <thread>

using namespace moxygen;
using namespace openmoq::moqx;
using namespace testing;

namespace {

TEST(ServiceAdmissionTest, DrainIsPermanentAndCountsIdleAcceptedSessions) {
  ServiceAdmission admission;
  EXPECT_FALSE(admission.status().draining);
  ASSERT_TRUE(admission.accept(SessionId(1)));
  ASSERT_TRUE(admission.accept(SessionId(2)));
  auto status = admission.beginDrain();
  EXPECT_TRUE(status.draining);
  EXPECT_EQ(status.admittedSessions, 2);
  EXPECT_FALSE(admission.accept(SessionId(3)));
  EXPECT_EQ(admission.beginDrain().admittedSessions, 2);
  // End callbacks for rejected or already ended sessions do not decrement the count.
  admission.end(SessionId(3));
  admission.end(SessionId(1));
  admission.end(SessionId(1));
  EXPECT_EQ(admission.status().admittedSessions, 1);
  admission.end(SessionId(2));
  EXPECT_EQ(admission.status().admittedSessions, 0);
  EXPECT_TRUE(admission.status().draining);
  EXPECT_FALSE(admission.accept(SessionId(4)));
}

TEST(ServiceAdmissionTest, ConcurrentSetupIsEitherCountedOrRefused) {
  for (size_t attempt = 0; attempt < 64; ++attempt) {
    ServiceAdmission admission;
    std::barrier start(2);
    bool accepted = false;
    std::thread setup([&] {
      start.arrive_and_wait();
      accepted = admission.accept(SessionId(1));
    });
    start.arrive_and_wait();
    auto atDrain = admission.beginDrain();
    setup.join();
    EXPECT_EQ(atDrain.admittedSessions, accepted ? 1 : 0);
    EXPECT_EQ(admission.status().admittedSessions, accepted ? 1 : 0);
    EXPECT_FALSE(admission.accept(SessionId(2)));
  }
}

class AdmissionFiltersTest : public Test {
protected:
  void checkRequests(RequestErrorCode expected) {
    auto check = [&](auto result, uint64_t id) {
      ASSERT_TRUE(result.hasError());
      EXPECT_EQ(result.error().errorCode, expected);
      EXPECT_EQ(result.error().requestID, RequestID(id));
      if (expected == RequestErrorCode::INTERNAL_ERROR) {
        EXPECT_EQ(result.error().reasonPhrase, "Service is draining");
      }
    };
    SubscribeRequest sub;
    sub.requestID = RequestID(1);
    check(folly::coro::blockingWait(publisher_.subscribe(std::move(sub), nullptr)), 1);
    Fetch fetch;
    fetch.requestID = RequestID(2);
    check(folly::coro::blockingWait(publisher_.fetch(std::move(fetch), nullptr)), 2);
    SubscribeNamespace subNs;
    subNs.requestID = RequestID(3);
    check(folly::coro::blockingWait(publisher_.subscribeNamespace(std::move(subNs), nullptr)), 3);
    SubscribeTracks subTracks;
    subTracks.requestID = RequestID(4);
    check(folly::coro::blockingWait(publisher_.subscribeTracks(std::move(subTracks), nullptr)), 4);
    TrackStatus status;
    status.requestID = RequestID(5);
    check(folly::coro::blockingWait(publisher_.trackStatus(std::move(status))), 5);
    PublishNamespace pubNs;
    pubNs.requestID = RequestID(6);
    check(folly::coro::blockingWait(subscriber_.publishNamespace(std::move(pubNs), nullptr)), 6);
    PublishRequest pub;
    pub.requestID = RequestID(7);
    check(subscriber_.publish(std::move(pub), nullptr), 7);
  }

  std::shared_ptr<ServiceAdmission> admission_ = std::make_shared<ServiceAdmission>();
  std::shared_ptr<StrictMock<MockPublisher>> innerPublisher_ =
      std::make_shared<StrictMock<MockPublisher>>();
  std::shared_ptr<StrictMock<MockSubscriber>> innerSubscriber_ =
      std::make_shared<StrictMock<MockSubscriber>>();
  AdmissionPublisherFilter publisher_{innerPublisher_, admission_};
  AdmissionSubscriberFilter subscriber_{innerSubscriber_, admission_};
};

TEST_F(AdmissionFiltersTest, AllNewRequestsReachRelayBeforeDrainAndAreRefusedAfter) {
  auto reject = [](RequestID id) {
    return folly::makeUnexpected(RequestError{id, RequestErrorCode::NOT_SUPPORTED, "inner"});
  };
  EXPECT_CALL(*innerPublisher_, subscribe(_, _)).WillOnce([&](SubscribeRequest req, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(reject(req.requestID));
  });
  EXPECT_CALL(*innerPublisher_, fetch(_, _)).WillOnce([&](Fetch req, auto) {
    return folly::coro::makeTask<Publisher::FetchResult>(reject(req.requestID));
  });
  EXPECT_CALL(*innerPublisher_, subscribeNamespace(_, _))
      .WillOnce([&](SubscribeNamespace req, auto) {
        return folly::coro::makeTask<Publisher::SubscribeNamespaceResult>(reject(req.requestID));
      });
  EXPECT_CALL(*innerPublisher_, subscribeTracks(_, _)).WillOnce([&](SubscribeTracks req, auto) {
    return folly::coro::makeTask<Publisher::SubscribeTracksResult>(reject(req.requestID));
  });
  EXPECT_CALL(*innerPublisher_, trackStatus(_)).WillOnce([&](TrackStatus req) {
    return folly::coro::makeTask<Publisher::TrackStatusResult>(reject(req.requestID));
  });
  EXPECT_CALL(*innerSubscriber_, publishNamespace(_, _)).WillOnce([&](PublishNamespace req, auto) {
    return folly::coro::makeTask<Subscriber::PublishNamespaceResult>(reject(req.requestID));
  });
  EXPECT_CALL(*innerSubscriber_, publish(_, _))
      .WillOnce([&](PublishRequest req, auto) -> Subscriber::PublishResult {
        return reject(req.requestID);
      });
  checkRequests(RequestErrorCode::NOT_SUPPORTED);
  admission_->beginDrain();
  checkRequests(RequestErrorCode::INTERNAL_ERROR);
}

TEST_F(AdmissionFiltersTest, AcceptedSubscriptionCanUpdateAndUnsubscribeDuringDrain) {
  auto handle = std::make_shared<StrictMock<MockSubscriptionHandle>>(SubscribeOk{});
  EXPECT_CALL(*innerPublisher_, subscribe(_, _)).WillOnce([handle](auto, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        std::shared_ptr<SubscriptionHandle>(handle)
    );
  });
  auto result = folly::coro::blockingWait(publisher_.subscribe(SubscribeRequest{}, nullptr));
  ASSERT_TRUE(result.hasValue());
  admission_->beginDrain();
  EXPECT_CALL(*handle, requestUpdateCalled(_));
  EXPECT_CALL(*handle, requestUpdateResult()).WillOnce(Return(RequestOk{}));
  EXPECT_CALL(*handle, unsubscribe(ResetStreamErrorCode::CANCELLED));
  EXPECT_TRUE(folly::coro::blockingWait(result.value()->requestUpdate(RequestUpdate{})).hasValue());
  result.value()->unsubscribe();
}

TEST_F(AdmissionFiltersTest, AcceptedPublicationContinuesMediaAndCompletionDuringDrain) {
  auto consumer = std::make_shared<StrictMock<MockTrackConsumer>>();
  EXPECT_CALL(*innerSubscriber_, publish(_, _))
      .WillOnce([consumer](auto, auto) -> Subscriber::PublishResult {
        return Subscriber::PublishConsumerAndReplyTask{
            consumer,
            folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(PublishOk{})
        };
      });
  auto result = subscriber_.publish(PublishRequest{}, nullptr);
  ASSERT_TRUE(result.hasValue());
  // The asynchronous reply may itself finish after admission has closed.
  admission_->beginDrain();
  ASSERT_TRUE(folly::coro::blockingWait(std::move(result->reply)).hasValue());
  EXPECT_CALL(*consumer, objectStream(_, _, _))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_CALL(*consumer, publishDone(_))
      .WillOnce(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_TRUE(result->consumer->objectStream(ObjectHeader{0, 0, 0}, nullptr, false).hasValue());
  EXPECT_TRUE(result->consumer->publishDone(PublishDone{}).hasValue());
}

} // namespace
