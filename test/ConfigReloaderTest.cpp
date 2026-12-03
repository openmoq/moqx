/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "reload/ConfigReloader.h"

#include "MoqxRelayContext.h"
#include "admin/FakeResponseHandler.h"
#include "admin/ReloadHandler.h"
#include "config/Pkcs12.h"
#include "config/Pkcs12TestUtils.h"
#include "config/loader/ConfigInit.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>

#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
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

struct CertificateFiles {
  static config::TlsMaterial makeMaterial() {
    auto material = config::transcodePkcs12(config::test::makeSelfSignedPkcs12Der("pw"), "pw");
    if (material.hasError()) {
      throw std::runtime_error(material.error());
    }
    return std::move(*material);
  }

  config::TlsMaterial material{makeMaterial()};
  config::test::TempFile certificate{material.certChainPem, ".crt"};
  config::test::TempFile key{material.keyPem, ".key"};

  config::TlsMode mode() const {
    return config::TlsConfig{.certFile = certificate.path(), .keyFile = key.path()};
  }

  std::string yaml() const {
    auto yaml = baseYaml();
    const std::string insecure = "      insecure: true";
    yaml.replace(
        yaml.find(insecure),
        insecure.size(),
        "      insecure: false\n      cert_file: \"" + certificate.path() +
            "\"\n      key_file: \"" + key.path() + "\""
    );
    return yaml;
  }
};

// Counts how often the read is entered.
struct LoaderControl {
  std::atomic<int> calls{0};
};

// What the admin thread sees through the reloader's read lock.
struct AdminView {
  std::vector<std::string> services;
  uint32_t threads{0};
};

// A running relay in miniature: a real context with I/O, admin and worker threads, and a
// ConfigReloader reading a real YAML file. The admin thread has no view of its own: it reaches the
// reloader the way the admin routes do. The test thread plays the main EventBase: it drives the
// loop with pump(), as main would with loopForever().
class ReloaderHarness {
public:
  // With `trackStats`, adding a service suspends until every I/O thread has bound its track stats,
  // so hold() can keep a run in flight before anything becomes routable.
  explicit ReloaderHarness(
      const std::string& yaml,
      bool trackStats = false,
      reload::CertificateReloader* certificates = nullptr
  ) {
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
    // As main does: the track-stats flag first, then the I/O views.
    ctx_->setStatsRegistry(std::make_shared<stats::StatsRegistry>());
    ctx_->initThreadStatsCollectors(io_, trackStats);
    ctx_->installServiceViews(io_.getAllEventBases());

    reloader_ = std::make_unique<ConfigReloader>(
        ConfigReloader::Deps{&mainEvb_, ctx_.get(), certificates},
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
    destroyContext();
    std::filesystem::remove(path_);
  }

  // Stops and destroys the context, as main does before the reloader goes. Only after drain().
  void destroyContext() {
    if (ctx_) {
      ctx_->stop();
      ctx_->drainExecs(io_.getAllEventBases());
      ctx_->join();
      ctx_.reset();
    }
  }

  void writeYaml(const std::string& yaml) { std::ofstream(path_, std::ios::trunc) << yaml; }

  ConfigReloader& reloader() { return *reloader_; }
  LoaderControl& control() { return control_; }

  reload::ReloadStatus adminStatus() {
    return folly::via(admin_.getEventBase(), [this] { return reloader_->status(); }).get();
  }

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

  // The thread admin handlers run on.
  folly::EventBase* adminEvb() { return admin_.getEventBase(); }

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
                    admin::respondToReload(*reloader_, &req->fake, req->cancel.getToken())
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
                 auto* entry = ctx_->listenerMatcher(kListener).match(authority, "/");
                 return entry ? std::optional<std::string>(entry->name) : std::nullopt;
               }
    ).get();
  }

  // What every I/O thread routes `authority` to.
  std::vector<std::optional<std::string>> matchEverywhere(const std::string& authority) {
    std::vector<std::optional<std::string>> out;
    for (size_t i = 0; i < io_.numThreads(); ++i) {
      out.push_back(matchOn(ioEvb(i), authority));
    }
    return out;
  }

  // Reads the running config from the admin thread, as GET /config does.
  AdminView adminView() {
    return folly::via(
               admin_.getEventBase(),
               [this] {
                 return reloader_->withConfig([](const config::Config& c) {
                   AdminView v;
                   v.threads = c.threads;
                   for (const auto& [name, svc] : c.services) {
                     v.services.push_back(name);
                   }
                   std::sort(v.services.begin(), v.services.end());
                   return v;
                 });
               }
    ).get();
  }

  // submit() from the admin thread. Once shutdown has begun it returns false and posts nothing.
  // Before that it would start a reload, so only call it after beginShutdown().
  bool submitAcceptedOnAdminThread() {
    return folly::via(
               admin_.getEventBase(),
               [this] { return reloader_->submit().has_value(); }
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

TEST(ConfigReloader, SignalResultIsRetainedForAdminReaders) {
  ReloaderHarness h(baseYaml());
  auto initial = h.adminStatus();
  EXPECT_FALSE(initial.inProgress);
  EXPECT_FALSE(initial.lastResult.has_value());

  h.writeYaml(withExtra());
  h.reloader().requestReload();
  ASSERT_TRUE(h.pump([&] { return h.reloader().status().lastResult.has_value(); }));

  const auto status = h.adminStatus();
  EXPECT_FALSE(status.inProgress);
  ASSERT_TRUE(status.lastResult.has_value());
  EXPECT_EQ(status.lastResult->outcome, Outcome::Completed);
  EXPECT_THAT(status.lastResult->applied, ElementsAre("extra"));
  EXPECT_EQ(status.lastResult->generation, 2u);
}

TEST(ConfigReloader, BusyDoesNotReplaceLastTerminalResult) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  EXPECT_EQ(h.wait(h.post()).outcome, Outcome::Completed);
  h.writeYaml(withExtra());
  h.hold();
  auto first = h.post();
  ASSERT_TRUE(h.pump([&] { return h.control().calls == 2 && h.reloader().inFlight(); }));

  EXPECT_EQ(h.wait(h.post()).outcome, Outcome::Busy);
  const auto during = h.adminStatus();
  EXPECT_TRUE(during.inProgress);
  ASSERT_TRUE(during.lastResult.has_value());
  EXPECT_EQ(during.lastResult->outcome, Outcome::Completed);
  EXPECT_EQ(during.lastResult->generation, 1u);

  h.release();
  EXPECT_EQ(h.wait(std::move(first)).outcome, Outcome::Completed);
  const auto after = h.adminStatus();
  EXPECT_FALSE(after.inProgress);
  ASSERT_TRUE(after.lastResult.has_value());
  EXPECT_EQ(after.lastResult->generation, 2u);
}

TEST(ConfigReloader, LoadFailureIsRetainedAcrossShutdownRefusal) {
  ReloaderHarness h(baseYaml());
  h.writeYaml("not: [valid yaml");
  auto failed = h.wait(h.post());
  ASSERT_EQ(failed.outcome, Outcome::LoadFailed);

  h.reloader().beginShutdown();
  EXPECT_EQ(h.wait(h.post()).outcome, Outcome::ShuttingDown);
  const auto status = h.adminStatus();
  EXPECT_TRUE(status.shuttingDown);
  EXPECT_FALSE(status.inProgress);
  ASSERT_TRUE(status.lastResult.has_value());
  EXPECT_EQ(status.lastResult->outcome, Outcome::LoadFailed);
  EXPECT_EQ(status.lastResult->errors.size(), failed.errors.size());
  EXPECT_EQ(h.control().calls, 1);
}

TEST(ConfigReloader, ConfigLoadFailureReplacesCertificateAttemptButKeepsAppliedIdentity) {
  CertificateFiles files;
  auto manager = std::make_shared<tls::ReloadableCertManager>(files.mode());
  reload::CertificateReloader certificates({{"main", config::QuicStack::Mvfst, true, manager}});
  ReloaderHarness h(files.yaml(), false, &certificates);

  auto first = h.wait(h.post());
  ASSERT_TRUE(first.certificates.has_value());
  EXPECT_EQ(first.certificates->attempt, 1u);
  EXPECT_EQ(first.certificates->status, "unchanged");

  h.writeYaml("not: [valid yaml");
  auto failed = h.wait(h.post());
  EXPECT_EQ(failed.outcome, Outcome::LoadFailed);
  const auto status = h.adminStatus();
  ASSERT_TRUE(status.lastResult.has_value());
  ASSERT_TRUE(status.lastResult->certificates.has_value());
  const auto& retained = *status.lastResult->certificates;
  EXPECT_EQ(retained.attempt, 2u);
  EXPECT_EQ(retained.status, "rejected");
  ASSERT_EQ(retained.listeners.size(), 1u);
  EXPECT_EQ(retained.listeners[0].error, "configuration_load_failed");
  ASSERT_TRUE(retained.listeners[0].applied.has_value());
  EXPECT_EQ(*retained.listeners[0].applied, manager->metadata());
  EXPECT_EQ(retained.listeners[0].applied->generation, 1u);
}

TEST(ConfigReloader, AppliedCertificateSourceUpdatesRunningConfigWithoutIgnoredListenerChange) {
  CertificateFiles original;
  CertificateFiles replacement;
  auto manager = std::make_shared<tls::ReloadableCertManager>(original.mode());
  reload::CertificateReloader certificates({{"main", config::QuicStack::Mvfst, true, manager}});
  ReloaderHarness h(original.yaml(), false, &certificates);

  h.writeYaml(replacement.yaml());
  const auto result = h.wait(h.post());
  ASSERT_TRUE(result.certificates.has_value());
  EXPECT_EQ(result.certificates->status, "applied");
  EXPECT_EQ(manager->metadata().generation, 2u);
  EXPECT_EQ(result.generation, 1u); // Service generation is independent.
  EXPECT_THAT(result.ignored, IsEmpty());
  const auto runningSource = h.reloader().withConfig([](const config::Config& running) {
    return std::get<config::TlsConfig>(running.listeners.front().tlsMode).certFile;
  });
  EXPECT_EQ(runningSource, replacement.certificate.path());
}

TEST(ConfigReloader, AddsAServiceOnEveryIoThreadAndInTheRunningConfig) {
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

// The load errors go back to the client, so they name the field and the service but do not echo
// what the file contained.
TEST(ConfigReloader, ALoadFailureDoesNotEchoPathValues) {
  ReloaderHarness h(baseYaml());
  auto bad = serviceYaml("bad", "bad.test");
  const std::string valid = "{prefix: \"/\"}";
  bad.replace(bad.find(valid), valid.size(), "{exact: \"no-slash-secret\"}");
  h.writeYaml(configYaml(kOld + bad));

  auto failed = h.wait(h.post());

  EXPECT_EQ(failed.outcome, Outcome::LoadFailed);
  ASSERT_THAT(failed.errors, Not(IsEmpty()));
  std::string all;
  for (const auto& e : failed.errors) {
    all += e.message + "\n";
  }
  EXPECT_THAT(all, HasSubstr("bad"));
  EXPECT_THAT(all, HasSubstr(".path"));
  EXPECT_THAT(all, Not(HasSubstr("no-slash-secret")));
}

TEST(ConfigReloader, AServiceThatFailsToPrepareIsSkippedAndRetriedLater) {
  ReloaderHarness h(baseYaml());
  const auto badUpstream = "    upstream:\n"
                           "      url: "
                           "\"moqt://origin.example.com:4433/moq-relay?token=secret-value\"\n"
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
          Field(
              &reload::ReloadError::message,
              AllOf(
                  HasSubstr("upstream:"),
                  HasSubstr("/nonexistent/ca.pem"),
                  // The URL can hold a private query value; the error goes to logs and clients.
                  Not(HasSubstr("origin.example.com")),
                  Not(HasSubstr("secret-value"))
              )
          )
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

  // Let the POST's work finish on the I/O threads without pumping main: its completion is queued
  // on main but not processed, so inFlight_ is still set.
  h.release();
  std::this_thread::sleep_for(100ms);
  ASSERT_TRUE(h.reloader().inFlight());
  // The signal arrives now. If admission were deferred to a later loop turn, the POST's completion
  // (queued first) would run before it, and the signal would start a second load.
  h.reloader().requestReload();

  EXPECT_EQ(h.wait(std::move(post)).outcome, Outcome::Completed);
  ASSERT_TRUE(h.pump([turns = 0]() mutable { return turns++ > 5; })); // any deferred signal runs
  EXPECT_FALSE(h.reloader().inFlight());
  EXPECT_EQ(h.control().calls, 1);
}

// A signal that arrives during a run is dropped when it arrives. It must not be queued to a later
// loop turn, because the run can end first and the signal would then start a second one.
TEST(ConfigReloader, ASignalDuringARunIsDroppedEvenIfTheRunEndsBeforeItWouldHaveRun) {
  ReloaderHarness h(baseYaml());
  h.writeYaml(withExtra());
  folly::Baton<> blockIo;
  auto blocked = folly::via(h.ioEvb(1), [&] { blockIo.wait(); });
  // A fatal assertion below must not leave the I/O thread waiting on this local baton.
  SCOPE_EXIT {
    if (blocked.valid()) {
      blockIo.post();
      blocked.wait();
    }
  };
  auto post = h.post();
  // The run is installing views and waits on the blocked thread.
  ASSERT_TRUE(h.pump([&] { return h.matchOn(h.ioEvb(0), "extra.test") == Routed("extra"); }));
  ASSERT_TRUE(h.reloader().inFlight());

  blockIo.post();
  std::move(blocked).get();
  ASSERT_EQ(h.matchOn(h.ioEvb(1), "extra.test"), Routed("extra"));
  // Main has not run since, so the run's completion is queued on main but not processed: the run
  // is still in flight here, and ends before a loop callback queued now would run.
  std::this_thread::sleep_for(100ms);
  ASSERT_TRUE(h.reloader().inFlight());
  h.reloader().requestReload();

  EXPECT_EQ(h.wait(std::move(post)).outcome, Outcome::Completed);
  ASSERT_TRUE(h.pump([turns = 0]() mutable { return turns++ > 5; }));
  EXPECT_EQ(h.control().calls, 1);
}

// --- Shutdown ---

TEST(ConfigReloader, ShutdownDuringARunLetsItFinishAndDrainWaitsForIt) {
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
  EXPECT_EQ(r.outcome, Outcome::Completed);
  EXPECT_THAT(r.applied, ElementsAre("extra"));
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(Routed("extra"))));
  EXPECT_FALSE(h.submitAcceptedOnAdminThread());
}

TEST(ConfigReloader, AfterShutdownBeginsRequestsAreRefusedAndTheConfigStays) {
  ReloaderHarness h(baseYaml());

  h.reloader().beginShutdown();
  h.reloader().requestReload();
  auto refused = h.wait(h.post());

  EXPECT_EQ(refused.outcome, Outcome::ShuttingDown);
  EXPECT_EQ(h.control().calls, 0);
  EXPECT_FALSE(h.reloader().inFlight());
  EXPECT_FALSE(h.submitAcceptedOnAdminThread());
  EXPECT_THAT(h.adminView().services, ElementsAre("old")); // /config keeps answering while draining
}

// A reload records all its services in the running config in one step, so a reader never sees
// part of a batch. Run under TSAN to check the lock.
TEST(ConfigReloader, AConfigReaderNeverSeesAPartialBatch) {
  ReloaderHarness h(baseYaml());
  h.writeYaml(configYaml(
      kOld + serviceYaml("a", "a.test") + serviceYaml("b", "b.test") + serviceYaml("c", "c.test")
  ));
  std::atomic<bool> stop{false};
  std::atomic<bool> partial{false};
  std::atomic<size_t> reads{0};
  folly::Baton<> firstRead;
  std::thread reader([&] {
    while (!stop.load()) {
      auto count = h.adminView().services.size();
      if (count != 1 && count != 4) {
        partial = true;
      }
      if (reads.fetch_add(1) == 0) {
        firstRead.post();
      }
    }
  });
  // The reload must not finish before the reader has started.
  firstRead.wait();

  auto r = h.wait(h.post());
  stop = true;
  reader.join();

  EXPECT_THAT(r.applied, UnorderedElementsAre("a", "b", "c"));
  EXPECT_FALSE(partial.load());
  EXPECT_GT(reads.load(), 0u);
  EXPECT_THAT(h.adminView().services, ElementsAre("a", "b", "c", "old"));
}

// After drain() the reloader no longer touches the context, so main may destroy the context while
// admin still serves. Under ASAN a stray access fails here.
TEST(ConfigReloader, AfterDrainItOutlivesTheContext) {
  ReloaderHarness h(baseYaml());
  h.writeYaml(withExtra());
  h.reloader().beginShutdown();
  h.reloader().drain();

  h.destroyContext();

  EXPECT_FALSE(h.submitAcceptedOnAdminThread());
  EXPECT_THAT(h.adminView().services, ElementsAre("old"));
  EXPECT_EQ(h.wait(h.post()).outcome, Outcome::ShuttingDown);
  EXPECT_EQ(h.control().calls, 0);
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
  // The config snapshot served by GET /config must also reflect the finished activation.
  EXPECT_THAT(h.adminView().services, ElementsAre("extra", "old"));
}

// --- POST /config/reload, through respondToReload ---

folly::dynamic bodyJson(const FakeResponseHandler& fake) {
  return folly::parseJson(fake.body);
}

std::thread::id threadOf(folly::EventBase* evb) {
  return folly::via(evb, [] { return std::this_thread::get_id(); }).get();
}

TEST(ConfigReloadRequest, AppliesAServiceAndAnswersOnTheAdminThread) {
  ReloaderHarness h(baseYaml());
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

// The reload waits on main. The admin thread must suspend on it rather than block, or it could
// serve nothing else (/config, /state) while a reload runs.
TEST(ConfigReloadRequest, TheAdminThreadStaysFreeWhileARequestWaitsOnMain) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.writeYaml(withExtra());
  h.hold();
  auto req = h.startRequest();
  ASSERT_TRUE(h.waitUntilHeld());

  bool jobRan = false;
  int eomsWhenJobRan = -1;
  auto probe = folly::via(h.adminEvb(), [&] {
    eomsWhenJobRan = req->fake.eoms;
    jobRan = true;
  });
  // Timed wait that does not pump main: if the admin handler blocks on the reload, the probe never
  // runs, and an unbounded get() would hang here before I/O is released.
  const bool probeRan = probe.wait(5s).isReady();
  EXPECT_FALSE(req->done.isReady());
  h.release();

  ASSERT_TRUE(h.finish(*req));
  // The probe captures locals by reference, so it must be finished before they go out of scope.
  probe.wait(5s);
  ASSERT_TRUE(probe.isReady());
  EXPECT_TRUE(probeRan) << "the admin thread was blocked while the reload waited on main";
  EXPECT_TRUE(jobRan);
  EXPECT_EQ(eomsWhenJobRan, 0); // it ran while the request was still waiting
  EXPECT_EQ(req->fake.status, 200);
  EXPECT_THAT(h.adminView().services, ElementsAre("extra", "old"));
}

TEST(ConfigReloadRequest, ASecondRequestDuringARunIs409AndTheFirstStillCompletes) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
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
  auto req = h.startRequest();
  // The admin queue is FIFO, so once this returns the request's first part has run and its hop is
  // already waiting in main's queue.
  folly::via(h.adminEvb(), [] {}).get();
  EXPECT_FALSE(req->done.isReady());

  h.reloader().beginShutdown();
  h.reloader().drain();

  // Main is not pumped: only drain() may service the queued hop.
  ASSERT_TRUE(ReloaderHarness::finishWithoutMain(*req));
  EXPECT_EQ(req->fake.status, 503);
  EXPECT_EQ(bodyJson(req->fake), folly::parseJson(R"({"error":"shutting down"})"));
  EXPECT_EQ(h.control().calls, 0);
}

TEST(ConfigReloadRequest, ARequestRunningWhenShutdownBeginsStillGets200) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
  h.writeYaml(withExtra());
  h.hold();
  auto req = h.startRequest();
  ASSERT_TRUE(h.waitUntilHeld());

  h.reloader().beginShutdown();
  h.release();

  ASSERT_TRUE(h.finish(*req));
  EXPECT_EQ(req->fake.status, 200);
  EXPECT_THAT(h.matchEverywhere("extra.test"), Each(Eq(Routed("extra"))));
}

// The client's token says only whether to write. It must not reach the reload.
TEST(ConfigReloadRequest, AClientThatGoesAwayDoesNotCancelTheReloadAndIsNotWrittenTo) {
  ReloaderHarness h(baseYaml(), /*trackStats=*/true);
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

// beginShutdown() waits for a submit() that is inside its read-locked section, so a request is
// either already queued on main (and answered by drain()) or refused here.
TEST(ConfigReloadRequest, SubmitRacingShutdownIsQueuedOrRefusedNeverLost) {
  for (int round = 0; round < 20; ++round) {
    ReloaderHarness h(baseYaml());
    std::atomic<bool> go{false};
    std::optional<folly::SemiFuture<ReloadResult>> run;
    std::thread submitter([&] {
      while (!go.load()) {
      }
      run = h.reloader().submit();
    });

    go = true;
    h.reloader().beginShutdown();
    submitter.join();
    h.reloader().drain();

    if (run) {
      // Queued before the flag: drain() ran it, and it was refused rather than run.
      ASSERT_TRUE(run->isReady());
      EXPECT_EQ(std::move(*run).get().outcome, Outcome::ShuttingDown);
    }
    EXPECT_EQ(h.control().calls, 0);
  }
}

} // namespace
