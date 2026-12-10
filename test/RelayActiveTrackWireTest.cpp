/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoQIntegrationTestFixture.h"
#include "MoqxRelay.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/SessionParticipant.h"
#include "relay/SubscriberCrossExecFilter.h"

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Task.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GTest.h>
#include <moxygen/MoQSession.h>
#include <moxygen/ObjectReceiver.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <chrono>
#include <map>
#include <thread>
#include <vector>

using namespace moxygen;

namespace openmoq::moqx::test {

namespace {

const TrackNamespace kTestNamespace{{"test", "ns"}};
const FullTrackName kActiveTrack{kTestNamespace, "active"};
const FullTrackName kOtherTrack{kTestNamespace, "other"};

// One single-object group; false while the publisher is paused.
bool sendObject(TrackConsumer& consumer, uint64_t& nextGroup) {
  return consumer
      .objectStream(
          ObjectHeader(nextGroup++, 0, 0, kDefaultPriority, uint64_t{3}),
          folly::IOBuf::copyBuffer("abc")
      )
      .hasValue();
}

// A publisher's handle: counts the Forward State changes the relay sends it.
class ForwardRecorder : public SubscriptionHandle {
public:
  ForwardRecorder() = default;
  explicit ForwardRecorder(SubscribeOk ok) : SubscriptionHandle(std::move(ok)) {}

  void unsubscribe(ResetStreamErrorCode) override { unsubscribed = true; }

  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate update) override {
    if (update.forward) {
      ++(*update.forward ? resumes : pauses);
    }
    RequestOk ok;
    ok.requestID = update.requestID;
    co_return ok;
  }

  int pauses{0};
  int resumes{0};
  bool unsubscribed{false};
};

struct ObjectCounter : public ObjectReceiverCallback {
  FlowControlState onObject(std::optional<TrackAlias>, const ObjectHeader&, Payload) override {
    ++objects;
    return FlowControlState::UNBLOCKED;
  }
  void onObjectStatus(std::optional<TrackAlias>, const ObjectHeader&) override {}
  void onEndOfStream() override {}
  void onError(ResetStreamErrorCode) override {}
  void onPublishDone(PublishDone) override {}

  int objects{0};
};

// Answers the relay's SUBSCRIBEs for an announced namespace.
class UpstreamPublisher : public Publisher {
public:
  struct Track {
    bool forward{false};
    std::shared_ptr<TrackConsumer> consumer;
    std::shared_ptr<ForwardRecorder> handle;
    uint64_t nextGroup{0};

    bool send() { return consumer && sendObject(*consumer, nextGroup); }
  };

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    auto& track = tracks[sub.fullTrackName.trackName];
    track.forward = sub.forward;
    track.consumer = std::move(consumer);
    SubscribeOk ok;
    ok.requestID = sub.requestID;
    ok.trackAlias = TrackAlias(sub.requestID.value);
    ok.expires = std::chrono::milliseconds(0);
    ok.groupOrder = GroupOrder::OldestFirst;
    track.handle = std::make_shared<ForwardRecorder>(std::move(ok));
    co_return std::static_pointer_cast<SubscriptionHandle>(track.handle);
  }

  std::map<std::string, Track> tracks;
};

folly::coro::Task<folly::Expected<PublishOk, PublishError>> acceptPublish(RequestID requestID) {
  PublishOk ok;
  ok.requestID = requestID;
  ok.forward = true;
  co_return ok;
}

// Accepts every PUBLISH the relay sends for a SUBSCRIBE_TRACKS, forwarding.
class AcceptingSubscriber : public Subscriber {
public:
  PublishResult publish(PublishRequest pub, std::shared_ptr<SubscriptionHandle> handle) override {
    handles.push_back(std::move(handle));
    return PublishConsumerAndReplyTask{
        std::make_shared<ObjectReceiver>(ObjectReceiver::SUBSCRIBE, counter),
        acceptPublish(pub.requestID)
    };
  }

  std::shared_ptr<ObjectCounter> counter{std::make_shared<ObjectCounter>()};
  std::vector<std::shared_ptr<SubscriptionHandle>> handles;
};

// Real moxygen clients speak to a relay over QUIC on each draft. Before draft 22 the Forward State
// in PUBLISH_OK applies to the publisher; from draft 22 only REQUEST_UPDATE changes it.
class RelayActiveTrackWireTest : public MoQIntegrationTestFixture,
                                 public ::testing::WithParamInterface<std::string> {
protected:
  struct Published {
    std::shared_ptr<TrackConsumer> consumer;
    std::shared_ptr<ForwardRecorder> handle{std::make_shared<ForwardRecorder>()};
    PublishOk ok;
    uint64_t nextGroup{0};

    bool send() { return consumer && sendObject(*consumer, nextGroup); }
  };

  struct View {
    std::shared_ptr<SubscriptionHandle> handle;
    std::shared_ptr<ObjectCounter> counter{std::make_shared<ObjectCounter>()};
  };

  std::shared_ptr<Publisher> createServerPublishHandler() override {
    participant_ = std::make_shared<SessionParticipant>(
        std::make_shared<PublisherCrossExecFilter>(relayExec_.get(), relay_),
        std::make_shared<SubscriberCrossExecFilter>(relayExec_.get(), relay_),
        relayExec_.get()
    );
    return participant_;
  }
  std::shared_ptr<Subscriber> createServerSubscribeHandler() override { return participant_; }

  std::vector<folly::EventBase*> evbsToDrain() override { return {relayThread_.getEventBase()}; }

  void SetUp() override {
    relayExec_ = std::make_shared<MoQFollyExecutorImpl>(relayThread_.getEventBase());
    relay_ = std::make_shared<MoqxRelay>(
        MoqxRelay::Config{
            .cache = {.maxCachedTracks = 10},
            .activeTracks = {{
                .namespaceSegments = kTestNamespace.trackNamespace,
                .trackName = kActiveTrack.trackName,
            }},
        },
        /*relayID=*/"",
        relayExec_
    );
    relay_->setAllowedNamespacePrefix(TrackNamespace{});
    MoQIntegrationTestFixture::SetUp();
  }

  void TearDown() override {
    for (auto& client : clients_) {
      if (client->moqSession_) {
        client->moqSession_->close(SessionCloseErrorCode::NO_ERROR);
      }
    }
    MoQIntegrationTestFixture::TearDown();
    clients_.clear();
  }

  bool preDraft22() const { return GetParam() != "22"; }

  std::shared_ptr<MoQSession> connect(
      std::shared_ptr<Publisher> publishHandler = nullptr,
      std::shared_ptr<Subscriber> subscribeHandler = nullptr
  ) {
    auto client = createClient();
    folly::coro::blockingWait(
        client->setupMoQSession(
            std::chrono::seconds(2),
            std::chrono::seconds(2),
            std::move(publishHandler),
            std::move(subscribeHandler),
            quic::TransportSettings(),
            getMoqtProtocols(GetParam(), /*useStandard=*/true)
        ),
        &clientEvb()
    );
    auto session = client->moqSession_;
    clients_.push_back(std::move(client));
    return session;
  }

  Published publish(MoQSession& session, const FullTrackName& ftn, bool forward) {
    Published track;
    PublishRequest pub;
    pub.fullTrackName = ftn;
    pub.forward = forward;
    auto result = session.publish(std::move(pub), track.handle);
    if (!result.hasValue()) {
      ADD_FAILURE() << "PUBLISH failed: " << result.error().reasonPhrase;
      return track;
    }
    track.consumer = std::move(result->consumer);
    auto reply = folly::coro::blockingWait(std::move(result->reply), &clientEvb());
    if (!reply.hasValue()) {
      ADD_FAILURE() << "PUBLISH refused: " << reply.error().reasonPhrase;
      return track;
    }
    track.ok = std::move(reply.value());
    return track;
  }

  View subscribe(MoQSession& session, const FullTrackName& ftn, bool forward) {
    View view;
    auto result = folly::coro::blockingWait(
        session.subscribe(
            SubscribeRequest::make(
                ftn,
                kDefaultPriority,
                GroupOrder::OldestFirst,
                forward,
                LocationFilter::nextObject()
            ),
            std::make_shared<ObjectReceiver>(ObjectReceiver::SUBSCRIBE, view.counter)
        ),
        &clientEvb()
    );
    if (!result.hasValue()) {
      ADD_FAILURE() << "SUBSCRIBE failed: " << result.error().reasonPhrase;
      return view;
    }
    view.handle = std::move(result.value());
    return view;
  }

  void publishNamespace(MoQSession& session) {
    PublishNamespace pubNs;
    pubNs.trackNamespace = kTestNamespace;
    auto result = folly::coro::blockingWait(
        session.publishNamespace(std::move(pubNs), nullptr),
        &clientEvb()
    );
    ASSERT_TRUE(result.hasValue());
    publishNamespaceHandles_.push_back(std::move(result.value()));
  }

  std::shared_ptr<Publisher::SubscribeTracksHandle> subscribeTracks(MoQSession& session) {
    SubscribeTracks subTracks;
    subTracks.trackNamespacePrefix = kTestNamespace;
    subTracks.forward = true;
    auto result = folly::coro::blockingWait(
        session.subscribeTracks(std::move(subTracks), nullptr),
        &clientEvb()
    );
    if (!result.hasValue()) {
      ADD_FAILURE() << "SUBSCRIBE_TRACKS failed: " << result.error().reasonPhrase;
      return nullptr;
    }
    return std::move(result.value());
  }

  size_t cachedBytes(const FullTrackName& ftn) {
    size_t bytes = 0;
    relayThread_.getEventBase()->runInEventBaseThreadAndWait([&] {
      auto match = relay_->matchTracks(ftn.trackNamespace, &ftn.trackName, 1);
      if (!match.tracks.empty() && match.tracks[0].ftn == ftn) {
        bytes = match.tracks[0].cachedBytes;
      }
    });
    return bytes;
  }

  // Runs the client loop until done() holds, or about `ms` milliseconds pass.
  template <typename Fn> bool waitFor(Fn done, int ms = 5000) {
    for (int i = 0; i < ms && !done(); ++i) {
      clientEvb().loopOnce(EVLOOP_NONBLOCK);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
  }

  // Gives in-flight messages time to arrive, for checks that something did not happen.
  void settle() {
    waitFor([] { return false; }, 200);
  }

  folly::ScopedEventBaseThread relayThread_{"relay"};
  std::shared_ptr<MoQFollyExecutorImpl> relayExec_;
  std::shared_ptr<MoqxRelay> relay_;
  std::shared_ptr<SessionParticipant> participant_;
  std::vector<std::unique_ptr<MoQClient>> clients_;
  std::vector<std::shared_ptr<Subscriber::PublishNamespaceHandle>> publishNamespaceHandles_;
};

// An active track flows with no subscriber and keeps flowing after its subscriber leaves. A track
// that is not active is paused once its subscriber leaves.
TEST_P(RelayActiveTrackWireTest, ActivePublishOutlivesItsSubscriber) {
  auto publisher = connect();
  auto active = publish(*publisher, kActiveTrack, /*forward=*/true);
  auto other = publish(*publisher, kOtherTrack, /*forward=*/true);
  if (preDraft22()) {
    EXPECT_TRUE(active.ok.forward);
    EXPECT_FALSE(other.ok.forward);
  }
  ASSERT_TRUE(active.send());
  EXPECT_TRUE(waitFor([&] { return cachedBytes(kActiveTrack) > 0; }));

  auto viewer = connect();
  auto activeView = subscribe(*viewer, kActiveTrack, /*forward=*/true);
  auto otherView = subscribe(*viewer, kOtherTrack, /*forward=*/true);
  ASSERT_NE(activeView.handle, nullptr);
  ASSERT_NE(otherView.handle, nullptr);
  ASSERT_TRUE(waitFor([&] { return other.handle->resumes > 0; }));
  EXPECT_TRUE(active.send());
  EXPECT_TRUE(other.send());
  EXPECT_TRUE(waitFor([&] {
    return activeView.counter->objects > 0 && otherView.counter->objects > 0;
  }));

  activeView.handle->unsubscribe();
  otherView.handle->unsubscribe();
  ASSERT_TRUE(waitFor([&] { return other.handle->pauses > 0; }));
  settle();
  EXPECT_EQ(active.handle->pauses, 0);
  EXPECT_FALSE(active.handle->unsubscribed);
  EXPECT_FALSE(other.send());
  auto before = cachedBytes(kActiveTrack);
  EXPECT_TRUE(active.send());
  EXPECT_TRUE(waitFor([&] { return cachedBytes(kActiveTrack) > before; }));
}

// An active track PUBLISHed with FORWARD=0 waits for a forwarding subscriber, then keeps flowing
// after every subscriber leaves.
TEST_P(RelayActiveTrackWireTest, Forward0ActivePublishWaitsForAForwardingSubscriber) {
  auto publisher = connect();
  auto active = publish(*publisher, kActiveTrack, /*forward=*/false);
  if (preDraft22()) {
    EXPECT_FALSE(active.ok.forward);
  }
  EXPECT_FALSE(active.send());

  auto pausedViewer = connect();
  auto paused = subscribe(*pausedViewer, kActiveTrack, /*forward=*/false);
  ASSERT_NE(paused.handle, nullptr);
  settle();
  EXPECT_EQ(active.handle->resumes, 0);
  EXPECT_FALSE(active.send());

  auto forwardingViewer = connect();
  auto forwarding = subscribe(*forwardingViewer, kActiveTrack, /*forward=*/true);
  ASSERT_NE(forwarding.handle, nullptr);
  ASSERT_TRUE(waitFor([&] { return active.handle->resumes > 0; }));
  EXPECT_TRUE(active.send());
  EXPECT_TRUE(waitFor([&] { return forwarding.counter->objects > 0; }));

  forwarding.handle->unsubscribe();
  paused.handle->unsubscribe();
  settle();
  EXPECT_EQ(active.handle->pauses, 0);
  auto before = cachedBytes(kActiveTrack);
  EXPECT_TRUE(active.send());
  EXPECT_TRUE(waitFor([&] { return cachedBytes(kActiveTrack) > before; }));
}

// A FORWARD=0 PUBLISH of an active track starts at once for a forwarding SUBSCRIBE_TRACKS
// subscriber that is already there.
TEST_P(RelayActiveTrackWireTest, Forward0ActivePublishStartsForAnExistingTracksSubscriber) {
  auto sink = std::make_shared<AcceptingSubscriber>();
  auto viewer = connect(nullptr, sink);
  auto subTracks = subscribeTracks(*viewer);
  ASSERT_NE(subTracks, nullptr);

  auto publisher = connect();
  auto active = publish(*publisher, kActiveTrack, /*forward=*/false);
  if (preDraft22()) {
    EXPECT_TRUE(active.ok.forward);
  }
  ASSERT_TRUE(waitFor([&] { return sink->handles.size() == 1; }));
  settle();
  EXPECT_TRUE(active.send());
  EXPECT_TRUE(waitFor([&] { return sink->counter->objects > 0; }));

  subTracks->unsubscribeTracks();
}

// A paused SUBSCRIBE pulls an announced active track with FORWARD=1, and the relay neither pauses
// nor unsubscribes it when that subscriber leaves. A track that is not active is pulled paused and
// unsubscribed.
TEST_P(RelayActiveTrackWireTest, PausedSubscriberPullsActiveTrack) {
  auto upstream = std::make_shared<UpstreamPublisher>();
  auto publisher = connect(upstream);
  publishNamespace(*publisher);

  auto viewer = connect();
  auto activeView = subscribe(*viewer, kActiveTrack, /*forward=*/false);
  auto otherView = subscribe(*viewer, kOtherTrack, /*forward=*/false);
  ASSERT_NE(activeView.handle, nullptr);
  ASSERT_NE(otherView.handle, nullptr);
  auto& active = upstream->tracks[kActiveTrack.trackName];
  auto& other = upstream->tracks[kOtherTrack.trackName];
  ASSERT_NE(active.handle, nullptr);
  ASSERT_NE(other.handle, nullptr);
  EXPECT_TRUE(active.forward);
  EXPECT_FALSE(other.forward);
  ASSERT_TRUE(active.send());
  EXPECT_TRUE(waitFor([&] { return cachedBytes(kActiveTrack) > 0; }));

  activeView.handle->unsubscribe();
  otherView.handle->unsubscribe();
  ASSERT_TRUE(waitFor([&] { return other.handle->unsubscribed; }));
  settle();
  EXPECT_FALSE(active.handle->unsubscribed);
  EXPECT_EQ(active.handle->pauses, 0);
  auto before = cachedBytes(kActiveTrack);
  EXPECT_TRUE(active.send());
  EXPECT_TRUE(waitFor([&] { return cachedBytes(kActiveTrack) > before; }));
}

INSTANTIATE_TEST_SUITE_P(
    Drafts,
    RelayActiveTrackWireTest,
    ::testing::Values("16", "18", "22"),
    [](const ::testing::TestParamInfo<std::string>& info) { return "Draft" + info.param; }
);

} // namespace

} // namespace openmoq::moqx::test
