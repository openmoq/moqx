/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// Shared test fixture for MoqxRelay and NamespaceTree tests.
// Only include this from test .cpp files — it uses `using namespace` at file scope.

#pragma once

#include "MoqxRelay.h"
#include "peering/MoqtRelayBackend.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/SessionParticipant.h"
#include "relay/SubscriberCrossExecFilter.h"
#include <atomic>
#include <folly/Try.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Invoke.h>
#include <folly/coro/Task.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Baton.h>
#include <moxygen/MoQTrackProperties.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/test/MockMoQSession.h>
#include <moxygen/test/Mocks.h>

// NOLINTBEGIN(google-build-using-namespace)
using namespace testing;
using namespace moxygen;
using namespace openmoq::moqx;
// NOLINTEND(google-build-using-namespace)
using moxygen::test::MockMoQSession;

namespace openmoq::moqx::test {

enum class RelayMode {
  SingleThread,
  MultiThread,
  LocalForwarderMT,
  // Future: LocalForwarderMTCrossThread — separate publisherThread_ for pub/sub split
};

inline void PrintTo(RelayMode mode, std::ostream* os) {
  switch (mode) {
  case RelayMode::SingleThread:
    *os << "SingleThread";
    return;
  case RelayMode::MultiThread:
    *os << "MultiThread";
    return;
  case RelayMode::LocalForwarderMT:
    *os << "LocalForwarderMT";
    return;
  }
}

inline const TrackNamespace kTestNamespace{{"test", "namespace"}};
inline const TrackNamespace kAllowedPrefix{{"test"}};
inline const FullTrackName kTestTrackName{kTestNamespace, "track1"};

// A draft-18 session that negotiated MoQ Cluster and declared peerHop.
void negotiateCluster(
    MockMoQSession& session,
    uint64_t peerHop = 0,
    std::optional<uint64_t> peerCost = std::nullopt
);

PublishNamespace
clusterAdvert(std::vector<uint64_t> path, uint64_t cost, TrackNamespace ns = kTestNamespace);

// TestMoQExecutor that can be driven for tests.
// Compiles with a -Winaccessible-base warning: folly::Executor is reached both
// virtually (DrivableExecutor) and non-virtually (moxygen's MoQExecutor), so it
// is ambiguous here. Nothing upcasts to Executor; the fix belongs in moxygen.
class TestMoQExecutor : public MoQFollyExecutorImpl, public folly::DrivableExecutor {
public:
  explicit TestMoQExecutor();
  ~TestMoQExecutor() override;

  void add(folly::Func func) override;
  void drive() override;
  void driveFor(int n);

  // drive() without the relayEvb_ rendezvous, so a test can flush only what the
  // session executor already holds.
  void driveSessionExecOnly();

  void setRelayEvb(folly::EventBase* evb) { relayEvb_ = evb; }

private:
  folly::EventBase evb_;
  folly::EventBase* relayEvb_{nullptr};
};

// Test fixture for MoqxRelay and NamespaceTree tests.
class MoQRelayTest : public ::testing::TestWithParam<RelayMode> {
protected:
  virtual RelayMode relayMode() const { return GetParam(); }

  void SetUp() override;
  void TearDown() override;

  // Run first in TearDown, before the relay is released.
  std::vector<folly::Function<void()>> teardowns_;

  std::shared_ptr<MockMoQSession> createMockSession(uint64_t version = kVersionDraft16);
  // A mock session's default SUBSCRIBE answer.
  static folly::coro::Task<Publisher::SubscribeResult>
  refuseSubscribe(SubscribeRequest req, std::shared_ptr<TrackConsumer> consumer);
  // A session whose executor is some other iothread, for tests that split publisher and
  // subscriber across threads.
  std::shared_ptr<MockMoQSession> createMockSessionOn(
      std::shared_ptr<moxygen::MoQExecutor> exec,
      uint64_t version = kVersionDraft16
  );
  std::shared_ptr<Publisher::SubscriptionHandle> createMockSubscriptionHandle();

  void removeSession(std::shared_ptr<MoQSession> sess);

  std::shared_ptr<MockTrackConsumer> createMockConsumer();

  std::shared_ptr<SubscriptionHandle> subscribeToTrack(
      std::shared_ptr<MoQSession> session,
      const FullTrackName& trackName,
      std::shared_ptr<TrackConsumer> consumer,
      RequestID requestID = RequestID(0),
      bool addToState = true,
      folly::Optional<SubscribeErrorCode> expectedError = folly::none
  );

  static SubscribeRequest
  makeSubscribeRequest(RequestID requestID, const FullTrackName& trackName = kTestTrackName);

  // A subscribe that has been started but not waited for. Both members are heap-owned so
  // the coroutine can outlive the scope that launched it.
  struct PendingSubscribe {
    std::shared_ptr<folly::Try<Publisher::SubscribeResult>> result =
        std::make_shared<folly::Try<Publisher::SubscribeResult>>();
    std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);

    bool ready() const { return done->load(); }
    // Fails the test unless the subscribe finished and succeeded.
    std::shared_ptr<SubscriptionHandle> handle() const;
  };

  // Starts a subscribe on the calling thread and returns without waiting; the coroutine
  // runs on startExec. Use this when the caller needs it to land in a particular turn.
  PendingSubscribe startSubscribe(
      folly::Executor* startExec,
      const std::shared_ptr<MoQSession>& session,
      SubscribeRequest sub,
      std::shared_ptr<TrackConsumer> consumer
  );

  // exec_ reaches folly::Executor by two paths, so it needs the cast to be named.
  folly::Executor* sessionExec() { return static_cast<folly::DrivableExecutor*>(exec_.get()); }

  // startSubscribe from another thread, then one more turn there so the subscribe reaches
  // its first suspension before this returns.
  PendingSubscribe launchSubscribeOn(
      folly::EventBase* evb,
      const std::shared_ptr<MoQSession>& session,
      SubscribeRequest sub,
      std::shared_ptr<TrackConsumer> consumer
  );

  // Blocks relayEvb_ so a test can queue relay-phase work in a known order. The
  // constructor returns once the block is in effect; the destructor releases it.
  class RelayGate {
  public:
    RelayGate() = default;
    explicit RelayGate(folly::EventBase* evb);
    RelayGate(RelayGate&&) = default;
    RelayGate& operator=(RelayGate&&) = default;
    ~RelayGate() { release(); }
    void release();

  private:
    std::shared_ptr<folly::Baton<>> gate_;
  };
  RelayGate parkRelayExec() { return RelayGate(relayEvb_); }

  template <typename Func> void verifyOnRelayExec(Func&& func) {
    if (relayEvb_) {
      relayEvb_->runImmediatelyOrRunInEventBaseThreadAndWait(std::forward<Func>(func));
    } else {
      func();
    }
  }

  void driveIfMultiThread() {
    if (relayEvb_) {
      exec_->drive();
    }
  }

  // Drive every executor until `done()` is true or maxIters is reached. Each
  // exec_->drive() flushes exec_ and (in MT/LocalForwarderMT modes) synchronizes
  // with relayEvb_ via runInEventBaseThreadAndWait, so this deterministically
  // advances the relay's async cascades (e.g. forwardChanged/NGR requestUpdate)
  // instead of guessing a fixed drive count. Returns done() — false means it
  // timed out.
  template <typename Pred> bool driveUntil(Pred&& done, int maxIters = 500) {
    if (!relayEvb_) {
      // SingleThread: drive()'s loopOnce blocks until a timer when nothing is queued, so
      // drain queued work without blocking, then allow one blocking turn for timers.
      auto* evb = exec_->getBackingEventBase();
      for (int i = 0; i < maxIters && !done(); ++i) {
        evb->loopOnce(EVLOOP_NONBLOCK);
        flushAuxExecs();
      }
      if (!done()) {
        exec_->drive();
        flushAuxExecs();
      }
      return done();
    }
    for (int i = 0; i < maxIters && !done(); ++i) {
      exec_->drive();
      flushAuxExecs();
    }
    return done();
  }

  // What the relay would hold for session.
  Participant participantOf(const std::shared_ptr<MoQSession>& session) {
    return SessionParticipant::makeParticipant(
        session,
        relay_->getRelayExec(),
        peering_.get(),
        accessLogContextOf(session),
        depTrackerOf(session)
    );
  }

  // Makes the relay's requests to session pass through a DependentRequestTracker, as with auth on.
  std::shared_ptr<DependentRequestTracker> addDepTracker(const std::shared_ptr<MoQSession>& session
  ) {
    auto& depTracker = depTracker_[session.get()];
    if (!depTracker) {
      depTracker = std::make_shared<DependentRequestTracker>();
    }
    return depTracker;
  }

  std::shared_ptr<DependentRequestTracker> depTrackerOf(const std::shared_ptr<MoQSession>& session
  ) const {
    auto it = depTracker_.find(session.get());
    return it == depTracker_.end() ? nullptr : it->second;
  }

  void flushAuxExecs() {
    for (auto& aux : auxExecs_) {
      aux->evb->runInEventBaseThreadAndWait([]() {});
    }
  }

  template <typename Func>
  auto withSessionContext(std::shared_ptr<MoQSession> session, Func&& func) -> decltype(func()) {
    folly::RequestContextScopeGuard guard;
    attachParticipant(participantOf(session));
    folly::RequestContext::get()->setContextData(
        sessionRequestToken(),
        std::make_unique<MoQSession::MoQSessionRequestData>(std::move(session))
    );
    return func();
  }

  static const folly::RequestToken& sessionRequestToken();

  // The relay's requests to a session in this map are logged as tx.
  std::map<MoQSession*, std::shared_ptr<logging::AccessLogSessionContext>> accessLogContexts_;
  std::shared_ptr<logging::AccessLogSessionContext>
  accessLogContextOf(const std::shared_ptr<MoQSession>& session) const {
    auto it = accessLogContexts_.find(session.get());
    return it == accessLogContexts_.end() ? nullptr : it->second;
  }

  struct MockSessionState {
    std::shared_ptr<MoQSession> session;
    std::vector<std::shared_ptr<TrackConsumer>> publishConsumers;
    std::vector<std::shared_ptr<Subscriber::PublishNamespaceHandle>> publishNamespaceHandles;
    std::vector<std::shared_ptr<Publisher::SubscribeNamespaceHandle>> subscribeNamespaceHandles;
    std::vector<std::shared_ptr<Publisher::SubscriptionHandle>> subscribeHandles;

    void cleanup();
  };

  std::map<MoQSession*, std::shared_ptr<MockSessionState>> mockSessions_;
  std::map<MoQSession*, std::shared_ptr<moxygen::Publisher::SubscriptionHandle>> peerHandles_;
  std::map<MoQSession*, std::shared_ptr<DependentRequestTracker>> depTracker_;

  std::shared_ptr<MockSessionState> getOrCreateMockState(std::shared_ptr<MoQSession> session);
  void cleanupMockSession(std::shared_ptr<MoQSession> session);

  std::shared_ptr<Subscriber::PublishNamespaceHandle> doPublishNamespace(
      std::shared_ptr<MoQSession> session,
      const TrackNamespace& ns,
      bool addToState = true
  );
  std::shared_ptr<Subscriber::PublishNamespaceHandle> doPublishNamespaceMsg(
      std::shared_ptr<MoQSession> session,
      PublishNamespace ann,
      bool addToState = true
  );

  // Runs reply on exec_ and returns a flag set when it completes. Fails the test if the PUBLISH
  // is refused.
  std::shared_ptr<std::atomic<bool>>
  startPublishReply(folly::coro::Task<folly::Expected<PublishOk, PublishError>> reply);
  // Starts reply on exec_ and drives until it completes.
  void awaitPublishReply(folly::coro::Task<folly::Expected<PublishOk, PublishError>> reply);

  std::shared_ptr<TrackConsumer> doPublish(
      std::shared_ptr<MoQSession> session,
      const FullTrackName& trackName,
      bool addToState = true
  );

  // A null handle is replaced with a NiceMock, since MoQSession always supplies one.
  std::shared_ptr<Publisher::SubscribeNamespaceHandle> doSubscribeNamespace(
      std::shared_ptr<MoQSession> session,
      const TrackNamespace& nsPrefix,
      bool addToState = true,
      std::shared_ptr<Publisher::NamespacePublishHandle> namespacePublishHandle = nullptr
  );

  std::shared_ptr<MockSubgroupConsumer> createMockSubgroupConsumer();

  std::shared_ptr<TrackConsumer> doPublishWithHandle(
      std::shared_ptr<MoQSession> session,
      const FullTrackName& trackName,
      std::shared_ptr<Publisher::SubscriptionHandle> handle
  );

  std::shared_ptr<Publisher::SubscribeNamespaceHandle> doSubscribeNamespaceWithForward(
      std::shared_ptr<MoQSession> session,
      const TrackNamespace& nsPrefix,
      bool forward
  );

  void setupPublishSucceeds(std::shared_ptr<MockMoQSession> session);

  // The handle the relay publishes with. MoQSession keeps it in TrackPublisherImpl
  // and calls unsubscribe() on it, on its own io thread, when the peer sends
  // UNSUBSCRIBE — no relay-exec hop, unlike the handle subscribe() hands back.
  std::shared_ptr<moxygen::Publisher::SubscriptionHandle>
  peerHandle(const std::shared_ptr<MockMoQSession>& session);

  // Deliver a peer UNSUBSCRIBE on the calling thread, as MoQSession::onUnsubscribe does.
  void peerUnsubscribe(const std::shared_ptr<MockMoQSession>& session);

  std::shared_ptr<NiceMock<MockSubscriptionHandle>> makePublishHandle();

  // Rebuild relay_ (with the MT-mode relay exec) and its cross-exec filters.
  // Use this instead of constructing relay_ directly in tests that need a custom relay.
  void
  resetRelay(config::CacheConfig cache, const std::string& relayID = "", uint64_t relayHopID = 0);
  void resetRelay(
      MoqxRelay::Config relayConfig,
      const std::string& relayID = "",
      uint64_t relayHopID = 0
  );

  // An extra OS thread plus the MoQExecutor wrapping it, for a session off exec_.
  struct AuxExec {
    std::unique_ptr<folly::ScopedEventBaseThread> thread;
    std::shared_ptr<moxygen::MoQFollyExecutorImpl> exec;
    folly::EventBase* evb{nullptr};
  };

  // Fixture-owned, never a test-body local: CrossExecFilter posts `delete this`
  // to its target exec, and those filters are released by relayThread_'s
  // teardown in TearDown(), long after a test body's locals are gone.
  AuxExec& makeAuxExec(const std::string& threadName);

  // Barrier across exec_, relayEvb_ and the aux execs; mirrors
  // MoqxRelayContext::drainExecs.
  void drainExecs(int rounds = 2);

  // In MT mode: cross-exec filter wrappers that route test calls through relayExec_.
  // In ST mode: null — accessors fall back to relay_ directly.
  std::shared_ptr<moxygen::Publisher> publisherInterface_;
  std::shared_ptr<moxygen::Subscriber> subscriberInterface_;

  moxygen::Publisher* publisherInterface() {
    return publisherInterface_ ? publisherInterface_.get() : relay_.get();
  }
  moxygen::Subscriber* subscriberInterface() {
    return subscriberInterface_ ? subscriberInterface_.get() : relay_.get();
  }

  std::shared_ptr<TestMoQExecutor> exec_;
  std::shared_ptr<MoqxRelay> relay_;
  std::unique_ptr<MoqtRelayBackend> peering_;
  std::unique_ptr<folly::ScopedEventBaseThread> relayThread_;
  folly::EventBase* relayEvb_{nullptr};
  std::vector<std::unique_ptr<AuxExec>> auxExecs_;
};

} // namespace openmoq::moqx::test
