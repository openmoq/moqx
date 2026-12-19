/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelay.h"
#include "mosh/MoshNode.h"
#include "mosh/TrackReader.h"
#include "mosh/TrackWriter.h"
#include "relay/Participant.h"
#include "relay/PlainRouteCodec.h"

#include <folly/coro/Task.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GTest.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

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

// The origin of an Announcements track behind a node's relay: SUBSCRIBE from the writer, and
// FETCH from the current group that the writer keeps.
class Origin : public Publisher {
public:
  Origin(TrackWriter& writer, folly::Executor* exec) : writer_(writer), exec_(exec) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    priorities.push_back(sub.priority);
    SubscribeResult result = writer_.addSubscriber(makeSessionId(), sub, std::move(consumer));
    return folly::coro::makeTask<SubscribeResult>(std::move(result));
  }
  folly::coro::Task<FetchResult>
  fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) override {
    ++fetches;
    priorities.push_back(fetch.priority);
    return folly::coro::makeTask<FetchResult>(
        writer_.fetch(std::move(fetch), std::move(consumer), exec_)
    );
  }

  int fetches{0};
  // The subscriber priority of each SUBSCRIBE and FETCH, in arrival order.
  std::vector<uint8_t> priorities;

private:
  TrackWriter& writer_;
  folly::Executor* exec_;
};

// The node's relay in RelayExec mode on one EventBase, as MoshNode runs it, with a route to an
// origin and a reader that subscribes into it.
class NodeRelayTest : public ::testing::Test {
protected:
  NodeRelayTest() {
    relay_ = MoshNode::makeAnnouncementsRelay(exec_);
    origin_ = std::make_shared<Origin>(writer_, exec_.get());
    PublishNamespace pub;
    pub.requestID = RequestID(1);
    pub.trackNamespace = ftn_.trackNamespace;
    route_ = relay_->doPublishNamespace(std::move(pub), participant(origin_), nullptr);
  }

  ~NodeRelayTest() override {
    if (subscription_) {
      subscription_->unsubscribe();
    }
    subscription_.reset();
    reader_.reset();
    drive();
    route_.reset();
    relay_.reset();
    // The relay deletes its cache on the EventBase.
    drive();
  }

  Participant participant(std::shared_ptr<Publisher> publisher) {
    auto info = std::make_shared<ParticipantInfo>();
    info->sessionId = makeSessionId();
    info->version = kVersionDraft22;
    info->executor = exec_.get();
    info->routing = plainRouting({});
    return Participant(std::move(info), std::move(publisher), std::make_shared<Subscriber>());
  }

  template <typename T> T run(folly::coro::Task<T> task) {
    auto done = folly::coro::co_withExecutor(exec_.get(), std::move(task)).start();
    for (int i = 0; i < 1000 && !done.isReady(); ++i) {
      evb_.loopOnce(EVLOOP_NONBLOCK);
    }
    EXPECT_TRUE(done.isReady());
    return std::move(done).get();
  }

  void drive() {
    for (int i = 0; i < 20; ++i) {
      evb_.loopOnce(EVLOOP_NONBLOCK);
    }
  }

  void write(uint64_t object, bool snapshot) {
    writer_.write(0, 1, object, snapshot, folly::IOBuf::copyBuffer("x"));
  }

  // Subscribes with Relative Start 1 and a fill, as a node follows another node.
  void subscribe() {
    reader_ = makeTrackReader(
        exec_.get(),
        [this](ReceivedObject object) {
          seen.push_back({object.kind, object.group, object.subgroup, object.object});
        },
        [] {},
        /*awaitFill=*/true
    );
    auto sub = SubscribeRequest::make(
        ftn_,
        kMoshPriority,
        std::nullopt,
        true,
        LocationFilter::relativeStart(1)
    );
    sub.requestID = RequestID(2);
    sub.fill = FillParameters{};
    auto result =
        run(folly::coro::co_invoke([&]() -> folly::coro::Task<Publisher::SubscribeResult> {
          ParticipantScope scope(reader_participant_);
          co_return co_await relay_->subscribe(std::move(sub), reader_);
        }));
    ASSERT_TRUE(result.hasValue());
    subscription_ = std::move(result.value());
    if (!subscription_->subscribeOk().largest) {
      reader_->release();
    }
  }

  void refill() {
    reader_->awaitFill();
    RequestUpdate update;
    update.requestID = RequestID(3);
    update.fill = FillParameters{};
    auto result = run(
        folly::coro::co_invoke([&]() -> folly::coro::Task<SubscriptionHandle::RequestUpdateResult> {
          ParticipantScope scope(reader_participant_);
          co_return co_await subscription_->requestUpdate(std::move(update));
        })
    );
    ASSERT_TRUE(result.hasValue());
  }

  folly::EventBase evb_;
  std::shared_ptr<MoQFollyExecutorImpl> exec_ = std::make_shared<MoQFollyExecutorImpl>(&evb_);
  FullTrackName ftn_ = announcementsTrack({7, 1});
  TrackWriter writer_{ftn_, TrackWriter::History::CurrentGroup, [] {}};
  std::shared_ptr<Origin> origin_;
  std::shared_ptr<MoqxRelay> relay_;
  std::shared_ptr<Subscriber::PublishNamespaceHandle> route_;
  Participant reader_participant_ = participant(std::make_shared<Publisher>());
  std::shared_ptr<TrackReader> reader_;
  std::shared_ptr<SubscriptionHandle> subscription_;
  std::vector<Seen> seen;
};

TEST_F(NodeRelayTest, ALateSubscriberReadsTheCurrentGroupByFill) {
  write(0, true);
  write(1, false);
  subscribe();
  write(2, false);
  drive();
  EXPECT_EQ(
      seen,
      std::vector<Seen>({
          {Kind::Snapshot, 0, 1, 0},
          {Kind::Change, 0, 1, 1},
          {Kind::Change, 0, 1, 2},
      })
  );
  // The relay's cache lacked the group's start, so the fill reached the origin.
  EXPECT_EQ(origin_->fetches, 1);
}

TEST_F(NodeRelayTest, ARefillOnTheSameSubscriptionComesFromTheCache) {
  write(0, true);
  write(1, false);
  subscribe();
  write(2, false);
  drive();
  ASSERT_EQ(seen.size(), 3u);
  seen.clear();

  refill();
  drive();
  write(3, false);
  drive();
  EXPECT_EQ(
      seen,
      std::vector<Seen>({
          {Kind::Snapshot, 0, 1, 0},
          {Kind::Change, 0, 1, 1},
          {Kind::Change, 0, 1, 2},
          {Kind::Change, 0, 1, 3},
      })
  );
  EXPECT_EQ(origin_->fetches, 1);
}

// The node's relay subscribes and fetches upstream at kMoshPriority, so Announcements stay ahead of
// media on every hop.
TEST_F(NodeRelayTest, TheRelayAsksUpstreamAtMoshPriority) {
  write(0, true);
  subscribe();
  drive();
  EXPECT_EQ(origin_->priorities, std::vector<uint8_t>({kMoshPriority, kMoshPriority}));
}

TEST_F(NodeRelayTest, ASubscriberBeforeAnyObjectGetsNoFill) {
  subscribe();
  write(0, true);
  drive();
  EXPECT_EQ(seen, std::vector<Seen>({{Kind::Snapshot, 0, 1, 0}}));
  EXPECT_EQ(origin_->fetches, 0);
}

} // namespace
