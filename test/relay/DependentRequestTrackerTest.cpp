/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/DependentRequestTracker.h"

#include <folly/coro/BlockingWait.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/test/Mocks.h>

using namespace moxygen;
using namespace openmoq::moqx;
using testing::_;
using testing::NiceMock;

namespace {

const TrackNamespace kLive{{"live"}};
const FullTrackName kVideo{TrackNamespace{{"live", "cam"}}, "video"};

class DependentRequestTrackerTest : public testing::Test {
protected:
  struct Sent {
    std::shared_ptr<NiceMock<MockSubscriptionHandle>> handle;
    std::shared_ptr<NiceMock<MockTrackConsumer>> consumer;
    Publisher::SubscribeResult result;
  };

  static std::shared_ptr<NiceMock<MockSubscriptionHandle>> makeHandle() {
    SubscribeOk ok;
    ok.requestID = RequestID(3);
    return std::make_shared<NiceMock<MockSubscriptionHandle>>(ok);
  }

  // `sent` is set when the SUBSCRIBE goes out.
  folly::coro::Task<Publisher::SubscribeResult>
  subscribe(const FullTrackName& ftn, const Sent& child, bool* sent = nullptr) {
    return depTracker_->sendSubscribe(
        ftn,
        child.consumer,
        folly::coro::co_invoke(
            [handle = child.handle, sent]() -> folly::coro::Task<Publisher::SubscribeResult> {
              if (sent) {
                *sent = true;
              }
              co_return handle;
            }
        )
    );
  }

  Sent subscribeNow(const FullTrackName& ftn) {
    Sent child{makeHandle(), std::make_shared<NiceMock<MockTrackConsumer>>(), {}};
    child.result = folly::coro::blockingWait(subscribe(ftn, child));
    return child;
  }

  Subscriber::PublishResult publish(
      const FullTrackName& ftn,
      const std::shared_ptr<Publisher::SubscriptionHandle>& handle,
      const std::shared_ptr<TrackConsumer>& consumer,
      bool* sent = nullptr
  ) {
    return depTracker_->sendPublish(ftn, handle, [&]() -> Subscriber::PublishResult {
      if (sent) {
        *sent = true;
      }
      return Subscriber::PublishConsumerAndReplyTask{
          consumer,
          folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(PublishOk{})
      };
    });
  }

  static void expectEnded(const Sent& child, PublishDoneStatusCode code) {
    testing::InSequence order;
    EXPECT_CALL(*child.handle, unsubscribe(_));
    EXPECT_CALL(*child.consumer, publishDone(testing::Field(&PublishDone::statusCode, code)))
        .WillOnce(testing::Return(folly::unit));
  }

  static void expectLive(const Sent& child) {
    EXPECT_CALL(*child.handle, unsubscribe(_)).Times(0);
    EXPECT_CALL(*child.consumer, publishDone(_)).Times(0);
  }

  std::shared_ptr<DependentRequestTracker> depTracker_ =
      std::make_shared<DependentRequestTracker>();
};

TEST_F(DependentRequestTrackerTest, RevokingAParentEndsTheSubscribeUnderIt) {
  auto parent = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  auto child = subscribeNow(kVideo);
  ASSERT_TRUE(child.result.hasValue());
  expectEnded(child, PublishDoneStatusCode::INTERNAL_ERROR);
  parent->revoke();
}

TEST_F(DependentRequestTrackerTest, RevokingAParentEndsThePublishUnderIt) {
  auto parent = depTracker_->addParent(ChildRequest::Type::Publish, kLive);
  Sent child{makeHandle(), std::make_shared<NiceMock<MockTrackConsumer>>(), {}};
  ASSERT_TRUE(publish(kVideo, child.handle, child.consumer).hasValue());
  expectEnded(child, PublishDoneStatusCode::EXPIRED);
  parent->revoke();
}

TEST_F(DependentRequestTrackerTest, RevokingAParentLeavesTheOtherTypeAlone) {
  auto subscribeParent = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  auto publishParent = depTracker_->addParent(ChildRequest::Type::Publish, kLive);
  auto child = subscribeNow(kVideo);
  expectLive(child);
  publishParent->revoke();
}

TEST_F(DependentRequestTrackerTest, AReannouncedNamespaceKeepsTheChild) {
  auto first = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  auto child = subscribeNow(kVideo);
  auto second = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  expectLive(child);
  first->revoke();
}

TEST_F(DependentRequestTrackerTest, AWiderParentKeepsTheChild) {
  auto narrow = depTracker_->addParent(ChildRequest::Type::Subscribe, kVideo.trackNamespace);
  auto child = subscribeNow(kVideo);
  auto wide = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  expectLive(child);
  narrow->revoke();
}

// The child moves to the parent that kept it, and ends when that one is revoked too.
TEST_F(DependentRequestTrackerTest, AChildEndsWithTheParentItMovedTo) {
  auto first = depTracker_->addParent(ChildRequest::Type::Subscribe, kVideo.trackNamespace);
  auto child = subscribeNow(kVideo);
  auto second = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  first->revoke();
  expectEnded(child, PublishDoneStatusCode::INTERNAL_ERROR);
  second->revoke();
}

// PUBLISH_NAMESPACE_DONE leaves the subscriptions under it in place.
TEST_F(DependentRequestTrackerTest, ADoneParentReleasesItsChildrenAndAdmitsNoMore) {
  auto finished = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  auto child = subscribeNow(kVideo);
  expectLive(child);
  finished->done();

  Sent late{makeHandle(), std::make_shared<NiceMock<MockTrackConsumer>>(), {}};
  bool sent = false;
  EXPECT_TRUE(folly::coro::blockingWait(subscribe(kVideo, late, &sent)).hasError());
  EXPECT_FALSE(sent);
}

// A repeated PUBLISH_NAMESPACE replaces the first: its token now bounds the first's subscriptions.
TEST_F(DependentRequestTrackerTest, ADoneParentsChildEndsWithTheParentThatCoversIt) {
  auto first = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  auto child = subscribeNow(kVideo);
  auto second = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  first->done();
  expectEnded(child, PublishDoneStatusCode::INTERNAL_ERROR);
  second->revoke();
}

// A finished parent does not keep a child of another parent alive.
TEST_F(DependentRequestTrackerTest, ADoneParentDoesNotTakeInARevokedParentsChild) {
  auto finished = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  finished->done();
  auto narrow = depTracker_->addParent(ChildRequest::Type::Subscribe, kVideo.trackNamespace);
  auto child = subscribeNow(kVideo);
  expectEnded(child, PublishDoneStatusCode::INTERNAL_ERROR);
  narrow->revoke();
}

TEST_F(DependentRequestTrackerTest, DestroyingAParentMarksItDone) {
  auto parent = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  parent.reset();
  Sent child{makeHandle(), std::make_shared<NiceMock<MockTrackConsumer>>(), {}};
  EXPECT_TRUE(folly::coro::blockingWait(subscribe(kVideo, child)).hasError());
}

TEST_F(DependentRequestTrackerTest, ASubscribeRevokedInFlightIsUnsubscribedAndFails) {
  auto parent = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  Sent child{makeHandle(), std::make_shared<NiceMock<MockTrackConsumer>>(), {}};
  auto pending = subscribe(kVideo, child);
  parent->revoke();
  EXPECT_CALL(*child.handle, unsubscribe(_));
  EXPECT_CALL(*child.consumer, publishDone(_)).Times(0);
  auto result = folly::coro::blockingWait(std::move(pending));
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().requestID, RequestID(3));
}

// Includes a child the relay sent before the parent's end reached it.
TEST_F(DependentRequestTrackerTest, AChildWithoutAnActiveParentIsRefused) {
  Sent child{makeHandle(), std::make_shared<NiceMock<MockTrackConsumer>>(), {}};
  bool sent = false;
  EXPECT_TRUE(folly::coro::blockingWait(subscribe(kVideo, child, &sent)).hasError());
  EXPECT_FALSE(sent);

  auto revoked = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  revoked->revoke();
  EXPECT_TRUE(folly::coro::blockingWait(subscribe(kVideo, child, &sent)).hasError());
  EXPECT_FALSE(sent);

  auto other = depTracker_->addParent(ChildRequest::Type::Publish, TrackNamespace{{"other"}});
  bool published = false;
  EXPECT_TRUE(publish(kVideo, child.handle, child.consumer, &published).hasError());
  EXPECT_FALSE(published);
}

TEST_F(DependentRequestTrackerTest, AnExemptSessionSendsEveryChild) {
  depTracker_->exemptPeerSession();
  auto child = subscribeNow(kVideo);
  EXPECT_TRUE(child.result.hasValue());
  bool published = false;
  EXPECT_TRUE(publish(kVideo, child.handle, child.consumer, &published).hasValue());
  EXPECT_TRUE(published);
}

TEST_F(DependentRequestTrackerTest, AChildThatEndedIsNotEndedAgain) {
  auto parent = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  auto child = subscribeNow(kVideo);
  child.result.value().reset();
  auto handle = std::exchange(child.handle, nullptr);
  handle.reset();
  EXPECT_CALL(*child.consumer, publishDone(_)).Times(0);
  parent->revoke();
}

TEST_F(DependentRequestTrackerTest, ManyChildrenEndWithTheirParent) {
  auto parent = depTracker_->addParent(ChildRequest::Type::Subscribe, kLive);
  std::vector<Sent> children;
  for (int i = 0; i < 100; ++i) {
    children.push_back(subscribeNow(FullTrackName{kLive, "track" + std::to_string(i)}));
  }
  for (const auto& child : children) {
    expectEnded(child, PublishDoneStatusCode::INTERNAL_ERROR);
  }
  parent->revoke();
}

} // namespace
