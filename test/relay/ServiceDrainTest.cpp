/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/ServiceDrain.h"

#include "MoqxRelaySession.h"

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Sleep.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Baton.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <chrono>
#include <stdexcept>

using namespace moxygen;
using namespace openmoq::moqx;
using namespace std::chrono_literals;
using namespace testing;

namespace {

using State = ServiceDrain::State;
using Admission = ServiceDrain::Admission;

TEST(NewSessionUriTest, KeepsTheSessionsPathUnlessTheDestinationHasOne) {
  EXPECT_EQ(newSessionUri("moqt://b:4433", "/live?t=1", false, 18), "moqt://b:4433/live?t=1");
  EXPECT_EQ(newSessionUri("moqt://b:4433", "", false, 18), "moqt://b:4433");
  EXPECT_EQ(newSessionUri("moqt://b:4433/", "/live", false, 18), "moqt://b:4433/");
  EXPECT_EQ(newSessionUri("moqt://b/x", "/live", false, 18), "moqt://b/x");
  EXPECT_EQ(newSessionUri("moqt://b?x=1", "/live", false, 18), "moqt://b?x=1");
  EXPECT_EQ(newSessionUri("moqt://[::1]:4433", "/live", false, 18), "moqt://[::1]:4433/live");
}

TEST(NewSessionUriTest, UsesHttpsOnlyForWebTransportBeforeDraft18) {
  EXPECT_EQ(newSessionUri("moqt://b", "/live", true, 16), "https://b/live");
  EXPECT_EQ(newSessionUri("moqt://b", "/live", false, 16), "moqt://b/live");
  EXPECT_EQ(newSessionUri("moqt://b", "/live", true, 18), "moqt://b/live");
}

TEST(NewSessionUriTest, RejectsWhatGoawayCannotCarry) {
  EXPECT_EQ(newSessionUri("b:4433", "/live", false, 18), std::nullopt);
  EXPECT_EQ(newSessionUri("moqt://b", "/" + std::string(8192, 'x'), false, 18), std::nullopt);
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
  using Fn = std::function<folly::coro::Task<std::optional<std::string>>(DrainSession)>;
  explicit FakePolicy(Fn fn) : fn_(std::move(fn)) {}
  folly::coro::Task<std::optional<std::string>> destinationFor(DrainSession session) override {
    return fn_(std::move(session));
  }

private:
  Fn fn_;
};

// Every thread here is an I/O thread except the test's own.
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

  std::pair<std::shared_ptr<FakeSession>, Admission> arrive(IoThread& io) {
    auto session = std::make_shared<FakeSession>(io.exec, kVersionDraft18);
    session->setAuthority("live.example.com");
    session->setPath("/live");
    auto admission = Admission::Serve;
    run(io, [&] { admission = drain_->admit(session); });
    run(io, [] {}); // the GOAWAY that a redirect posts
    return {session, admission};
  }

  void end(IoThread& io, const std::shared_ptr<FakeSession>& session) {
    run(io, [&] { drain_->onSessionEnd(*session); });
  }

  void begin(std::chrono::milliseconds timeout = 60s, std::shared_ptr<DrainPolicy> policy = {}) {
    drain_->begin({io1_.evb, io2_.evb}, {.timeout = timeout, .policy = std::move(policy)});
    folly::coro::blockingWait(drain_->started());
    run(io1_, [] {});
    run(io2_, [] {});
  }

  bool waitForClose(IoThread& io, const std::shared_ptr<FakeSession>& session) {
    const auto giveUp = std::chrono::steady_clock::now() + 10s;
    bool closed = false;
    while (!closed && std::chrono::steady_clock::now() < giveUp) {
      std::this_thread::sleep_for(5ms);
      run(io, [&] { closed = session->isClosed(); });
    }
    return closed;
  }

  IoThread io1_;
  IoThread io2_;
  std::shared_ptr<ServiceDrain> drain_ = std::make_shared<ServiceDrain>("live");
};

TEST_F(ServiceDrainTest, AcceptsUntilItBegins) {
  auto [session, admission] = arrive(io1_);
  EXPECT_EQ(admission, Admission::Serve);
  EXPECT_FALSE(MoqxRelaySession::refusesNewRequests(*session));
  end(io1_, session);
  EXPECT_EQ(drain_->status().state, State::Accepting);
}

TEST_F(ServiceDrainTest, NoSessionsDrainsAtOnce) {
  begin();
  EXPECT_EQ(drain_->status().state, State::Drained);
  EXPECT_TRUE(drain_->drained().isReady());
}

TEST_F(ServiceDrainTest, NoIoThreadsDrainsAtOnce) {
  drain_->begin({}, {.timeout = 60s, .policy = nullptr});
  folly::coro::blockingWait(drain_->started());
  EXPECT_EQ(drain_->status().state, State::Drained);
}

TEST_F(ServiceDrainTest, CountsOpenSessionsOnEveryThread) {
  auto s1 = arrive(io1_).first;
  auto s2 = arrive(io2_).first;
  auto gone = arrive(io2_).first;
  end(io2_, gone);

  begin();
  auto status = drain_->status();
  EXPECT_EQ(status.state, State::Draining);
  EXPECT_EQ(status.sessions, 2u);
  EXPECT_GT(status.remaining, 0ms);
  for (const auto& session : {s1, s2}) {
    ASSERT_EQ(session->goaways.size(), 1u);
    EXPECT_EQ(session->goaways[0].newSessionUri, "");
    EXPECT_GT(session->goaways[0].timeout, 0u);
    EXPECT_LE(session->goaways[0].timeout, 60000u);
    EXPECT_TRUE(MoqxRelaySession::refusesNewRequests(*session));
  }

  end(io1_, s1);
  EXPECT_EQ(drain_->status().state, State::Draining);
  end(io2_, s2);
  status = drain_->status();
  EXPECT_EQ(status.state, State::Drained);
  EXPECT_EQ(status.sessions, 0u);
  EXPECT_EQ(status.forced, 0u);
  EXPECT_EQ(status.remaining, 0ms);
}

TEST_F(ServiceDrainTest, RefusesNewSessionsWithoutAPolicy) {
  auto open = arrive(io1_).first;
  begin();
  auto [late, admission] = arrive(io1_);
  EXPECT_EQ(admission, Admission::Refuse);
  EXPECT_TRUE(late->goaways.empty());
  end(io1_, late);
  EXPECT_EQ(drain_->status().sessions, 1u);
  end(io1_, open);
  EXPECT_EQ(drain_->status().state, State::Drained);
}

// A session is served until its own thread switches, and is then counted.
TEST_F(ServiceDrainTest, WaitsForAStuckThread) {
  folly::Baton<> release;
  io2_.evb->runInEventBaseThread([&] { release.wait(); });
  drain_->begin({io1_.evb, io2_.evb}, {.timeout = 60s, .policy = nullptr});
  run(io1_, [] {});
  EXPECT_EQ(arrive(io1_).second, Admission::Refuse);
  EXPECT_EQ(drain_->status().state, State::Draining);
  release.post();
  folly::coro::blockingWait(drain_->started());
  EXPECT_EQ(drain_->status().state, State::Drained);
}

TEST_F(ServiceDrainTest, RepeatedBeginChangesNothing) {
  auto session = arrive(io1_).first;
  begin(60s);
  begin(1ms, std::make_shared<StaticDrainPolicy>("moqt://b"));
  EXPECT_GT(drain_->status().remaining, 30s);
  EXPECT_EQ(session->goaways.size(), 1u);
  EXPECT_EQ(arrive(io1_).second, Admission::Refuse);
  end(io1_, session);
}

TEST_F(ServiceDrainTest, ClosesSessionsAtTheDeadline) {
  auto stays = arrive(io1_).first;
  auto leaves = arrive(io2_).first;
  begin(200ms);
  end(io2_, leaves);
  ASSERT_TRUE(waitForClose(io1_, stays));
  EXPECT_EQ(stays->getCloseResult()->error, SessionCloseErrorCode::GOAWAY_TIMEOUT);
  EXPECT_FALSE(leaves->isClosed());
  end(io1_, stays);
  EXPECT_EQ(drain_->status().state, State::Drained);
  EXPECT_EQ(drain_->status().forced, 1u);
}

TEST_F(ServiceDrainTest, ShortenOnlyMovesTheDeadlineForward) {
  auto session = arrive(io1_).first;
  begin(60s);
  drain_->shorten({io1_.evb, io2_.evb}, 3600s);
  EXPECT_LE(drain_->status().remaining, 60s);
  drain_->shorten({io1_.evb, io2_.evb}, 50ms);
  ASSERT_TRUE(waitForClose(io1_, session));
  end(io1_, session);
  EXPECT_EQ(drain_->status().forced, 1u);
}

TEST_F(ServiceDrainTest, PolicyChoosesPerSession) {
  auto open = arrive(io1_).first;
  std::vector<DrainSession> asked; // written on io1_ only
  begin(60s, std::make_shared<FakePolicy>([&](DrainSession session) {
          asked.push_back(session);
          return folly::coro::makeTask<std::optional<std::string>>(
              session.isNew ? "moqt://new:4433" : "moqt://open:4433"
          );
        }));
  auto [late, admission] = arrive(io1_);

  EXPECT_EQ(admission, Admission::Redirect);
  ASSERT_EQ(open->goaways.size(), 1u);
  EXPECT_EQ(open->goaways[0].newSessionUri, "moqt://open:4433/live");
  ASSERT_EQ(late->goaways.size(), 1u);
  EXPECT_EQ(late->goaways[0].newSessionUri, "moqt://new:4433/live");
  EXPECT_TRUE(MoqxRelaySession::refusesNewRequests(*late));
  ASSERT_EQ(asked.size(), 2u);
  EXPECT_EQ(asked[0].service, "live");
  EXPECT_EQ(asked[0].authority, "live.example.com");
  EXPECT_EQ(asked[0].path, "/live");
  EXPECT_FALSE(asked[0].isNew);
  EXPECT_TRUE(asked[1].isNew);

  // A redirected session does not hold the drain open.
  end(io1_, open);
  EXPECT_EQ(drain_->status().state, State::Drained);
  // It still has time to receive its GOAWAY after the drain has ended.
  auto later = arrive(io1_).first;
  ASSERT_EQ(later->goaways.size(), 1u);
  EXPECT_GE(later->goaways[0].timeout, 1000u);
}

// An open session is told to reconnect where it was; a new one is closed.
TEST_F(ServiceDrainTest, NoUsableDestination) {
  const std::vector<FakePolicy::Fn> policies{
      [](DrainSession) { return folly::coro::makeTask<std::optional<std::string>>(std::nullopt); },
      [](DrainSession) { return folly::coro::makeTask<std::optional<std::string>>("not a URI"); },
      [](DrainSession) -> folly::coro::Task<std::optional<std::string>> {
        throw std::runtime_error("no control plane");
        co_return std::nullopt;
      },
  };
  for (const auto& policy : policies) {
    drain_ = std::make_shared<ServiceDrain>("live");
    auto open = arrive(io1_).first;
    begin(60s, std::make_shared<FakePolicy>(policy));
    ASSERT_EQ(open->goaways.size(), 1u);
    EXPECT_EQ(open->goaways[0].newSessionUri, "");

    auto late = arrive(io1_).first;
    EXPECT_TRUE(late->goaways.empty());
    ASSERT_TRUE(late->isClosed());
    EXPECT_EQ(late->getCloseResult()->error, SessionCloseErrorCode::NO_ERROR);
    end(io1_, open);
  }
}

TEST_F(ServiceDrainTest, SlowPolicyIsCancelled) {
  auto open = arrive(io1_).first;
  begin(
      60s,
      std::make_shared<FakePolicy>(
          [](DrainSession) -> folly::coro::Task<std::optional<std::string>> {
            co_await folly::coro::sleep(60s);
            co_return "moqt://b";
          }
      )
  );
  auto late = arrive(io1_).first;
  EXPECT_TRUE(open->goaways.empty());
  EXPECT_TRUE(waitForClose(io1_, late));
  size_t goaways = 0;
  run(io1_, [&] { goaways = open->goaways.size(); });
  EXPECT_EQ(goaways, 1u);
  end(io1_, open);
}

} // namespace
