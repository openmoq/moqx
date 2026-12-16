/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayTestFixture.h"
#include "MockClusterPeer.h"

namespace openmoq::moqx::test {

void negotiateCluster(MockMoQSession& session, uint64_t peerHop, std::optional<uint64_t> peerCost) {
  ON_CALL(session, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft18));
  negotiateClusterPeer(session, peerHop, peerCost);
}

PublishNamespace clusterAdvert(std::vector<uint64_t> path, uint64_t cost, TrackNamespace ns) {
  PublishNamespace pubNs;
  pubNs.trackNamespace = std::move(ns);
  pubNs.params.insertParam(Parameter(
      MoQClusterExtension::kHopPathParam,
      encodeRelayHopPath(path, kVersionDraft18).value()
  ));
  pubNs.params.insertParam(Parameter(MoQClusterExtension::kRouteCostParam, cost));
  return pubNs;
}

TestMoQExecutor::TestMoQExecutor() : MoQFollyExecutorImpl(&evb_) {}
TestMoQExecutor::~TestMoQExecutor() = default;
void TestMoQExecutor::add(folly::Func func) {
  MoQFollyExecutorImpl::add(std::move(func));
}
void TestMoQExecutor::drive() {
  auto* evb = getBackingEventBase();
  if (!evb) {
    return;
  }
  evb->loopOnce();
  if (relayEvb_) {
    // flush our pending task to relay
    relayEvb_->runInEventBaseThreadAndWait([]() {});
    // now flush any tasks created by our task
    relayEvb_->runInEventBaseThreadAndWait([]() {});
    evb->loopOnce();
  }
}
void TestMoQExecutor::driveSessionExecOnly() {
  if (auto* evb = getBackingEventBase()) {
    evb->loopOnce();
  }
}

void TestMoQExecutor::driveFor(int n) {
  for (int i = 0; i < n; i++) {
    drive();
  }
}

void MoQRelayTest::SetUp() {
  exec_ = std::make_shared<TestMoQExecutor>();
  if (relayMode() == RelayMode::MultiThread || relayMode() == RelayMode::LocalForwarderMT) {
    relayThread_ = std::make_unique<folly::ScopedEventBaseThread>("relay-test");
    relayEvb_ = relayThread_->getEventBase();
    exec_->setRelayEvb(relayEvb_);
  }
  resetRelay(config::CacheConfig{.maxCachedTracks = 0});
  relay_->setAllowedNamespacePrefix(kAllowedPrefix);
  if (relayMode() == RelayMode::MultiThread || relayMode() == RelayMode::LocalForwarderMT) {
    ASSERT_NE(relay_->getRelayExec(), nullptr);
  }
}

void MoQRelayTest::resetRelay(
    config::CacheConfig cache,
    const std::string& relayID,
    uint64_t relayHopID
) {
  resetRelay(MoqxRelay::Config{.cache = std::move(cache)}, relayID, relayHopID);
}

void MoQRelayTest::resetRelay(
    MoqxRelay::Config relayConfig,
    const std::string& relayID,
    uint64_t relayHopID
) {
  std::shared_ptr<folly::Executor> relayExec;
  if (relayEvb_) {
    relayExec = std::make_shared<moxygen::MoQFollyExecutorImpl>(relayEvb_);
  }
  bool useLocalForwarders = relayEvb_ && relayMode() == RelayMode::LocalForwarderMT;
  if (relay_) {
    relay_->setPeering(nullptr);
    relay_->setReciprocalPeerHandler(nullptr);
  }
  relay_ = std::make_shared<MoqxRelay>(
      std::move(relayConfig),
      relayID,
      std::move(relayExec),
      useLocalForwarders,
      MoqxRelay::kDefaultMaxDeselected,
      MoqxRelay::kDefaultIdleTimeout,
      MoqxRelay::kDefaultActivityThreshold
  );
  peering_ = std::make_unique<MoqtRelayBackend>(
      relay_,
      config::ServiceConfig{},
      relayHopID ? std::optional(relayHopID) : std::nullopt
  );
  relay_->setPeering(peering_.get());
  relay_->setReciprocalPeerHandler(peering_->reciprocalMoqtPeerHandler());
  if (relayEvb_) {
    if (relayMode() == RelayMode::LocalForwarderMT) {
      publisherInterface_ = relay_->createPublisherFilter();
      subscriberInterface_ = relay_->createSubscriberFilter();
    } else {
      publisherInterface_ = std::make_shared<PublisherCrossExecFilter>(relayEvb_, relay_);
      subscriberInterface_ = std::make_shared<SubscriberCrossExecFilter>(relayEvb_, relay_);
    }
  }
}

MoQRelayTest::AuxExec& MoQRelayTest::makeAuxExec(const std::string& threadName) {
  // SingleThread has no relay thread, so the relay would run on the aux thread too.
  if (relayMode() == RelayMode::SingleThread) {
    ADD_FAILURE() << "SingleThread runs every session on one thread; skip this test there";
  }
  auto aux = std::make_unique<AuxExec>();
  aux->thread = std::make_unique<folly::ScopedEventBaseThread>(threadName);
  aux->evb = aux->thread->getEventBase();
  aux->exec = std::make_shared<moxygen::MoQFollyExecutorImpl>(aux->evb);
  auxExecs_.push_back(std::move(aux));
  return *auxExecs_.back();
}

void MoQRelayTest::drainExecs(int rounds) {
  for (int i = 0; i < rounds; ++i) {
    for (auto& aux : auxExecs_) {
      aux->evb->runInEventBaseThreadAndWait([]() {});
    }
    if (relayEvb_) {
      relayEvb_->runInEventBaseThreadAndWait([]() {});
    }
    if (exec_) {
      exec_->drive();
    }
  }
}

void MoQRelayTest::TearDown() {
  for (auto& teardown : teardowns_) {
    teardown();
  }
  teardowns_.clear();
  // CrossExecFilter posts `delete this` to targetExec_, so an exec must outlive
  // the filters aimed at it. Drain before freeing relay state, and again after
  // the last release; ~fixture frees auxExecs_ then exec_ after that.
  drainExecs();
  mockSessions_.clear(); // declared before exec_, so ~fixture frees it too late
  peerHandles_.clear();  // same, and their release hops to relayExec_
  drainExecs();
  exec_->setRelayEvb(nullptr);
  publisherInterface_.reset();
  subscriberInterface_.reset();
  // Something may still hold the relay, so it must not point at the freed backend.
  if (relay_) {
    relay_->setPeering(nullptr);
    relay_->setReciprocalPeerHandler(nullptr);
  }
  relay_.reset();
  peering_.reset();
  relayThread_.reset();
  relayEvb_ = nullptr;
  drainExecs();
}

std::shared_ptr<MockMoQSession> MoQRelayTest::createMockSession(uint64_t version) {
  return createMockSessionOn(exec_, version);
}

std::shared_ptr<MockMoQSession>
MoQRelayTest::createMockSessionOn(std::shared_ptr<moxygen::MoQExecutor> exec, uint64_t version) {
  auto session = std::make_shared<NiceMock<MockMoQSession>>(std::move(exec));
  ON_CALL(*session, getNegotiatedVersion()).WillByDefault(Return(version));
  // A publisher without the track. The relay subscribes every publisher of a namespace.
  ON_CALL(*session, subscribe(_, _)).WillByDefault(refuseSubscribe);
  getOrCreateMockState(session);
  return session;
}

folly::coro::Task<Publisher::SubscribeResult>
MoQRelayTest::refuseSubscribe(SubscribeRequest req, std::shared_ptr<TrackConsumer>) {
  co_return folly::makeUnexpected(
      SubscribeError{req.requestID, SubscribeErrorCode::DOES_NOT_EXIST, "no such track"}
  );
}

SubscribeRequest
MoQRelayTest::makeSubscribeRequest(RequestID requestID, const FullTrackName& trackName) {
  SubscribeRequest sub;
  sub.fullTrackName = trackName;
  sub.requestID = requestID;
  sub.filter = LocationFilter::nextObject();
  return sub;
}

std::shared_ptr<SubscriptionHandle> MoQRelayTest::PendingSubscribe::handle() const {
  if (!ready()) {
    ADD_FAILURE() << "subscribe never finished";
    return nullptr;
  }
  if (result->hasException()) {
    ADD_FAILURE() << "subscribe threw: " << result->exception().what();
    return nullptr;
  }
  if (result->value().hasError()) {
    ADD_FAILURE() << "subscribe failed: " << result->value().error().reasonPhrase;
    return nullptr;
  }
  return result->value().value();
}

MoQRelayTest::PendingSubscribe MoQRelayTest::startSubscribe(
    folly::Executor* startExec,
    const std::shared_ptr<MoQSession>& session,
    SubscribeRequest sub,
    std::shared_ptr<TrackConsumer> consumer
) {
  PendingSubscribe pending;
  withSessionContext(session, [&]() {
    auto task = publisherInterface()->subscribe(std::move(sub), std::move(consumer));
    co_withExecutor(
        folly::getKeepAliveToken(startExec),
        folly::coro::co_invoke(
            [t = std::move(task), result = pending.result, done = pending.done](
            ) mutable -> folly::coro::Task<void> {
              *result = co_await folly::coro::co_awaitTry(std::move(t));
              done->store(true);
            }
        )
    ).start();
  });
  return pending;
}

MoQRelayTest::PendingSubscribe MoQRelayTest::launchSubscribeOn(
    folly::EventBase* evb,
    const std::shared_ptr<MoQSession>& session,
    SubscribeRequest sub,
    std::shared_ptr<TrackConsumer> consumer
) {
  PendingSubscribe pending;
  evb->runInEventBaseThreadAndWait([&]() {
    pending = startSubscribe(evb, session, std::move(sub), consumer);
  });
  evb->runInEventBaseThreadAndWait([]() {});
  return pending;
}

MoQRelayTest::RelayGate::RelayGate(folly::EventBase* evb)
    : gate_(std::make_shared<folly::Baton<>>()) {
  auto parked = std::make_shared<folly::Baton<>>();
  evb->add([gate = gate_, parked] {
    parked->post();
    gate->wait();
  });
  XCHECK(parked->try_wait_for(std::chrono::seconds(5))) << "relay exec never parked";
}

void MoQRelayTest::RelayGate::release() {
  if (gate_) {
    gate_->post();
    gate_.reset();
  }
}

std::shared_ptr<Publisher::SubscriptionHandle> MoQRelayTest::createMockSubscriptionHandle() {
  SubscribeOk ok;
  ok.requestID = RequestID(0);
  ok.trackAlias = TrackAlias(0);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
  return handle;
}

void MoQRelayTest::removeSession(std::shared_ptr<MoQSession> sess) {
  cleanupMockSession(std::move(sess));
}

std::shared_ptr<MockTrackConsumer> MoQRelayTest::createMockConsumer() {
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  ON_CALL(*consumer, setTrackAlias(_))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*consumer, publishDone(_))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  return consumer;
}

std::shared_ptr<SubscriptionHandle> MoQRelayTest::subscribeToTrack(
    std::shared_ptr<MoQSession> session,
    const FullTrackName& trackName,
    std::shared_ptr<TrackConsumer> consumer,
    RequestID requestID,
    bool addToState,
    folly::Optional<SubscribeErrorCode> expectedError
) {
  SubscribeRequest sub;
  sub.fullTrackName = trackName;
  sub.requestID = requestID;
  sub.filter = LocationFilter::nextObject();
  std::shared_ptr<SubscriptionHandle> handle{nullptr};
  withSessionContext(session, [&]() {
    auto task = publisherInterface()->subscribe(std::move(sub), consumer);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    if (expectedError.has_value()) {
      EXPECT_FALSE(res.hasValue());
      const auto& err = res.error();
      EXPECT_EQ(err.errorCode, *expectedError);
    } else {
      EXPECT_TRUE(res.hasValue());
      handle = *res;
      if (addToState) {
        getOrCreateMockState(session)->subscribeHandles.push_back(handle);
      }
    }
  });
  return handle;
}

// static
const folly::RequestToken& MoQRelayTest::sessionRequestToken() {
  static folly::RequestToken token("moq_session");
  return token;
}

void MoQRelayTest::MockSessionState::cleanup() {
  for (auto& consumer : publishConsumers) {
    consumer->publishDone(
        {RequestID(0), PublishDoneStatusCode::SESSION_CLOSED, 0, "mock session cleanup"}
    );
  }
  publishConsumers.clear();

  for (auto& handle : publishNamespaceHandles) {
    if (handle) {
      handle->publishNamespaceDone();
    }
  }
  publishNamespaceHandles.clear();

  for (auto& handle : subscribeNamespaceHandles) {
    if (handle) {
      handle->unsubscribeNamespace();
    }
  }
  subscribeNamespaceHandles.clear();

  for (auto& handle : subscribeHandles) {
    if (handle) {
      handle->unsubscribe();
    }
  }
  subscribeHandles.clear();
}

std::shared_ptr<MoQRelayTest::MockSessionState>
MoQRelayTest::getOrCreateMockState(std::shared_ptr<MoQSession> session) {
  auto it = mockSessions_.find(session.get());
  if (it == mockSessions_.end()) {
    auto state = std::make_shared<MockSessionState>();
    state->session = session;
    mockSessions_[session.get()] = state;
    return state;
  }
  return it->second;
}

void MoQRelayTest::cleanupMockSession(std::shared_ptr<MoQSession> session) {
  auto it = mockSessions_.find(session.get());
  if (it != mockSessions_.end()) {
    withSessionContext(it->second->session, [&]() { it->second->cleanup(); });
    mockSessions_.erase(it);
  }
}

std::shared_ptr<Subscriber::PublishNamespaceHandle> MoQRelayTest::doPublishNamespace(
    std::shared_ptr<MoQSession> session,
    const TrackNamespace& ns,
    bool addToState
) {
  PublishNamespace ann;
  ann.trackNamespace = ns;
  return doPublishNamespaceMsg(std::move(session), std::move(ann), addToState);
}

std::shared_ptr<Subscriber::PublishNamespaceHandle> MoQRelayTest::doPublishNamespaceMsg(
    std::shared_ptr<MoQSession> session,
    PublishNamespace ann,
    bool addToState
) {
  return withSessionContext(session, [&]() {
    auto task = subscriberInterface()->publishNamespace(std::move(ann), nullptr);
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    EXPECT_TRUE(res.hasValue());
    if (res.hasValue()) {
      if (addToState) {
        getOrCreateMockState(session)->publishNamespaceHandles.push_back(*res);
      }
      return *res;
    }
    return std::shared_ptr<Subscriber::PublishNamespaceHandle>(nullptr);
  });
}

std::shared_ptr<std::atomic<bool>>
MoQRelayTest::startPublishReply(folly::coro::Task<folly::Expected<PublishOk, PublishError>> reply) {
  auto done = std::make_shared<std::atomic<bool>>(false);
  co_withExecutor(
      static_cast<folly::DrivableExecutor*>(exec_.get()),
      folly::coro::co_invoke([reply = std::move(reply), done]() mutable -> folly::coro::Task<void> {
        auto result = co_await folly::coro::co_awaitTry(std::move(reply));
        EXPECT_TRUE(result.hasValue() && result->hasValue()) << "PUBLISH refused";
        *done = true;
      })
  ).start();
  return done;
}

void MoQRelayTest::awaitPublishReply(
    folly::coro::Task<folly::Expected<PublishOk, PublishError>> reply
) {
  // In LocalForwarder mode the reply takes several executor hops, and a session sends nothing to
  // the consumer before it.
  auto done = startPublishReply(std::move(reply));
  EXPECT_TRUE(driveUntil([&] { return done->load(); })) << "PUBLISH reply did not complete";
}

std::shared_ptr<TrackConsumer> MoQRelayTest::doPublish(
    std::shared_ptr<MoQSession> session,
    const FullTrackName& trackName,
    bool addToState
) {
  PublishRequest pub;
  pub.fullTrackName = trackName;
  return withSessionContext(session, [&]() {
    auto res = subscriberInterface()->publish(std::move(pub), createMockSubscriptionHandle());
    EXPECT_TRUE(res.hasValue());
    if (res.hasValue()) {
      if (addToState) {
        getOrCreateMockState(session)->publishConsumers.push_back(res->consumer);
      }
      awaitPublishReply(std::move(res->reply));
      return res->consumer;
    }
    return std::shared_ptr<TrackConsumer>(nullptr);
  });
}

std::shared_ptr<Publisher::SubscribeNamespaceHandle> MoQRelayTest::doSubscribeNamespace(
    std::shared_ptr<MoQSession> session,
    const TrackNamespace& nsPrefix,
    bool addToState,
    std::shared_ptr<Publisher::NamespacePublishHandle> namespacePublishHandle
) {
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = nsPrefix;
  if (!namespacePublishHandle) {
    namespacePublishHandle = std::make_shared<NiceMock<MockNamespacePublishHandle>>();
  }
  return withSessionContext(session, [&]() {
    auto task = publisherInterface()->subscribeNamespace(
        std::move(subNs),
        std::move(namespacePublishHandle)
    );
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    EXPECT_TRUE(res.hasValue());
    if (res.hasValue()) {
      if (addToState) {
        getOrCreateMockState(session)->subscribeNamespaceHandles.push_back(*res);
      }
      return *res;
    }
    return std::shared_ptr<Publisher::SubscribeNamespaceHandle>(nullptr);
  });
}

std::shared_ptr<MockSubgroupConsumer> MoQRelayTest::createMockSubgroupConsumer() {
  auto sg = std::make_shared<NiceMock<MockSubgroupConsumer>>();
  ON_CALL(*sg, beginObject(_, _, _, _))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*sg, objectPayload(_, _))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(ObjectPublishStatus::IN_PROGRESS))
      );
  ON_CALL(*sg, endOfSubgroup())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*sg, endOfGroup(_))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*sg, endOfTrackAndGroup(_))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  return sg;
}

std::shared_ptr<TrackConsumer> MoQRelayTest::doPublishWithHandle(
    std::shared_ptr<MoQSession> session,
    const FullTrackName& trackName,
    std::shared_ptr<Publisher::SubscriptionHandle> handle
) {
  return withSessionContext(session, [&]() -> std::shared_ptr<TrackConsumer> {
    PublishRequest pub;
    pub.fullTrackName = trackName;
    auto res = subscriberInterface()->publish(std::move(pub), std::move(handle));
    EXPECT_TRUE(res.hasValue());
    if (!res.hasValue()) {
      return nullptr;
    }
    auto consumer = res->consumer;
    getOrCreateMockState(session)->publishConsumers.push_back(consumer);
    awaitPublishReply(std::move(res->reply));
    return consumer;
  });
}

std::shared_ptr<Publisher::SubscribeNamespaceHandle> MoQRelayTest::doSubscribeNamespaceWithForward(
    std::shared_ptr<MoQSession> session,
    const TrackNamespace& nsPrefix,
    bool forward
) {
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = nsPrefix;
  subNs.forward = forward;
  return withSessionContext(session, [&]() {
    auto task = publisherInterface()->subscribeNamespace(
        std::move(subNs),
        std::make_shared<NiceMock<MockNamespacePublishHandle>>()
    );
    auto res = folly::coro::blockingWait(std::move(task), exec_.get());
    EXPECT_TRUE(res.hasValue());
    if (!res.hasValue()) {
      return std::shared_ptr<Publisher::SubscribeNamespaceHandle>(nullptr);
    }
    getOrCreateMockState(session)->subscribeNamespaceHandles.push_back(*res);
    return *res;
  });
}

void MoQRelayTest::setupPublishSucceeds(std::shared_ptr<MockMoQSession> session) {
  // A session gives each PUBLISH it sends a request ID. The relay is the server, so its request
  // IDs are odd.
  ON_CALL(*session, publish(_, _))
      .WillByDefault(Invoke(
          [this, key = session.get(), next = std::make_shared<uint64_t>(1)](
              PublishRequest pub,
              std::shared_ptr<Publisher::SubscriptionHandle> handle
          ) -> Subscriber::PublishResult {
            peerHandles_[key] = std::move(handle);
            pub.requestID = RequestID(*next);
            *next += 2;
            PublishOk ok{
                pub.requestID,
                /*forward=*/pub.forward,
                /*priority=*/128,
                std::nullopt,
                LocationFilter::nextObject()
            };
            return Subscriber::PublishConsumerAndReplyTask{
                createMockConsumer(),
                folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok)),
                /*consumerReady=*/false,
                pub.requestID
            };
          }
      ));
}

std::shared_ptr<Publisher::SubscriptionHandle>
MoQRelayTest::peerHandle(const std::shared_ptr<MockMoQSession>& session) {
  auto it = peerHandles_.find(session.get());
  return it == peerHandles_.end() ? nullptr : it->second;
}

void MoQRelayTest::peerUnsubscribe(const std::shared_ptr<MockMoQSession>& session) {
  auto handle = peerHandle(session);
  ASSERT_NE(handle, nullptr) << "session was never published to";
  handle->unsubscribe();
}

std::shared_ptr<NiceMock<MockSubscriptionHandle>> MoQRelayTest::makePublishHandle() {
  SubscribeOk ok;
  ok.requestID = RequestID(0);
  ok.trackAlias = TrackAlias(0);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  auto handle = std::make_shared<NiceMock<MockSubscriptionHandle>>(std::move(ok));
  ON_CALL(*handle, requestUpdateResult())
      .WillByDefault(Return(folly::makeExpected<RequestError>(RequestOk{})));
  return handle;
}

} // namespace openmoq::moqx::test
