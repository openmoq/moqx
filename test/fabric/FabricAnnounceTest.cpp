/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayTestFixture.h"
#include "fabric/FabricAnnouncer.h"
#include "fabric/FabricBackend.h"
#include "fabric/FabricObject.h"
#include "fabric/FabricParticipant.h"

#include <folly/ScopeGuard.h>
#include <folly/coro/BlockingWait.h>
#include <folly/io/IOBuf.h>
#include <gmock/gmock.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace openmoq::moqx::test {

class RecordingAnnouncer : public FabricAnnouncer {
public:
  RecordingAnnouncer() : session(makeSessionId()) {}

  void announceNamespace(Scope, const TrackNamespace& ns) override {
    std::lock_guard<std::mutex> lock(mu);
    namespaces.push_back(ns);
  }
  void withdrawNamespace(Scope, const TrackNamespace& ns) override {
    std::lock_guard<std::mutex> lock(mu);
    withdrawnNamespaces.push_back(ns);
  }
  void announceTrack(Scope, const FullTrackName& ftn) override {
    std::lock_guard<std::mutex> lock(mu);
    tracks.push_back(ftn);
  }
  void withdrawTrack(Scope, const FullTrackName& ftn) override {
    std::lock_guard<std::mutex> lock(mu);
    withdrawnTracks.push_back(ftn);
  }
  void sendObject(Scope, const FullTrackName& ftn, FabricObject object) override {
    std::lock_guard<std::mutex> lock(mu);
    sent.push_back(SentObject{ftn, std::move(object)});
  }
  void endSubgroup(Scope, const FullTrackName&, uint64_t, uint64_t, bool reset) override {
    std::lock_guard<std::mutex> lock(mu);
    endedResets.push_back(reset);
  }
  void resetSubgroups(Scope, const FullTrackName& ftn) override {
    std::lock_guard<std::mutex> lock(mu);
    resetTracks.push_back({ftn, sent.size()});
  }
  void endTrack(Scope, const FullTrackName& ftn) override {
    std::lock_guard<std::mutex> lock(mu);
    endedTracks.push_back(ftn);
  }
  void subscribeTrack(Scope, const FullTrackName& ftn) override {
    std::lock_guard<std::mutex> lock(mu);
    subscribed.push_back(ftn);
  }
  void unsubscribeTrack(Scope, const FullTrackName& ftn) override {
    std::lock_guard<std::mutex> lock(mu);
    unsubscribed.push_back(ftn);
  }
  SessionId sessionId() const override { return session; }

  SessionId session;
  std::mutex mu;
  std::vector<TrackNamespace> namespaces;
  std::vector<TrackNamespace> withdrawnNamespaces;
  std::vector<FullTrackName> tracks;
  std::vector<FullTrackName> withdrawnTracks;

  struct SentObject {
    FullTrackName ftn;
    FabricObject object;
  };
  std::vector<SentObject> sent;
  // One entry per endSubgroup, true for a reset.
  std::vector<bool> endedResets;
  // Each track reset, with the number of objects sent before it.
  std::vector<std::pair<FullTrackName, size_t>> resetTracks;
  std::vector<FullTrackName> endedTracks;
  std::vector<FullTrackName> subscribed;
  std::vector<FullTrackName> unsubscribed;
};

Publisher::SubscribeResult acceptNamespaceSubscribe(SubscribeRequest sub) {
  SubscribeOk ok;
  ok.requestID = sub.requestID;
  ok.trackAlias = TrackAlias(0);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  return std::static_pointer_cast<Publisher::SubscriptionHandle>(
      std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok))
  );
}

void allowPublisherSubscribe(MockMoQSession& session) {
  ON_CALL(session, subscribe(_, _)).WillByDefault([](SubscribeRequest sub, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(acceptNamespaceSubscribe(std::move(sub)
    ));
  });
}

// The participant runs on the session executor, like a session on that I/O thread.
std::shared_ptr<folly::Executor> sessionWorker(const std::shared_ptr<TestMoQExecutor>& exec) {
  return std::shared_ptr<folly::Executor>(exec, static_cast<folly::DrivableExecutor*>(exec.get()));
}

// The participant is detached at teardown, before the relay goes, as FabricBackend::stop does.
std::shared_ptr<FabricParticipant> makeFabricParticipant(
    const std::shared_ptr<MoqxRelay>& relay,
    std::shared_ptr<RecordingAnnouncer> announcer,
    const std::shared_ptr<TestMoQExecutor>& exec,
    std::vector<folly::Function<void()>>& teardowns
) {
  auto participant = std::make_shared<FabricParticipant>(
      std::move(announcer),
      relay,
      sessionWorker(exec),
      FabricAnnouncer::Scope{}
  );
  participant->attach();
  teardowns.emplace_back([weak = std::weak_ptr<FabricParticipant>(participant)] {
    if (auto participant = weak.lock()) {
      participant->detach();
    }
  });
  return participant;
}

// One object on a new subgroup stream from a peer, as moq-fabric delivers it.
void deliverPeerObject(
    FabricParticipant& participant,
    const FullTrackName& ftn,
    uint64_t streamId,
    FabricObject object
) {
  FabricSubgroupWriter writer(1, moxygen::kVersionDraft18);
  auto encoded = writer.write(object, true);
  ASSERT_TRUE(encoded.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(encoded->data(), encoded->size(), true));
  for (const auto& event : reader.take()) {
    participant.acceptEvent(ftn, streamId, event);
  }
}

TEST_P(MoQRelayTest, FabricAnnouncesLocalPublishAndNamespace) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto first = createMockSession();
  auto second = createMockSession();

  auto firstHandle = doPublishNamespace(first, kTestNamespace);
  auto secondHandle = doPublishNamespace(second, kTestNamespace);
  auto consumer = doPublish(first, kTestTrackName);
  driveIfMultiThread();

  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    ASSERT_EQ(announcer->namespaces.size(), 1u);
    EXPECT_EQ(announcer->namespaces[0], kTestNamespace);
    ASSERT_EQ(announcer->tracks.size(), 1u);
    EXPECT_EQ(announcer->tracks[0], kTestTrackName);
  }

  // A second publisher replaces the non-cluster route. The first done must not
  // withdraw the namespace while the second publisher remains.
  firstHandle->publishNamespaceDone();
  driveIfMultiThread();
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->withdrawnNamespaces.empty());
  }

  secondHandle->publishNamespaceDone();
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->withdrawnNamespaces.size() == 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_EQ(announcer->withdrawnNamespaces[0], kTestNamespace);
  }

  consumer->publishDone(PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"});
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->withdrawnTracks.size() == 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_EQ(announcer->withdrawnTracks[0], kTestTrackName);
  }

  removeSession(first);
  removeSession(second);
}

TEST_P(MoQRelayTest, FabricReplaysActiveNamespacesOnRelayAdd) {
  auto core = std::make_shared<FabricCore>();
  core->setWorker(sessionWorker(exec_));
  core->addRelay(relay_, {});
  core->arm();
  std::shared_ptr<MoqxRelay> added;
  // The participants detach on the worker before their relays go, even after a failed assertion.
  SCOPE_EXIT {
    core->disarm();
    exec_->drive();
  };

  const TrackNamespace withdrawn{{"test", "withdrawn"}};
  const TrackNamespace addedLater{{"test", "later"}};
  core->onNamespace({}, std::vector<std::string>(kTestNamespace.trackNamespace), 18, false);
  core->onNamespace({}, std::vector<std::string>(withdrawn.trackNamespace), 18, false);
  core->onNamespace({}, std::vector<std::string>(withdrawn.trackNamespace), 18, true);

  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    verifyOnRelayExec([&] {
      published = relay_->findNamespacePublisher(kTestNamespace).has_value();
    });
    return published;
  }));

  std::shared_ptr<folly::Executor> relayExec;
  if (relayEvb_) {
    relayExec = std::make_shared<moxygen::MoQFollyExecutorImpl>(relayEvb_);
  }
  added = std::make_shared<MoqxRelay>(MoqxRelay::Config{}, "added", std::move(relayExec));
  added->setAllowedNamespacePrefix(kAllowedPrefix);
  core->addRelay(added, {});
  // The added relay gets the active name, and not the withdrawn one, from the replay.
  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    bool stale = true;
    verifyOnRelayExec([&] {
      published = added->findNamespacePublisher(kTestNamespace).has_value();
      stale = added->findNamespacePublisher(withdrawn).has_value();
    });
    return published && !stale;
  }));

  // A name announced after the replay reaches both relays live.
  core->onNamespace({}, std::vector<std::string>(addedLater.trackNamespace), 18, false);
  ASSERT_TRUE(driveUntil([&] {
    bool both = false;
    verifyOnRelayExec([&] {
      both = added->findNamespacePublisher(addedLater).has_value() &&
             relay_->findNamespacePublisher(addedLater).has_value();
    });
    return both;
  }));
  verifyOnRelayExec([&] {
    EXPECT_TRUE(relay_->findNamespacePublisher(kTestNamespace).has_value());
    EXPECT_FALSE(relay_->findNamespacePublisher(withdrawn).has_value());
  });
}

// A peer name reaches only the relays in its scope, live and in the replay to a relay added later.
TEST_P(MoQRelayTest, FabricPeerNamespaceStaysInItsScope) {
  const FabricAnnouncer::Scope scope{1};
  const FabricAnnouncer::Scope otherScope{2};
  auto core = std::make_shared<FabricCore>();
  core->setWorker(sessionWorker(exec_));
  core->addRelay(relay_, scope);
  core->arm();
  std::shared_ptr<MoqxRelay> added;
  SCOPE_EXIT {
    core->disarm();
    exec_->drive();
  };

  const TrackNamespace other{{"test", "other"}};
  core->onNamespace(scope, std::vector<std::string>(kTestNamespace.trackNamespace), 18, false);
  core->onNamespace(otherScope, std::vector<std::string>(other.trackNamespace), 18, false);

  std::shared_ptr<folly::Executor> relayExec;
  if (relayEvb_) {
    relayExec = std::make_shared<moxygen::MoQFollyExecutorImpl>(relayEvb_);
  }
  added = std::make_shared<MoqxRelay>(MoqxRelay::Config{}, "added", std::move(relayExec));
  added->setAllowedNamespacePrefix(kAllowedPrefix);
  core->addRelay(added, otherScope);
  ASSERT_TRUE(driveUntil([&] {
    bool both = false;
    verifyOnRelayExec([&] {
      both = relay_->findNamespacePublisher(kTestNamespace).has_value() &&
             added->findNamespacePublisher(other).has_value();
    });
    return both;
  }));
  verifyOnRelayExec([&] {
    EXPECT_FALSE(relay_->findNamespacePublisher(other).has_value());
    EXPECT_FALSE(added->findNamespacePublisher(kTestNamespace).has_value());
  });
}

// A peer namespace whose fields each fit 4,096 bytes but together exceed MoQT's limit on a
// name is dropped.
TEST_P(MoQRelayTest, FabricDropsPeerNamespaceOverTheTotalNameLimit) {
  auto core = std::make_shared<FabricCore>();
  core->setWorker(sessionWorker(exec_));
  core->addRelay(relay_, {});
  core->arm();
  SCOPE_EXIT {
    core->disarm();
    exec_->drive();
  };
  const std::string half(2048, 'a');
  auto bytes = [](const std::string& field) {
    return std::vector<uint8_t>(field.begin(), field.end());
  };
  core->OnPeerNamespace(
      {},
      {bytes("test"), bytes(half), bytes(half)},
      moq::fabric::Encoding::kMoqt18,
      false
  );
  core->OnPeerNamespace({}, {bytes("test"), bytes("fits")}, moq::fabric::Encoding::kMoqt18, false);

  const TrackNamespace fits{{"test", "fits"}};
  const TrackNamespace tooLong{{"test", half, half}};
  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    verifyOnRelayExec([&] { published = relay_->findNamespacePublisher(fits).has_value(); });
    return published;
  }));
  verifyOnRelayExec([&] { EXPECT_FALSE(relay_->findNamespacePublisher(tooLong).has_value()); });
}

// A replaced publication's late objects and done do not reach moq-fabric under the
// replacement's name.
TEST_P(MoQRelayTest, FabricReplacedPublishCallbacksAreIgnored) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publish = [&](RequestID id) {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    pub.requestID = id;
    return peering->publish(pub, createMockSubscriptionHandle());
  };
  auto objectOn = [](const std::shared_ptr<TrackConsumer>& consumer, uint64_t id) {
    auto subgroup = consumer->beginSubgroup(0, 0, kDefaultPriority);
    ASSERT_TRUE(subgroup.hasValue());
    EXPECT_TRUE(subgroup.value()->object(id, folly::IOBuf::copyBuffer("x")).hasValue());
  };
  auto first = publish(RequestID(1));
  ASSERT_TRUE(first.hasValue());
  auto second = publish(RequestID(2));
  ASSERT_TRUE(second.hasValue());

  objectOn(first->consumer, 1);
  first->consumer->publishDone(
      PublishDone{RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "old"}
  );
  objectOn(second->consumer, 2);
  std::lock_guard<std::mutex> lock(announcer->mu);
  ASSERT_EQ(announcer->sent.size(), 1u);
  EXPECT_EQ(announcer->sent[0].object.objectId, 2u);
  EXPECT_TRUE(announcer->withdrawnTracks.empty());
}

// A replacement publish resets the subgroups that the old one left open, before it sends.
TEST_P(MoQRelayTest, FabricReplacementResetsOpenSubgroups) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publish = [&](RequestID id) {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    pub.requestID = id;
    return peering->publish(pub, createMockSubscriptionHandle());
  };
  auto first = publish(RequestID(1));
  ASSERT_TRUE(first.hasValue());
  auto open = first->consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(open.hasValue());
  EXPECT_TRUE(open.value()->object(1, folly::IOBuf::copyBuffer("x")).hasValue());

  auto second = publish(RequestID(2));
  ASSERT_TRUE(second.hasValue());
  auto reopened = second->consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(reopened.hasValue());
  EXPECT_TRUE(reopened.value()->object(2, folly::IOBuf::copyBuffer("y")).hasValue());

  std::lock_guard<std::mutex> lock(announcer->mu);
  ASSERT_EQ(announcer->sent.size(), 2u);
  ASSERT_EQ(announcer->resetTracks.size(), 2u);
  EXPECT_EQ(announcer->resetTracks[1].first, kTestTrackName);
  EXPECT_EQ(announcer->resetTracks[1].second, 1u);
}

// A publish after the last one ended with a subgroup open resets it, so the new publisher's
// first object starts a new stream instead of continuing the old one.
TEST_P(MoQRelayTest, FabricPublishAfterEndedPublishResetsOpenSubgroups) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publish = [&](RequestID id) {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    pub.requestID = id;
    return peering->publish(pub, createMockSubscriptionHandle());
  };
  auto first = publish(RequestID(1));
  ASSERT_TRUE(first.hasValue());
  auto open = first->consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(open.hasValue());
  EXPECT_TRUE(open.value()->object(1, folly::IOBuf::copyBuffer("x")).hasValue());
  first->consumer->publishDone(
      PublishDone{RequestID(1), PublishDoneStatusCode::TRACK_ENDED, 0, "ended"}
  );

  auto second = publish(RequestID(2));
  ASSERT_TRUE(second.hasValue());
  std::lock_guard<std::mutex> lock(announcer->mu);
  ASSERT_EQ(announcer->resetTracks.size(), 2u);
  EXPECT_EQ(announcer->resetTracks[1].first, kTestTrackName);
  EXPECT_EQ(announcer->resetTracks[1].second, 1u);
}

// After a replacement ends, only its open subgroups finish. The replaced publication's late
// subgroup end would close the replacement's subgroup with the same ids.
TEST_P(MoQRelayTest, FabricReplacedPublishCannotEndTheReplacementsSubgroup) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publish = [&](RequestID id) {
    PublishRequest pub;
    pub.fullTrackName = kTestTrackName;
    pub.requestID = id;
    return peering->publish(pub, createMockSubscriptionHandle());
  };
  auto first = publish(RequestID(1));
  ASSERT_TRUE(first.hasValue());
  peering->onSubscribe(kTestTrackName);
  auto stale = first->consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(stale.hasValue());
  EXPECT_TRUE(stale.value()->object(1, folly::IOBuf::copyBuffer("x")).hasValue());

  auto second = publish(RequestID(2));
  ASSERT_TRUE(second.hasValue());
  auto open = second->consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(open.hasValue());
  EXPECT_TRUE(open.value()->object(2, folly::IOBuf::copyBuffer("y")).hasValue());
  second->consumer->publishDone(
      PublishDone{RequestID(2), PublishDoneStatusCode::TRACK_ENDED, 0, "ended"}
  );

  EXPECT_TRUE(stale.value()->endOfSubgroup().hasValue());
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->endedResets.empty());
  }
  EXPECT_TRUE(open.value()->endOfSubgroup().hasValue());
  std::lock_guard<std::mutex> lock(announcer->mu);
  EXPECT_EQ(announcer->endedResets, std::vector<bool>{false});
}

// An object too large for moq-fabric resets its subgroup, whole or in fragments, rather than
// leaving a gap that ends with FIN.
TEST_P(MoQRelayTest, FabricOversizedObjectResetsItsSubgroup) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.requestID = RequestID(1);
  auto published = peering->publish(pub, createMockSubscriptionHandle());
  ASSERT_TRUE(published.hasValue());
  auto oversized = folly::IOBuf::create(kMaxFabricPayload + 1);
  oversized->append(kMaxFabricPayload + 1);

  auto whole = published->consumer->beginSubgroup(0, 0, kDefaultPriority);
  ASSERT_TRUE(whole.hasValue());
  EXPECT_TRUE(whole.value()->object(1, folly::IOBuf::copyBuffer("x")).hasValue());
  EXPECT_TRUE(whole.value()->object(2, oversized->clone(), noExtensions(), true).hasValue());

  auto fragmented = published->consumer->beginSubgroup(0, 1, kDefaultPriority);
  ASSERT_TRUE(fragmented.hasValue());
  EXPECT_TRUE(fragmented.value()->beginObject(1, kMaxFabricPayload + 1, nullptr).hasValue());

  // The same through objectStream, which carries one object of the subgroup per call.
  EXPECT_TRUE(
      published->consumer
          ->objectStream(ObjectHeader(0, 2, 1, kDefaultPriority), folly::IOBuf::copyBuffer("y"))
          .hasValue()
  );
  EXPECT_TRUE(published->consumer
                  ->objectStream(ObjectHeader(0, 2, 2, kDefaultPriority), oversized->clone(), true)
                  .hasValue());

  std::lock_guard<std::mutex> lock(announcer->mu);
  EXPECT_EQ(announcer->sent.size(), 2u);
  EXPECT_EQ(announcer->endedResets, (std::vector<bool>{true, true, true}));
}

// A local subscribe routed here before the peer announced the track keeps it. The rejected
// injection does not block a local publisher that later publishes the track.
TEST_P(MoQRelayTest, FabricLocalPublishAfterRejectedInjection) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    verifyOnRelayExec([&] {
      auto publisher = relay_->findNamespacePublisher(kTestNamespace);
      published = publisher && *publisher == announcer->sessionId();
    });
    return published;
  }));
  auto subscriber = createMockSession();
  ASSERT_NE(
      subscribeToTrack(subscriber, kTestTrackName, createMockConsumer(), RequestID(1)),
      nullptr
  );
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));
  peering->onTrack(kTestTrackName, false);
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });

  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.requestID = RequestID(2);
  EXPECT_TRUE(peering->publish(pub, createMockSubscriptionHandle()).hasValue());
  removeSession(subscriber);
  exec_->drive();
}

// A local PUBLISH that replaces an injected peer track is announced to the fabric.
TEST_P(MoQRelayTest, FabricLocalPublishReplacesInjection) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onTrack(kTestTrackName, false);
  auto publishedBy = [&](SessionId id) {
    bool found = false;
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      found = track.publisher && *track.publisher == id;
    });
    return found;
  };
  ASSERT_TRUE(driveUntil([&] { return publishedBy(announcer->sessionId()); }));

  auto session = createMockSession();
  allowPublisherSubscribe(*session);
  doPublishNamespace(session, kTestNamespace);
  ASSERT_NE(doPublishWithHandle(session, kTestTrackName, makePublishHandle()), nullptr);
  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return std::count(announcer->tracks.begin(), announcer->tracks.end(), kTestTrackName) > 0;
  }));
  removeSession(session);
}

// A subscriber that joins after the peer announces a track already pulled for a local
// subscriber still receives objects.
TEST_P(MoQRelayTest, FabricLaterSubscriberJoinsAPulledTrack) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    verifyOnRelayExec([&] {
      auto publisher = relay_->findNamespacePublisher(kTestNamespace);
      published = publisher && *publisher == announcer->sessionId();
    });
    return published;
  }));
  // A consumer that accepts every subgroup and object, and records that an object arrived.
  auto accepting = [&](std::atomic<bool>& received) {
    auto consumer = createMockConsumer();
    ON_CALL(*consumer, beginSubgroup(_, _, _, _)).WillByDefault([&](auto, auto, auto, auto) {
      auto subgroup = createMockSubgroupConsumer();
      ON_CALL(*subgroup, object(_, _, _, _)).WillByDefault([&](auto, auto, auto, auto) {
        received = true;
        return folly::makeExpected<MoQPublishError>(folly::unit);
      });
      return folly::makeExpected<MoQPublishError>(
          std::static_pointer_cast<SubgroupConsumer>(subgroup)
      );
    });
    return consumer;
  };
  std::atomic<bool> firstGot{false};
  std::atomic<bool> got{false};
  auto first = createMockSession();
  ASSERT_NE(subscribeToTrack(first, kTestTrackName, accepting(firstGot), RequestID(1)), nullptr);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));
  peering->onTrack(kTestTrackName, false);
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });

  auto second = createMockSession();
  ASSERT_NE(subscribeToTrack(second, kTestTrackName, accepting(got), RequestID(2)), nullptr);
  turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  FabricObject object;
  object.group = 3;
  object.subgroup = 1;
  object.objectId = 8;
  object.priority = 4;
  object.payload = {'p'};
  deliverPeerObject(*peering, kTestTrackName, 11, std::move(object));
  driveUntil([&] { return firstGot && got; });
  EXPECT_TRUE(firstGot);
  EXPECT_TRUE(got);
  removeSession(first);
  removeSession(second);
  exec_->drive();
}

// The participant's backfill is not held to the client match limit, as a peer relay's is not.
TEST_P(MoQRelayTest, FabricAttachBackfillsPastTheMatchLimit) {
  auto session = createMockSession();
  constexpr size_t kNamespaces = MoqxRelay::kMaxNamespaceMatches + 1;
  for (size_t i = 0; i < kNamespaces; ++i) {
    TrackNamespace ns = kTestNamespace;
    ns.trackNamespace.push_back(std::to_string(i));
    doPublishNamespace(session, ns);
  }
  driveIfMultiThread();

  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->namespaces.size() == kNamespaces;
  }));
  removeSession(session);
  // Each withdraw is a queued task, and one loop pass runs ten. SingleThread's driveUntil
  // makes only one pass.
  auto withdrawn = [&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->withdrawnNamespaces.size();
  };
  for (int i = 0; i < 500 && withdrawn() < kNamespaces; ++i) {
    exec_->drive();
  }
  EXPECT_EQ(withdrawn(), kNamespaces);
}

// After a pause, only the newer of two open streams for the same subgroup opens again.
TEST_P(MoQRelayTest, FabricReopenSkipsSupersededStream) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto consumer = createMockConsumer();
  int begins = 0;
  std::vector<std::string> payloads;
  ON_CALL(*consumer, beginSubgroup(_, _, _, _)).WillByDefault([&](auto, auto, auto, auto) {
    ++begins;
    auto subgroup = createMockSubgroupConsumer();
    ON_CALL(*subgroup, object(_, _, _, _)).WillByDefault([&](auto, Payload payload, auto, auto) {
      payloads.push_back(payload ? payload->moveToFbString().toStdString() : "");
      return folly::makeExpected<MoQPublishError>(folly::unit);
    });
    return folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(subgroup)
    );
  });
  auto handle =
      folly::coro::blockingWait(peering->subscribe(makeSubscribeRequest(RequestID(1)), consumer));
  ASSERT_TRUE(handle.hasValue());
  // Two streams carry subgroup (3, 1). Each stays open without FIN.
  struct Stream {
    FabricSubgroupWriter writer{1, moxygen::kVersionDraft18};
    FabricStreamReader reader{moxygen::kVersionDraft18};
  };
  std::map<uint64_t, Stream> streams;
  auto send = [&](uint64_t streamId, uint64_t objectId, const std::string& payload) {
    auto& stream = streams[streamId];
    FabricObject object;
    object.group = 3;
    object.subgroup = 1;
    object.objectId = objectId;
    object.payload.assign(payload.begin(), payload.end());
    auto encoded = stream.writer.write(object, objectId == 1);
    ASSERT_TRUE(encoded.has_value());
    ASSERT_TRUE(stream.reader.ingest(encoded->data(), encoded->size(), false));
    for (const auto& event : stream.reader.take()) {
      peering->acceptEvent(kTestTrackName, streamId, event);
    }
  };
  send(11, 1, "old");
  send(12, 1, "new");
  ASSERT_EQ(begins, 2);

  auto update = [&](bool forward) {
    RequestUpdate request;
    request.requestID = RequestID(2);
    request.forward = forward;
    EXPECT_TRUE(folly::coro::blockingWait(handle.value()->requestUpdate(request)).hasValue());
  };
  update(false);
  begins = 0;
  update(true);
  EXPECT_EQ(begins, 1);
  // Only the newer stream delivers after the resume.
  payloads.clear();
  send(11, 2, "old");
  send(12, 2, "new");
  EXPECT_EQ(payloads, std::vector<std::string>{"new"});

  // After the newer stream ends, the older one stays retired.
  FabricStreamReader::Event end;
  end.kind = FabricStreamReader::Event::Kind::End;
  peering->acceptEvent(kTestTrackName, 12, end);
  update(false);
  begins = 0;
  update(true);
  EXPECT_EQ(begins, 0);
}

// A subgroup header that arrives while the track is paused opens the subgroup only on resume.
TEST_P(MoQRelayTest, FabricHeaderWhilePausedOpensOnResume) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto consumer = createMockConsumer();
  int begins = 0;
  ON_CALL(*consumer, beginSubgroup(_, _, _, _)).WillByDefault([&](auto, auto, auto, auto) {
    ++begins;
    auto subgroup = createMockSubgroupConsumer();
    ON_CALL(*subgroup, object(_, _, _, _))
        .WillByDefault(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    return folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(subgroup)
    );
  });
  auto handle =
      folly::coro::blockingWait(peering->subscribe(makeSubscribeRequest(RequestID(1)), consumer));
  ASSERT_TRUE(handle.hasValue());
  auto update = [&](bool forward) {
    RequestUpdate request;
    request.requestID = RequestID(2);
    request.forward = forward;
    EXPECT_TRUE(folly::coro::blockingWait(handle.value()->requestUpdate(request)).hasValue());
  };
  update(false);

  FabricSubgroupWriter writer{1, moxygen::kVersionDraft18};
  FabricStreamReader reader{moxygen::kVersionDraft18};
  FabricObject object;
  object.group = 3;
  object.subgroup = 1;
  object.objectId = 1;
  object.payload.assign(1, 'x');
  auto encoded = writer.write(object, true);
  ASSERT_TRUE(encoded.has_value());
  ASSERT_TRUE(reader.ingest(encoded->data(), encoded->size(), false));
  for (const auto& event : reader.take()) {
    peering->acceptEvent(kTestTrackName, 11, event);
  }
  EXPECT_EQ(begins, 0);

  update(true);
  EXPECT_EQ(begins, 1);
}

// A subscribe that arrives after the last one left reopens a subgroup still arriving.
TEST_P(MoQRelayTest, FabricResubscribeReopensRememberedSubgroup) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  int begins = 0;
  auto makeConsumer = [&] {
    auto consumer = createMockConsumer();
    ON_CALL(*consumer, beginSubgroup(_, _, _, _)).WillByDefault([&](auto, auto, auto, auto) {
      ++begins;
      auto subgroup = createMockSubgroupConsumer();
      ON_CALL(*subgroup, object(_, _, _, _))
          .WillByDefault(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
      return folly::makeExpected<MoQPublishError>(
          std::static_pointer_cast<SubgroupConsumer>(subgroup)
      );
    });
    return consumer;
  };
  auto first = folly::coro::blockingWait(
      peering->subscribe(makeSubscribeRequest(RequestID(1)), makeConsumer())
  );
  ASSERT_TRUE(first.hasValue());
  FabricSubgroupWriter writer{1, moxygen::kVersionDraft18};
  FabricStreamReader reader{moxygen::kVersionDraft18};
  FabricObject object;
  object.group = 3;
  object.subgroup = 1;
  object.objectId = 1;
  object.payload.assign(1, 'x');
  auto encoded = writer.write(object, true);
  ASSERT_TRUE(encoded.has_value());
  ASSERT_TRUE(reader.ingest(encoded->data(), encoded->size(), false));
  for (const auto& event : reader.take()) {
    peering->acceptEvent(kTestTrackName, 11, event);
  }
  ASSERT_EQ(begins, 1);

  first.value()->unsubscribe();
  auto second = folly::coro::blockingWait(
      peering->subscribe(makeSubscribeRequest(RequestID(2)), makeConsumer())
  );
  ASSERT_TRUE(second.hasValue());
  EXPECT_EQ(begins, 2);
}

// Detaching from a running relay ends a subscribe routed to the participant.
TEST_P(MoQRelayTest, FabricDetachEndsRoutedSubscribe) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto consumer = createMockConsumer();
  bool ended = false;
  EXPECT_CALL(*consumer, publishDone(_)).WillOnce([&](auto) {
    ended = true;
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  auto handle =
      folly::coro::blockingWait(peering->subscribe(makeSubscribeRequest(RequestID(1)), consumer));
  ASSERT_TRUE(handle.hasValue());
  peering->detach();
  EXPECT_TRUE(ended);
}

// Detaching from a running relay ends the injected track there.
TEST_P(MoQRelayTest, FabricDetachEndsInjectedTrack) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onTrack(kTestTrackName, false);
  auto injected = [&] {
    bool found = false;
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      found = track.publisher && *track.publisher == announcer->sessionId();
    });
    return found;
  };
  ASSERT_TRUE(driveUntil(injected));

  peering->detach();
  EXPECT_TRUE(driveUntil([&] { return !injected(); }));
}

// Detaching drops the participant's demand on a local PUBLISH that it forwarded to peers.
TEST_P(MoQRelayTest, FabricDetachPausesLocalPublisher) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  allowPublisherSubscribe(*session);
  doPublishNamespace(session, kTestNamespace);
  auto handle = makePublishHandle();
  ASSERT_NE(doPublishWithHandle(session, kTestTrackName, handle), nullptr);

  bool forwarding = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillOnce([&](const RequestUpdate& update) {
    forwarding = update.forward.has_value() && *update.forward;
  });
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return forwarding; }));
  ASSERT_TRUE(Mock::VerifyAndClearExpectations(handle.get()));

  bool paused = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillOnce([&](const RequestUpdate& update) {
    paused = update.forward.has_value() && !*update.forward;
  });
  peering->detach();
  EXPECT_TRUE(driveUntil([&] { return paused; }));
  removeSession(session);
}

// Detaching from a running relay removes the namespace routes the participant published, and
// the released participant refuses a subscribe.
TEST_P(MoQRelayTest, FabricDetachEndsNamespaceRoutes) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  auto routed = [&] {
    bool found = false;
    verifyOnRelayExec([&] {
      auto publisher = relay_->findNamespacePublisher(kTestNamespace);
      found = publisher && *publisher == announcer->sessionId();
    });
    return found;
  };
  ASSERT_TRUE(driveUntil(routed));

  peering->detach();
  EXPECT_TRUE(driveUntil([&] { return !routed(); }));
  auto refused = folly::coro::blockingWait(
      peering->subscribe(makeSubscribeRequest(RequestID(1)), createMockConsumer())
  );
  EXPECT_TRUE(refused.hasError());
}

// A namespace callback queued for the worker before detach runs after it. It must
// not announce a namespace that nothing would withdraw.
TEST_P(MoQRelayTest, FabricNamespaceCallbackAfterDetachIsIgnored) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));

  peering->detach();
  peering->namespaceMsg(kTestNamespace);
  peering->namespaceDoneMsg(kTestNamespace);
  driveIfMultiThread();
  exec_->drive();

  std::lock_guard<std::mutex> lock(announcer->mu);
  EXPECT_TRUE(announcer->namespaces.empty());
  EXPECT_TRUE(announcer->withdrawnNamespaces.empty());
}

TEST_P(MoQRelayTest, FabricReplacementPublishKeepsTrackAnnouncement) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  doPublishNamespace(session, kTestNamespace);
  auto firstConsumer = doPublish(session, kTestTrackName);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->tracks.size() == 1u;
  }));

  PublishRequest replacement;
  replacement.fullTrackName = kTestTrackName;
  replacement.requestID = RequestID(2);
  Subscriber::PublishResult secondPublish{folly::makeUnexpected(
      PublishError{RequestID(2), PublishErrorCode::INTERNAL_ERROR, "not published"}
  )};
  // The participant runs on the session executor.
  secondPublish = peering->publish(replacement, createMockSubscriptionHandle());
  ASSERT_TRUE(secondPublish.hasValue());
  int turns = 0;
  ASSERT_TRUE(driveUntil([&] { return ++turns > (relayEvb_ ? 4 : 1); }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_EQ(announcer->tracks.size(), 1u);
  }

  firstConsumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "replaced"}
  );
  turns = 0;
  ASSERT_TRUE(driveUntil([&] { return ++turns > (relayEvb_ ? 4 : 1); }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->withdrawnTracks.empty());
  }

  PublishDone replacementDone{RequestID(2), PublishDoneStatusCode::TRACK_ENDED, 0, "done"};
  ASSERT_TRUE(secondPublish->consumer->publishDone(std::move(replacementDone)).hasValue());
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->withdrawnTracks.size() == 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_EQ(announcer->withdrawnTracks[0], kTestTrackName);
  }
  removeSession(session);
}

TEST_P(MoQRelayTest, FabricInjectsNamespaceAndTrack) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));

  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);

  std::optional<SessionId> namespacePublisher;
  bool trackPublished = false;
  for (int i = 0; i < 20 && !trackPublished; ++i) {
    exec_->drive();
    verifyOnRelayExec([&] {
      namespacePublisher = relay_->findNamespacePublisher(kTestNamespace);
      auto track = relay_->findPublishState(kTestTrackName);
      trackPublished = track.publisher && *track.publisher == announcer->sessionId();
    });
  }
  ASSERT_TRUE(namespacePublisher.has_value());
  EXPECT_EQ(*namespacePublisher, announcer->sessionId());
  EXPECT_TRUE(trackPublished);
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->namespaces.empty());
    EXPECT_TRUE(announcer->tracks.empty());
  }

  peering->onNamespace(kTestNamespace, true);
  peering->onTrack(kTestTrackName, true);
  ASSERT_TRUE(driveUntil([&] {
    bool gone = false;
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      gone = !relay_->findNamespacePublisher(kTestNamespace).has_value() &&
             !(track.publisher && *track.publisher == announcer->sessionId());
    });
    return gone;
  }));
}

// Publishing one track does not claim the rest of its namespace.
TEST_P(MoQRelayTest, FabricPeerTrackDoesNotPublishNamespace) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onTrack(kTestTrackName, false);
  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      published = track.publisher && *track.publisher == announcer->sessionId();
    });
    return published;
  }));
  verifyOnRelayExec([&] {
    EXPECT_FALSE(relay_->findNamespacePublisher(kTestNamespace).has_value());
  });
}

// The new publish is announced before the old one is withdrawn. The withdraw
// must not remove the namespace or the track the new publish is using.
TEST_P(MoQRelayTest, FabricAnnounceBeforeWithdrawKeepsTrack) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      published = track.publisher && *track.publisher == announcer->sessionId();
    });
    return published;
  }));

  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  peering->onNamespace(kTestNamespace, true);
  peering->onTrack(kTestTrackName, true);
  exec_->drive();
  verifyOnRelayExec([&] {
    auto track = relay_->findPublishState(kTestTrackName);
    EXPECT_TRUE(track.publisher && *track.publisher == announcer->sessionId());
    EXPECT_TRUE(relay_->findNamespacePublisher(kTestNamespace).has_value());
  });

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  auto mockSg = createMockSubgroupConsumer();
  std::mutex gotMu;
  std::string got;
  EXPECT_CALL(*mock, beginSubgroup(9, 1, 4, testing::_))
      .WillOnce(testing::Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(mockSg))
      ));
  EXPECT_CALL(*mockSg, object(1, testing::_, testing::_, testing::_))
      .WillOnce(testing::Invoke([&](uint64_t, Payload payload, Extensions, bool) {
        std::string bytes;
        if (payload && payload->computeChainDataLength() > 0) {
          auto copy = payload->cloneCoalesced();
          bytes.assign(reinterpret_cast<const char*>(copy->data()), copy->length());
        }
        std::lock_guard<std::mutex> lock(gotMu);
        got = std::move(bytes);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      }));
  subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  FabricObject object;
  object.group = 9;
  object.subgroup = 1;
  object.objectId = 1;
  object.priority = 4;
  object.payload = {'n', 'e', 'x', 't'};
  FabricSubgroupWriter writer(1, moxygen::kVersionDraft18);
  auto encoded = writer.write(object, true);
  ASSERT_TRUE(encoded.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(encoded->data(), encoded->size(), false));
  auto events = reader.take();
  for (const auto& event : events) {
    peering->acceptEvent(kTestTrackName, 40, event);
  }
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(gotMu);
    return got == "next";
  }));
  removeSession(subscriber);
  exec_->drive();
}

// The withdraw runs while the injected publish waits for its reply. Ending the
// relay's consumer before the reply would be lost, and the publication would stay.
TEST_P(MoQRelayTest, FabricWithdrawDuringInjectEndsThePublication) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onTrack(kTestTrackName, false);
  sessionExec()->add([&] { peering->onTrack(kTestTrackName, true); });
  auto published = [&] {
    bool found = false;
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      found = track.publisher && *track.publisher == announcer->sessionId();
    });
    return found;
  };
  for (int i = 0; i < 20; ++i) {
    exec_->drive();
  }
  EXPECT_FALSE(published());
}

// A subscriber can arrive once the peered namespace is published and before the
// track announce. That subscribe has to pull, and the later track inject must
// not tear the pull down.
TEST_P(MoQRelayTest, FabricSubscribeBeforeTrackInjectPulls) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  ASSERT_TRUE(driveUntil([&] {
    bool published = false;
    verifyOnRelayExec([&] {
      auto publisher = relay_->findNamespacePublisher(kTestNamespace);
      published = publisher && *publisher == announcer->sessionId();
    });
    return published;
  }));

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  auto mockSg = createMockSubgroupConsumer();
  std::atomic<bool> got{false};
  EXPECT_CALL(*mock, beginSubgroup(3, 1, 4, testing::_))
      .WillOnce(testing::Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(mockSg))
      ));
  EXPECT_CALL(*mockSg, object(8, testing::_, testing::_, testing::_))
      .WillOnce(testing::Invoke([&](uint64_t, Payload, Extensions, bool) {
        got = true;
        return folly::makeExpected<MoQPublishError>(folly::unit);
      }));
  ON_CALL(*mockSg, endOfSubgroup())
      .WillByDefault(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ASSERT_NE(subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1)), nullptr);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  peering->onTrack(kTestTrackName, false);
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 1); });
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->unsubscribed.empty());
    EXPECT_EQ(announcer->subscribed.size(), 1u);
  }
  // The injected publish does not take the routed subscriber's consumer.
  FabricObject object;
  object.group = 3;
  object.subgroup = 1;
  object.objectId = 8;
  object.priority = 4;
  object.payload = {'p'};
  deliverPeerObject(*peering, kTestTrackName, 11, std::move(object));
  EXPECT_TRUE(driveUntil([&] { return got.load(); }));
  removeSession(subscriber);
  exec_->drive();
}

// A pull that PUBLISH_OK started ends when the last local subscriber leaves.
TEST_P(MoQRelayTest, FabricInjectedPullEndsWhenSubscribersLeave) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto subscriber = createMockSession();
  setupPublishSucceeds(subscriber);
  doSubscribeNamespaceWithForward(subscriber, kTestNamespace, /*forward=*/true);
  peering->onTrack(kTestTrackName, false);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  peerUnsubscribe(subscriber);
  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->unsubscribed.size() == 1u;
  }));
  removeSession(subscriber);
}

// A replaced subscription's late unsubscribe leaves its replacement pulling.
TEST_P(MoQRelayTest, FabricReplacedSubscribeUnsubscribeKeepsReplacement) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto first = createMockConsumer();
  auto second = createMockConsumer();
  auto request = makeSubscribeRequest(RequestID(1));
  auto firstHandle = folly::coro::blockingWait(peering->subscribe(request, first));
  ASSERT_TRUE(firstHandle.hasValue());
  request.requestID = RequestID(2);
  auto secondHandle = folly::coro::blockingWait(peering->subscribe(request, second));
  ASSERT_TRUE(secondHandle.hasValue());

  firstHandle.value()->unsubscribe(ResetStreamErrorCode::CANCELLED);
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_EQ(announcer->subscribed.size(), 1u);
    EXPECT_TRUE(announcer->unsubscribed.empty());
  }
  secondHandle.value()->unsubscribe(ResetStreamErrorCode::CANCELLED);
  std::lock_guard<std::mutex> lock(announcer->mu);
  EXPECT_EQ(announcer->unsubscribed.size(), 1u);
}

// Detaching ends the participant's pulls, so peers stop sending those tracks here.
TEST_P(MoQRelayTest, FabricDetachUnpulls) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto request = makeSubscribeRequest(RequestID(1));
  auto handle = folly::coro::blockingWait(peering->subscribe(request, createMockConsumer()));
  ASSERT_TRUE(handle.hasValue());

  peering->detach();
  exec_->drive();
  std::lock_guard<std::mutex> lock(announcer->mu);
  ASSERT_EQ(announcer->unsubscribed.size(), 1u);
  EXPECT_EQ(announcer->unsubscribed[0], kTestTrackName);
}

namespace {
// Shared, not stack: the relay can call the mocks during teardown, after the test body.
struct RelaySubscribeProbe {
  std::atomic<bool> subscribed{false};
  std::atomic<bool> unsubscribed{false};
  std::shared_ptr<TrackConsumer> consumer;
};

std::shared_ptr<RelaySubscribeProbe> expectRelaySubscribe(MockMoQSession& session) {
  auto probe = std::make_shared<RelaySubscribeProbe>();
  EXPECT_CALL(session, subscribe(_, _))
      .WillOnce([probe](SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) {
        SubscribeOk ok;
        ok.requestID = sub.requestID;
        ok.trackAlias = TrackAlias(0);
        ok.expires = std::chrono::milliseconds(0);
        ok.groupOrder = GroupOrder::OldestFirst;
        auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
        ON_CALL(*handle, unsubscribe(_)).WillByDefault([probe](auto) {
          probe->unsubscribed = true;
        });
        probe->consumer = std::move(consumer);
        probe->subscribed = true;
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            std::static_pointer_cast<Publisher::SubscriptionHandle>(handle)
        );
      });
  return probe;
}
} // namespace

// The participant keeps a relay subscribe through PUBLISH_NAMESPACE_DONE, as a session does.
TEST_P(MoQRelayTest, FabricNamespaceDoneKeepsRelaySubscribe) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publisher = createMockSession();
  auto probe = expectRelaySubscribe(*publisher);
  auto nsHandle = doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));

  nsHandle->publishNamespaceDone();
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  EXPECT_FALSE(probe->unsubscribed.load());
  removeSession(publisher);
}

// When the publisher ends the track, the participant subscribes again for its peers,
// and the relay routes that to the publisher announced since.
TEST_P(MoQRelayTest, FabricRelaySubscribeMovesToTheNextPublisher) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto first = createMockSession();
  auto second = createMockSession();
  auto firstProbe = expectRelaySubscribe(*first);
  auto secondProbe = expectRelaySubscribe(*second);
  auto firstNs = doPublishNamespace(first, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return firstProbe->subscribed.load(); }));

  firstNs->publishNamespaceDone();
  doPublishNamespace(second, kTestNamespace);
  driveIfMultiThread();
  firstProbe->consumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"}
  );
  EXPECT_TRUE(driveUntil([&] { return secondProbe->subscribed.load(); }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->endedTracks.empty());
  }
  removeSession(first);
  removeSession(second);
}

// When the only publisher ends the track, the participant tells its peers instead of
// subscribing again, which would ask the publisher to start the track over.
TEST_P(MoQRelayTest, FabricRelaySubscribeEndsTheTrackForPeers) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publisher = createMockSession();
  auto probe = expectRelaySubscribe(*publisher);
  doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));

  probe->consumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"}
  );
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return !announcer->endedTracks.empty();
  }));
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_EQ(announcer->endedTracks, std::vector<FullTrackName>{kTestTrackName});
  }
  removeSession(publisher);
}

// A namespace less specific than the publisher's does not replace it: the relay still routes
// the track to the same publisher, so its track end still reaches the peers.
TEST_P(MoQRelayTest, FabricRelaySubscribeIgnoresALessSpecificNamespace) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publisher = createMockSession();
  auto broader = createMockSession();
  auto probe = expectRelaySubscribe(*publisher);
  EXPECT_CALL(*broader, subscribe(_, _)).Times(0);
  doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));

  doPublishNamespace(broader, TrackNamespace({kTestNamespace[0]}));
  driveIfMultiThread();
  probe->consumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"}
  );
  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return !announcer->endedTracks.empty();
  }));
  removeSession(publisher);
  removeSession(broader);
}

// Once the publisher's namespace is withdrawn, the relay routes the track by the less specific
// namespace, so the track's end moves the peers to that publisher.
TEST_P(MoQRelayTest, FabricRelaySubscribeMovesToALessSpecificNamespaceAfterWithdrawal) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publisher = createMockSession();
  auto broader = createMockSession();
  auto probe = expectRelaySubscribe(*publisher);
  auto broaderProbe = expectRelaySubscribe(*broader);
  auto nsHandle = doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));

  doPublishNamespace(broader, TrackNamespace({kTestNamespace[0]}));
  driveIfMultiThread();
  nsHandle->publishNamespaceDone();
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  probe->consumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"}
  );
  EXPECT_TRUE(driveUntil([&] { return broaderProbe->subscribed.load(); }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->endedTracks.empty());
  }
  removeSession(publisher);
  removeSession(broader);
}

// The empty namespace, which draft 18 allows, covers every track, so it takes over too.
TEST_P(MoQRelayTest, FabricRelaySubscribeMovesToTheEmptyNamespaceAfterWithdrawal) {
  relay_->setAllowedNamespacePrefix(TrackNamespace(std::vector<std::string>{}));
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publisher = createMockSession();
  auto root = createMockSession(kVersionDraft18);
  auto probe = expectRelaySubscribe(*publisher);
  auto rootProbe = expectRelaySubscribe(*root);
  auto nsHandle = doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));

  doPublishNamespace(root, TrackNamespace(std::vector<std::string>{}));
  driveIfMultiThread();
  nsHandle->publishNamespaceDone();
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  probe->consumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"}
  );
  EXPECT_TRUE(driveUntil([&] { return rootProbe->subscribed.load(); }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->endedTracks.empty());
  }
  removeSession(publisher);
  removeSession(root);
}

// When the less specific namespace is withdrawn too, no publisher routes the track, so the
// track's end reaches the peers instead of a subscribe that nothing serves.
TEST_P(MoQRelayTest, FabricRelaySubscribeEndsTheTrackAfterEveryRouteIsWithdrawn) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publisher = createMockSession();
  auto broader = createMockSession();
  auto probe = expectRelaySubscribe(*publisher);
  EXPECT_CALL(*broader, subscribe(_, _)).Times(0);
  auto nsHandle = doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));

  auto broaderHandle = doPublishNamespace(broader, TrackNamespace({kTestNamespace[0]}));
  driveIfMultiThread();
  nsHandle->publishNamespaceDone();
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  broaderHandle->publishNamespaceDone();
  turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  probe->consumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "done"}
  );
  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return !announcer->endedTracks.empty();
  }));
  removeSession(publisher);
  removeSession(broader);
}

// The publisher sends an object past its End of Track, and each later SUBSCRIBE_OK has that object
// as Largest. The participant tells its peers that the track ended and does not subscribe again.
TEST_P(MoQRelayTest, FabricRelaySubscribeEndsAMalformedTrackForPeers) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10, .maxCachedGroupsPerTrack = 10});
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));

  // Shared because the mocks outlive the test body.
  struct Upstream {
    std::atomic<int> subscribes{0};
    std::shared_ptr<TrackConsumer> consumer;
  };
  constexpr int kMaxSubscribes = 20;
  auto upstream = std::make_shared<Upstream>();
  auto publisher = createMockSession();
  ON_CALL(*publisher, subscribe(_, _))
      .WillByDefault(
          [upstream](SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer)
              -> folly::coro::Task<Publisher::SubscribeResult> {
            const int previous = upstream->subscribes.load();
            if (previous == kMaxSubscribes) {
              co_return folly::makeUnexpected(
                  SubscribeError{sub.requestID, SubscribeErrorCode::INTERNAL_ERROR, "too many"}
              );
            }
            SubscribeOk ok;
            ok.requestID = sub.requestID;
            ok.trackAlias = TrackAlias(0);
            ok.expires = std::chrono::milliseconds(0);
            ok.groupOrder = GroupOrder::OldestFirst;
            if (previous == 0) {
              upstream->consumer = std::move(consumer);
            } else {
              ok.largest = AbsoluteLocation{1, 0};
            }
            upstream->subscribes = previous + 1;
            co_return std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
          }
      );
  doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return upstream->subscribes.load() == 1; }));
  int turns = 0;
  driveUntil([&] { return ++turns > 20; });

  ObjectHeader end;
  end.status = ObjectStatus::END_OF_TRACK;
  EXPECT_TRUE(upstream->consumer->objectStream(end, nullptr, /*lastInGroup=*/true).hasValue());
  ObjectHeader pastTheEnd;
  pastTheEnd.group = 1;
  pastTheEnd.length = 0;
  // The relay can refuse this object.
  (void)upstream->consumer->objectStream(pastTheEnd, nullptr, /*lastInGroup=*/false);

  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return !announcer->endedTracks.empty();
  }));
  turns = 0;
  driveUntil([&] { return ++turns > 50; });
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_EQ(announcer->endedTracks, std::vector<FullTrackName>{kTestTrackName});
  }
  EXPECT_EQ(upstream->subscribes.load(), 1);
  upstream->consumer.reset();
  removeSession(publisher);
}

// A publisher that goes away without ending the track does not end it for peers: the track
// may come back from a publisher on another node.
TEST_P(MoQRelayTest, FabricRelaySubscribeLostPublisherDoesNotEndTheTrack) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto first = createMockSession();
  auto second = createMockSession();
  auto firstProbe = expectRelaySubscribe(*first);
  auto secondProbe = expectRelaySubscribe(*second);
  auto firstNs = doPublishNamespace(first, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return firstProbe->subscribed.load(); }));

  firstNs->publishNamespaceDone();
  driveIfMultiThread();
  firstProbe->consumer->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "upstream disconnect"}
  );
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->endedTracks.empty());
  }
  doPublishNamespace(second, kTestNamespace);
  EXPECT_TRUE(driveUntil([&] { return secondProbe->subscribed.load(); }));
  removeSession(first);
  removeSession(second);
}

// A subgroup sent through the relay keeps the header flags its publisher wrote. Only its
// first object can begin the subgroup.
TEST_P(MoQRelayTest, FabricRelaySubscribeKeepsSubgroupHeaderFlags) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto publisher = createMockSession();
  auto probe = expectRelaySubscribe(*publisher);
  doPublishNamespace(publisher, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));

  TrackConsumer::BeginSubgroupOptions options;
  options.containsLastInGroup = true;
  options.beginsWithFirstObject = true;
  auto subgroup = probe->consumer->beginSubgroup(5, 0, 3, options);
  ASSERT_TRUE(subgroup.hasValue());
  ASSERT_TRUE(subgroup.value()->object(0, folly::IOBuf::copyBuffer("a")).hasValue());
  ASSERT_TRUE(subgroup.value()->object(1, folly::IOBuf::copyBuffer("b"), {}, true).hasValue());
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->sent.size() == 2u;
  }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->sent[0].object.subgroupEndsGroup);
    EXPECT_TRUE(announcer->sent[0].object.beginsWithFirstObject);
    EXPECT_TRUE(announcer->sent[1].object.subgroupEndsGroup);
    EXPECT_FALSE(announcer->sent[1].object.beginsWithFirstObject);
  }
  removeSession(publisher);
}

// A peer's track end reaches a routed subscribe as PUBLISH_DONE once its open subgroups end.
TEST_P(MoQRelayTest, FabricPeerTrackEndWaitsForOpenSubgroups) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto consumer = createMockConsumer();
  ON_CALL(*consumer, beginSubgroup(_, _, _, _)).WillByDefault([&](auto, auto, auto, auto) {
    auto subgroup = createMockSubgroupConsumer();
    ON_CALL(*subgroup, object(_, _, _, _))
        .WillByDefault(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    return folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(subgroup)
    );
  });
  std::optional<PublishDone> done;
  EXPECT_CALL(*consumer, publishDone(_)).WillOnce([&](PublishDone publishDone) {
    done = std::move(publishDone);
    return folly::makeExpected<MoQPublishError>(folly::unit);
  });
  auto handle =
      folly::coro::blockingWait(peering->subscribe(makeSubscribeRequest(RequestID(1)), consumer));
  ASSERT_TRUE(handle.hasValue());

  FabricSubgroupWriter writer{1, moxygen::kVersionDraft18};
  FabricStreamReader reader{moxygen::kVersionDraft18};
  FabricObject object;
  object.group = 3;
  object.objectId = 1;
  object.payload.assign(1, 'x');
  auto encoded = writer.write(object, true);
  ASSERT_TRUE(encoded.has_value());
  ASSERT_TRUE(reader.ingest(encoded->data(), encoded->size(), false));
  for (const auto& event : reader.take()) {
    peering->acceptEvent(kTestTrackName, 11, event);
  }

  FabricObject marker;
  marker.group = kFabricTrackEndGroup;
  marker.status = static_cast<uint8_t>(ObjectStatus::END_OF_TRACK);
  marker.lastInGroup = true;
  deliverPeerObject(*peering, kTestTrackName, 12, marker);
  EXPECT_FALSE(done.has_value());

  FabricStreamReader::Event end;
  end.kind = FabricStreamReader::Event::Kind::End;
  peering->acceptEvent(kTestTrackName, 11, end);
  ASSERT_TRUE(done.has_value());
  EXPECT_EQ(done->statusCode, PublishDoneStatusCode::TRACK_ENDED);
  std::lock_guard<std::mutex> lock(announcer->mu);
  EXPECT_EQ(announcer->unsubscribed, std::vector<FullTrackName>{kTestTrackName});
}

// A peer subscribe that arrives before the core is armed reaches the relay once it is.
TEST_P(MoQRelayTest, FabricPeerSubscribeBeforeArmReachesRelay) {
  auto core = std::make_shared<FabricCore>();
  core->setWorker(sessionWorker(exec_));
  core->addRelay(relay_, {});
  auto publisher = createMockSession();
  auto probe = expectRelaySubscribe(*publisher);
  doPublishNamespace(publisher, kTestNamespace);

  core->onSubscribe(
      {},
      std::vector<std::string>(kTestTrackName.trackNamespace.trackNamespace),
      kTestTrackName.trackName,
      1
  );
  core->arm();
  EXPECT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));
  // The participants detach on the worker before their relays go.
  core->disarm();
  exec_->drive();
  removeSession(publisher);
}

// Names published before the participant attaches are announced when the relay
// replays them.
TEST_P(MoQRelayTest, FabricAnnouncesNamesPublishedBeforeAttach) {
  auto session = createMockSession();
  doPublishNamespace(session, kTestNamespace);
  auto consumer = doPublish(session, kTestTrackName);
  driveIfMultiThread();

  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->namespaces.size() == 1u && announcer->tracks.size() == 1u;
  }));
  removeSession(session);
}

// The subscriber connects before any publisher has announced. The subscribe has
// to pull immediately, and the later announce must not drop that pull.
TEST_P(MoQRelayTest, FabricSubscribeBeforeAnnouncePulls) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  ASSERT_NE(subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1)), nullptr);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 1); });
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->unsubscribed.empty());
    ASSERT_EQ(announcer->subscribed.size(), 1u);
    EXPECT_EQ(announcer->subscribed[0], kTestTrackName);
  }
  removeSession(subscriber);
  exec_->drive();
}

// A peered subscribe that matches a client's PUBLISH_NAMESPACE subscribes that
// track from the client. A track outside the namespace does not.
TEST_P(MoQRelayTest, FabricNamespaceSubscribePullsPublisher) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  std::atomic<int> pulls{0};
  EXPECT_CALL(*session, subscribe(_, _))
      .WillOnce([&](SubscribeRequest sub, std::shared_ptr<TrackConsumer>) {
        EXPECT_EQ(sub.fullTrackName, kTestTrackName);
        EXPECT_TRUE(sub.forward);
        pulls.fetch_add(1);
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            acceptNamespaceSubscribe(std::move(sub))
        );
      });
  doPublishNamespace(session, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return pulls.load() == 1; }));

  peering->onSubscribe(FullTrackName{TrackNamespace{{"other"}}, "track"});
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 4 : 1); });
  EXPECT_EQ(pulls.load(), 1);
  removeSession(session);
  exec_->drive();
}

// The peered subscribe can arrive before the namespace. The later
// PUBLISH_NAMESPACE subscribes the matching track from that client.
TEST_P(MoQRelayTest, FabricSubscribeBeforeNamespacePullsPublisher) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onSubscribe(kTestTrackName);

  auto session = createMockSession();
  std::atomic<bool> pulled{false};
  EXPECT_CALL(*session, subscribe(_, _))
      .WillOnce([&](SubscribeRequest sub, std::shared_ptr<TrackConsumer>) {
        EXPECT_EQ(sub.fullTrackName, kTestTrackName);
        EXPECT_TRUE(sub.forward);
        pulled.store(true);
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            acceptNamespaceSubscribe(std::move(sub))
        );
      });
  doPublishNamespace(session, kTestNamespace);
  ASSERT_TRUE(driveUntil([&] { return pulled.load(); }));
  removeSession(session);
  exec_->drive();
}

// A subscribe that arrived before any publisher is served by the fabric fallback.
// A later local PUBLISH_NAMESPACE is not reached through fabric, so that
// subscription ends and the subscriber's next SUBSCRIBE reaches the local publisher.
TEST_P(MoQRelayTest, FabricLocalPublisherEndsFallbackSubscription) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));

  auto subscriber = createMockSession();
  auto first = createMockConsumer();
  std::atomic<bool> ended{false};
  EXPECT_CALL(*first, publishDone(_)).WillOnce([&](const PublishDone&) {
    ended.store(true);
    return folly::unit;
  });
  ASSERT_NE(subscribeToTrack(subscriber, kTestTrackName, first, RequestID(1)), nullptr);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  auto session = createMockSession();
  std::atomic<bool> pulled{false};
  EXPECT_CALL(*session, subscribe(_, _))
      .WillOnce([&](SubscribeRequest sub, std::shared_ptr<TrackConsumer>) {
        EXPECT_EQ(sub.fullTrackName, kTestTrackName);
        pulled.store(true);
        return folly::coro::makeTask<Publisher::SubscribeResult>(
            acceptNamespaceSubscribe(std::move(sub))
        );
      });
  doPublishNamespace(session, kTestNamespace);
  ASSERT_TRUE(driveUntil([&] { return ended.load(); }));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->unsubscribed.size() == 1u;
  }));
  EXPECT_FALSE(pulled.load());

  auto second = createMockConsumer();
  ASSERT_NE(subscribeToTrack(subscriber, kTestTrackName, second, RequestID(3)), nullptr);
  ASSERT_TRUE(driveUntil([&] { return pulled.load(); }));
  removeSession(subscriber);
  removeSession(session);
  exec_->drive();
}

TEST_P(MoQRelayTest, FabricSendsObjectsToSubscribedPeer) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  allowPublisherSubscribe(*session);
  doPublishNamespace(session, kTestNamespace);
  auto consumer = doPublish(session, kTestTrackName);
  peering->onSubscribe(kTestTrackName);
  int turns = 0;
  ASSERT_TRUE(driveUntil([&] { return ++turns > (relayEvb_ ? 4 : 1); }));

  ObjectHeader header(9, 2, 4, /*priority=*/6, ObjectStatus::NORMAL);
  auto payload = folly::IOBuf::copyBuffer(std::string("hello-peer"));
  ASSERT_TRUE(consumer->objectStream(header, std::move(payload), true).hasValue());
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->sent.size() == 1u;
  }));
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    ASSERT_EQ(announcer->sent.size(), 1u);
    EXPECT_EQ(announcer->sent[0].ftn, kTestTrackName);
    const auto& object = announcer->sent[0].object;
    EXPECT_EQ(object.group, 9u);
    EXPECT_EQ(object.subgroup, 2u);
    EXPECT_EQ(object.objectId, 4u);
    EXPECT_EQ(object.priority, 6);
    EXPECT_TRUE(object.lastInGroup);
    EXPECT_FALSE(object.datagram);
    EXPECT_EQ(object.status, static_cast<uint8_t>(ObjectStatus::NORMAL));
    EXPECT_EQ(std::string(object.payload.begin(), object.payload.end()), "hello-peer");
  }
  removeSession(session);
}

// A publisher that published before anyone subscribed is paused. A later peer
// subscribe has to send REQUEST_UPDATE forward=true or it never writes objects.
TEST_P(MoQRelayTest, FabricSubscribeResumesPausedPublisher) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  allowPublisherSubscribe(*session);
  doPublishNamespace(session, kTestNamespace);
  auto handle = makePublishHandle();
  doPublishWithHandle(session, kTestTrackName, handle);

  bool resumed = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillOnce([&](const RequestUpdate& update) {
    resumed = update.forward.has_value() && *update.forward;
  });

  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return resumed; }));
  ASSERT_TRUE(Mock::VerifyAndClearExpectations(handle.get()));

  removeSession(session);
}

// A peer subscriber is already interested when the publisher starts. PUBLISH_OK
// has to carry forward=1, which the relay applies as a request update.
TEST_P(MoQRelayTest, FabricSubscribeBeforePublisherResumes) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onSubscribe(kTestTrackName);

  auto session = createMockSession();
  ON_CALL(*session, subscribe(_, _)).WillByDefault([](SubscribeRequest sub, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(acceptNamespaceSubscribe(std::move(sub)
    ));
  });
  doPublishNamespace(session, kTestNamespace);
  auto handle = makePublishHandle();
  bool resumed = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillOnce([&](const RequestUpdate& update) {
    resumed = update.forward.has_value() && *update.forward;
  });
  doPublishWithHandle(session, kTestTrackName, handle);
  ASSERT_TRUE(driveUntil([&] { return resumed; }));
  removeSession(session);
}

// A peer subscribes before the publisher sends PUBLISH_NAMESPACE and PUBLISH.
// The PUBLISH has to keep forwarding to the peer: a relay subscribe started for
// the namespace must not displace it or pause the publisher.
TEST_P(MoQRelayTest, FabricSubscribeBeforeNamespaceAndPublishDeliversObjects) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onSubscribe(kTestTrackName);
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });

  auto session = createMockSession();
  ON_CALL(*session, subscribe(_, _)).WillByDefault([](SubscribeRequest sub, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(acceptNamespaceSubscribe(std::move(sub)
    ));
  });
  auto handle = makePublishHandle();
  std::atomic<bool> paused{false};
  ON_CALL(*handle, requestUpdateCalled(_)).WillByDefault([&](const RequestUpdate& update) {
    if (update.forward.has_value() && !*update.forward) {
      paused.store(true);
    }
  });
  doPublishNamespace(session, kTestNamespace);
  auto consumer = doPublishWithHandle(session, kTestTrackName, handle);
  turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  EXPECT_FALSE(paused.load());

  ObjectHeader header(1, 0, 0, /*priority=*/6, ObjectStatus::NORMAL);
  ASSERT_TRUE(
      consumer->objectStream(header, folly::IOBuf::copyBuffer(std::string("x")), true).hasValue()
  );
  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->sent.size() == 1u;
  }));
  removeSession(session);
}

// The relay subscribe for a peer is in place when the publisher sends PUBLISH. The
// PUBLISH takes the track over and keeps forwarding to the peer.
TEST_P(MoQRelayTest, FabricPublishAfterRelaySubscribeDeliversObjects) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  auto probe = expectRelaySubscribe(*session);
  doPublishNamespace(session, kTestNamespace);
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return probe->subscribed.load(); }));
  int turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });

  auto handle = makePublishHandle();
  std::atomic<bool> paused{false};
  ON_CALL(*handle, requestUpdateCalled(_)).WillByDefault([&](const RequestUpdate& update) {
    if (update.forward.has_value() && !*update.forward) {
      paused.store(true);
    }
  });
  auto consumer = doPublishWithHandle(session, kTestTrackName, handle);
  turns = 0;
  driveUntil([&] { return ++turns > (relayEvb_ ? 8 : 2); });
  EXPECT_FALSE(paused.load());

  ObjectHeader header(1, 0, 0, /*priority=*/6, ObjectStatus::NORMAL);
  ASSERT_TRUE(
      consumer->objectStream(header, folly::IOBuf::copyBuffer(std::string("x")), true).hasValue()
  );
  EXPECT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->sent.size() == 1u;
  }));
  removeSession(session);
}

// A live subgroup used to hide the forward=0 update: removeSubscriber waits for
// the subgroup to end before onEmpty, and suppresses forwardChanged. The
// publisher then keeps sending after the last peer subscriber has left.
TEST_P(MoQRelayTest, FabricUnsubscribePausesPublisher) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  allowPublisherSubscribe(*session);
  doPublishNamespace(session, kTestNamespace);
  auto handle = makePublishHandle();
  auto consumer = doPublishWithHandle(session, kTestTrackName, handle);
  ASSERT_NE(consumer, nullptr);

  bool forwarding = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillOnce([&](const RequestUpdate& update) {
    forwarding = update.forward.has_value() && *update.forward;
  });
  peering->onSubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return forwarding; }));
  ASSERT_TRUE(Mock::VerifyAndClearExpectations(handle.get()));

  std::shared_ptr<SubgroupConsumer> subgroup;
  withSessionContext(session, [&] {
    auto opened = consumer->beginSubgroup(1, 0, 0);
    ASSERT_TRUE(opened.hasValue());
    subgroup = opened.value();
    auto wrote = subgroup->object(0, folly::IOBuf::copyBuffer("x"));
    ASSERT_TRUE(wrote.hasValue());
  });
  ASSERT_NE(subgroup, nullptr);

  bool paused = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillOnce([&](const RequestUpdate& update) {
    paused = update.forward.has_value() && !*update.forward;
  });
  peering->onUnsubscribe(kTestTrackName);
  ASSERT_TRUE(driveUntil([&] { return paused; }));
  // A mock session does not reset its open streams when it closes.
  withSessionContext(session, [&] { subgroup->reset(ResetStreamErrorCode::CANCELLED); });
  subgroup.reset();
  removeSession(session);
}

// A directly connected client that is still forwarding keeps the publisher going
// after the last peering subscriber leaves.
TEST_P(MoQRelayTest, FabricUnsubscribeKeepsForwardingClient) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  auto session = createMockSession();
  allowPublisherSubscribe(*session);
  doPublishNamespace(session, kTestNamespace);
  auto handle = makePublishHandle();
  ASSERT_NE(doPublishWithHandle(session, kTestTrackName, handle), nullptr);

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  EXPECT_CALL(*mock, beginSubgroup(_, _, _, _))
      .WillRepeatedly(Return(folly::makeExpected<MoQPublishError>(
          std::static_pointer_cast<SubgroupConsumer>(createMockSubgroupConsumer())
      )));
  bool forwarding = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillRepeatedly([&](const RequestUpdate& update) {
    if (update.forward.has_value() && *update.forward) {
      forwarding = true;
    }
  });
  subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1));
  ASSERT_TRUE(driveUntil([&] { return forwarding; }));
  ASSERT_TRUE(Mock::VerifyAndClearExpectations(handle.get()));

  bool paused = false;
  EXPECT_CALL(*handle, requestUpdateCalled(_)).WillRepeatedly([&](const RequestUpdate& update) {
    if (update.forward.has_value() && !*update.forward) {
      paused = true;
    }
  });
  peering->onSubscribe(kTestTrackName);
  peering->onUnsubscribe(kTestTrackName);
  driveUntil([&] { return paused; }, 20);
  EXPECT_FALSE(paused);
  removeSession(subscriber);
  removeSession(session);
  // The last local subscriber leaving queues a publisher update. Run it before
  // the mock handle is destroyed with the test.
  exec_->drive();
}

TEST_P(MoQRelayTest, FabricDeliversObjectsToLocalSubscriber) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  bool published = false;
  for (int i = 0; i < 20 && !published; ++i) {
    exec_->drive();
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      published = track.publisher && *track.publisher == announcer->sessionId();
    });
  }
  ASSERT_TRUE(published);

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  auto mockSg = createMockSubgroupConsumer();
  std::mutex gotMu;
  std::string got;
  EXPECT_CALL(*mock, beginSubgroup(3, 1, 4, testing::_))
      .WillOnce(testing::Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(mockSg))
      ));
  EXPECT_CALL(*mockSg, object(8, testing::_, testing::_, testing::_))
      .WillOnce(testing::Invoke([&](uint64_t, Payload payload, Extensions, bool) {
        std::string bytes;
        if (payload && payload->computeChainDataLength() > 0) {
          auto copy = payload->cloneCoalesced();
          bytes.assign(reinterpret_cast<const char*>(copy->data()), copy->length());
        }
        std::lock_guard<std::mutex> lock(gotMu);
        got = std::move(bytes);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      }));
  EXPECT_CALL(*mockSg, endOfSubgroup())
      .WillRepeatedly(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return !announcer->subscribed.empty();
  }));

  FabricObject object;
  object.group = 3;
  object.subgroup = 1;
  object.objectId = 8;
  object.priority = 4;
  object.payload = {'p', 'i', 'n', 'g'};
  FabricSubgroupWriter writer(1, moxygen::kVersionDraft18);
  auto encoded = writer.write(object, true);
  ASSERT_TRUE(encoded.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(encoded->data(), encoded->size(), true));
  auto events = reader.take();
  for (const auto& event : events) {
    peering->acceptEvent(kTestTrackName, 11, event);
  }
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(gotMu);
    return got.size() == 4u;
  }));
  {
    std::lock_guard<std::mutex> lock(gotMu);
    EXPECT_EQ(got, "ping");
  }
  {
    std::lock_guard<std::mutex> lock(announcer->mu);
    EXPECT_TRUE(announcer->sent.empty());
    ASSERT_EQ(announcer->subscribed.size(), 1u);
    EXPECT_EQ(announcer->subscribed[0], kTestTrackName);
  }
  removeSession(subscriber);
}

// The peered publisher keeps the same subgroup after the local subscriber
// leaves and comes back. The objects that arrived while nobody was listening
// reset that subgroup, so the next object has to open it again.
TEST_P(MoQRelayTest, FabricResubscribeReceivesOpenSubgroup) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  bool published = false;
  for (int i = 0; i < 20 && !published; ++i) {
    exec_->drive();
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      published = track.publisher && *track.publisher == announcer->sessionId();
    });
  }
  ASSERT_TRUE(published);

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  auto mockSg = createMockSubgroupConsumer();
  EXPECT_CALL(*mock, beginSubgroup(3, 1, 4, testing::_))
      .WillOnce(testing::Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(mockSg))
      ));
  EXPECT_CALL(*mockSg, object(testing::_, testing::_, testing::_, testing::_))
      .WillRepeatedly(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_CALL(*mockSg, endOfSubgroup())
      .WillRepeatedly(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_CALL(*mockSg, reset(testing::_)).WillRepeatedly(testing::Return());
  subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  FabricSubgroupWriter writer(1, moxygen::kVersionDraft18);
  FabricStreamReader reader(moxygen::kVersionDraft18);
  auto deliver = [&](uint64_t objectId, std::string bytes, bool start) {
    FabricObject object;
    object.group = 3;
    object.subgroup = 1;
    object.objectId = objectId;
    object.priority = 4;
    object.payload.assign(bytes.begin(), bytes.end());
    auto encoded = writer.write(object, start);
    if (!encoded || !reader.ingest(encoded->data(), encoded->size(), false)) {
      ADD_FAILURE() << "subgroup object did not encode";
      return;
    }
    auto events = reader.take();
    for (const auto& event : events) {
      peering->acceptEvent(kTestTrackName, 11, event);
    }
  };
  deliver(8, "ping", true);
  exec_->drive();

  removeSession(subscriber);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->unsubscribed.size() == 1u;
  }));
  // One more object while nobody is forwarding. The relay drops the subgroup.
  deliver(9, "gap", false);
  exec_->drive();

  auto again = createMockSession();
  auto mockAgain = createMockConsumer();
  auto sgAgain = createMockSubgroupConsumer();
  std::mutex gotMu;
  std::string got;
  EXPECT_CALL(*mockAgain, beginSubgroup(3, 1, 4, testing::_))
      .WillOnce(testing::Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(sgAgain))
      ));
  EXPECT_CALL(*sgAgain, object(10, testing::_, testing::_, testing::_))
      .WillOnce(testing::Invoke([&](uint64_t, Payload payload, Extensions, bool) {
        std::string bytes;
        if (payload && payload->computeChainDataLength() > 0) {
          auto copy = payload->cloneCoalesced();
          bytes.assign(reinterpret_cast<const char*>(copy->data()), copy->length());
        }
        std::lock_guard<std::mutex> lock(gotMu);
        got = std::move(bytes);
        return folly::makeExpected<MoQPublishError>(folly::unit);
      }));
  subscribeToTrack(again, kTestTrackName, mockAgain, RequestID(2));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 2u;
  }));
  deliver(10, "pong", false);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(gotMu);
    return got.size() == 4u;
  }));
  {
    std::lock_guard<std::mutex> lock(gotMu);
    EXPECT_EQ(got, "pong");
  }
  removeSession(again);
  exec_->drive();
}

// The publisher opens the subgroup again on a new stream. An object still
// arriving on the previous stream must not open the subgroup over the new one.
TEST_P(MoQRelayTest, FabricOldStreamDoesNotResetNewSubgroup) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  bool published = false;
  for (int i = 0; i < 20 && !published; ++i) {
    exec_->drive();
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      published = track.publisher && *track.publisher == announcer->sessionId();
    });
  }
  ASSERT_TRUE(published);

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  auto mockSg = createMockSubgroupConsumer();
  std::atomic<int> opened{0};
  EXPECT_CALL(*mock, beginSubgroup(3, 1, 4, testing::_))
      .WillRepeatedly(testing::DoAll(
          testing::InvokeWithoutArgs([&] { opened.fetch_add(1); }),
          testing::Return(folly::makeExpected<MoQPublishError>(
              std::static_pointer_cast<SubgroupConsumer>(mockSg)
          ))
      ));
  std::mutex gotMu;
  std::vector<std::string> got;
  EXPECT_CALL(*mockSg, object(testing::_, testing::_, testing::_, testing::_))
      .WillRepeatedly(testing::Invoke([&](uint64_t, Payload payload, Extensions, bool) {
        std::string bytes;
        if (payload && payload->computeChainDataLength() > 0) {
          auto copy = payload->cloneCoalesced();
          bytes.assign(reinterpret_cast<const char*>(copy->data()), copy->length());
        }
        std::lock_guard<std::mutex> lock(gotMu);
        got.push_back(std::move(bytes));
        return folly::makeExpected<MoQPublishError>(folly::unit);
      }));
  EXPECT_CALL(*mockSg, endOfSubgroup())
      .WillRepeatedly(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_CALL(*mockSg, reset(testing::_)).WillRepeatedly(testing::Return());
  subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  auto deliver = [&](uint64_t streamId,
                     FabricSubgroupWriter& writer,
                     FabricStreamReader& reader,
                     uint64_t objectId,
                     std::string bytes,
                     bool start) {
    FabricObject object;
    object.group = 3;
    object.subgroup = 1;
    object.objectId = objectId;
    object.priority = 4;
    object.payload.assign(bytes.begin(), bytes.end());
    auto encoded = writer.write(object, start);
    if (!encoded || !reader.ingest(encoded->data(), encoded->size(), false)) {
      ADD_FAILURE() << "subgroup object did not encode";
      return;
    }
    auto events = reader.take();
    for (const auto& event : events) {
      peering->acceptEvent(kTestTrackName, streamId, event);
    }
  };
  FabricSubgroupWriter firstWriter(1, moxygen::kVersionDraft18);
  FabricStreamReader firstReader(moxygen::kVersionDraft18);
  FabricSubgroupWriter nextWriter(1, moxygen::kVersionDraft18);
  FabricStreamReader nextReader(moxygen::kVersionDraft18);
  deliver(11, firstWriter, firstReader, 1, "old1", true);
  exec_->drive();
  deliver(22, nextWriter, nextReader, 1, "new1", true);
  ASSERT_TRUE(driveUntil([&] { return opened.load() == 2; }));
  deliver(11, firstWriter, firstReader, 2, "late", false);
  exec_->drive();
  EXPECT_EQ(opened.load(), 2);
  deliver(22, nextWriter, nextReader, 2, "live", false);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(gotMu);
    return !got.empty() && got.back() == "live";
  }));
  {
    std::lock_guard<std::mutex> lock(gotMu);
    EXPECT_EQ(std::count(got.begin(), got.end(), "late"), 0);
  }
  removeSession(subscriber);
  exec_->drive();
}

// Two streams of one track are two subgroups. An object still arriving on the
// first must not write into the second, and closing the first must not reset
// the second. Their subgroups differ: the forwarder keeps one live copy of a
// group and subgroup, and a second copy resets the first consumer.
TEST_P(MoQRelayTest, FabricStreamsOfOneTrackStayApart) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  bool published = false;
  for (int i = 0; i < 20 && !published; ++i) {
    exec_->drive();
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      published = track.publisher && *track.publisher == announcer->sessionId();
    });
  }
  ASSERT_TRUE(published);

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  auto firstSg = createMockSubgroupConsumer();
  auto secondSg = createMockSubgroupConsumer();
  std::atomic<int> opened{0};
  EXPECT_CALL(*mock, beginSubgroup(3, 1, 4, testing::_))
      .WillOnce(testing::DoAll(
          testing::InvokeWithoutArgs([&] { opened.fetch_add(1); }),
          testing::Return(folly::makeExpected<MoQPublishError>(
              std::static_pointer_cast<SubgroupConsumer>(firstSg)
          ))
      ));
  EXPECT_CALL(*mock, beginSubgroup(3, 2, 4, testing::_))
      .WillOnce(testing::DoAll(
          testing::InvokeWithoutArgs([&] { opened.fetch_add(1); }),
          testing::Return(folly::makeExpected<MoQPublishError>(
              std::static_pointer_cast<SubgroupConsumer>(secondSg)
          ))
      ));
  std::mutex gotMu;
  std::string firstGot;
  std::string secondGot;
  auto remember = [&](std::string& dest, Payload payload) {
    std::string bytes;
    if (payload && payload->computeChainDataLength() > 0) {
      auto copy = payload->cloneCoalesced();
      bytes.assign(reinterpret_cast<const char*>(copy->data()), copy->length());
    }
    std::lock_guard<std::mutex> lock(gotMu);
    dest = std::move(bytes);
  };
  EXPECT_CALL(*firstSg, object(testing::_, testing::_, testing::_, testing::_))
      .WillRepeatedly(testing::Invoke([&](uint64_t, Payload payload, Extensions, bool) {
        remember(firstGot, std::move(payload));
        return folly::makeExpected<MoQPublishError>(folly::unit);
      }));
  EXPECT_CALL(*secondSg, object(testing::_, testing::_, testing::_, testing::_))
      .WillRepeatedly(testing::Invoke([&](uint64_t, Payload payload, Extensions, bool) {
        remember(secondGot, std::move(payload));
        return folly::makeExpected<MoQPublishError>(folly::unit);
      }));
  EXPECT_CALL(*firstSg, endOfSubgroup())
      .WillRepeatedly(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_CALL(*secondSg, endOfSubgroup())
      .WillRepeatedly(testing::Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  std::atomic<int> firstResets{0};
  std::atomic<int> secondResets{0};
  EXPECT_CALL(*firstSg, reset(testing::_)).WillRepeatedly(testing::Invoke([&](auto&&) {
    firstResets.fetch_add(1);
  }));
  EXPECT_CALL(*secondSg, reset(testing::_)).WillRepeatedly(testing::Invoke([&](auto&&) {
    secondResets.fetch_add(1);
  }));
  subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  auto deliver = [&](uint64_t streamId,
                     FabricSubgroupWriter& writer,
                     FabricStreamReader& reader,
                     uint64_t objectId,
                     std::string bytes,
                     bool start,
                     uint64_t subgroup) {
    FabricObject object;
    object.group = 3;
    object.subgroup = subgroup;
    object.objectId = objectId;
    object.priority = 4;
    object.payload.assign(bytes.begin(), bytes.end());
    auto encoded = writer.write(object, start);
    if (!encoded || !reader.ingest(encoded->data(), encoded->size(), false)) {
      ADD_FAILURE() << "subgroup object did not encode";
      return;
    }
    auto events = reader.take();
    for (const auto& event : events) {
      peering->acceptEvent(kTestTrackName, streamId, event);
    }
  };
  FabricSubgroupWriter firstWriter(1, moxygen::kVersionDraft18);
  FabricStreamReader firstReader(moxygen::kVersionDraft18);
  FabricSubgroupWriter secondWriter(1, moxygen::kVersionDraft18);
  FabricStreamReader secondReader(moxygen::kVersionDraft18);
  deliver(11, firstWriter, firstReader, 1, "old1", true, 1);
  exec_->drive();
  deliver(12, secondWriter, secondReader, 1, "new1", true, 2);
  ASSERT_TRUE(driveUntil([&] { return opened.load() == 2; }));
  deliver(11, firstWriter, firstReader, 2, "late", false, 1);
  exec_->drive();
  EXPECT_EQ(opened.load(), 2);
  {
    std::lock_guard<std::mutex> lock(gotMu);
    EXPECT_EQ(firstGot, "late");
    EXPECT_EQ(secondGot, "new1");
  }
  peering->finishIngress(kTestTrackName, 11, true);
  exec_->drive();
  EXPECT_EQ(firstResets.load(), 1);
  EXPECT_EQ(secondResets.load(), 0);
  deliver(12, secondWriter, secondReader, 2, "live", false, 2);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(gotMu);
    return secondGot == "live";
  }));
  EXPECT_EQ(opened.load(), 2);
  EXPECT_EQ(secondResets.load(), 0);
  removeSession(subscriber);
  exec_->drive();
}

// Data is still arriving when the last local subscriber disconnects. The open
// subgroup must not hide forward=0, or the peered publisher keeps sending.
TEST_P(MoQRelayTest, FabricOpenSubgroupDisconnectUnpulls) {
  auto announcer = std::make_shared<RecordingAnnouncer>();
  auto peering = makeFabricParticipant(relay_, announcer, exec_, teardowns_);
  ASSERT_TRUE(driveUntil([&] { return peering->ready(); }));
  peering->onNamespace(kTestNamespace, false);
  peering->onTrack(kTestTrackName, false);
  bool published = false;
  for (int i = 0; i < 20 && !published; ++i) {
    exec_->drive();
    verifyOnRelayExec([&] {
      auto track = relay_->findPublishState(kTestTrackName);
      published = track.publisher && *track.publisher == announcer->sessionId();
    });
  }
  ASSERT_TRUE(published);

  auto subscriber = createMockSession();
  auto mock = createMockConsumer();
  auto mockSg = createMockSubgroupConsumer();
  std::atomic<bool> opened{false};
  EXPECT_CALL(*mock, beginSubgroup(3, 1, 4, testing::_))
      .WillOnce(testing::DoAll(
          testing::InvokeWithoutArgs([&] { opened = true; }),
          testing::Return(folly::makeExpected<MoQPublishError>(
              std::static_pointer_cast<SubgroupConsumer>(mockSg)
          ))
      ));
  subscribeToTrack(subscriber, kTestTrackName, mock, RequestID(1));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 1u;
  }));

  FabricStreamReader::Event header;
  header.kind = FabricStreamReader::Event::Kind::Subgroup;
  header.object.group = 3;
  header.object.subgroup = 1;
  header.object.priority = 4;
  peering->acceptEvent(kTestTrackName, 11, header);
  ASSERT_TRUE(driveUntil([&] { return opened.load(); }));

  removeSession(subscriber);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->unsubscribed.size() == 1u;
  }));

  // The subgroup is still open, so the next subscriber joins that forwarder.
  // Disconnecting them has to pause the publisher again.
  auto subscriber2 = createMockSession();
  auto mock2 = createMockConsumer();
  auto mockSg2 = createMockSubgroupConsumer();
  ON_CALL(*mock2, beginSubgroup(testing::_, testing::_, testing::_, testing::_))
      .WillByDefault(testing::Return(
          folly::makeExpected<MoQPublishError>(std::static_pointer_cast<SubgroupConsumer>(mockSg2))
      ));
  subscribeToTrack(subscriber2, kTestTrackName, mock2, RequestID(2));
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->subscribed.size() == 2u;
  }));
  removeSession(subscriber2);
  ASSERT_TRUE(driveUntil([&] {
    std::lock_guard<std::mutex> lock(announcer->mu);
    return announcer->unsubscribed.size() == 2u;
  }));
  if (exec_) {
    exec_->drive();
  }
}

} // namespace openmoq::moqx::test
