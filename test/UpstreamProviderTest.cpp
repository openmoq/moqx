/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "UpstreamProvider.h"
#include "MoQIntegrationTestFixture.h"
#include "MoqxRelay.h"
#include "MoqxRelayContext.h"
#include "SessionUidExtension.h"
#include "logging/access/AccessLog.h"
#include "logging/access/AccessLogRecord.h"
#include "peering/MoqtRelayBackend.h"
#include "relay/SessionParticipant.h"
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>

#include <folly/SocketAddress.h>
#include <folly/coro/Baton.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Collect.h>
#include <folly/coro/Sleep.h>
#include <folly/coro/Task.h>
#include <folly/logging/xlog.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/MoQSession.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/ObjectReceiver.h>
#include <moxygen/test/MockMoQSession.h>
#include <moxygen/test/Mocks.h>

#include <atomic>
#include <limits>
#include <optional>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace moxygen;
using namespace testing;

namespace openmoq::moqx::test {

namespace {

const TrackNamespace kTestNamespace{{"test", "ns"}};
const FullTrackName kTestTrack{kTestNamespace, "track1"};

Publisher::SubscribeResult makeSubscribeOk(const SubscribeRequest& sub) {
  SubscribeOk ok;
  ok.requestID = sub.requestID;
  ok.trackAlias = TrackAlias(sub.requestID.value);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  return std::make_shared<MockSubscriptionHandle>(std::move(ok));
}

Publisher::FetchResult makeFetchOk(const Fetch& fetch) {
  FetchOk ok;
  ok.requestID = fetch.requestID;
  ok.groupOrder = GroupOrder::OldestFirst;
  ok.endOfTrack = 1;
  return std::make_shared<MockFetchHandle>(std::move(ok));
}

Publisher::SubscribeNamespaceResult makeSubscribeNamespaceOk(const SubscribeNamespace& subNs) {
  return std::make_shared<MockSubscribeNamespaceHandle>(SubscribeNamespaceOk{subNs.requestID});
}

Publisher::TrackStatusResult makeTrackStatusOk(const TrackStatus& req) {
  TrackStatusOk ok;
  ok.requestID = req.requestID;
  ok.trackAlias = TrackAlias(req.requestID.value);
  return ok;
}

folly::coro::Task<folly::Expected<PublishOk, PublishError>> makePublishOkTask(RequestID reqID) {
  PublishOk ok;
  ok.requestID = reqID;
  co_return ok;
}

Subscriber::PublishResult makePublishOk(const PublishRequest& pub) {
  auto consumer = std::make_shared<NiceMock<MockTrackConsumer>>();
  ON_CALL(*consumer, setTrackAlias(_))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  ON_CALL(*consumer, publishDone(_))
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  return Subscriber::PublishConsumerAndReplyTask{
      std::move(consumer),
      makePublishOkTask(pub.requestID),
  };
}

struct NoopObjectCallback : public ObjectReceiverCallback {
  FlowControlState onObject(std::optional<TrackAlias>, const ObjectHeader&, Payload) override {
    return FlowControlState::UNBLOCKED;
  }
  void onObjectStatus(std::optional<TrackAlias>, const ObjectHeader&) override {}
  void onEndOfStream() override {}
  void onError(ResetStreamErrorCode) override {}
  void onPublishDone(PublishDone) override {}
};

// Keeps every record. Only the provider's executor writes to it.
class CapturingAccessLog : public logging::AccessLog {
public:
  logging::AccessLogSessionGate
  gateSession(std::string_view, std::string_view, std::string_view) const override {
    return {.matched = 1, .sampled = true};
  }
  logging::AccessLogSinkMask
  eventMask(const logging::AccessLogSessionGate&, logging::AccessLogEvent, bool) const override {
    return 1;
  }
  void
  submit(std::unique_ptr<logging::AccessLogRecord> record, logging::AccessLogSinkMask) override {
    records_.push_back(*record);
  }

  std::vector<logging::AccessLogRecord> of(logging::AccessLogEvent event) const {
    std::vector<logging::AccessLogRecord> out;
    for (const auto& record : records_) {
      if (record.event == event) {
        out.push_back(record);
      }
    }
    return out;
  }

private:
  std::vector<logging::AccessLogRecord> records_;
};

} // namespace

// --- Pure function tests: getPeerRelayID / makePeerSubNs ---
// These don't need a fixture or event loop.

TEST(PeerSubNsHelpers, PeerSubNsRoundTrip) {
  // A subNs built with a relayID returns that ID; without one returns nullopt.
  auto withID = makePeerSubNs("my-relay-id");
  auto id = getPeerRelayID(withID);
  EXPECT_TRUE(id.has_value());
  EXPECT_EQ(*id, "my-relay-id");
  EXPECT_EQ(withID.trackNamespacePrefix, TrackNamespace{});
  EXPECT_EQ(withID.options, SubscribeNamespaceOptions::BOTH);
  EXPECT_FALSE(withID.forward);

  auto withoutID = makePeerSubNs();
  EXPECT_FALSE(getPeerRelayID(withoutID).has_value());
  EXPECT_FALSE(withoutID.forward);
}

TEST(PeerSubNsHelpers, NormalSubNsIsNotPeer) {
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = TrackNamespace{{"test"}};
  subNs.options = SubscribeNamespaceOptions::BOTH;
  EXPECT_FALSE(getPeerRelayID(subNs).has_value());
}

// --- Integration fixture tests ---
// All coroutine tests must use blockingWait(..., &clientEvb()) because the
// provider and its session are bound to that event loop. CO_TEST_F cannot be
// used here.

class UpstreamProviderTest : public MoQIntegrationTestFixture {
protected:
  std::shared_ptr<Publisher> createServerPublishHandler() override { return serverPublisher_; }

  std::shared_ptr<Subscriber> createServerSubscribeHandler() override { return serverSubscriber_; }

  void SetUp() override {
    serverPublisher_ = std::make_shared<NiceMock<MockPublisher>>();
    serverSubscriber_ = std::make_shared<NiceMock<MockSubscriber>>();
    MoQIntegrationTestFixture::SetUp();
    provider_ = std::make_shared<UpstreamProvider>(
        clientExec(),
        serverUrl(),
        /*publishHandler=*/nullptr,
        /*subscribeHandler=*/nullptr,
        /*relayExec=*/nullptr,
        std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>()
    );
  }

  void TearDown() override {
    provider_->stop();
    // Clear the hooks before the server teardown closes the session.
    clientEvb().loopOnce();
    MoQIntegrationTestFixture::TearDown();
  }

  std::shared_ptr<ObjectReceiver> makeReceiver() {
    return std::make_shared<ObjectReceiver>(
        ObjectReceiver::SUBSCRIBE,
        std::make_shared<NoopObjectCallback>()
    );
  }

  SubscribeRequest makeSubscribeRequest(FullTrackName track = kTestTrack) {
    return SubscribeRequest::make(
        std::move(track),
        kDefaultPriority,
        GroupOrder::OldestFirst,
        /*forward=*/true,
        LocationType::LargestObject
    );
  }

  Fetch makeFetchRequest() {
    return Fetch(RequestID(2), kTestTrack, AbsoluteLocation{0, 0}, AbsoluteLocation{100, 100});
  }

  void expectSubscribe() {
    EXPECT_CALL(*serverPublisher_, subscribe(_, _))
        .WillOnce(
            [](SubscribeRequest sub,
               std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
              co_return makeSubscribeOk(sub);
            }
        );
  }

  void allowSubscribe() {
    EXPECT_CALL(*serverPublisher_, subscribe(_, _))
        .WillRepeatedly(
            [](SubscribeRequest sub,
               std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
              co_return makeSubscribeOk(sub);
            }
        );
  }

  void expectPublishNamespace() {
    EXPECT_CALL(*serverSubscriber_, publishNamespace(_, _))
        .WillOnce(
            [](PublishNamespace pubNs, std::shared_ptr<Subscriber::PublishNamespaceCallback>)
                -> folly::coro::Task<Subscriber::PublishNamespaceResult> {
              co_return std::make_shared<MockPublishNamespaceHandle>(
                  PublishNamespaceOk{pubNs.requestID}
              );
            }
        );
  }

  std::shared_ptr<UpstreamProvider> provider_;
  std::shared_ptr<NiceMock<MockPublisher>> serverPublisher_;
  std::shared_ptr<NiceMock<MockSubscriber>> serverSubscriber_;
};

TEST_F(UpstreamProviderTest, ConnectAndSetup) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        EXPECT_NE(provider_->currentSession(), nullptr);
      }(),
      &clientEvb()
  );
}

// The server declares a Hop ID, as a moqx relay listener does.
class UpstreamClusterTest : public UpstreamProviderTest {
protected:
  static constexpr uint64_t kServerHop = 500;
  static constexpr uint64_t kNoRelayCost = std::numeric_limits<uint64_t>::max();

  void configureServer(moxygen::MoQServer& server) override {
    server.addExtension(std::make_shared<moxygen::MoQClusterExtension>(kServerHop));
  }

  void onServerClientSetup(const moxygen::Setup& clientSetup) override {
    const auto* cost =
        clientSetup.params.getFirstParam(moxygen::MoQClusterExtension::kRelayCostOption);
    clientRelayCost_ = cost ? cost->asUint64 : kNoRelayCost;
    clientSetupSeen_.post();
  }

  // Draft-18 peers send SETUP concurrently, so the client can finish its
  // handshake before the server reads the client's SETUP.
  uint64_t awaitClientRelayCost() {
    EXPECT_TRUE(clientSetupSeen_.try_wait_for(std::chrono::seconds(5)));
    return clientRelayCost_;
  }

  folly::Baton<> clientSetupSeen_;
  std::atomic<uint64_t> clientRelayCost_{kNoRelayCost};
};

TEST_F(UpstreamClusterTest, NegotiatesClusterOnDraft18) {
  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      serverUrl(),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/nullptr,
      /*onDisconnect=*/nullptr,
      std::chrono::milliseconds(5000),
      std::chrono::milliseconds(5000),
      /*hopID=*/400,
      /*relayCost=*/7
  );
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto session = provider_->currentSession();
        EXPECT_NE(session, nullptr);
        if (session) {
          EXPECT_EQ(getDraftMajorVersion(session->getNegotiatedVersion()), 18u);
          EXPECT_TRUE(moxygen::MoQClusterExtension::isNegotiated(*session));
          EXPECT_EQ(moxygen::MoQClusterExtension::peerHopID(*session), kServerHop);
        }
      }(),
      &clientEvb()
  );
  EXPECT_EQ(awaitClientRelayCost(), 7u);
}

// The default provider does not declare a Hop ID, as with cluster.enabled false.
TEST_F(UpstreamClusterTest, NoHopIDLeavesClusterOff) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto session = provider_->currentSession();
        EXPECT_NE(session, nullptr);
        if (session) {
          EXPECT_FALSE(moxygen::MoQClusterExtension::isNegotiated(*session));
        }
      }(),
      &clientEvb()
  );
  EXPECT_EQ(awaitClientRelayCost(), kNoRelayCost);
}

// The relay sends SESSION_UID only on sessions it accepts.
class UpstreamSessionUidTest : public UpstreamProviderTest {
protected:
  void onServerClientSetup(const moxygen::Setup& clientSetup) override {
    clientSentUid_ = clientSetup.params.hasParam(SessionUidExtension::kSessionUidOption);
    clientSetupSeen_.post();
  }

  folly::Baton<> clientSetupSeen_;
  std::atomic<bool> clientSentUid_{true};
};

TEST_F(UpstreamSessionUidTest, AnUpstreamSessionDoesNotSendSessionUid) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        EXPECT_NE(provider_->currentSession(), nullptr);
      }(),
      &clientEvb()
  );
  EXPECT_TRUE(clientSetupSeen_.try_wait_for(std::chrono::seconds(5)));
  EXPECT_FALSE(clientSentUid_);
}

// Relay-to-relay links use draft 18.
TEST_F(UpstreamProviderTest, ConnectsWithDraft18) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto session = provider_->currentSession();
        EXPECT_NE(session, nullptr);
        if (session) {
          EXPECT_EQ(getDraftMajorVersion(session->getNegotiatedVersion()), 18u);
        }
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, AppliesSubscriptionBufferLimit) {
  provider_->setSubscriptionBufferBytes(64 * 1024);
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto session = provider_->currentSession();
        EXPECT_NE(session, nullptr);
        if (session) {
          EXPECT_EQ(session->getMoqSettings().bufferingThresholds.perSubscription, 64u * 1024);
        }
      }(),
      &clientEvb()
  );
}

// Exercises slow path (coSubscribe): not yet connected when subscribe is called.
TEST_F(UpstreamProviderTest, SubscribeForwardsToUpstream) {
  expectSubscribe();

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        auto result = co_await provider_->subscribe(makeSubscribeRequest(), makeReceiver());
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

// Exercises fast path (getSession()): already connected when subscribe is called.
TEST_F(UpstreamProviderTest, SubscribeFastPathAfterConnect) {
  allowSubscribe();

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto result = co_await provider_->subscribe(makeSubscribeRequest(), makeReceiver());
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

// Two subscribes fired before connected: both wait on the same connectPromise_
// and succeed after a single connection is established.
TEST_F(UpstreamProviderTest, ConcurrentSubscribesWhileConnecting) {
  EXPECT_CALL(*serverPublisher_, subscribe(_, _))
      .Times(2)
      .WillRepeatedly(
          [](SubscribeRequest sub,
             std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return makeSubscribeOk(sub);
          }
      );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        auto [r1, r2] = co_await folly::coro::collectAll(
            provider_->subscribe(makeSubscribeRequest(), makeReceiver()),
            // Before draft 22, a session subscribes to a track once.
            provider_->subscribe(
                makeSubscribeRequest(FullTrackName{kTestTrack.trackNamespace, "other"}),
                makeReceiver()
            )
        );
        EXPECT_TRUE(r1.hasValue());
        EXPECT_TRUE(r2.hasValue());
        EXPECT_NE(provider_->currentSession(), nullptr);
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, FetchForwardsToUpstream) {
  EXPECT_CALL(*serverPublisher_, fetch(_, _))
      .WillOnce(
          [](Fetch fetch,
             std::shared_ptr<FetchConsumer>) -> folly::coro::Task<Publisher::FetchResult> {
            co_return makeFetchOk(fetch);
          }
      );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        auto result = co_await provider_->fetch(makeFetchRequest(), nullptr);
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, SubscribeNamespaceForwardsToUpstream) {
  EXPECT_CALL(*serverPublisher_, subscribeNamespace(_, _))
      .WillOnce(
          [](SubscribeNamespace subNs, std::shared_ptr<Publisher::NamespacePublishHandle>)
              -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            co_return makeSubscribeNamespaceOk(subNs);
          }
      );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        SubscribeNamespace subNs;
        subNs.requestID = RequestID(3);
        subNs.trackNamespacePrefix = kTestNamespace;
        subNs.options = SubscribeNamespaceOptions::BOTH;
        auto result = co_await provider_->subscribeNamespace(std::move(subNs), nullptr);
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

// Draft 18 SUBSCRIBE_NAMESPACE does not carry the PUBLISH option, so the
// provider must send SUBSCRIBE_TRACKS itself.
TEST_F(UpstreamProviderTest, SubscribeTracksForwardsToUpstream) {
  EXPECT_CALL(*serverPublisher_, subscribeNamespace(_, _)).Times(0);
  EXPECT_CALL(*serverPublisher_, subscribeTracks(_, _))
      .WillOnce(
          [](SubscribeTracks subTracks, std::shared_ptr<Publisher::TracksPublishHandle>)
              -> folly::coro::Task<Publisher::SubscribeTracksResult> {
            EXPECT_EQ(subTracks.trackNamespacePrefix, kTestNamespace);
            co_return std::make_shared<NiceMock<MockSubscribeTracksHandle>>(
                SubscribeTracksOk{subTracks.requestID}
            );
          }
      );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        SubscribeTracks subTracks;
        subTracks.requestID = RequestID(3);
        subTracks.trackNamespacePrefix = kTestNamespace;
        auto result = co_await provider_->subscribeTracks(std::move(subTracks), nullptr);
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, PublishNamespaceForwardsToUpstream) {
  expectPublishNamespace();

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        PublishNamespace pubNs;
        pubNs.requestID = RequestID(1);
        pubNs.trackNamespace = kTestNamespace;
        auto result = co_await provider_->publishNamespace(std::move(pubNs), nullptr);
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

// When relayID is set, UpstreamProvider issues a wildcard subscribeNamespace
// with a peer auth token to the upstream on connect.
TEST_F(UpstreamProviderTest, PeerSubNsHandshakeOnConnect) {
  EXPECT_CALL(*serverPublisher_, subscribeNamespace(_, _))
      .WillOnce(
          [](SubscribeNamespace subNs, std::shared_ptr<Publisher::NamespacePublishHandle>)
              -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            EXPECT_TRUE(getPeerRelayID(subNs).has_value());
            EXPECT_EQ(subNs.trackNamespacePrefix, TrackNamespace{});
            co_return makeSubscribeNamespaceOk(subNs);
          }
      );

  // Rebuild provider_ with the onConnect hook so TearDown handles cleanup.
  // The default provider was never started (session_==null), so no stop() needed.
  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      serverUrl(),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/
      [](std::shared_ptr<MoQSession> session,
         std::shared_ptr<logging::AccessLogSessionContext>) -> folly::coro::Task<void> {
        auto result = co_await session->subscribeNamespace(makePeerSubNs("test-relay-id"), nullptr);
        EXPECT_TRUE(result.hasValue());
      }
  );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        EXPECT_NE(provider_->currentSession(), nullptr);
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, StopFailsPendingOperations) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        provider_->stop();
        co_await folly::coro::co_reschedule_on_current_executor;

        bool threw = false;
        try {
          co_await provider_->subscribe(makeSubscribeRequest(), makeReceiver());
        } catch (const std::runtime_error& e) {
          threw = true;
          XLOG(DBG1) << "Expected error: " << e.what();
        }
        EXPECT_TRUE(threw);
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, SessionCloseTriggersProactiveReconnect) {
  allowSubscribe();

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->subscribe(makeSubscribeRequest(), makeReceiver());
        auto firstSession = provider_->currentSession();
        EXPECT_NE(firstSession, nullptr);

        // Close the session; provider proactively starts a reconnect loop.
        firstSession->close(SessionCloseErrorCode::NO_ERROR);

        // After re-subscribing the provider should have a new session.
        auto result = co_await provider_->subscribe(makeSubscribeRequest(), makeReceiver());
        EXPECT_TRUE(result.hasValue());
        EXPECT_NE(provider_->currentSession(), nullptr);
        EXPECT_NE(provider_->currentSession(), firstSession);
      }(),
      &clientEvb()
  );
}

// A session that ends right after it connects, as when the upstream refuses it at SETUP, is
// redialed after the initial backoff. One that outlived the backoff is redialed at once.
TEST_F(UpstreamProviderTest, ShortSessionIsRedialedAfterBackoff) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto first = provider_->currentSession();
        if (!first) {
          ADD_FAILURE() << "no session";
          co_return;
        }
        first->close(SessionCloseErrorCode::NO_ERROR);

        co_await folly::coro::sleep(std::chrono::milliseconds(500));
        EXPECT_EQ(provider_->currentSession(), nullptr);

        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!provider_->currentSession() && std::chrono::steady_clock::now() < deadline) {
          co_await folly::coro::sleep(std::chrono::milliseconds(10));
        }
        auto second = provider_->currentSession();
        if (!second) {
          ADD_FAILURE() << "no session";
          co_return;
        }
        EXPECT_NE(second, first);

        co_await folly::coro::sleep(std::chrono::milliseconds(1100));
        second->close(SessionCloseErrorCode::NO_ERROR);
        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        while (!provider_->currentSession() && std::chrono::steady_clock::now() < deadline) {
          co_await folly::coro::sleep(std::chrono::milliseconds(10));
        }
        EXPECT_NE(provider_->currentSession(), nullptr);
        EXPECT_NE(provider_->currentSession(), second);
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, GoawayResetsSession) {
  allowSubscribe();

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->subscribe(makeSubscribeRequest(), makeReceiver());
        auto firstSession = provider_->currentSession();
        EXPECT_NE(firstSession, nullptr);

        provider_->goaway(Goaway{""});
        EXPECT_EQ(provider_->currentSession(), nullptr);

        auto result = co_await provider_->subscribe(makeSubscribeRequest(), makeReceiver());
        EXPECT_TRUE(result.hasValue());
        EXPECT_NE(provider_->currentSession(), nullptr);
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, PublishFailsWhenStopped) {
  provider_->stop();

  PublishRequest pub;
  pub.requestID = RequestID(1);
  pub.fullTrackName = kTestTrack;
  pub.groupOrder = GroupOrder::OldestFirst;

  clientEvb().loopOnce();
  auto result = provider_->publish(std::move(pub), nullptr);
  EXPECT_TRUE(result.hasError());
  EXPECT_EQ(result.error().errorCode, PublishErrorCode::INTERNAL_ERROR);
}

// --- trackStatus ---

TEST_F(UpstreamProviderTest, TrackStatusForwardsToUpstream) {
  EXPECT_CALL(*serverPublisher_, trackStatus(_))
      .WillOnce([](TrackStatus req) -> folly::coro::Task<Publisher::TrackStatusResult> {
        co_return makeTrackStatusOk(req);
      });

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        auto result = co_await provider_->trackStatus(makeSubscribeRequest());
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

TEST_F(UpstreamProviderTest, TrackStatusFastPathAfterConnect) {
  EXPECT_CALL(*serverPublisher_, trackStatus(_))
      .WillOnce([](TrackStatus req) -> folly::coro::Task<Publisher::TrackStatusResult> {
        co_return makeTrackStatusOk(req);
      });

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto result = co_await provider_->trackStatus(makeSubscribeRequest());
        EXPECT_TRUE(result.hasValue());
      }(),
      &clientEvb()
  );
}

// --- publish() ---

// publish() when already connected: synchronous fast-path via session_->publish().
TEST_F(UpstreamProviderTest, PublishFastPathAfterConnect) {
  EXPECT_CALL(*serverSubscriber_, publish(_, _))
      .WillOnce(
          [](PublishRequest pub, std::shared_ptr<SubscriptionHandle>) -> Subscriber::PublishResult {
            return makePublishOk(pub);
          }
      );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();

        PublishRequest pub;
        pub.requestID = RequestID(1);
        pub.fullTrackName = kTestTrack;
        pub.groupOrder = GroupOrder::OldestFirst;

        auto result = provider_->publish(
            pub,
            std::make_shared<NiceMock<MockSubscriptionHandle>>(SubscribeOk{})
        );
        EXPECT_TRUE(result.hasValue());
        if (!result.hasValue()) {
          co_return;
        }
        auto ok = co_await std::move(result.value().reply);
        EXPECT_TRUE(ok.hasValue());
      }(),
      &clientEvb()
  );
}

// publish() before connected: PendingTrackConsumer proxy that connects and wires
// setDownstream() before any forwarding can happen.
TEST_F(UpstreamProviderTest, PublishPreConnectPath) {
  EXPECT_CALL(*serverSubscriber_, publish(_, _))
      .WillOnce(
          [](PublishRequest pub, std::shared_ptr<SubscriptionHandle>) -> Subscriber::PublishResult {
            return makePublishOk(pub);
          }
      );

  PublishRequest pub;
  pub.requestID = RequestID(1);
  pub.fullTrackName = kTestTrack;
  pub.groupOrder = GroupOrder::OldestFirst;

  // Not yet connected — returns PendingTrackConsumer + reply task immediately.
  auto result =
      provider_->publish(pub, std::make_shared<NiceMock<MockSubscriptionHandle>>(SubscribeOk{}));
  ASSERT_TRUE(result.hasValue());

  // Driving the reply task triggers connect and returns PublishOk.
  folly::coro::blockingWait(
      [reply = std::move(result.value().reply)]() mutable -> folly::coro::Task<void> {
        auto ok = co_await std::move(reply);
        EXPECT_TRUE(ok.hasValue());
      }(),
      &clientEvb()
  );
}

// --- waitForConnected ---

TEST_F(UpstreamProviderTest, WaitForConnectedAlreadyConnected) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        // Already connected — must return immediately rather than blocking until timeout.
        co_await provider_->waitForConnected(std::chrono::milliseconds(100));
        EXPECT_NE(provider_->currentSession(), nullptr);
      }(),
      &clientEvb()
  );
}

// A caller on another thread must not read provider state until the provider's executor runs.
TEST_F(UpstreamProviderTest, WaitForConnectedRunsOnProviderExecutor) {
  folly::EventBase callerEvb;
  bool done = false;
  auto waiter = [&]() -> folly::coro::Task<void> {
    co_await provider_->waitForConnected(std::chrono::milliseconds(100));
    done = true;
  };
  folly::coro::co_withExecutor(&callerEvb, waiter()).start();

  callerEvb.loopOnce(EVLOOP_NONBLOCK);
  EXPECT_FALSE(done);
  clientEvb().loopOnce(EVLOOP_NONBLOCK);
  callerEvb.loopOnce(EVLOOP_NONBLOCK);
  EXPECT_TRUE(done);
}

// --- Shutdown / close paths ---

// stop() with no session established — dtor XCHECK (!session_ && !client_) must hold.
TEST_F(UpstreamProviderTest, StopBeforeStart) {
  provider_->stop();
  // TearDown calls stop() again; both must be safe.
}

// stop() is idempotent: calling it twice must not crash or double-free.
TEST_F(UpstreamProviderTest, StopIsIdempotent) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> { co_await provider_->start(); }(),
      &clientEvb()
  );
  provider_->stop();
  provider_->stop();
}

// onDisconnect hook fires when the upstream session is closed.
TEST_F(UpstreamProviderTest, OnDisconnectHookFires) {
  // Replace the default (never-started) provider with one that has the hooks. They also fire from
  // TearDown's stop(), after this frame is gone.
  struct HookState {
    bool fired{false};
    int connects{0};
  };
  auto state = std::make_shared<HookState>();
  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      serverUrl(),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/
      [state](std::shared_ptr<MoQSession>, std::shared_ptr<logging::AccessLogSessionContext>)
          -> folly::coro::Task<void> {
        ++state->connects;
        co_return;
      },
      /*onDisconnect=*/
      [state](std::shared_ptr<MoQSession> session) { state->fired = session != nullptr; }
  );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        EXPECT_NE(provider_->currentSession(), nullptr);
        if (!provider_->currentSession()) {
          co_return;
        }
        provider_->currentSession()->close(SessionCloseErrorCode::NO_ERROR);
        // Waiting for the reconnect keeps TearDown from stopping it mid-setup.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (state->connects < 2 && std::chrono::steady_clock::now() < deadline) {
          co_await folly::coro::sleep(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(state->connects, 2);
        EXPECT_TRUE(state->fired);
      }(),
      &clientEvb()
  );
}

// stop() reports the connected session as disconnected, so the relay can release its handles while
// the session's executor still runs.
TEST_F(UpstreamProviderTest, StopFiresOnDisconnectHook) {
  auto disconnected = std::make_shared<std::shared_ptr<MoQSession>>();
  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      serverUrl(),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/nullptr,
      /*onDisconnect=*/
      [disconnected](std::shared_ptr<MoQSession> session) { *disconnected = std::move(session); }
  );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto session = provider_->currentSession();
        EXPECT_NE(session, nullptr);
        provider_->stop();
        co_await folly::coro::sleep(std::chrono::milliseconds(50));
        EXPECT_EQ(*disconnected, session);
        disconnected->reset();
      }(),
      &clientEvb()
  );
}

// A hook that closes its session runs once for that session.
TEST_F(UpstreamProviderTest, StopReportsASessionTheHookClosesOnce) {
  auto calls = std::make_shared<int>(0);
  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      serverUrl(),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/nullptr,
      /*onDisconnect=*/
      [calls](std::shared_ptr<MoQSession> session) {
        ++*calls;
        session->close(SessionCloseErrorCode::NO_ERROR);
      }
  );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        EXPECT_NE(provider_->currentSession(), nullptr);
        provider_->stop();
        co_await folly::coro::sleep(std::chrono::milliseconds(50));
        EXPECT_EQ(*calls, 1);
      }(),
      &clientEvb()
  );
}

// An upstream that dies between CLIENT_SETUP and SERVER_SETUP surfaces as
// cancellation, not an error, because MoQSession cancels its own token.
class UpstreamSetupCancelledTest : public UpstreamProviderTest {
protected:
  bool refuseClientSetup() override { return refuseNextSetup_.exchange(false); }

  std::atomic<bool> refuseNextSetup_{true};
};

TEST_F(UpstreamSetupCancelledTest, ConnectCancelledDuringSetupRetries) {
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        // start() returns once the loop connects or gives up, so the retry runs inline.
        co_await provider_->start();
        EXPECT_NE(provider_->currentSession(), nullptr);
        EXPECT_EQ(provider_->stateString(), "connected");
      }(),
      &clientEvb()
  );
}

// The upstream allows no unidirectional streams, so the client cannot open its draft 18 control
// stream.
class UpstreamNoControlStreamTest : public UpstreamProviderTest {
protected:
  std::optional<quic::TransportSettings> serverTransportSettings() const override {
    auto settings = moxygen::MoQServer::defaultTransportSettings();
    settings.advertisedInitialMaxStreamsUni = 0;
    return settings;
  }
};

// The attempt fails at once and is logged, and stop() afterwards does not crash.
TEST_F(UpstreamNoControlStreamTest, ControlStreamFailureEndsTheAttempt) {
  auto log = std::make_shared<CapturingAccessLog>();
  provider_->setAccessLog(log, "default");
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        folly::coro::co_withExecutor(&clientEvb(), provider_->start()).start();
        // Shorter than the 5 s setup timeout, which closes the session itself.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (log->of(logging::AccessLogEvent::SETUP).empty() &&
               std::chrono::steady_clock::now() < deadline) {
          co_await folly::coro::sleep(std::chrono::milliseconds(10));
        }
        provider_->stop();
        co_await folly::coro::co_reschedule_on_current_executor;
      }(),
      &clientEvb()
  );
  auto setups = log->of(logging::AccessLogEvent::SETUP);
  ASSERT_FALSE(setups.empty());
  EXPECT_EQ(setups.front().status, logging::AccessLogStatus::Rejected);
  auto ends = log->of(logging::AccessLogEvent::SESSION_END);
  ASSERT_FALSE(ends.empty());
  EXPECT_EQ(
      ends.front().errorCode,
      std::optional<uint64_t>(folly::to_underlying(SessionCloseErrorCode::INTERNAL_ERROR))
  );
}

// stop() before a session close must not spawn a reconnect loop.
TEST_F(UpstreamProviderTest, StopSuppressesReconnectAfterSessionClose) {
  allowSubscribe();

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        co_await provider_->start();
        auto session = provider_->currentSession();
        EXPECT_NE(session, nullptr);
        if (!session) {
          co_return;
        }

        provider_->stop();
        session->close(SessionCloseErrorCode::NO_ERROR);

        co_await folly::coro::sleep(std::chrono::milliseconds(50));
        EXPECT_EQ(provider_->currentSession(), nullptr);
      }(),
      &clientEvb()
  );
}

// stop() clears onConnect_ while its coroutine is suspended; the coroutine still reads its
// captures when it resumes.
TEST_F(UpstreamProviderTest, StopDuringOnConnectKeepsHookAlive) {
  folly::coro::Baton entered, release;
  auto marker = std::make_shared<int>(0);
  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      serverUrl(),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/
      [marker,
       &entered,
       &release](std::shared_ptr<MoQSession>, std::shared_ptr<logging::AccessLogSessionContext>)
          -> folly::coro::Task<void> {
        entered.post();
        co_await release;
        ++*marker;
      }
  );

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        folly::coro::co_withExecutor(&clientEvb(), provider_->start()).start();
        co_await entered;
        provider_->stop();
        co_await folly::coro::co_reschedule_on_current_executor;
        release.post();
        co_await folly::coro::co_reschedule_on_current_executor;
      }(),
      &clientEvb()
  );
}

// stop() during the hook closes the session, so the connect it interrupted must fail.
TEST_F(UpstreamProviderTest, StopDuringOnConnectFailsSubscribe) {
  folly::coro::Baton entered, release;
  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      serverUrl(),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/
      [&entered,
       &release](std::shared_ptr<MoQSession>, std::shared_ptr<logging::AccessLogSessionContext>)
          -> folly::coro::Task<void> {
        entered.post();
        co_await release;
      }
  );

  bool done = false;
  bool threw = false;
  auto subscribe = [&]() -> folly::coro::Task<void> {
    auto result = co_await folly::coro::co_awaitTry(
        provider_->subscribe(makeSubscribeRequest(), makeReceiver())
    );
    threw = result.hasException();
    done = true;
  };
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        folly::coro::co_withExecutor(&clientEvb(), subscribe()).start();
        co_await entered;
        provider_->stop();
        co_await folly::coro::co_reschedule_on_current_executor;
        release.post();
        co_await folly::coro::sleep(std::chrono::milliseconds(50));
      }(),
      &clientEvb()
  );
  EXPECT_TRUE(done);
  EXPECT_TRUE(threw);
}

// stop() cancels a setup that a slow-path subscribe started, rather than waiting out the connect
// timeout. The upstream is a UDP socket that is bound but not read.
TEST_F(UpstreamProviderTest, StopCancelsSlowPathSetup) {
  int silentFd = ::socket(AF_INET6, SOCK_DGRAM, 0);
  ASSERT_GE(silentFd, 0);
  folly::SocketAddress bindAddr("::1", 0);
  sockaddr_storage storage;
  auto len = bindAddr.getAddress(&storage);
  ASSERT_EQ(::bind(silentFd, reinterpret_cast<sockaddr*>(&storage), len), 0);
  folly::SocketAddress silentAddr;
  silentAddr.setFromLocalAddress(folly::NetworkSocket::fromFd(silentFd));

  provider_ = std::make_shared<UpstreamProvider>(
      clientExec(),
      proxygen::URL(folly::to<std::string>("moqt://[::1]:", silentAddr.getPort(), "/test")),
      /*publishHandler=*/nullptr,
      /*subscribeHandler=*/nullptr,
      /*relayExec=*/nullptr,
      std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
      /*onConnect=*/nullptr,
      /*onDisconnect=*/nullptr,
      /*connectTimeout=*/std::chrono::seconds(10)
  );

  struct Outcome {
    bool done{false};
    bool threw{false};
  };
  auto outcome = std::make_shared<Outcome>();
  // Parameters, not captures: on failure this coroutine outlives the test body.
  auto subscribe = [](std::shared_ptr<Outcome> outcome,
                      std::shared_ptr<UpstreamProvider> provider,
                      SubscribeRequest sub,
                      std::shared_ptr<ObjectReceiver> receiver) -> folly::coro::Task<void> {
    auto result = co_await folly::coro::co_awaitTry(provider->subscribe(sub, std::move(receiver)));
    outcome->threw = result.hasException();
    outcome->done = true;
  };
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        folly::coro::co_withExecutor(
            &clientEvb(),
            subscribe(outcome, provider_, makeSubscribeRequest(), makeReceiver())
        )
            .start();
        while (provider_->stateString() != "connecting") {
          co_await folly::coro::co_reschedule_on_current_executor;
        }
        provider_->stop();
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!outcome->done && std::chrono::steady_clock::now() < deadline) {
          co_await folly::coro::sleep(std::chrono::milliseconds(10));
        }
      }(),
      &clientEvb()
  );
  EXPECT_TRUE(outcome->done);
  EXPECT_TRUE(outcome->threw);
  ::close(silentFd);
}

// ===== RelayUpstreamSubscribeRaceTest =============================================
//
// Regression test for the TOCTOU race in MoqxRelay::subscribe() that caused
// folly::PromiseAlreadySatisfied → std::terminate (crash of 2026-04-10).
//
// Root cause: two concurrent subscribers both pass subscriptions_.find()==end()
// before either calls subscriptions_.emplace(), because the only suspension
// point between the find() and emplace() is
//   co_await upstream_->waitForConnected().
// Both coroutines suspend there, both resume with a valid upstreamSession, both
// call emplace() for the same key (the second emplace silently returns the
// existing entry), and both eventually call rsub.promise.setValue() on the same
// subscriptions_ entry — the second call throws PromiseAlreadySatisfied.
//
// Fix: after waitForConnected() returns, re-check subscriptions_.find() and
// fall through to the second-subscriber path if another coroutine already
// emplaced the entry while we were waiting.
//
// Test setup:
//   provider_->start() is launched FIRST in collectAll so that it runs first,
//   creating connectPromise_ (state=Connecting) before the two subscribe tasks
//   start.  The QUIC handshake is async, so start() suspends at network I/O.
//   subscribeTask(1) and subscribeTask(2) then enter waitForConnected() and
//   block on connectPromise_.  After the handshake completes,
//   peering.onUpstreamConnect → session.subscribeNamespace; the server mock
//   calls nsHandle->namespaceMsg(kTestNamespace) which invokes
//   MoqxRelayNamespaceHandle::namespaceMsg → relay.doPublishNamespace
//   synchronously, so the namespace is in the relay tree before
//   connectPromise_ is fulfilled.  Both subscribe coroutines then resume with
//   a valid upstreamSession and the race is triggered.

class RelayUpstreamSubscribeRaceTest : public MoQIntegrationTestFixture {
protected:
  std::shared_ptr<Publisher> createServerPublishHandler() override { return serverPublisher_; }

  void SetUp() override {
    serverPublisher_ = std::make_shared<NiceMock<MockPublisher>>();
    // The peering handshake waits for this reply.
    ON_CALL(*serverPublisher_, subscribeTracks(_, _))
        .WillByDefault(
            [](SubscribeTracks subTracks, std::shared_ptr<Publisher::TracksPublishHandle>)
                -> folly::coro::Task<Publisher::SubscribeTracksResult> {
              SubscribeTracksOk ok;
              ok.requestID = subTracks.requestID;
              co_return std::make_shared<NiceMock<MockSubscribeTracksHandle>>(std::move(ok));
            }
        );
    MoQIntegrationTestFixture::SetUp();

    relay_ = std::make_shared<MoqxRelay>(MoqxRelay::Config{.cache = {.maxCachedTracks = 0}});
    relay_->setAllowedNamespacePrefix(TrackNamespace{}); // allow all namespaces
    peering_ = std::make_unique<MoqtRelayBackend>(
        relay_,
        config::ServiceConfig{},
        /*hopID=*/std::nullopt
    );
    relay_->setPeering(peering_.get());
    relay_->setReciprocalPeerHandler(peering_->reciprocalMoqtPeerHandler());

    auto onConnect =
        [peering = peering_.get(),
         relayExec = relay_->getRelayExec(
         )](std::shared_ptr<MoQSession> session,
            std::shared_ptr<logging::AccessLogSessionContext>) -> folly::coro::Task<void> {
      co_await peering->onUpstreamConnect(SessionParticipant::makeParticipant(session, relayExec));
    };
    auto onDisconnect = [peering = peering_.get()](std::shared_ptr<MoQSession> session) {
      peering->onUpstreamDisconnect(session->sessionId());
    };

    provider_ = std::make_shared<UpstreamProvider>(
        clientExec(),
        serverUrl(),
        relay_, // publishHandler: upstream NAMESPACE messages enter relay tree
        relay_, // subscribeHandler: relay's publishes forwarded upstream
        relay_->getRelayExec(),
        std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
        std::move(onConnect),
        std::move(onDisconnect)
    );
    peering_->addUpstream(provider_);

    // Mock sessions representing two downstream subscribers.
    subSession1_ = std::make_shared<NiceMock<moxygen::test::MockMoQSession>>(clientExec());
    ON_CALL(*subSession1_, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft16));
    subSession2_ = std::make_shared<NiceMock<moxygen::test::MockMoQSession>>(clientExec());
    ON_CALL(*subSession2_, getNegotiatedVersion()).WillByDefault(Return(kVersionDraft16));
  }

  void TearDown() override {
    peering_->stop();
    MoQIntegrationTestFixture::TearDown();
  }

  SubscribeRequest makeSubscribeRequest() {
    return SubscribeRequest::make(
        kTestTrack,
        kDefaultPriority,
        GroupOrder::OldestFirst,
        /*forward=*/true,
        LocationType::LargestObject
    );
  }

  // Runs relay_->subscribe() with `sess` set as the request session in the
  // folly RequestContext (required by MoQSession::getRequestSession() inside
  // the relay).  The RequestContextScopeGuard is a coroutine-local variable and
  // is preserved across suspension / resumption by folly's coro framework.
  folly::coro::Task<void> subscribeTask(std::shared_ptr<MoQSession> sess, SubscribeRequest req) {
    folly::RequestContextScopeGuard ctx;
    attachParticipant(
        SessionParticipant::makeParticipant(sess, relay_->getRelayExec(), peering_.get())
    );
    folly::RequestContext::get()->setContextData(
        folly::RequestToken("moq_session"),
        std::make_unique<MoQSession::MoQSessionRequestData>(std::move(sess))
    );
    auto consumer = std::make_shared<ObjectReceiver>(
        ObjectReceiver::SUBSCRIBE,
        std::make_shared<NoopObjectCallback>()
    );
    auto result = co_await relay_->subscribe(std::move(req), std::move(consumer));
    // With the fix: both subscribes succeed (the second falls through to the
    // second-subscriber path and waits for the first's promise).
    // Without the fix: std::terminate before we reach this line.
    EXPECT_TRUE(result.hasValue()) << "subscribe unexpectedly failed: "
                                   << (result.hasError() ? result.error().reasonPhrase : "");
  }

  std::shared_ptr<NiceMock<MockPublisher>> serverPublisher_;
  // Declared before relay_ so that it is destroyed after it.
  std::unique_ptr<MoqtRelayBackend> peering_;
  std::shared_ptr<MoqxRelay> relay_;
  std::shared_ptr<UpstreamProvider> provider_;
  std::shared_ptr<NiceMock<moxygen::test::MockMoQSession>> subSession1_;
  std::shared_ptr<NiceMock<moxygen::test::MockMoQSession>> subSession2_;
};

// Without the fix this test crashes with PromiseAlreadySatisfied → std::terminate.
// With the fix both subscribes complete successfully.
// A backend that dials its configured upstream reports the link, and stops reporting peers
// pending once the upstream session connects.
TEST_F(RelayUpstreamSubscribeRaceTest, BackendReportsItsDialedUpstream) {
  ON_CALL(*serverPublisher_, subscribeNamespace(_, _))
      .WillByDefault(
          [](SubscribeNamespace subNs, std::shared_ptr<Publisher::NamespacePublishHandle>)
              -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            co_return makeSubscribeNamespaceOk(subNs);
          }
      );
  config::ServiceConfig service;
  service.upstream = config::UpstreamConfig{.url = serverUrl().getUrl(), .tls = {.insecure = true}};
  MoqtRelayBackend backend(relay_, service, /*hopID=*/std::nullopt);
  backend.start(&clientEvb());
  EXPECT_TRUE(backend.peersPending());
  for (int i = 0; i < 2000 && backend.peersPending(); ++i) {
    clientEvb().loopOnce(EVLOOP_NONBLOCK);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_FALSE(backend.peersPending());

  struct Links : PeerVisitor {
    std::vector<PeerLink> links;
    void onPeer(const PeerLink& link) override { links.push_back(link); }
  };
  // The provider reports Connected once the peering handshake finishes.
  Links links;
  for (int i = 0; i < 2000; ++i) {
    links.links.clear();
    folly::coro::blockingWait(backend.visitPeers(links), &clientEvb());
    if (!links.links.empty() && links.links[0].state == PeerLink::State::Connected) {
      break;
    }
    clientEvb().loopOnce(EVLOOP_NONBLOCK);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_EQ(links.links.size(), 1u);
  EXPECT_EQ(links.links[0].direction, PeerLink::Direction::Dialed);
  EXPECT_EQ(links.links[0].state, PeerLink::State::Connected);
  EXPECT_EQ(links.links[0].address, serverUrl().getUrl());

  backend.stop();
  clientEvb().loop();
}

// Peers stay pending until the peering handshake finishes, so a subscribe that arrives during the
// handshake waits for the route that the handshake brings.
TEST_F(RelayUpstreamSubscribeRaceTest, SubscribeDuringTheHandshakeWaitsForItsRoute) {
  folly::coro::Baton respond;
  std::atomic<bool> handshakeStarted{false};
  ON_CALL(*serverPublisher_, subscribeNamespace(_, _))
      .WillByDefault(
          [&](SubscribeNamespace subNs, std::shared_ptr<Publisher::NamespacePublishHandle> nsHandle
          ) -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            handshakeStarted = true;
            co_await respond;
            nsHandle->namespaceMsg(kTestNamespace);
            co_return makeSubscribeNamespaceOk(subNs);
          }
      );
  ON_CALL(*serverPublisher_, subscribe(_, _))
      .WillByDefault(
          [](SubscribeRequest sub,
             std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return makeSubscribeOk(sub);
          }
      );
  config::ServiceConfig service;
  service.upstream = config::UpstreamConfig{.url = serverUrl().getUrl(), .tls = {.insecure = true}};
  MoqtRelayBackend backend(relay_, service, /*hopID=*/std::nullopt);
  relay_->setPeering(&backend);
  backend.start(&clientEvb());
  auto pump = [&](auto done, int loops = 2000) {
    for (int i = 0; i < loops && !done(); ++i) {
      clientEvb().loopOnce(EVLOOP_NONBLOCK);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  pump([&] { return handshakeStarted.load(); });
  ASSERT_TRUE(handshakeStarted);
  EXPECT_TRUE(backend.peersPending());

  auto subscribed = folly::coro::co_withExecutor(
                        &clientEvb(),
                        subscribeTask(subSession1_, makeSubscribeRequest())
  )
                        .start();
  pump([] { return false; }, /*loops=*/50);
  EXPECT_FALSE(subscribed.isReady());

  respond.post();
  pump([&] { return subscribed.isReady(); });
  EXPECT_TRUE(subscribed.isReady());
  EXPECT_FALSE(backend.peersPending());

  backend.stop();
  clientEvb().loop();
  relay_->setPeering(peering_.get());
}

TEST_F(RelayUpstreamSubscribeRaceTest, ConcurrentSubscribesSameTrack) {
  // Server accepts the peer subNs sent by peering.onUpstreamConnect and
  // immediately announces kTestNamespace so it appears in the relay tree before
  // connectPromise_ is fulfilled.  The trackNamespacePrefix of the peer subNs
  // is {} (wildcard), so the suffix passed to namespaceMsg IS the full namespace.
  EXPECT_CALL(*serverPublisher_, subscribeNamespace(_, _))
      .WillOnce(
          [](SubscribeNamespace subNs, std::shared_ptr<Publisher::NamespacePublishHandle> nsHandle
          ) -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            // Calling namespaceMsg here invokes
            // MoqxRelayNamespaceHandle::namespaceMsg → relay.doPublishNamespace
            // synchronously, so the namespace is in the relay tree by the time
            // subscribeNamespace returns (and before connectPromise_ is set).
            nsHandle->namespaceMsg(kTestNamespace);
            co_return makeSubscribeNamespaceOk(subNs);
          }
      );

  // Both relay→upstream SUBSCRIBE requests succeed.  Without the fix, both
  // coroutines reach this point for the same subscriptions_ entry and call
  // rsub.promise.setValue() twice → PromiseAlreadySatisfied → crash.
  EXPECT_CALL(*serverPublisher_, subscribe(_, _))
      .WillRepeatedly(
          [](SubscribeRequest sub,
             std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return makeSubscribeOk(sub);
          }
      );

  SubscribeRequest subReq1 = makeSubscribeRequest();
  subReq1.requestID = RequestID(1);
  SubscribeRequest subReq2 = makeSubscribeRequest();
  subReq2.requestID = RequestID(2);

  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        // collectAll launch order is deterministic:
        //   [0] provider_->start(): suspends at QUIC handshake after setting
        //       state=Connecting and creating connectPromise_.
        //   [1] subscribeTask(1): enters waitForConnected(), blocks on
        //       connectPromise_ — connectPromise_ is now set (state=Connecting).
        //   [2] subscribeTask(2): same.
        // After the handshake, onUpstreamConnect fires, namespace enters the
        // relay tree, connectPromise_ is fulfilled, and both tasks resume.
        co_await folly::coro::collectAll(
            provider_->start(),
            subscribeTask(subSession1_, std::move(subReq1)),
            subscribeTask(subSession2_, std::move(subReq2))
        );
      }(),
      &clientEvb()
  );
}

// Adds an upstream whose connect hangs: it dials a UDP socket that is bound but not read.
class RelayUpstreamHungPeerTest : public RelayUpstreamSubscribeRaceTest {
protected:
  void SetUp() override {
    RelayUpstreamSubscribeRaceTest::SetUp();
    silentFd_ = ::socket(AF_INET6, SOCK_DGRAM, 0);
    ASSERT_GE(silentFd_, 0);
    folly::SocketAddress bindAddr("::1", 0);
    sockaddr_storage storage;
    auto len = bindAddr.getAddress(&storage);
    ASSERT_EQ(::bind(silentFd_, reinterpret_cast<sockaddr*>(&storage), len), 0);
    folly::SocketAddress silentAddr;
    silentAddr.setFromLocalAddress(folly::NetworkSocket::fromFd(silentFd_));

    hung_ = std::make_shared<UpstreamProvider>(
        clientExec(),
        proxygen::URL(folly::to<std::string>("moqt://[::1]:", silentAddr.getPort(), "/test")),
        relay_,
        relay_,
        relay_->getRelayExec(),
        std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
        nullptr,
        nullptr,
        std::chrono::seconds(10)
    );
    peering_->addUpstream(hung_);
  }

  void TearDown() override {
    RelayUpstreamSubscribeRaceTest::TearDown();
    ::close(silentFd_);
  }

  int silentFd_{-1};
  std::shared_ptr<UpstreamProvider> hung_;
};

// A miss returns once a connected upstream routes it, without waiting out the hung one.
TEST_F(RelayUpstreamHungPeerTest, MissReturnsOnceAnUpstreamRoutesIt) {
  EXPECT_CALL(*serverPublisher_, subscribeNamespace(_, _))
      .WillOnce(
          [](SubscribeNamespace subNs, std::shared_ptr<Publisher::NamespacePublishHandle> nsHandle
          ) -> folly::coro::Task<Publisher::SubscribeNamespaceResult> {
            nsHandle->namespaceMsg(kTestNamespace);
            co_return makeSubscribeNamespaceOk(subNs);
          }
      );
  EXPECT_CALL(*serverPublisher_, subscribe(_, _))
      .WillOnce(
          [](SubscribeRequest sub,
             std::shared_ptr<TrackConsumer>) -> folly::coro::Task<Publisher::SubscribeResult> {
            co_return makeSubscribeOk(sub);
          }
      );

  SubscribeRequest subReq = makeSubscribeRequest();
  subReq.requestID = RequestID(1);
  folly::coro::blockingWait(
      [&]() -> folly::coro::Task<void> {
        folly::coro::co_withExecutor(clientExec().get(), hung_->start()).start();
        while (hung_->stateString() != "connecting") {
          co_await folly::coro::co_reschedule_on_current_executor;
        }
        auto start = std::chrono::steady_clock::now();
        co_await folly::coro::collectAll(
            provider_->start(),
            subscribeTask(subSession1_, std::move(subReq))
        );
        // The hung upstream's wait alone lasts 5 seconds.
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(3));
        EXPECT_EQ(hung_->stateString(), "connecting");
      }(),
      &clientEvb()
  );
}

// --- upstream.tls.ca_cert ---

// The fixture's default server presents proxygen's built-in cert, which the test CA did not sign.
class UpstreamCACertTest : public MoQIntegrationTestFixture {
protected:
  std::shared_ptr<Publisher> createServerPublishHandler() override {
    return std::make_shared<NiceMock<MockPublisher>>();
  }

  // UpstreamProvider retries a failed connect forever, so dial once with a bare client.
  bool connectTrustingTestCA() {
    auto verifier = makeUpstreamVerifier(config::UpstreamTlsConfig{.caCertFile = TEST_CERT_PATH});
    MoQClient
        client(clientExec(), serverUrl(), MoQRelaySession::createRelaySessionFactory(), verifier);
    bool connected = false;
    folly::coro::blockingWait(
        [&]() -> folly::coro::Task<void> {
          try {
            co_await client.setupMoQSession(
                std::chrono::seconds(2),
                std::chrono::seconds(2),
                nullptr,
                nullptr,
                quic::TransportSettings(),
                getMoqtProtocols("18", /*useStandard=*/true)
            );
            connected = true;
            client.moqSession_->close(SessionCloseErrorCode::NO_ERROR);
          } catch (const std::exception& e) {
            XLOG(DBG1) << "connect failed: " << e.what();
          }
        }(),
        &clientEvb()
    );
    return connected;
  }
};

class UpstreamCACertSignedServerTest : public UpstreamCACertTest {
protected:
  std::string serverCertFile() const override { return TEST_CERT_PATH; }
  std::string serverKeyFile() const override { return TEST_KEY_PATH; }
};

TEST_F(UpstreamCACertSignedServerTest, ConnectsWhenTheConfiguredCASignedTheServerCert) {
  EXPECT_TRUE(connectTrustingTestCA());
}

TEST_F(UpstreamCACertTest, RejectsAServerCertOutsideTheConfiguredCA) {
  EXPECT_FALSE(connectTrustingTestCA());
}

config::UpstreamConfig makeUpstream(std::string url, config::UpstreamTlsConfig tls = {}) {
  return config::UpstreamConfig{.url = std::move(url), .tls = std::move(tls)};
}

TEST(MoqtRelayBackendTest, ConstructorReportsABadCAAndNamesTheUpstream) {
  config::ServiceConfig service;
  service.upstreams = {
      makeUpstream("moqt://one.example.com:4433/", {.insecure = true}),
      makeUpstream(
          "moqt://user:secret-pass@two.example.com:4433/relay?token=secret-value",
          {.caCertFile = "/nonexistent/ca.pem"}
      ),
  };
  auto relay = std::make_shared<MoqxRelay>(MoqxRelay::Config{});
  try {
    MoqtRelayBackend backend(relay, service, /*hopID=*/std::nullopt);
    FAIL() << "expected the constructor to throw";
  } catch (const std::runtime_error& e) {
    EXPECT_THAT(e.what(), testing::HasSubstr("upstreams[1] (moqt://two.example.com:4433/relay):"));
    EXPECT_THAT(e.what(), testing::Not(testing::HasSubstr("secret")));
    EXPECT_THAT(e.what(), testing::HasSubstr("cannot load /nonexistent/ca.pem"));
  }
}

TEST(MoqtRelayBackendTest, ConstructorAcceptsTheLegacySingleUpstreamAndNone) {
  auto relay = std::make_shared<MoqxRelay>(MoqxRelay::Config{});
  config::ServiceConfig service;
  EXPECT_NO_THROW(MoqtRelayBackend(relay, service, /*hopID=*/std::nullopt));

  service.upstream = makeUpstream("moqt://origin.example.com:4433/", {.insecure = true});
  EXPECT_NO_THROW(MoqtRelayBackend(relay, service, /*hopID=*/std::nullopt));
}

} // namespace openmoq::moqx::test
