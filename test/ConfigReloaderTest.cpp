/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "reload/ConfigReloader.h"

#include "MoqxRelayContext.h"
#include "admin/AdminReloadState.h"
#include "admin/FakeResponseHandler.h"
#include "admin/ReloadHandler.h"
#include "config/loader/ConfigInit.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

#include <folly/CancellationToken.h>
#include <folly/coro/Task.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/futures/Future.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/json/json.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <folly/synchronization/Baton.h>

using namespace testing;
using namespace openmoq::moqx;
using namespace std::chrono_literals;
using admin::test_util::FakeResponseHandler;
using reload::ConfigReloader;
using reload::Outcome;
using reload::ReloadResult;

namespace {

constexpr const char* kListener = "main";

std::string
serviceYaml(const std::string& name, const std::string& authority, const std::string& extra = "") {
  return "  " + name +
         ":\n"
         "    match:\n"
         "      - authority: {exact: \"" +
         authority +
         "\"}\n"
         "        path: {prefix: \"/\"}\n"
         "    cache:\n"
         "      enabled: true\n"
         "      max_tracks: 100\n"
         "      max_groups_per_track: 3\n"
         "    max_subscription_buffer_kb: 51200\n" +
         extra;
}

std::string configYaml(const std::string& services, const std::string& topLevel = "") {
  return topLevel +
         "listeners:\n"
         "  main:\n"
         "    udp:\n"
         "      socket:\n"
         "        address: \"::\"\n"
         "        port: 9668\n"
         "    tls:\n"
         "      insecure: true\n"
         "    endpoint: \"/moq-relay\"\n"
         "services:\n" +
         services;
}

const std::string kOld = serviceYaml("old", "old.test");

std::string baseYaml(const std::string& topLevel = "") {
  return configYaml(kOld, topLevel);
}

std::string withExtra(const std::string& topLevel = "") {
  return configYaml(kOld + serviceYaml("extra", "extra.test"), topLevel);
}

// Counts how often the read is entered.
struct LoaderControl {
  std::atomic<int> calls{0};
};

struct AdminView {
  bool hasConfig{false};
  std::vector<std::string> services;
  uint32_t threads{0};
  bool shuttingDown{false};
};

// A running relay in miniature: a real context with I/O, admin and worker threads, a real
// AdminReloadState, and a ConfigReloader reading a real YAML file. The test thread plays the main
// EventBase: it drives the loop with pump(), as main would with loopForever().
class ReloaderHarness {
public:
  // With `trackStats`, adding a service suspends until every I/O thread has bound its track stats,
  // so hold() can keep a run in flight before anything becomes routable.
  explicit ReloaderHarness(const std::string& yaml, bool trackStats = false) {
    static std::atomic<int> counter{0};
    path_ = std::filesystem::temp_directory_path() / ("moqx_reload_" + std::to_string(::getpid()) +
                                                      "_" + std::to_string(counter++) + ".yaml");
    writeYaml(yaml);

    auto loaded = config::loadAndResolveConfig(path_.string(), false);
    XCHECK(loaded.hasValue()) << "startup config: " << loaded.error().front();
    auto resolved = std::move(*loaded);

    ctx_ = std::make_unique<MoqxRelayContext>(
        resolved.config.services,
        resolved.config.relayID,
        resolved.config.useRelayThread,
        resolved.config.useLocalForwarders,
        resolved.config.cluster
    );
    ctx_->initUpstreams(worker_.getEventBase());
    ctx_->installServiceViews(io_.getAllEventBases());
    ctx_->installServiceViews({folly::getKeepAliveToken(admin_.getEventBase())});
    folly::via(admin_.getEventBase(), [&] {
      adminState_.setConfig(std::make_unique<const config::Config>(resolved.config));
    }).get();

    reloader_ = std::make_unique<ConfigReloader>(
        ConfigReloader::Deps{
            &mainEvb_,
            ctx_.get(),
            {&io_, admin_.getEventBase(), trackStats},
            &adminState_
        },
        std::move(resolved),
        [this] { return load(); }
    );
  }

  ~ReloaderHarness() {
    reloader_->beginShutdown();
    release(); // never leave an I/O thread blocked
    reloader_->drain();
    waitForRequests();
    reloader_.reset();
    ctx_->stop();
    ctx_->drainExecs(io_.getAllEventBases());
    ctx_->join();
    std::filesystem::remove(path_);
  }

  void writeYaml(const std::string& yaml) { std::ofstream(path_, std::ios::trunc) << yaml; }

  ConfigReloader& reloader() { return *reloader_; }
  LoaderControl& control() { return control_; }

  // Blocks an I/O thread, so a run that adds a service stays in flight, after its read and before
  // it commits, until release(). Needs a harness built with trackStats, and a file that adds a
  // service.
  void hold() {
    ioEvb(1)->runInEventBaseThread([this] { hold_.wait(); });
  }

  // Pumps until a run has read the file and is therefore held.
  bool waitUntilHeld() {
    return pump([&] { return control_.calls >= 1; });
  }

  void release() {
    if (!released_.exchange(true)) {
      hold_.post();
    }
  }

  // Runs the main loop until done() or the timeout.
  template <typename Pred> bool pump(Pred done, std::chrono::milliseconds timeout = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      mainEvb_.loopOnce(EVLOOP_NONBLOCK);
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

  // POST-style reload, started on the main EventBase.
  folly::SemiFuture<ReloadResult> post() {
    return folly::coro::co_withExecutor(&mainEvb_, reloader_->reload()).start();
  }

  ReloadResult wait(folly::SemiFuture<ReloadResult>&& result) {
    if (!pump([&] { return result.isReady(); })) {
      ADD_FAILURE() << "reload did not finish";
      return {};
    }
    return std::move(result).get();
  }

  // The admin side of the harness: the state a route handler reads, and the thread it runs on.
  admin::AdminReloadState& adminState() { return adminState_; }
  folly::EventBase* adminEvb() { return admin_.getEventBase(); }

  // Makes the reloader reachable from the admin thread, as main does just before its loop.
  void publishReloader() { adminState_.setReloader(*admin_.getEventBase(), reloader_.get()); }

  // One POST /config/reload as the route runs it, against a fake downstream. `cancel` is the
  // client's token.
  struct Request {
    FakeResponseHandler fake;
    folly::CancellationSource cancel;
    folly::SemiFuture<folly::Unit> done;
  };

  // The harness owns the request, so a test that fails and returns early cannot destroy the fake
  // under a coroutine still running on the admin thread.
  Request* startRequest() {
    auto& req = requests_.emplace_back(std::make_unique<Request>());
    req->done = folly::coro::co_withExecutor(
                    admin_.getEventBase(),
                    admin::respondToReload(adminState_, &req->fake, req->cancel.getToken())
    )
                    .start();
    return req.get();
  }

  // Waits for the response while driving the main loop, which the reload needs.
  bool finish(Request& req, std::chrono::milliseconds timeout = 10s) {
    return pump([&] { return req.done.isReady(); }, timeout);
  }

  // Waits without driving the main loop, to prove a request was answered without needing it.
  static bool finishWithoutMain(Request& req, std::chrono::milliseconds timeout = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!req.done.isReady()) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

  folly::EventBase* ioEvb(size_t i) { return io_.getAllEventBases()[i].get(); }

  std::optional<std::string> matchOn(folly::EventBase* evb, const std::string& authority) {
    return folly::via(
               evb,
               [&]() -> std::optional<std::string> {
                 auto name = ctx_->listenerMatcher(kListener).match(authority, "/");
                 return name ? std::optional<std::string>(*name) : std::nullopt;
               }
    ).get();
  }

  // What every view target (each I/O thread, then admin) routes `authority` to.
  std::vector<std::optional<std::string>> matchEverywhere(const std::string& authority) {
    std::vector<std::optional<std::string>> out;
    for (size_t i = 0; i < io_.numThreads(); ++i) {
      out.push_back(matchOn(ioEvb(i), authority));
    }
    out.push_back(matchOn(admin_.getEventBase(), authority));
    return out;
  }

  AdminView adminView() {
    return folly::via(
               admin_.getEventBase(),
               [this] {
                 AdminView v;
                 v.shuttingDown = adminState_.shuttingDown();
                 if (const auto* c = adminState_.config()) {
                   v.hasConfig = true;
                   v.threads = c->threads;
                   for (const auto& [name, svc] : c->services) {
                     v.services.push_back(name);
                   }
                   std::sort(v.services.begin(), v.services.end());
                 }
                 return v;
               }
    ).get();
  }

private:
  // Shutdown has begun and drain() has run, so every request finishes (or already has). A request
  // that still does not is leaked rather than destroyed under its coroutine.
  void waitForRequests() {
    for (auto& req : requests_) {
      if (!pump([&] { return req->done.isReady(); })) {
        ADD_FAILURE() << "a request never finished";
        (void)req.release();
      }
    }
    requests_.clear();
  }

  folly::Expected<config::ResolvedConfig, std::vector<std::string>> load() {
    ++control_.calls;
    return config::loadAndResolveConfig(path_.string(), false);
  }

  std::filesystem::path path_;
  LoaderControl control_;
  std::atomic<bool> released_{false};
  folly::Baton<> hold_; // outlives io_, whose threads may still be running the held job
  folly::EventBase mainEvb_;
  folly::IOThreadPoolExecutor io_{2};
  folly::ScopedEventBaseThread admin_;
  folly::ScopedEventBaseThread worker_;
  admin::AdminReloadState adminState_;
  std::vector<std::unique_ptr<Request>> requests_;
  std::unique_ptr<MoqxRelayContext> ctx_;
  std::unique_ptr<ConfigReloader> reloader_;
};

using Routed = std::optional<std::string>;

// --- What a reload applies and reports ---

TEST(ConfigReloader, UnchangedFileIsANoop) {
  ReloaderHarness h(baseYaml());

  auto r = h.wait(h.post());

  EXPECT_EQ(r.outcome, Outcome::Completed);
  EXPECT_THAT(r.applied, IsEmpty());
  EXPECT_THAT(r.ignored, IsEmpty());
  EXPECT_THAT(r.errors, IsEmpty());
  EXPECT_EQ(r.generation, 1u);
}

TEST(ConfigReloader, AddsAServiceOnEveryThreadAndInTheAdminCopy) {
  ReloaderHarness h(baseYaml());
  h.writeYaml(withExtra());

  auto r = h.wait(h.post());

  EXPECT_EQ(r.outcome, Outcome::Completed);
  EXPECT_THAT(r.applied, ElementsAre("extra"));
  EXPECT_THAT(r.errors, IsEmpty());
  EXPECT_EQ(r.generation, 2u);
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(Routed("extra"))));
  EXPECT_THAT(h.matchEverywhere("old.test"), Each(Eq(Routed("old"))));
  EXPECT_THAT(h.adminView().services, ElementsAre("extra", "old"));

  // The added service is now part of the running config, so it is not "new" again.
  auto again = h.wait(h.post());
  EXPECT_THAT(again.applied, IsEmpty());
  EXPECT_THAT(again.ignored, IsEmpty());
  EXPECT_EQ(again.generation, 2u);
}

TEST(ConfigReloader, AnIgnoredChangeDoesNotBlockTheAddition) {
  ReloaderHarness h(baseYaml());
  h.writeYaml(withExtra("threads: 2\n"));

  auto r = h.wait(h.post());

  EXPECT_THAT(r.applied, ElementsAre("extra"));
  EXPECT_THAT(r.ignored, Contains(Field(&config::IgnoredChange::path, "threads")));
  EXPECT_EQ(h.adminView().threads, 1u); // the running config keeps the old value
}

// relay_id and the cluster hop id are random on every resolve when omitted. The reloader keeps the
// startup config's "generated" flags, so a plain reload does not report them as changed.
TEST(ConfigReloader, AGeneratedIdentityIsNotReportedAsAChange) {
  ReloaderHarness h(baseYaml());

  auto r = h.wait(h.post());

  EXPECT_THAT(r.ignored, IsEmpty());
  EXPECT_THAT(r.applied, IsEmpty());
}

TEST(ConfigReloader, ALoadFailureAppliesNothingAndTheNextReloadRecovers) {
  ReloaderHarness h(baseYaml());
  h.writeYaml("not: [valid yaml");

  auto failed = h.wait(h.post());

  EXPECT_EQ(failed.outcome, Outcome::LoadFailed);
  EXPECT_THAT(failed.applied, IsEmpty());
  EXPECT_THAT(failed.errors, Not(IsEmpty()));
  EXPECT_THAT(failed.applied, IsEmpty());
  EXPECT_EQ(failed.generation, 1u);
  EXPECT_THAT(h.adminView().services, ElementsAre("old"));

  h.writeYaml(withExtra());
  auto recovered = h.wait(h.post());
  EXPECT_THAT(recovered.applied, ElementsAre("extra"));
  EXPECT_EQ(recovered.generation, 2u);
}

TEST(ConfigReloader, AServiceThatFailsToPrepareIsSkippedAndRetriedLater) {
  ReloaderHarness h(baseYaml());
  const auto badUpstream = "    upstream:\n"
                           "      url: \"moqt://origin.example.com:4433/moq-relay\"\n"
                           "      tls:\n"
                           "        insecure: false\n"
                           "        ca_cert: /nonexistent/ca.pem\n";
  h.writeYaml(configYaml(
      kOld + serviceYaml("good", "good.test") + serviceYaml("bad", "bad.test", badUpstream)
  ));

  auto first = h.wait(h.post());

  EXPECT_EQ(first.outcome, Outcome::Completed);
  EXPECT_THAT(first.applied, ElementsAre("good"));
  EXPECT_THAT(
      first.errors,
      ElementsAre(AllOf(
          Field(&reload::ReloadError::service, "bad"),
          Field(&reload::ReloadError::message, HasSubstr("/nonexistent/ca.pem"))
      ))
  );
  EXPECT_THAT(h.matchEverywhere("good.test"), Each(Eq(Routed("good"))));
  EXPECT_THAT(h.matchEverywhere("bad.test"), Each(Eq(std::nullopt)));

  // Only what applied was recorded, so the fixed service is still "new" and now applies.
  h.writeYaml(configYaml(kOld + serviceYaml("good", "good.test") + serviceYaml("bad", "bad.test")));
  auto second = h.wait(h.post());
  EXPECT_THAT(second.applied, ElementsAre("bad"));
  EXPECT_EQ(second.generation, 3u);
  EXPECT_THAT(h.matchEverywhere("bad.test"), Each(Eq(Routed("bad"))));
}

// --- Single flight ---

TEST(ConfigReloader, ARequestDuringARunIsRefusedAsBusy) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.writeYaml(withExtra());
  h.hold();
  h.reloader().requestReload();
  ASSERT_TRUE(h.waitUntilHeld());

  auto busy = h.wait(h.post());

  EXPECT_EQ(busy.outcome, Outcome::Busy);
  EXPECT_THAT(busy.applied, IsEmpty());
  EXPECT_TRUE(h.reloader().inFlight());
  h.release();
  ASSERT_TRUE(h.pump([&] { return !h.reloader().inFlight(); }));
  EXPECT_EQ(h.control().calls, 1);
}

TEST(ConfigReloader, SignalsDuringARunAreDroppedNotQueued) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.writeYaml(withExtra());
  h.hold();
  for (int i = 0; i < 5; ++i) {
    h.reloader().requestReload();
  }
  ASSERT_TRUE(h.waitUntilHeld());

  h.release();

  ASSERT_TRUE(h.pump([&] { return !h.reloader().inFlight(); }));
  EXPECT_EQ(h.control().calls, 1);
}

TEST(ConfigReloader, ASignalDuringAPostIsDroppedNotQueued) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.writeYaml(withExtra());
  h.hold();
  auto post = h.post();
  ASSERT_TRUE(h.waitUntilHeld());
  h.reloader().requestReload();
  ASSERT_TRUE(h.pump([turns = 0]() mutable { return turns++ > 0; })); // the signal is handled

  h.release();

  EXPECT_EQ(h.wait(std::move(post)).outcome, Outcome::Completed);
  ASSERT_TRUE(h.pump([&] { return !h.reloader().inFlight(); }));
  EXPECT_EQ(h.control().calls, 1);
}

// --- Shutdown ---

TEST(ConfigReloader, ShutdownBeforeTheCommitDiscardsTheRunAndDrainWaitsForIt) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.writeYaml(withExtra());
  h.hold();
  auto post = h.post();
  ASSERT_TRUE(h.waitUntilHeld());

  h.reloader().beginShutdown();
  EXPECT_TRUE(h.reloader().inFlight());
  std::thread releaser([&] {
    std::this_thread::sleep_for(100ms);
    h.release();
  });
  h.reloader().drain(); // returns only once the run has ended
  releaser.join();

  EXPECT_FALSE(h.reloader().inFlight());
  auto r = h.wait(std::move(post));
  EXPECT_EQ(r.outcome, Outcome::ShuttingDown);
  EXPECT_THAT(r.applied, IsEmpty());
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(std::nullopt)));
  EXPECT_TRUE(h.adminView().shuttingDown);
}

TEST(ConfigReloader, AfterShutdownBeginsRequestsAreRefusedAndTheAdminCopyStays) {
  ReloaderHarness h(baseYaml());

  h.reloader().beginShutdown();
  h.reloader().requestReload();
  auto refused = h.wait(h.post());

  EXPECT_EQ(refused.outcome, Outcome::ShuttingDown);
  EXPECT_EQ(h.control().calls, 0);
  EXPECT_FALSE(h.reloader().inFlight());
  auto view = h.adminView();
  EXPECT_TRUE(view.shuttingDown);
  EXPECT_TRUE(view.hasConfig); // /config keeps answering while the relay drains
}

// Once services start becoming routable the reload finishes rather than leaving some threads on
// the new view and others on the old.
TEST(ConfigReloader, ShutdownDuringPublishFinishesTheActivation) {
  ReloaderHarness h(baseYaml());
  h.writeYaml(withExtra());
  folly::Baton<> blockIo;
  auto blocked = folly::via(h.ioEvb(1), [&] { blockIo.wait(); });
  auto post = h.post();
  const bool started =
      h.pump([&] { return h.matchOn(h.ioEvb(0), "extra.test") == Routed("extra"); });

  h.reloader().beginShutdown();
  const bool stillRunning = h.reloader().inFlight(); // the blocked thread has yet to swap
  blockIo.post();
  std::move(blocked).get();

  EXPECT_TRUE(started);
  EXPECT_TRUE(stillRunning);
  auto r = h.wait(std::move(post));
  EXPECT_EQ(r.outcome, Outcome::Completed);
  EXPECT_THAT(r.applied, ElementsAre("extra"));
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(Routed("extra"))));
}

// --- POST /config/reload, through respondToReload ---

folly::dynamic bodyJson(const FakeResponseHandler& fake) {
  return folly::parseJson(fake.body);
}

std::thread::id threadOf(folly::EventBase* evb) {
  return folly::via(evb, [] { return std::this_thread::get_id(); }).get();
}

TEST(ConfigReloadRequest, BeforeTheReloaderIsPublishedTheRelayIsNotReady) {
  ReloaderHarness h(baseYaml());

  auto req = h.startRequest();

  ASSERT_TRUE(ReloaderHarness::finishWithoutMain(*req));
  EXPECT_EQ(req->fake.status, 503);
  EXPECT_EQ(bodyJson(req->fake), folly::parseJson(R"({"error":"relay not ready"})"));
  EXPECT_EQ(h.control().calls, 0);
}

TEST(ConfigReloadRequest, AppliesAServiceAndAnswersOnTheAdminThread) {
  ReloaderHarness h(baseYaml());
  h.publishReloader();
  h.writeYaml(withExtra());

  auto req = h.startRequest();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_EQ(req->fake.status, 200);
  EXPECT_EQ(req->fake.contentType, "application/json");
  EXPECT_EQ(req->fake.eoms, 1);
  EXPECT_EQ(req->fake.eomThread, threadOf(h.adminEvb()));
  auto body = bodyJson(req->fake);
  EXPECT_EQ(body["generation"], 2);
  EXPECT_EQ(body["applied"], folly::dynamic::array("extra"));
  EXPECT_EQ(body["errors"], folly::dynamic::array());
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(Routed("extra"))));
  EXPECT_THAT(h.adminView().services, ElementsAre("extra", "old"));
}

TEST(ConfigReloadRequest, ALoadFailureIs400WithTheErrors) {
  ReloaderHarness h(baseYaml());
  h.publishReloader();
  h.writeYaml("not: [valid yaml");

  auto req = h.startRequest();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_EQ(req->fake.status, 400);
  EXPECT_EQ(req->fake.contentType, "application/json");
  auto body = bodyJson(req->fake);
  EXPECT_EQ(body["applied"], folly::dynamic::array());
  EXPECT_GT(body["errors"].size(), 0u);
  EXPECT_TRUE(body["errors"][0]["service"].isNull());
}

// The reload waits on main while main publishes the new view to admin. If the admin thread blocked
// on the reload instead of suspending, the publish would never run.
TEST(ConfigReloadRequest, TheAdminThreadStaysFreeWhileARequestWaitsOnMain) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.publishReloader();
  h.writeYaml(withExtra());
  h.hold();
  auto req = h.startRequest();
  ASSERT_TRUE(h.waitUntilHeld());

  bool jobRan = false;
  int eomsWhenJobRan = -1;
  folly::via(h.adminEvb(), [&] {
    eomsWhenJobRan = req->fake.eoms;
    jobRan = true;
  }).get();
  EXPECT_FALSE(req->done.isReady());
  h.release();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_TRUE(jobRan);
  EXPECT_EQ(eomsWhenJobRan, 0); // it ran while the request was still waiting
  EXPECT_EQ(req->fake.status, 200);
  EXPECT_THAT(h.adminView().services, ElementsAre("extra", "old"));
}

TEST(ConfigReloadRequest, ASecondRequestDuringARunIs409AndTheFirstStillCompletes) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.publishReloader();
  h.writeYaml(withExtra());
  h.hold();
  auto first = h.startRequest();
  ASSERT_TRUE(h.waitUntilHeld());

  auto second = h.startRequest();

  ASSERT_TRUE(h.finish(*second));
  EXPECT_EQ(second->fake.status, 409);
  EXPECT_EQ(bodyJson(second->fake), folly::parseJson(R"({"error":"reload in progress"})"));
  EXPECT_FALSE(first->done.isReady());
  h.release();
  ASSERT_TRUE(h.finish(*first));
  EXPECT_EQ(first->fake.status, 200);
  EXPECT_EQ(h.control().calls, 1);
}

TEST(ConfigReloadRequest, ARunStartedBySignalMakesARequestBusy) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.publishReloader();
  h.writeYaml(withExtra());
  h.hold();
  h.reloader().requestReload();
  ASSERT_TRUE(h.waitUntilHeld());

  auto req = h.startRequest();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_EQ(req->fake.status, 409);
  h.release();
  ASSERT_TRUE(h.pump([&] { return !h.reloader().inFlight(); }));
  EXPECT_EQ(h.control().calls, 1);
}

// The main loop is never pumped here, so a request that had to hop to main could not be answered.
TEST(ConfigReloadRequest, AfterShutdownBeginsTheAdminThreadAnswersWithoutHopping) {
  ReloaderHarness h(baseYaml());
  h.publishReloader();
  h.reloader().beginShutdown();

  auto req = h.startRequest();

  ASSERT_TRUE(ReloaderHarness::finishWithoutMain(*req));
  EXPECT_EQ(req->fake.status, 503);
  EXPECT_EQ(bodyJson(req->fake), folly::parseJson(R"({"error":"shutting down"})"));
  EXPECT_EQ(h.control().calls, 0);
}

// A hop queued before the flag was set is answered by drain() instead of being left to hang.
TEST(ConfigReloadRequest, AHopQueuedBeforeTheFlagIsAnsweredByTheDrain) {
  ReloaderHarness h(baseYaml());
  h.publishReloader();
  auto req = h.startRequest();
  // The admin queue is FIFO, so once this returns the request's first part has run and its hop is
  // already waiting in main's queue.
  folly::via(h.adminEvb(), [] {}).get();
  EXPECT_FALSE(req->done.isReady());

  h.reloader().beginShutdown();
  h.reloader().drain();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_EQ(req->fake.status, 503);
  EXPECT_EQ(bodyJson(req->fake), folly::parseJson(R"({"error":"shutting down"})"));
  EXPECT_EQ(h.control().calls, 0);
}

TEST(ConfigReloadRequest, ShutdownBeforeTheCommitIs503AndNothingBecomesRoutable) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.publishReloader();
  h.writeYaml(withExtra());
  h.hold();
  auto req = h.startRequest();
  ASSERT_TRUE(h.waitUntilHeld());

  h.reloader().beginShutdown();
  h.release();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_EQ(req->fake.status, 503);
  EXPECT_EQ(bodyJson(req->fake), folly::parseJson(R"({"error":"shutting down"})"));
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(std::nullopt)));
}

// The client's token says only whether to write. It must not reach the reload.
TEST(ConfigReloadRequest, AClientThatGoesAwayDoesNotCancelTheReloadAndIsNotWrittenTo) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.publishReloader();
  h.writeYaml(withExtra());
  h.hold();
  auto req = h.startRequest();
  ASSERT_TRUE(h.waitUntilHeld());

  req->cancel.requestCancellation();
  h.release();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_EQ(req->fake.headerSends, 0);
  EXPECT_EQ(req->fake.eoms, 0);
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(Routed("extra"))));
  EXPECT_THAT(h.adminView().services, ElementsAre("extra", "old"));
}

TEST(ConfigReloadRequest, ShutdownClearsTheReloaderOnTheAdminThread) {
  ReloaderHarness h(baseYaml());
  h.publishReloader();
  auto reachable = [&] {
    return folly::via(h.adminEvb(), [&] { return h.adminState().reloader() != nullptr; }).get();
  };
  ASSERT_TRUE(reachable());

  h.reloader().beginShutdown();

  EXPECT_FALSE(reachable());
}

} // namespace
