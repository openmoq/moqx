/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayContext.h"
#include "MoqxRelaySession.h"
#include "logging/access/AccessLogRecord.h"

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Task.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/executors/TimedDrivableExecutor.h>
#include <folly/futures/Future.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Baton.h>
#include <moxygen/MoQTypes.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>
#include <moxygen/test/MockMoQSession.h>

#include <atomic>
#include <chrono>
#include <thread>

using namespace testing;
using namespace moxygen;
using namespace openmoq::moqx;

namespace {

using MatchEntry = config::ServiceConfig::MatchEntry;

constexpr std::string_view kListener = "main";

config::ServiceConfig
makeService(std::string authority, std::vector<std::string> listeners = {std::string(kListener)}) {
  return config::ServiceConfig{
      .match = {MatchEntry{
          .authority = MatchEntry::ExactAuthority{std::move(authority)},
          .path = MatchEntry::PrefixPath{"/"},
      }},
      .listeners = std::move(listeners),
      .cache = {100, 3},
  };
}

config::ServiceConfig makeAnyAuthorityService(std::vector<std::string> listeners) {
  return config::ServiceConfig{
      .match = {MatchEntry{
          .authority = MatchEntry::AnyAuthority{},
          .path = MatchEntry::PrefixPath{"/"},
      }},
      .listeners = std::move(listeners),
      .cache = {100, 3},
  };
}

// Rejects any session without a setup token, as UNAUTHORIZED.
config::AuthConfig requireSetupTokenAuth() {
  return config::AuthConfig{
      .enabled = true,
      .tokenType = 77,
      .hmacKeys = {config::AuthConfig::HmacKey{.id = "k1", .secret = "supersecretvalue"}},
      .requireSetupToken = true,
      .maxTokensPerMessage = 4,
  };
}

config::ServiceConfig makeServiceWithAuth(std::string authority, config::AuthConfig auth) {
  auto svc = makeService(std::move(authority));
  svc.auth = std::move(auth);
  return svc;
}

// Build a MockMoQSession with the given authority and path.
// Uses a shared executor so the session doesn't spin up its own thread.
std::shared_ptr<NiceMock<test::MockMoQSession>>
makeSession(std::shared_ptr<MoQExecutor> exec, std::string authority, std::string path = "") {
  auto session = std::make_shared<NiceMock<test::MockMoQSession>>(exec);
  session->setAuthority(std::move(authority));
  session->setPath(std::move(path));
  return session;
}

// A real MoqxRelaySession, so the service binding's dynamic_cast is exercised.
std::shared_ptr<MoqxRelaySession>
makeRelaySession(std::shared_ptr<MoQExecutor> exec, std::string authority) {
  auto session = std::make_shared<MoqxRelaySession>(
      std::string(kListener),
      folly::MaybeManagedPtr<proxygen::WebTransport>(nullptr),
      uint64_t{0},
      std::move(exec)
  );
  session->setAuthority(std::move(authority));
  return session;
}

// Records the sessions a relay closed. Claims every session is a peer so the relay reports it.
class RecordingPeerHandler : public ReciprocalMoqtPeerHandler {
public:
  std::optional<std::string> authorizePeer(const TrackRequestParameters&) const override {
    return std::nullopt;
  }
  folly::coro::Task<bool> onPeerConnected(Participant, std::string) override { co_return true; }
  void onPeerDisconnected(SessionId) override {}
  void onPeerClosed(SessionId session) override { closed.push_back(session); }
  std::optional<std::string> peerIdOf(SessionId) const override { return "peer"; }

  std::vector<SessionId> closed; // written on the relay thread, read after drainExecs
};

class MoqxRelayContextTest : public ::testing::Test {
protected:
  void SetUp() override {
    folly::EventBase* evb = &evb_;
    exec_ = std::make_shared<MoQFollyExecutorImpl>(evb);
  }

  folly::EventBase evb_;
  std::shared_ptr<MoQExecutor> exec_;
  ClientSetup emptySetup_;
  uint64_t anyVersion_{0};
};

// --- validateAuthority ---

TEST_F(MoqxRelayContextTest, ValidateAuthority_Hit) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc", makeService("live.example.com")},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto session = makeSession(exec_, "live.example.com");
  auto result =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session);

  EXPECT_TRUE(result.hasValue());
}

TEST_F(MoqxRelayContextTest, ValidateAuthority_AppliesSubscriptionBufferLimit) {
  auto svc = makeService("live.example.com");
  svc.maxSubscriptionBufferKb = 64;
  MoqxRelayContext ctx({{"svc", svc}}, "test-relay");

  auto session = makeSession(exec_, "live.example.com");
  ASSERT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session)
          .hasValue()
  );
  EXPECT_EQ(session->getMoqSettings().bufferingThresholds.perSubscription, 64u * 1024);
}

TEST_F(MoqxRelayContextTest, ValidateAuthority_Miss) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc", makeService("live.example.com")},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto session = makeSession(exec_, "unknown.example.com");
  auto result =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session);

  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(result.error(), SessionCloseErrorCode::INVALID_AUTHORITY);
}

TEST_F(MoqxRelayContextTest, ValidateAuthority_EmptyAuthority_Miss) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc", makeService("live.example.com")},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto session = makeSession(exec_, "");
  auto result =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session);

  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(result.error(), SessionCloseErrorCode::INVALID_AUTHORITY);
}

// Two services with distinct authorities: each session is routed to the right
// one (and the wrong authority still misses).
TEST_F(MoqxRelayContextTest, ValidateAuthority_TwoServices) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc-a", makeService("a.example.com")},
      {"svc-b", makeService("b.example.com")},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto sessionA = makeSession(exec_, "a.example.com");
  auto sessionB = makeSession(exec_, "b.example.com");
  auto sessionC = makeSession(exec_, "c.example.com");

  EXPECT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, sessionA)
          .hasValue()
  );
  EXPECT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, sessionB)
          .hasValue()
  );

  auto miss =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, sessionC);
  ASSERT_FALSE(miss.hasValue());
  EXPECT_EQ(miss.error(), SessionCloseErrorCode::INVALID_AUTHORITY);
}

// Path matching: sessions on the same authority but different paths route to
// the right service.
TEST_F(MoqxRelayContextTest, ValidateAuthority_PathRouting) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"relay",
       config::ServiceConfig{
           .match = {MatchEntry{
               .authority = MatchEntry::AnyAuthority{},
               .path = MatchEntry::ExactPath{"/moq-relay"},
           }},
           .listeners = {std::string(kListener)},
           .cache = {100, 3},
       }},
      {"live",
       config::ServiceConfig{
           .match = {MatchEntry{
               .authority = MatchEntry::AnyAuthority{},
               .path = MatchEntry::PrefixPath{"/live/"},
           }},
           .listeners = {std::string(kListener)},
           .cache = {100, 3},
       }},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto sessionRelay = makeSession(exec_, "any.host", "/moq-relay");
  auto sessionLive = makeSession(exec_, "any.host", "/live/stream");
  auto sessionOther = makeSession(exec_, "any.host", "/other");

  EXPECT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, sessionRelay)
          .hasValue()
  );
  EXPECT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, sessionLive)
          .hasValue()
  );

  auto miss =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, sessionOther);
  ASSERT_FALSE(miss.hasValue());
  EXPECT_EQ(miss.error(), SessionCloseErrorCode::INVALID_AUTHORITY);
}

TEST_F(MoqxRelayContextTest, AccessLogPeerClassFollowsTheClusterHopID) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc", makeService("live.example.com")},
  };
  ClientSetup fromRelay;
  ASSERT_TRUE(
      fromRelay.params.insertParam(SetupParameter(MoQClusterExtension::kHopIdOption, 7)).hasValue()
  );

  MoqxRelayContext clustered(services, "test-relay");
  EXPECT_EQ(clustered.accessLogPeerClass(fromRelay), openmoq::moqx::logging::kAccessLogRelayPeer);
  EXPECT_EQ(
      clustered.accessLogPeerClass(emptySetup_),
      openmoq::moqx::logging::kAccessLogParticipant
  );

  MoqxRelayContext unclustered(services, "test-relay", true, false, std::nullopt);
  EXPECT_EQ(
      unclustered.accessLogPeerClass(fromRelay),
      openmoq::moqx::logging::kAccessLogParticipant
  );
}

// --- validateAuthority: listener binding ---

// A service bound only to "internal" does not exist on "public".
TEST_F(MoqxRelayContextTest, ValidateAuthority_UnboundListenerMisses) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"ops", makeService("ops.example.com", {"internal"})},
      // Gives "public" a matcher, so the miss comes from the binding filter.
      {"live", makeService("live.example.com", {"public"})},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto onInternal = makeSession(exec_, "ops.example.com");
  EXPECT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher("internal"), emptySetup_, anyVersion_, onInternal)
          .hasValue()
  );

  auto onPublic = makeSession(exec_, "ops.example.com");
  auto miss =
      ctx.validateAuthority(ctx.listenerMatcher("public"), emptySetup_, anyVersion_, onPublic);
  ASSERT_FALSE(miss.hasValue());
  EXPECT_EQ(miss.error(), SessionCloseErrorCode::INVALID_AUTHORITY);
}

// "ops" does not exist on "public"; the catch-all bound there wins.
// "ops" requires a setup token and the catch-all does not: the result names the service.
TEST_F(MoqxRelayContextTest, ValidateAuthority_FallsThroughToBoundService) {
  auto ops = makeService("ops.example.com", {"internal"});
  ops.auth = requireSetupTokenAuth();
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"ops", std::move(ops)},
      {"public-catchall", makeAnyAuthorityService({"public"})},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto onPublic = makeSession(exec_, "ops.example.com");
  EXPECT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher("public"), emptySetup_, anyVersion_, onPublic)
          .hasValue()
  );

  auto onInternal = makeSession(exec_, "ops.example.com");
  auto toOps =
      ctx.validateAuthority(ctx.listenerMatcher("internal"), emptySetup_, anyVersion_, onInternal);
  ASSERT_FALSE(toOps.hasValue());
  EXPECT_EQ(toOps.error(), SessionCloseErrorCode::UNAUTHORIZED);
}

TEST_F(MoqxRelayContextTest, ValidateAuthority_ServiceOnTwoListeners) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"live", makeService("live.example.com", {"public", "internal"})},
  };
  MoqxRelayContext ctx(services, "test-relay");

  for (std::string_view listener : {"public", "internal"}) {
    auto session = makeSession(exec_, "live.example.com");
    EXPECT_TRUE(
        ctx.validateAuthority(ctx.listenerMatcher(listener), emptySetup_, anyVersion_, session)
            .hasValue()
    ) << listener;
  }
  auto onOther = makeSession(exec_, "live.example.com");
  auto miss =
      ctx.validateAuthority(ctx.listenerMatcher("other"), emptySetup_, anyVersion_, onOther);
  ASSERT_FALSE(miss.hasValue());
  EXPECT_EQ(miss.error(), SessionCloseErrorCode::INVALID_AUTHORITY);
}

// Identical rules on disjoint listeners: the listener picks the service.
// Only "ops" requires a setup token, so the result names the service.
TEST_F(MoqxRelayContextTest, ValidateAuthority_SameRuleOnDisjointListeners) {
  auto ops = makeAnyAuthorityService({"internal"});
  ops.auth = requireSetupTokenAuth();
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"ops", std::move(ops)},
      {"live", makeAnyAuthorityService({"public"})},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto onPublic = makeSession(exec_, "any.host");
  EXPECT_TRUE(
      ctx.validateAuthority(ctx.listenerMatcher("public"), emptySetup_, anyVersion_, onPublic)
          .hasValue()
  );

  auto onInternal = makeSession(exec_, "any.host");
  auto toOps =
      ctx.validateAuthority(ctx.listenerMatcher("internal"), emptySetup_, anyVersion_, onInternal);
  ASSERT_FALSE(toOps.hasValue());
  EXPECT_EQ(toOps.error(), SessionCloseErrorCode::UNAUTHORIZED);
}

// --- installServiceViews ---

namespace {
config::ServiceConfig makeExactPathService(std::string path) {
  return config::ServiceConfig{
      .match = {MatchEntry{
          .authority = MatchEntry::AnyAuthority{},
          .path = MatchEntry::ExactPath{std::move(path)},
      }},
      .listeners = {std::string(kListener)},
      .cache = {100, 3},
  };
}

template <typename F> auto runOn(folly::ScopedEventBaseThread& thread, F&& fn) {
  return folly::via(thread.getEventBase(), std::forward<F>(fn)).get();
}
} // namespace

TEST_F(MoqxRelayContextTest, InstallServiceViews_IoThreadResolvesAndRoutes) {
  MoqxRelayContext ctx({{"svc", makeService("live.example.com")}}, "test-relay");
  folly::ScopedEventBaseThread io;
  ctx.installServiceViews({folly::getKeepAliveToken(io.getEventBase())});

  auto matched = runOn(io, [&]() -> std::optional<std::string> {
    const auto* entry = ctx.listenerMatcher(kListener).match("live.example.com", "/");
    return entry ? std::optional<std::string>(entry->name) : std::nullopt;
  });
  EXPECT_EQ(matched, std::optional<std::string>("svc"));

  auto accepted = runOn(io, [&] {
    auto workerExec = std::make_shared<MoQFollyExecutorImpl>(io.getEventBase());
    auto session = makeSession(workerExec, "live.example.com");
    return ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session)
        .hasValue();
  });
  EXPECT_TRUE(accepted);
}

// SETUP may suspend (auth) and a reload may swap the view meanwhile: the matched entry must
// outlive the view it was found in.
TEST_F(MoqxRelayContextTest, InstallServiceViews_MatchedEntrySurvivesAViewSwap) {
  MoqxRelayContext ctx({{"svc", makeService("live.example.com")}}, "test-relay");
  folly::ScopedEventBaseThread io;
  ctx.installServiceViews({folly::getKeepAliveToken(io.getEventBase())});

  auto* entry =
      runOn(io, [&] { return ctx.listenerMatcher(kListener).match("live.example.com", "/"); });
  ASSERT_NE(entry, nullptr);

  // Adding a service swaps in a new view on every I/O thread.
  folly::ScopedEventBaseThread worker;
  ctx.initUpstreams(worker.getEventBase());
  auto added =
      folly::coro::blockingWait(ctx.addServicesAsync({{"other", makeService("other.example.com")}})
      );
  ASSERT_EQ(added.applied.size(), 1u);
  EXPECT_EQ(entry->name, "svc");
  auto again =
      runOn(io, [&] { return ctx.listenerMatcher(kListener).match("live.example.com", "/"); });
  EXPECT_EQ(again, entry);
}

// A thread that was not given a view matches nothing, even after others were.
TEST_F(MoqxRelayContextTest, InstallServiceViews_UninstalledThreadMatchesNothing) {
  MoqxRelayContext ctx({{"relay", makeExactPathService("/moq-relay")}}, "test-relay");
  folly::ScopedEventBaseThread installed;
  folly::ScopedEventBaseThread other;
  ctx.installServiceViews({folly::getKeepAliveToken(installed.getEventBase())});

  auto matched = runOn(other, [&] {
    return ctx.listenerMatcher(kListener).match("any.host", "/moq-relay") != nullptr;
  });
  EXPECT_FALSE(matched);
}

TEST_F(MoqxRelayContextTest, InstallServiceViews_EveryTargetGetsAView) {
  MoqxRelayContext ctx({{"svc", makeService("live.example.com")}}, "test-relay");
  folly::ScopedEventBaseThread io1;
  folly::ScopedEventBaseThread io2;
  folly::ScopedEventBaseThread io3;
  ctx.installServiceViews(
      {folly::getKeepAliveToken(io1.getEventBase()),
       folly::getKeepAliveToken(io2.getEventBase()),
       folly::getKeepAliveToken(io3.getEventBase())}
  );

  for (auto* thread : {&io1, &io2, &io3}) {
    EXPECT_TRUE(runOn(*thread, [&] {
      return ctx.listenerMatcher(kListener).match("live.example.com", "/") != nullptr;
    }));
  }
}

// ready() needs only initUpstreams; it does not depend on the calling thread's view.
TEST_F(MoqxRelayContextTest, Ready_AfterInitUpstreamsOnAnyThread) {
  MoqxRelayContext ctx({{"svc", makeService("live.example.com")}}, "test-relay");
  folly::ScopedEventBaseThread worker;
  folly::ScopedEventBaseThread other;
  EXPECT_FALSE(ctx.ready());

  ctx.initUpstreams(worker.getEventBase());
  EXPECT_TRUE(ctx.ready());
  EXPECT_TRUE(runOn(other, [&] { return ctx.ready(); }));
}

// The admin walks read the table under its lock, so they run on a thread that has no view.
TEST_F(MoqxRelayContextTest, AdminWalks_RunOnAThreadWithoutAView) {
  MoqxRelayContext ctx({{"svc", makeService("live.example.com")}}, "test-relay");
  folly::ScopedEventBaseThread worker;
  folly::ScopedEventBaseThread admin;
  ctx.initUpstreams(worker.getEventBase());
  FullTrackName ftn{TrackNamespace({"live"}), "video"};

  auto purged = folly::coro::blockingWait(
      folly::coro::co_withExecutor(admin.getEventBase(), ctx.purgeCache("svc", ftn, std::nullopt))
  );
  ASSERT_TRUE(purged.hasValue());
  EXPECT_EQ(*purged, 0u);

  auto metrics = folly::coro::blockingWait(folly::coro::co_withExecutor(
      admin.getEventBase(),
      ctx.aggregateTrackMetrics("", TrackNamespace({"live"}), std::nullopt, 10)
  ));
  EXPECT_EQ(metrics.matched, 0u);
  EXPECT_TRUE(metrics.tracks.empty());
}

// Blocking on the loop we are running on would deadlock.
TEST_F(MoqxRelayContextTest, InstallServiceViews_RejectsCallingFromTargetThread) {
  MoqxRelayContext ctx({{"svc", makeService("live.example.com")}}, "test-relay");
  EXPECT_DEATH(
      {
        folly::ScopedEventBaseThread io;
        runOn(io, [&] { ctx.installServiceViews({folly::getKeepAliveToken(io.getEventBase())}); });
      },
      "must not be called from a target EventBase's own thread"
  );
}

// --- validateAuthority: anonymous claim ---

TEST_F(
    MoqxRelayContextTest,
    ValidateAuthority_AnonymousClaimAllowsConnectWithoutSetupTokenWhenNotRequired
) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc",
       makeServiceWithAuth(
           "live.example.com",
           config::AuthConfig{
               .enabled = true,
               .tokenType = 77,
               .hmacKeys = {config::AuthConfig::HmacKey{.id = "k1", .secret = "supersecretvalue"}},
               .requireSetupToken = false,
               .anonymousClaim =
                   {config::AuthConfig::AnonymousScope{.actions = {auth::Action::Subscribe}}},
               .maxTokensPerMessage = 4,
           }
       )},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto session = makeSession(exec_, "live.example.com");
  auto result =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session);

  EXPECT_TRUE(result.hasValue());
}

TEST_F(MoqxRelayContextTest, ValidateAuthority_AnonymousClaimDoesNotBypassRequiredSetupToken) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc",
       makeServiceWithAuth(
           "live.example.com",
           config::AuthConfig{
               .enabled = true,
               .tokenType = 77,
               .hmacKeys = {config::AuthConfig::HmacKey{.id = "k1", .secret = "supersecretvalue"}},
               .requireSetupToken = true,
               .anonymousClaim =
                   {config::AuthConfig::AnonymousScope{.actions = {auth::Action::Subscribe}}},
               .maxTokensPerMessage = 4,
           }
       )},
  };
  MoqxRelayContext ctx(services, "test-relay");

  auto session = makeSession(exec_, "live.example.com");
  auto result =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session);

  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(result.error(), SessionCloseErrorCode::UNAUTHORIZED);
}

// --- session-to-service binding ---

TEST_F(MoqxRelayContextTest, ValidateAuthority_BindsMatchedServiceRelay) {
  MoqxRelayContext ctx(
      {{"svc-a", makeService("a.example.com")}, {"svc-b", makeService("b.example.com")}},
      "test-relay"
  );

  auto bind = [&](std::string authority) {
    auto session = makeRelaySession(exec_, std::move(authority));
    EXPECT_TRUE(
        ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session)
            .hasValue()
    );
    return session;
  };
  auto a = bind("a.example.com");
  auto b = bind("b.example.com");
  auto otherB = bind("b.example.com");

  ASSERT_NE(MoqxRelaySession::relayOf(*a), nullptr);
  ASSERT_NE(MoqxRelaySession::relayOf(*b), nullptr);
  EXPECT_NE(MoqxRelaySession::relayOf(*a), MoqxRelaySession::relayOf(*b));
  EXPECT_EQ(MoqxRelaySession::relayOf(*b), MoqxRelaySession::relayOf(*otherB));
}

TEST_F(MoqxRelayContextTest, ServiceActiveTracksReachOnlyItsRelay) {
  auto withRule = makeService("a.example.com");
  withRule.activeTracks = {config::ActiveTrackRule{.trackName = "video"}};
  MoqxRelayContext ctx(
      {{"svc-a", std::move(withRule)}, {"svc-b", makeService("b.example.com")}},
      "test-relay"
  );

  auto bind = [&](std::string authority) {
    auto session = makeRelaySession(exec_, std::move(authority));
    EXPECT_TRUE(
        ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session)
            .hasValue()
    );
    return session;
  };
  auto a = bind("a.example.com");
  auto b = bind("b.example.com");
  auto* relayA = MoqxRelaySession::relayOf(*a);
  auto* relayB = MoqxRelaySession::relayOf(*b);
  ASSERT_NE(relayA, nullptr);
  ASSERT_NE(relayB, nullptr);
  const FullTrackName video{TrackNamespace({"live"}), "video"};
  EXPECT_TRUE(relayA->isActiveTrack(video));
  EXPECT_FALSE(relayB->isActiveTrack(video));
}

TEST_F(MoqxRelayContextTest, OnSessionEnd_KeepsBindingInsteadOfRematching) {
  MoqxRelayContext ctx(
      {{"svc-a", makeService("a.example.com")}, {"svc-b", makeService("b.example.com")}},
      "test-relay"
  );
  auto bind = [&](std::string authority) {
    auto session = makeRelaySession(exec_, std::move(authority));
    EXPECT_TRUE(
        ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session)
            .hasValue()
    );
    return session;
  };
  auto session = bind("a.example.com");
  // Only here to reach svc-b's relay.
  auto sessionB = bind("b.example.com");

  RecordingPeerHandler handlerA;
  RecordingPeerHandler handlerB;
  MoqxRelaySession::relayOf(*session)->setReciprocalPeerHandler(&handlerA);
  MoqxRelaySession::relayOf(*sessionB)->setReciprocalPeerHandler(&handlerB);

  // Stands in for a service added after SETUP that would now match this session.
  session->setAuthority("b.example.com");
  ctx.onSessionEnd(session);
  // onSessionEnd posts to the relay thread; run it before ctx frees the service.
  ctx.drainExecs({});

  EXPECT_THAT(handlerA.closed, ElementsAre(session->sessionId()));
  EXPECT_THAT(handlerB.closed, IsEmpty());
}

TEST_F(MoqxRelayContextTest, ValidateAuthority_FailedSetupBindsNothing) {
  MoqxRelayContext ctx(
      {{"svc", makeServiceWithAuth("a.example.com", requireSetupTokenAuth())}},
      "test-relay"
  );

  auto session = makeRelaySession(exec_, "a.example.com");
  auto result =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session);

  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(result.error(), SessionCloseErrorCode::UNAUTHORIZED);
  EXPECT_EQ(MoqxRelaySession::relayOf(*session), nullptr);
  ctx.onSessionEnd(session);
}

TEST_F(MoqxRelayContextTest, ValidateAuthority_NoMatchBindsNothing) {
  MoqxRelayContext ctx({{"svc", makeService("a.example.com")}}, "test-relay");

  auto session = makeRelaySession(exec_, "unknown.example.com");
  auto result =
      ctx.validateAuthority(ctx.listenerMatcher(kListener), emptySetup_, anyVersion_, session);

  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(result.error(), SessionCloseErrorCode::INVALID_AUTHORITY);
  EXPECT_EQ(MoqxRelaySession::relayOf(*session), nullptr);
}

// --- purgeCache ---

TEST_F(MoqxRelayContextTest, PurgeCache_TwoServicesRequireName) {
  folly::F14FastMap<std::string, config::ServiceConfig> services = {
      {"svc-a", makeService("a.example.com")},
      {"svc-b", makeService("b.example.com")},
  };
  MoqxRelayContext ctx(services, "test-relay");
  folly::ScopedEventBaseThread worker;
  ctx.initUpstreams(worker.getEventBase());
  FullTrackName ftn{TrackNamespace({"live"}), "video"};

  auto unnamed = folly::coro::blockingWait(ctx.purgeCache("", ftn, std::nullopt));
  ASSERT_TRUE(unnamed.hasError());
  EXPECT_EQ(unnamed.error(), MoqxRelayContext::PurgeError::ServiceRequired);

  auto unknown = folly::coro::blockingWait(ctx.purgeCache("svc-c", ftn, std::nullopt));
  ASSERT_TRUE(unknown.hasError());
  EXPECT_EQ(unknown.error(), MoqxRelayContext::PurgeError::UnknownService);

  auto named = folly::coro::blockingWait(ctx.purgeCache("svc-a", ftn, std::nullopt));
  ASSERT_TRUE(named.hasValue());
  EXPECT_EQ(*named, 0u);
}

// --- upstreams ---

TEST_F(MoqxRelayContextTest, UnreadableUpstreamCACertFailsStartup) {
  auto svc = makeService("a.example.com");
  svc.upstream = config::UpstreamConfig{
      .url = "moqt://origin.example.com:4433/?token=secret-value",
      .tls = config::UpstreamTlsConfig{.caCertFile = "/nonexistent/ca.pem"},
  };
  EXPECT_THAT(
      [&] { MoqxRelayContext ctx({{"svc-a", svc}}, "test-relay"); },
      testing::ThrowsMessage<std::runtime_error>(testing::AllOf(
          testing::HasSubstr("service 'svc-a'"),
          testing::HasSubstr("upstream (moqt://origin.example.com:4433/):"),
          testing::HasSubstr("cannot load /nonexistent/ca.pem"),
          testing::Not(testing::HasSubstr("secret-value"))
      ))
  );
}

config::UpstreamConfig makeUpstream(std::string url, config::UpstreamTlsConfig tls = {}) {
  return config::UpstreamConfig{.url = std::move(url), .tls = std::move(tls)};
}

// --- addServices ---

// A context that looks like a running relay: workers for I/O, admin and the upstream backends,
// with views installed on the I/O threads as main does at startup. Admin has no view; it reads
// the table under its lock. Reload tests must route on these threads, not the test thread.
class LiveContext {
public:
  explicit LiveContext(
      folly::F14FastMap<std::string, config::ServiceConfig> services = {},
      bool useRelayThread = true,
      bool trackStats = false
  )
      : io_(useRelayThread ? 2 : 1), // threads > 1 requires use_relay_thread
        ctx_(services, "test-relay", useRelayThread) {
    ctx_.initUpstreams(worker_.getEventBase());
    // As main does: the track-stats flag first, then the views.
    ctx_.setStatsRegistry(std::make_shared<stats::StatsRegistry>());
    ctx_.initThreadStatsCollectors(io_, trackStats);
    ctx_.installServiceViews(io_.getAllEventBases());
  }

  ~LiveContext() {
    ctx_.stop();
    ctx_.drainExecs(io_.getAllEventBases());
    ctx_.join();
  }

  MoqxRelayContext::AddResult add(folly::F14FastMap<std::string, config::ServiceConfig> newServices
  ) {
    return folly::coro::blockingWait(ctx_.addServicesAsync(std::move(newServices)));
  }

  // What every I/O thread routes `authority` to.
  std::vector<std::optional<std::string>> matchEverywhere(const std::string& authority) {
    std::vector<folly::EventBase*> evbs;
    for (const auto& ka : io_.getAllEventBases()) {
      evbs.push_back(ka.get());
    }
    std::vector<std::optional<std::string>> out;
    for (auto* evb : evbs) {
      out.push_back(folly::via(evb, [&]() -> std::optional<std::string> {
                      auto* entry = ctx_.listenerMatcher(kListener).match(authority, "/");
                      return entry ? std::optional<std::string>(entry->name) : std::nullopt;
                    }).get());
    }
    return out;
  }

  MoqxRelayContext& ctx() { return ctx_; }

  // Holds one I/O thread until `release` is posted.
  void blockIoThread(folly::Baton<>& release) {
    io_.getAllEventBases().front()->runInEventBaseThread([&release] { release.wait(); });
  }

  // Purges `name` from the admin thread, which has no view, as the admin route does.
  folly::Expected<size_t, MoqxRelayContext::PurgeError> purgeFromAdmin(const std::string& name) {
    FullTrackName ftn{TrackNamespace({"live"}), "video"};
    return folly::coro::co_withExecutor(
               admin_.getEventBase(),
               ctx_.purgeCache(name, ftn, std::nullopt)
    )
        .start()
        .get();
  }

private:
  folly::IOThreadPoolExecutor io_;
  folly::ScopedEventBaseThread admin_;
  folly::ScopedEventBaseThread worker_;
  MoqxRelayContext ctx_;
};

std::pair<std::string, config::ServiceConfig> newService(std::string name, std::string authority) {
  return {std::move(name), makeService(std::move(authority))};
}

config::ServiceConfig withBadCA(config::ServiceConfig svc) {
  svc.upstream = makeUpstream(
      "moqt://origin.example.com:4433/?token=secret-value",
      {.caCertFile = "/nonexistent/ca.pem"}
  );
  return svc;
}

MATCHER_P(RoutesTo, name, "") {
  return arg == std::optional<std::string>(name);
}

TEST_F(MoqxRelayContextTest, AddServices_RoutesOnEveryIoThread) {
  LiveContext live({{"old", makeService("old.example.com")}});

  auto result = live.add({newService("new", "new.example.com")});

  EXPECT_THAT(result.applied, ElementsAre("new"));
  EXPECT_THAT(result.errors, IsEmpty());
  EXPECT_THAT(live.matchEverywhere("new.example.com"), Each(RoutesTo("new")));
  EXPECT_THAT(live.matchEverywhere("old.example.com"), Each(RoutesTo("old")));
}

// Admin reads the table, not a view, so it sees the service once the call returns.
TEST_F(MoqxRelayContextTest, AddServices_AdminSeesTheNewService) {
  LiveContext live({{"old", makeService("old.example.com")}});
  auto before = live.purgeFromAdmin("new");
  ASSERT_TRUE(before.hasError());
  EXPECT_EQ(before.error(), MoqxRelayContext::PurgeError::UnknownService);

  ASSERT_THAT(live.add({newService("new", "new.example.com")}).applied, ElementsAre("new"));
  EXPECT_TRUE(live.purgeFromAdmin("new").hasValue());
}

// Admin reads the table while main inserts. The batch is inserted under the write lock, so the
// reads never see a rehash in progress; run under TSAN to check it.
TEST_F(MoqxRelayContextTest, AddServices_AdminReadsWhileServicesAreInserted) {
  LiveContext live({{"old", makeService("old.example.com")}});
  std::atomic<bool> stop{false};
  std::atomic<size_t> reads{0};
  std::thread reader([&] {
    while (!stop.load()) {
      EXPECT_TRUE(live.purgeFromAdmin("old").hasValue());
      reads.fetch_add(1);
    }
  });

  // Wait (bounded) for confirmed reader progress, not just thread creation, so the reader has
  // completed a purge before additions begin and a stalled reader cannot hang the test.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (reads.load() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (reads.load() == 0) {
    stop.store(true);
    reader.join();
    FAIL() << "admin reader made no progress within 5s";
  }

  for (int i = 0; i < 6; ++i) {
    auto name = "svc" + std::to_string(i);
    EXPECT_THAT(live.add({newService(name, name + ".example.com")}).applied, ElementsAre(name));
  }
  stop.store(true);
  reader.join();

  EXPECT_GT(reads.load(), 0u);
  EXPECT_TRUE(live.purgeFromAdmin("svc5").hasValue());
}

// Adding services (each with its own relay thread) does not disturb the running relay.
TEST_F(MoqxRelayContextTest, AddServices_ExistingServiceStillWorksAfterAdd) {
  LiveContext live({{"old", makeService("old.example.com")}});

  ASSERT_THAT(
      live.add({newService("a", "a.example.com"), newService("b", "b.example.com")}).applied,
      UnorderedElementsAre("a", "b")
  );

  EXPECT_TRUE(live.purgeFromAdmin("old").hasValue());
}

TEST_F(MoqxRelayContextTest, AddServices_ToAContextStartedWithNoServices) {
  LiveContext live;
  EXPECT_THAT(live.add({newService("new", "new.example.com")}).applied, ElementsAre("new"));
  EXPECT_THAT(live.matchEverywhere("new.example.com"), Each(RoutesTo("new")));
}

TEST_F(MoqxRelayContextTest, AddServices_SingleThreadModeUsesNoRelayThread) {
  LiveContext live({{"old", makeService("old.example.com")}}, /*useRelayThread=*/false);
  EXPECT_THAT(live.add({newService("new", "new.example.com")}).applied, ElementsAre("new"));
  EXPECT_THAT(live.matchEverywhere("new.example.com"), Each(RoutesTo("new")));
}

TEST_F(MoqxRelayContextTest, AddServices_BadCASkipsOneAndAppliesTheOther) {
  LiveContext live;
  auto result = live.add(
      {{"bad", withBadCA(makeService("bad.example.com"))}, newService("good", "good.example.com")}
  );

  EXPECT_THAT(result.applied, ElementsAre("good"));
  ASSERT_EQ(result.errors.size(), 1u);
  EXPECT_EQ(result.errors[0].service, "bad");
  EXPECT_THAT(result.errors[0].message, HasSubstr("upstream (moqt://origin.example.com:4433/)"));
  EXPECT_THAT(result.errors[0].message, HasSubstr("/nonexistent/ca.pem"));
  EXPECT_THAT(result.errors[0].message, Not(HasSubstr("secret-value")));
  EXPECT_THAT(live.matchEverywhere("bad.example.com"), Each(Eq(std::nullopt)));
  EXPECT_THAT(live.matchEverywhere("good.example.com"), Each(RoutesTo("good")));
}

TEST_F(MoqxRelayContextTest, AddServices_AllVerifiersFailingAppliesNothing) {
  LiveContext live({{"old", makeService("old.example.com")}});
  auto result = live.add({{"bad", withBadCA(makeService("bad.example.com"))}});

  EXPECT_THAT(result.applied, IsEmpty());
  EXPECT_EQ(result.errors.size(), 1u);
  EXPECT_THAT(live.matchEverywhere("bad.example.com"), Each(Eq(std::nullopt)));
  EXPECT_THAT(live.matchEverywhere("old.example.com"), Each(RoutesTo("old")));
}

TEST_F(MoqxRelayContextTest, AddServices_AppliesWithTrackStatsEnabled) {
  LiveContext live({{"old", makeService("old.example.com")}}, true, /*trackStats=*/true);
  auto result = live.add({newService("new", "new.example.com")});
  EXPECT_THAT(result.applied, ElementsAre("new"));
  EXPECT_THAT(result.errors, IsEmpty());
  EXPECT_THAT(live.matchEverywhere("new.example.com"), Each(RoutesTo("new")));
}

// --- drain ---

// Records GOAWAYs instead of sending them, and ends the session only when the test does.
class GoawaySession : public MoqxRelaySession {
public:
  explicit GoawaySession(std::shared_ptr<MoQExecutor> exec)
      : MoqxRelaySession(
            std::string(kListener),
            folly::MaybeManagedPtr<proxygen::WebTransport>(nullptr),
            uint64_t{0},
            std::move(exec)
        ) {}
  void goaway(Goaway goaway) override { goaways.push_back(std::move(goaway)); }
  std::vector<Goaway> goaways;
};

DrainRequest drainRequest(std::string destination = "") {
  return {
      .timeout = std::chrono::seconds(60),
      .policy = destination.empty() ? nullptr
                                    : std::make_shared<StaticDrainPolicy>(std::move(destination)),
  };
}

// One I/O thread, and services "a" and "b" on one listener.
class MoqxRelayContextDrainTest : public Test {
protected:
  MoqxRelayContextDrainTest() {
    ctx_.initUpstreams(worker_.getEventBase());
    ctx_.installServiceViews({folly::getKeepAliveToken(io_.getEventBase())});
  }

  ~MoqxRelayContextDrainTest() override {
    ctx_.stop();
    ctx_.drainExecs({folly::getKeepAliveToken(io_.getEventBase())});
    ctx_.join();
  }

  folly::Expected<folly::Unit, SessionCloseErrorCode>
  setup(const std::shared_ptr<GoawaySession>& session, std::string authority) {
    folly::Expected<folly::Unit, SessionCloseErrorCode> result;
    io_.getEventBase()->runInEventBaseThreadAndWait([&] {
      session->setAuthority(std::move(authority));
      auto listener = ctx_.listenerMatcher(kListener);
      ctx_.onNewSession(listener, session);
      result = ctx_.validateAuthority(listener, ClientSetup{}, 0, session);
    });
    return result;
  }

  std::shared_ptr<GoawaySession> open(std::string authority) {
    auto session = std::make_shared<GoawaySession>(exec_);
    EXPECT_TRUE(setup(session, std::move(authority)).hasValue());
    return session;
  }

  void end(const std::shared_ptr<GoawaySession>& session) {
    io_.getEventBase()->runInEventBaseThreadAndWait([&] { ctx_.onSessionEnd(session); });
  }

  // The test's thread is main.
  auto drain(std::string service, DrainRequest request = drainRequest()) {
    return folly::coro::blockingWait(ctx_.drain(std::move(service), std::move(request)));
  }

  // Returns once both services are draining.
  folly::SemiFuture<folly::Unit> drainForShutdown(DrainRequest request = drainRequest()) {
    auto done =
        folly::coro::co_withExecutor(&main_, ctx_.drainForShutdown(std::move(request))).start();
    main_.drain();
    io_.getEventBase()->runInEventBaseThreadAndWait([] {});
    main_.drain();
    return done;
  }

  void finish(folly::SemiFuture<folly::Unit> done) {
    std::move(done).via(&main_).getVia(&main_, std::chrono::seconds(5));
  }

  std::vector<ServiceDrain::State> states() {
    std::vector<ServiceDrain::State> out;
    for (const auto& service : folly::coro::blockingWait(ctx_.drainStatus())) {
      out.push_back(service.status.state);
    }
    return out;
  }

  using State = ServiceDrain::State;

  folly::TimedDrivableExecutor main_;
  folly::ScopedEventBaseThread io_;
  folly::ScopedEventBaseThread worker_;
  std::shared_ptr<MoQExecutor> exec_ = std::make_shared<MoQFollyExecutorImpl>(io_.getEventBase());
  MoqxRelayContext ctx_{
      {{"a", makeService("a.example.com")}, {"b", makeService("b.example.com")}},
      "test-relay"
  };
};

TEST_F(MoqxRelayContextDrainTest, OneServiceLeavesTheOtherAccepting) {
  auto a = open("a.example.com");
  auto b = open("b.example.com");

  auto drained = drain("a");
  ASSERT_TRUE(drained.has_value());
  ASSERT_EQ(drained->size(), 1u);
  EXPECT_EQ(drained->front().service, "a");
  EXPECT_EQ(drained->front().status.sessions, 1u);
  EXPECT_THAT(states(), ElementsAre(State::Draining, State::Accepting));
  EXPECT_EQ(a->goaways.size(), 1u);
  EXPECT_TRUE(b->goaways.empty());

  auto late = std::make_shared<GoawaySession>(exec_);
  auto refused = setup(late, "a.example.com");
  ASSERT_TRUE(refused.hasError());
  EXPECT_EQ(refused.error(), SessionCloseErrorCode::NO_ERROR);
  EXPECT_TRUE(late->goaways.empty());
  end(late);

  auto otherB = open("b.example.com");
  end(a);
  EXPECT_THAT(states(), ElementsAre(State::Drained, State::Accepting));
  end(b);
  end(otherB);
  EXPECT_THAT(states(), ElementsAre(State::Drained, State::Accepting));
}

TEST_F(MoqxRelayContextDrainTest, UnknownServiceDrainsNothing) {
  EXPECT_FALSE(drain("missing").has_value());
  EXPECT_THAT(states(), ElementsAre(State::Accepting, State::Accepting));
}

TEST_F(MoqxRelayContextDrainTest, RedirectedSessionGetsGoawayAndNoRelay) {
  ASSERT_TRUE(drain("a", drainRequest("moqt://relay-b:4433")).has_value());

  auto session = open("a.example.com");
  ASSERT_EQ(session->goaways.size(), 1u);
  EXPECT_EQ(session->goaways[0].newSessionUri, "moqt://relay-b:4433");
  EXPECT_EQ(MoqxRelaySession::relayOf(*session), nullptr);
  EXPECT_THAT(states(), ElementsAre(State::Drained, State::Accepting));
  end(session);
}

TEST_F(MoqxRelayContextDrainTest, ShutdownDrainCompletesWithTheLastSession) {
  auto a = open("a.example.com");
  auto b = open("b.example.com");
  auto done = drainForShutdown();
  end(a);
  main_.drain();
  EXPECT_FALSE(done.isReady());
  end(b);
  finish(std::move(done));
  EXPECT_THAT(states(), ElementsAre(State::Drained, State::Drained));
}

TEST_F(MoqxRelayContextDrainTest, ShutdownWaitsForAnEarlierDrain) {
  auto a = open("a.example.com");
  ASSERT_TRUE(drain("a").has_value());
  auto done = drainForShutdown();
  EXPECT_EQ(a->goaways.size(), 1u);
  EXPECT_FALSE(done.isReady());
  end(a);
  finish(std::move(done));
}

TEST_F(MoqxRelayContextDrainTest, WholeRelayDrainRefusesConnections) {
  int refusals = 0;
  ctx_.setConnectionRefusal(std::string(kListener), [&] { ++refusals; });

  ASSERT_TRUE(drain("a").has_value());
  EXPECT_EQ(refusals, 0);
  ASSERT_TRUE(drain("").has_value());
  EXPECT_EQ(refusals, 1);
  finish(drainForShutdown());
  EXPECT_EQ(refusals, 1);
}

TEST_F(MoqxRelayContextDrainTest, ShutdownDrainRefusesConnectionsBeforeSessionsEnd) {
  int refusals = 0;
  ctx_.setConnectionRefusal(std::string(kListener), [&] { ++refusals; });
  auto a = open("a.example.com");

  auto done = drainForShutdown();
  EXPECT_EQ(refusals, 1);
  EXPECT_FALSE(done.isReady());
  end(a);
  finish(std::move(done));
}

// A client must connect to learn where to go.
TEST_F(MoqxRelayContextDrainTest, ListenerWithARedirectingServiceKeepsAccepting) {
  auto added = folly::coro::blockingWait(
      ctx_.addServicesAsync({{"c", makeService("c.example.com", {"other"})}})
  );
  ASSERT_THAT(added.applied, ElementsAre("c"));
  std::vector<std::string> refused;
  for (const std::string listener : {std::string(kListener), std::string("other")}) {
    ctx_.setConnectionRefusal(listener, [&refused, listener] { refused.push_back(listener); });
  }

  ASSERT_TRUE(drain("a", drainRequest("moqt://relay-b:4433")).has_value());
  ASSERT_TRUE(drain("").has_value());
  EXPECT_THAT(refused, ElementsAre("other"));
}

// Teardown may free the context once stop() returns, so a drain that resumes later ends.
TEST_F(MoqxRelayContextDrainTest, StopEndsADrainThatIsStillStarting) {
  folly::Baton<> release;
  io_.getEventBase()->runInEventBaseThread([&] { release.wait(); });
  auto done = folly::coro::co_withExecutor(&main_, ctx_.drainForShutdown(drainRequest())).start();
  main_.drain();
  ctx_.stop();
  release.post();
  EXPECT_THROW(
      std::move(done).via(&main_).getVia(&main_, std::chrono::seconds(5)),
      folly::OperationCancelled
  );

  // Both services had started, together, before stop().
  for (const auto* authority : {"a.example.com", "b.example.com"}) {
    auto session = std::make_shared<GoawaySession>(exec_);
    EXPECT_TRUE(setup(session, authority).hasError()) << authority;
    end(session);
  }
}

TEST_F(MoqxRelayContextDrainTest, NoServiceIsAddedWhileTheRelayDrains) {
  ASSERT_TRUE(drain("a").has_value());
  auto added =
      folly::coro::blockingWait(ctx_.addServicesAsync({{"c", makeService("c.example.com")}}));
  EXPECT_THAT(added.applied, ElementsAre("c"));

  ASSERT_TRUE(drain("").has_value());
  auto refused =
      folly::coro::blockingWait(ctx_.addServicesAsync({{"d", makeService("d.example.com")}}));
  EXPECT_THAT(refused.applied, IsEmpty());
  ASSERT_EQ(refused.errors.size(), 1u);
  EXPECT_EQ(refused.errors[0].service, "d");
  EXPECT_THAT(states(), ElementsAre(State::Drained, State::Drained, State::Drained));
}

// Binding track stats suspends the addition, so a drain can start before the service is added.
TEST_F(MoqxRelayContextTest, AddServices_FailsWhenTheRelayStartsDrainingMeanwhile) {
  LiveContext live({{"old", makeService("old.example.com")}}, true, /*trackStats=*/true);
  int refusals = 0;
  live.ctx().setConnectionRefusal(std::string(kListener), [&] { ++refusals; });
  folly::coro::blockingWait(live.ctx().drain("old", drainRequest()));

  folly::TimedDrivableExecutor main;
  folly::Baton<> release;
  live.blockIoThread(release);
  auto added = folly::coro::co_withExecutor(
                   &main,
                   live.ctx().addServicesAsync({newService("new", "new.example.com")})
  )
                   .start();
  main.drain();
  EXPECT_FALSE(added.isReady());
  auto drained =
      folly::coro::co_withExecutor(&main, live.ctx().drain("", drainRequest("moqt://relay-b:4433")))
          .start();
  main.drain();
  release.post();

  auto result = std::move(added).via(&main).getVia(&main, std::chrono::seconds(5));
  EXPECT_THAT(result.applied, IsEmpty());
  ASSERT_EQ(result.errors.size(), 1u);
  EXPECT_EQ(result.errors[0].service, "new");
  EXPECT_EQ(result.errors[0].message, "the relay is draining");

  auto statuses = std::move(drained).via(&main).getVia(&main, std::chrono::seconds(5));
  ASSERT_TRUE(statuses.has_value());
  EXPECT_EQ(statuses->size(), 1u);
  EXPECT_EQ(refusals, 1);
  EXPECT_THAT(live.matchEverywhere("new.example.com"), Each(Eq(std::nullopt)));
}

} // namespace
