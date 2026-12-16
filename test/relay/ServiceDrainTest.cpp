/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/ServiceDrain.h"

#include "MoqxRelaySession.h"

#include <folly/coro/BlockingWait.h>
#include <folly/executors/InlineExecutor.h>
#include <folly/executors/TimedDrivableExecutor.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Baton.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <chrono>
#include <functional>
#include <thread>

using namespace moxygen;
using namespace openmoq::moqx;
using namespace std::chrono_literals;
using namespace testing;

namespace {

using State = ServiceDrain::State;
using Admission = ServiceDrain::Admission;

TEST(DrainDestinationTest, PicksTheSchemeForTheTransport) {
  for (const std::string rest :
       {"b", "[::1]:4433", "b:4433/live?x=1", "b/a%20b?u=x@y", "b?u=moqt://c", "b/moqt://c"}) {
    EXPECT_EQ(drainDestinationError(rest), std::nullopt) << rest;
    EXPECT_EQ(drainDestinationUri(rest, /*webTransport=*/true), "https://" + rest);
    EXPECT_EQ(drainDestinationUri(rest, /*webTransport=*/false), "moqt://" + rest);
    for (const std::string scheme : {"moqt://", "https://"}) {
      const auto uri = scheme + rest;
      EXPECT_EQ(drainDestinationError(uri), std::nullopt) << uri;
      EXPECT_EQ(drainDestinationUri(uri, /*webTransport=*/true), uri);
      EXPECT_EQ(drainDestinationUri(uri, /*webTransport=*/false), "moqt://" + rest);
    }
  }
}

TEST(DrainDestinationTest, RejectsWhatGoawayShouldNotCarry) {
  for (const std::string scheme : {"", "moqt://", "https://"}) {
    for (const auto* rest :
         {"",
          "/live",
          ":4433",
          "b:99999",
          "b c",
          "b/\n",
          "user@b",
          "@b",
          ":@b/live",
          "b|bad",
          "[zz]",
          "b/%ZZ",
          "b/x?y=%4",
          "b/live#x"}) {
      EXPECT_NE(drainDestinationError(scheme + rest), std::nullopt) << scheme << rest;
    }
  }
  for (const auto* uri : {"http://b", "wss://b/live", "://b", "//b", "moqt:b", "https:/b"}) {
    EXPECT_NE(drainDestinationError(uri), std::nullopt) << uri;
  }
}

TEST(DrainDestinationTest, LimitsTheLengthWithTheScheme) {
  const auto ofSize = [](std::string start, size_t size) {
    start.resize(size, 'x');
    return start;
  };
  EXPECT_EQ(drainDestinationError(ofSize("moqt://b/", 8192)), std::nullopt);
  EXPECT_NE(drainDestinationError(ofSize("moqt://b/", 8193)), std::nullopt);
  EXPECT_EQ(drainDestinationError(ofSize("https://b/", 8192)), std::nullopt);
  EXPECT_NE(drainDestinationError(ofSize("https://b/", 8193)), std::nullopt);
  EXPECT_EQ(drainDestinationError(ofSize("b/", 8184)), std::nullopt);
  EXPECT_NE(drainDestinationError(ofSize("b/", 8185)), std::nullopt);
}

// Records GOAWAYs instead of sending them.
class FakeSession : public MoqxRelaySession {
public:
  FakeSession(std::shared_ptr<MoQExecutor> exec, uint64_t version)
      : MoqxRelaySession(
            "main",
            folly::MaybeManagedPtr<proxygen::WebTransport>(nullptr),
            version,
            std::move(exec)
        ) {}
  void goaway(Goaway goaway) override { goaways.push_back(std::move(goaway)); }
  std::vector<Goaway> goaways;
};

class FakePolicy : public DrainPolicy {
public:
  using Fn = std::function<std::optional<std::string>(const DrainSession&)>;
  explicit FakePolicy(Fn fn) : fn_(std::move(fn)) {}
  std::optional<std::string> destinationFor(const DrainSession& session) override {
    return fn_(session);
  }

private:
  Fn fn_;
};

// Every thread here is an I/O thread, and the test's own thread is main.
class ServiceDrainTest : public Test {
protected:
  struct IoThread {
    folly::ScopedEventBaseThread thread;
    folly::EventBase* evb{thread.getEventBase()};
    std::shared_ptr<MoQExecutor> exec{std::make_shared<MoQFollyExecutorImpl>(evb)};
  };

  static void run(IoThread& io, folly::FunctionRef<void()> fn) {
    io.evb->runInEventBaseThreadAndWait([&] { fn(); });
  }

  std::pair<std::shared_ptr<FakeSession>, Admission>
  arrive(IoThread& io, bool webTransport = false) {
    auto session = std::make_shared<FakeSession>(io.exec, kVersionDraft18);
    session->setWebTransport(webTransport);
    session->setAuthority("live.example.com");
    session->setPath("/live");
    auto admission = Admission::Serve;
    run(io, [&] { admission = drain_->admit(session); });
    return {session, admission};
  }

  void end(IoThread& io, const std::shared_ptr<FakeSession>& session) {
    run(io, [&] { drain_->onSessionEnd(*session); });
  }

  void begin(std::chrono::milliseconds timeout = 60s, std::shared_ptr<DrainPolicy> policy = {}) {
    folly::coro::blockingWait(
        drain_->begin({io1_.evb, io2_.evb}, {.timeout = timeout, .policy = std::move(policy)})
    );
  }

  ServiceDrain::Status status() { return folly::coro::blockingWait(drain_->status()); }

  // Inline, so that isReady() follows the drain.
  folly::Future<folly::Unit> drained() {
    return drain_->drained().via(&folly::InlineExecutor::instance());
  }

  IoThread io1_;
  IoThread io2_;
  std::shared_ptr<ServiceDrain> drain_ = std::make_shared<ServiceDrain>("live");
};

TEST_F(ServiceDrainTest, AcceptsUntilItBegins) {
  auto [session, admission] = arrive(io1_);
  EXPECT_EQ(admission, Admission::Serve);
  end(io1_, session);
  EXPECT_EQ(status().state, State::Accepting);
}

TEST_F(ServiceDrainTest, NoSessionsDrainsAtOnce) {
  begin();
  EXPECT_EQ(status().state, State::Drained);
  EXPECT_TRUE(drained().isReady());
}

TEST_F(ServiceDrainTest, NoIoThreadsDrainsAtOnce) {
  folly::coro::blockingWait(drain_->begin({}, {.timeout = 60s, .policy = nullptr}));
  EXPECT_EQ(status().state, State::Drained);
  EXPECT_TRUE(drained().isReady());
}

TEST_F(ServiceDrainTest, CountsOpenSessionsOnEveryThread) {
  auto s1 = arrive(io1_).first;
  auto s2 = arrive(io2_).first;
  auto gone = arrive(io2_).first;
  end(io2_, gone);

  begin();
  auto done = drained();
  auto current = status();
  EXPECT_EQ(current.state, State::Draining);
  EXPECT_EQ(current.sessions, 2u);
  EXPECT_GT(current.remaining, 0ms);
  for (const auto& session : {s1, s2}) {
    ASSERT_EQ(session->goaways.size(), 1u);
    EXPECT_EQ(session->goaways[0].newSessionUri, "");
    EXPECT_GT(session->goaways[0].timeout, 0u);
    EXPECT_LE(session->goaways[0].timeout, 60000u);
  }

  end(io1_, s1);
  EXPECT_EQ(status().state, State::Draining);
  EXPECT_FALSE(done.isReady());
  end(io2_, s2);
  current = status();
  EXPECT_EQ(current.state, State::Drained);
  EXPECT_EQ(current.sessions, 0u);
  EXPECT_EQ(current.forced, 0u);
  EXPECT_EQ(current.remaining, 0ms);
  EXPECT_TRUE(done.isReady());
}

TEST_F(ServiceDrainTest, RefusesNewSessionsWithoutAPolicy) {
  auto open = arrive(io1_).first;
  begin();
  auto [late, admission] = arrive(io1_);
  EXPECT_EQ(admission, Admission::Refuse);
  EXPECT_TRUE(late->goaways.empty());
  end(io1_, late);
  EXPECT_EQ(status().sessions, 1u);
  end(io1_, open);
  EXPECT_EQ(status().state, State::Drained);
}

// begin() completes only once every thread has switched and sent its GOAWAYs.
TEST_F(ServiceDrainTest, WaitsForAStuckThread) {
  auto open = arrive(io2_).first;
  folly::Baton<> release;
  io2_.evb->runInEventBaseThread([&] { release.wait(); });
  folly::TimedDrivableExecutor mainExec;
  auto begun = folly::coro::co_withExecutor(
                   &mainExec,
                   drain_->begin({io1_.evb, io2_.evb}, {.timeout = 60s, .policy = nullptr})
  )
                   .start();
  mainExec.drain();
  run(io1_, [] {});
  EXPECT_EQ(arrive(io1_).second, Admission::Refuse);
  mainExec.drain();
  EXPECT_FALSE(begun.isReady());
  release.post();
  std::move(begun).via(&mainExec).getVia(&mainExec, 10s);
  EXPECT_EQ(open->goaways.size(), 1u);
  end(io2_, open);
}

TEST_F(ServiceDrainTest, RepeatedBeginChangesNothing) {
  auto session = arrive(io1_).first;
  begin(60s);
  begin(1ms, std::make_shared<StaticDrainPolicy>("moqt://b"));
  EXPECT_GT(status().remaining, 30s);
  EXPECT_EQ(session->goaways.size(), 1u);
  EXPECT_EQ(arrive(io1_).second, Admission::Refuse);
  end(io1_, session);
}

// At the deadline a session closes itself with GOAWAY_TIMEOUT.
TEST_F(ServiceDrainTest, CountsAGoawayTimeoutCloseAsForced) {
  auto withRequests = arrive(io1_).first;
  auto leaves = arrive(io2_).first;
  begin();
  end(io2_, leaves);
  run(io1_, [&] { withRequests->close(SessionCloseErrorCode::GOAWAY_TIMEOUT); });
  end(io1_, withRequests);
  EXPECT_EQ(status().state, State::Drained);
  EXPECT_EQ(status().forced, 1u);
}

// The client closed it, even though the deadline had passed.
TEST_F(ServiceDrainTest, DoesNotCountACleanCloseAfterTheDeadline) {
  auto late = arrive(io1_).first;
  begin(100ms);
  ASSERT_EQ(late->goaways.size(), 1u);
  EXPECT_LE(late->goaways[0].timeout, 100u);
  std::this_thread::sleep_for(150ms);
  run(io1_, [&] { late->close(SessionCloseErrorCode::NO_ERROR); });
  end(io1_, late);
  EXPECT_EQ(status().state, State::Drained);
  EXPECT_EQ(status().forced, 0u);
}

TEST_F(ServiceDrainTest, PolicyChoosesPerSession) {
  auto open = arrive(io1_).first;
  std::vector<DrainSession> asked; // written on io1_ only
  begin(60s, std::make_shared<FakePolicy>([&](const DrainSession& session) {
          asked.push_back(session);
          return session.isNew ? "moqt://new:4433" : "moqt://open:4433";
        }));
  auto [late, admission] = arrive(io1_);

  EXPECT_EQ(admission, Admission::Redirect);
  ASSERT_EQ(open->goaways.size(), 1u);
  EXPECT_EQ(open->goaways[0].newSessionUri, "moqt://open:4433");
  ASSERT_EQ(late->goaways.size(), 1u);
  EXPECT_EQ(late->goaways[0].newSessionUri, "moqt://new:4433");
  ASSERT_EQ(asked.size(), 2u);
  EXPECT_EQ(asked[0].service, "live");
  EXPECT_EQ(asked[0].authority, "live.example.com");
  EXPECT_EQ(asked[0].path, "/live");
  EXPECT_FALSE(asked[0].isNew);
  EXPECT_TRUE(asked[1].isNew);

  // A redirected session does not hold the drain open.
  end(io1_, open);
  EXPECT_EQ(status().state, State::Drained);
  // It still has time to receive its GOAWAY after the drain has ended.
  auto later = arrive(io1_).first;
  ASSERT_EQ(later->goaways.size(), 1u);
  EXPECT_GE(later->goaways[0].timeout, 1000u);
}

TEST_F(ServiceDrainTest, SendsEachTransportASchemeItCanDial) {
  struct Case {
    std::string destination;
    std::string webTransport;
    std::string direct;
  };
  const std::vector<Case> cases{
      {"b:4433/live", "https://b:4433/live", "moqt://b:4433/live"},
      {"moqt://b:4433/live", "moqt://b:4433/live", "moqt://b:4433/live"},
      {"https://b:4433/live", "https://b:4433/live", "moqt://b:4433/live"},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.destination);
    drain_ = std::make_shared<ServiceDrain>("live");
    auto openWebTransport = arrive(io1_, /*webTransport=*/true).first;
    auto openDirect = arrive(io1_).first;
    begin(60s, std::make_shared<StaticDrainPolicy>(test.destination));
    auto lateWebTransport = arrive(io1_, /*webTransport=*/true).first;
    auto lateDirect = arrive(io1_).first;
    for (const auto& session : {openWebTransport, lateWebTransport}) {
      ASSERT_EQ(session->goaways.size(), 1u);
      EXPECT_EQ(session->goaways[0].newSessionUri, test.webTransport);
    }
    for (const auto& session : {openDirect, lateDirect}) {
      ASSERT_EQ(session->goaways.size(), 1u);
      EXPECT_EQ(session->goaways[0].newSessionUri, test.direct);
    }
    end(io1_, openWebTransport);
    end(io1_, openDirect);
  }
}

// An open session is told to reconnect where it was; a new one is refused.
TEST_F(ServiceDrainTest, NoUsableDestination) {
  const std::vector<FakePolicy::Fn> policies{
      [](const DrainSession&) { return std::nullopt; },
      [](const DrainSession&) { return "not a URI"; },
  };
  for (const auto& policy : policies) {
    drain_ = std::make_shared<ServiceDrain>("live");
    auto open = arrive(io1_).first;
    begin(60s, std::make_shared<FakePolicy>(policy));
    ASSERT_EQ(open->goaways.size(), 1u);
    EXPECT_EQ(open->goaways[0].newSessionUri, "");

    auto [late, admission] = arrive(io1_);
    EXPECT_EQ(admission, Admission::Refuse);
    EXPECT_TRUE(late->goaways.empty());
    end(io1_, open);
  }
}

} // namespace
