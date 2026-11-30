/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// EventBase host tests: MvfstrEvbHost and the crate's Rust host (EvbLocalHost, EvbIoHost) on a real
// folly::EventBase. The tasks are the crate's test-only host probes (HostProbe.h), which run on
// the host through the traits mvfstr's driver and Roxygen use. ctest runs each test in its own
// process, one at a time (RUN_SERIAL): the sleep_until test measures timer lateness with the loop
// thread pinned to MOQX_MVFSTR_TEST_CPU (default: the highest CPU this process may use). Its 50 us
// p99 bar holds on an idle core, so the test applies it only when the loop thread waited on its
// CPU's run queue for at most 1.25 us per arm on average, and otherwise prints why not.

#include "transport/mvfstr/MvfstrEvbHost.h"

#include "HostProbe.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <folly/ScopeGuard.h>
#include <folly/io/async/AsyncTimeout.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/EventHandler.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GTest.h>

namespace {

using openmoq::moqx::mvfstr::MvfstrEvbHost;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct StormFree {
  void operator()(moqx_mvfstr_probe_storm* p) const { moqx_mvfstr_probe_storm_free(p); }
};
struct SleepFree {
  void operator()(moqx_mvfstr_probe_sleep* p) const { moqx_mvfstr_probe_sleep_free(p); }
};
struct YieldFree {
  void operator()(moqx_mvfstr_probe_yield* p) const { moqx_mvfstr_probe_yield_free(p); }
};
struct IoFree {
  void operator()(moqx_mvfstr_probe_io* p) const { moqx_mvfstr_probe_io_free(p); }
};
using StormPtr = std::unique_ptr<moqx_mvfstr_probe_storm, StormFree>;
using SleepPtr = std::unique_ptr<moqx_mvfstr_probe_sleep, SleepFree>;
using YieldPtr = std::unique_ptr<moqx_mvfstr_probe_yield, YieldFree>;
using IoPtr = std::unique_ptr<moqx_mvfstr_probe_io, IoFree>;

moqx_mvfstr_probe_storm_counts_info counts(const StormPtr& storm) {
  return moqx_mvfstr_probe_storm_counts(storm.get());
}
moqx_mvfstr_probe_io_counts_info counts(const IoPtr& watch) {
  return moqx_mvfstr_probe_io_counts(watch.get());
}
moqx_mvfstr_probe_yield_counts_info counts(const YieldPtr& rounds) {
  return moqx_mvfstr_probe_yield_counts(rounds.get());
}

constexpr const char* kNoHost = "MvfstrEvbHost made no Rust host (moqx_mvfstr_host_new)";

class Fd {
public:
  explicit Fd(int fd = -1) : fd_(fd) {}
  ~Fd() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  Fd& operator=(Fd&& other) noexcept {
    std::swap(fd_, other.fd_);
    return *this;
  }
  int get() const { return fd_; }

private:
  int fd_;
};

struct SocketPair {
  Fd a;
  Fd b;
};

// Two connected, non-blocking UDP sockets on 127.0.0.1.
SocketPair udpPair() {
  SocketPair pair{
      Fd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)),
      Fd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0))
  };
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sockaddr_in bound[2]{};
  int i = 0;
  for (int fd : {pair.a.get(), pair.b.get()}) {
    EXPECT_GE(fd, 0);
    EXPECT_EQ(::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr), 0);
    socklen_t len = sizeof bound[i];
    EXPECT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&bound[i]), &len), 0);
    ++i;
  }
  EXPECT_EQ(::connect(pair.a.get(), reinterpret_cast<const sockaddr*>(&bound[1]), sizeof addr), 0);
  EXPECT_EQ(::connect(pair.b.get(), reinterpret_cast<const sockaddr*>(&bound[0]), sizeof addr), 0);
  return pair;
}

// A connected, non-blocking AF_UNIX datagram pair: a send fails with EAGAIN once the peer's
// receive queue is full, and the sender is writable again once the peer reads.
SocketPair unixDgramPair() {
  int fds[2] = {-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds), 0);
  return SocketPair{Fd(fds[0]), Fd(fds[1])};
}

bool sendByte(int fd) {
  const char byte = 'x';
  return ::send(fd, &byte, 1, 0) == 1;
}

// Waits up to 1 s for `fd` to be readable.
bool waitReadable(int fd) {
  pollfd p{fd, POLLIN, 0};
  return ::poll(&p, 1, 1000) == 1;
}

// Reads every queued datagram; returns how many.
size_t drain(int fd) {
  char buf[2048];
  size_t n = 0;
  while (::recv(fd, buf, sizeof buf, 0) >= 0) {
    ++n;
  }
  return n;
}

// Sends 1-byte datagrams until a send fails with EAGAIN; returns how many were sent, or 0 if a send
// failed for another reason.
size_t fillUntilEagain(int fd) {
  for (size_t sent = 0; sent < 1'000'000; ++sent) {
    if (!sendByte(fd)) {
      return errno == EAGAIN ? sent : 0;
    }
  }
  return 0;
}

size_t threadCount() {
  size_t n = 0;
  if (DIR* dir = ::opendir("/proc/self/task")) {
    while (const dirent* entry = ::readdir(dir)) {
      n += entry->d_name[0] != '.';
    }
    ::closedir(dir);
  }
  return n;
}

std::chrono::nanoseconds threadCpuTime() {
  timespec ts{};
  ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
}

// MOQX_MVFSTR_TEST_CPU, else the highest CPU this process may run on.
int testCpu() {
  if (const char* env = std::getenv("MOQX_MVFSTR_TEST_CPU")) {
    return std::atoi(env);
  }
  cpu_set_t set;
  CPU_ZERO(&set);
  if (::sched_getaffinity(0, sizeof set, &set) == 0) {
    for (int cpu = CPU_SETSIZE - 1; cpu >= 0; --cpu) {
      if (CPU_ISSET(cpu, &set)) {
        return cpu;
      }
    }
  }
  return 0;
}

// Time the calling thread has spent waiting on a run queue (/proc/thread-self/schedstat), or -1 ns.
std::chrono::nanoseconds runQueueWait() {
  std::ifstream schedstat("/proc/thread-self/schedstat");
  unsigned long long cpu = 0, wait = 0;
  if (!(schedstat >> cpu >> wait)) {
    return std::chrono::nanoseconds(-1);
  }
  return std::chrono::nanoseconds(wait);
}

// Pins the calling thread to one CPU for its scope.
class PinThread {
public:
  explicit PinThread(int cpu) {
    CPU_ZERO(&saved_);
    ok_ = ::pthread_getaffinity_np(::pthread_self(), sizeof saved_, &saved_) == 0;
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(cpu, &one);
    ok_ = ok_ && ::pthread_setaffinity_np(::pthread_self(), sizeof one, &one) == 0;
  }
  ~PinThread() { ::pthread_setaffinity_np(::pthread_self(), sizeof saved_, &saved_); }
  bool ok() const { return ok_; }

private:
  cpu_set_t saved_;
  bool ok_ = false;
};

// Wakes the EventBase (a no-op posted to it) whenever `progress` has not changed for `stall`, so a
// blocking loop iteration cannot hang the test; kicked() says whether it ever had to.
class LoopKicker {
public:
  LoopKicker(folly::EventBase& evb, std::chrono::milliseconds stall)
      : evb_(evb), stall_(stall), thread_([this] { run(); }) {}
  ~LoopKicker() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    cv_.notify_all();
    thread_.join();
  }
  void progress(uint64_t value) { progress_.store(value, std::memory_order_relaxed); }
  bool kicked() const { return kicked_.load(); }

private:
  void run() {
    std::unique_lock<std::mutex> lock(mutex_);
    uint64_t seen = progress_.load();
    while (!cv_.wait_for(lock, stall_, [this] { return stop_; })) {
      const uint64_t now = progress_.load();
      if (now == seen) {
        kicked_ = true;
        evb_.runInEventBaseThread([] {});
      }
      seen = now;
    }
  }

  folly::EventBase& evb_;
  const std::chrono::milliseconds stall_;
  std::atomic<uint64_t> progress_{0};
  std::atomic<bool> kicked_{false};
  std::mutex mutex_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::thread thread_;
};

// A persistent READ handler that calls `onReady` once in every epoll pass while its fd is readable.
class ReadMarker : public folly::EventHandler {
public:
  ReadMarker(folly::EventBase& evb, int fd, std::function<void()> onReady)
      : folly::EventHandler(&evb, folly::NetworkSocket::fromFd(fd)), onReady_(std::move(onReady)) {
    registerHandler(READ | PERSIST);
  }
  ~ReadMarker() override { unregisterHandler(); }
  void handlerReady(uint16_t /*events*/) noexcept override { onReady_(); }

private:
  std::function<void()> onReady_;
};

void loopNonBlocking(folly::EventBase& evb, int iterations) {
  for (int i = 0; i < iterations; ++i) {
    evb.loopOnce(EVLOOP_NONBLOCK);
  }
}

// Non-blocking loop iterations until `done()` or `limit` has passed; returns done().
bool loopUntil(
    folly::EventBase& evb,
    const std::function<bool()>& done,
    std::chrono::milliseconds limit
) {
  const auto deadline = Clock::now() + limit;
  while (!done() && Clock::now() < deadline) {
    evb.loopOnce(EVLOOP_NONBLOCK);
  }
  return done();
}

// Polls `done()` every millisecond from the calling thread until it holds or `limit` has passed.
bool waitFor(const std::function<bool()>& done, std::chrono::milliseconds limit) {
  const auto deadline = Clock::now() + limit;
  while (!done() && Clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return done();
}

// --- Spawn ---

TEST(MvfstrEvbHost, SpawnedTaskIsNotPolledInlineAndRunsInTheNextPump) {
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  loopNonBlocking(evb, 2);
  const uint64_t pumps = host.pumpCount();

  StormPtr storm(moqx_mvfstr_probe_storm_new(host.rustHost(), 1));
  ASSERT_NE(storm, nullptr);
  EXPECT_EQ(counts(storm).polls, 0u) << "spawn_local polled the task inline";

  evb.loopOnce(EVLOOP_NONBLOCK);
  EXPECT_EQ(host.pumpCount(), pumps + 1)
      << "the spawn did not make the host pump once in the next loop iteration";
  EXPECT_EQ(counts(storm).parked, 1u) << "the next pump did not run the spawned task";
}

// --- sleep_until ---

TEST(MvfstrEvbHost, SleepUntilNeverFiresEarlyAndItsP99LatenessIsAtMost50us) {
  constexpr uint64_t kArms = 100'000;
  constexpr uint64_t kDelayNs = 300'000;
  constexpr int64_t kP99LimitNs = 50'000;
  // The p99 bar applies when the loop thread waited at most this long per arm, on average, on its
  // CPU's run queue. On the development host, quiet runs waited 0.25 to 1.27 us per arm with p99 at
  // 23 to 41 us; beyond that p99 rose with the wait and crossed the bar at 1.8 us per arm, and
  // other tasks pinned to the CPU took it to 2.9 to 26 us per arm and p99 to 56 to 1,024 us. Load
  // on the core's SMT sibling did not move p99.
  constexpr int64_t kIdleWaitPerArmNs = 1'250;
  const int cpu = testCpu();
  PinThread pin(cpu);
  ASSERT_TRUE(pin.ok()) << "could not pin the loop thread to CPU " << cpu;

  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  SleepPtr sleep(moqx_mvfstr_probe_sleep_new(host.rustHost(), kArms, kDelayNs));
  ASSERT_NE(sleep, nullptr);

  // Blocking iterations: the loop waits in epoll for the host's timer between sleeps.
  const auto waitBefore = runQueueWait();
  uint64_t done = 0;
  {
    LoopKicker kicker(evb, 2s);
    while ((done = moqx_mvfstr_probe_sleep_done(sleep.get())) < kArms && !kicker.kicked()) {
      kicker.progress(done);
      evb.loopOnce();
    }
  }
  ASSERT_EQ(done, kArms) << "only " << done << " of " << kArms
                         << " sleeps completed before none completed for 2 s";
  const auto waitAfter = runQueueWait();
  const bool measured = waitBefore.count() >= 0 && waitAfter.count() >= 0;
  const int64_t waitPerArmNs =
      measured ? static_cast<int64_t>((waitAfter - waitBefore).count() / kArms) : -1;
  const bool idle = measured && waitPerArmNs <= kIdleWaitPerArmNs;

  std::vector<int64_t> lateness(kArms);
  ASSERT_EQ(moqx_mvfstr_probe_sleep_lateness(sleep.get(), lateness.data(), kArms), kArms);
  const auto early =
      std::count_if(lateness.begin(), lateness.end(), [](int64_t ns) { return ns < 0; });
  const int64_t earliest = *std::min_element(lateness.begin(), lateness.end());
  std::sort(lateness.begin(), lateness.end());
  const int64_t p50 = lateness[kArms / 2 - 1];
  const int64_t p99 = lateness[kArms * 99 / 100 - 1];
  const int64_t worst = lateness.back();
  std::printf(
      "sleep_until(now + 300 us) on CPU %d, %llu arms: %lld early; lateness p50 %lld ns, "
      "p99 %lld ns, max %lld ns; run-queue wait %lld ns per arm (idle at most %lld ns), so the "
      "%lld ns p99 bar %s\n",
      cpu,
      static_cast<unsigned long long>(kArms),
      static_cast<long long>(early),
      static_cast<long long>(p50),
      static_cast<long long>(p99),
      static_cast<long long>(worst),
      static_cast<long long>(waitPerArmNs),
      static_cast<long long>(kIdleWaitPerArmNs),
      static_cast<long long>(kP99LimitNs),
      idle ? "applies" : "does not apply (other tasks held the pinned CPU)"
  );
  EXPECT_EQ(early, 0) << early << " of " << kArms << " sleeps resumed before their deadline (the "
                      << "earliest by " << -earliest << " ns)";
  if (idle) {
    EXPECT_LE(p99, kP99LimitNs) << "p99 lateness " << p99 << " ns over " << kArms
                                << " arms on an idle core";
  }
  ::testing::Test::RecordProperty("p99_ns", std::to_string(p99));
  ::testing::Test::RecordProperty("run_queue_wait_per_arm_ns", std::to_string(waitPerArmNs));
  ::testing::Test::RecordProperty("p99_bar_applied", idle ? "yes" : "no");
}

// --- Cross-thread wake ---

// One wake of a parked task from another thread, 20 ms after the owner thread blocked in one loop
// iteration; a kicker ends the iteration after 2 s without progress.
struct RemoteWake {
  uint64_t woken{0};
  moqx_mvfstr_probe_storm_counts_info after{};
  bool kicked{false};
  Clock::duration elapsed{};
};

RemoteWake wakeFromAnotherThread(folly::EventBase& evb, MvfstrEvbHost& host) {
  RemoteWake wake;
  StormPtr storm(moqx_mvfstr_probe_storm_new(host.rustHost(), 1));
  EXPECT_NE(storm, nullptr);
  if (storm == nullptr) {
    return wake;
  }
  EXPECT_TRUE(loopUntil(
      evb,
      [&] { return counts(storm).parked == 1; },
      5s
  )) << "the task never parked";

  std::atomic<uint64_t> woken{0};
  std::thread waker([&] {
    std::this_thread::sleep_for(20ms);
    woken = moqx_mvfstr_probe_storm_wake(storm.get(), 0, 1);
  });
  {
    LoopKicker kicker(evb, 2s);
    const auto start = Clock::now();
    evb.loopOnce(); // one iteration, blocked in epoll until the wake
    wake.elapsed = Clock::now() - start;
    wake.kicked = kicker.kicked();
  }
  waker.join();
  wake.woken = woken.load();
  wake.after = counts(storm);
  return wake;
}

TEST(MvfstrEvbHost, WakeFromAnotherThreadRunsTheTaskWithinOneLoopIterationOnTheOwnerThread) {
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  const auto wake = wakeFromAnotherThread(evb, host);
  EXPECT_EQ(wake.woken, 1u) << "the wake found no stored waker";
  EXPECT_EQ(wake.after.ran, 1u) << "the task woken from another thread did not run in the loop "
                                   "iteration that the wake ended";
  EXPECT_EQ(wake.after.off_owner, 0u) << "the task was polled off the owner thread";
}

// A wall-clock bound, so this test carries the mvfstr_timing label.
TEST(MvfstrEvbHost, WakeFromAnotherThreadEndsTheBlockedEpollWaitWithin1s) {
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  const auto wake = wakeFromAnotherThread(evb, host);
  EXPECT_EQ(wake.woken, 1u) << "the wake found no stored waker";
  EXPECT_FALSE(wake.kicked) << "the kicker, not the wake, ended the blocked epoll wait";
  EXPECT_LT(wake.elapsed, 1s) << "the wake did not end the blocked epoll wait";
}

// --- EvbIoHost ---

TEST(MvfstrEvbHost, ReadableSocketLeftUnreadIsReportedAgainWithoutReRegistration) {
  constexpr uint64_t kIterations = 10;
  auto pair = udpPair(); // outlives the host and its handlers
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  const uint64_t registrationsBefore = host.readRegistrations();
  IoPtr watch(moqx_mvfstr_probe_io_new(host.rustHost(), pair.a.get()));
  ASSERT_NE(watch, nullptr) << "IoHost::register failed";
  loopNonBlocking(evb, 3);
  const uint64_t registrations = host.readRegistrations();
  EXPECT_EQ(registrations, registrationsBefore + 1)
      << "registering the socket did not register one folly read handler";
  EXPECT_EQ(counts(watch).read_sets, 0u) << "an empty socket was reported readable";

  ASSERT_TRUE(sendByte(pair.b.get()));
  ASSERT_TRUE(waitReadable(pair.a.get()));
  loopNonBlocking(evb, kIterations);
  const auto unread = counts(watch);
  EXPECT_GE(unread.read_sets, kIterations - 1)
      << "a socket left readable was not reported again in each of " << kIterations
      << " loop iterations";
  EXPECT_LE(unread.read_sets, kIterations) << "more than one read report per loop iteration";
  EXPECT_EQ(host.readRegistrations(), registrations)
      << "the socket's read handler was registered again";
  EXPECT_EQ(unread.write_sets, 0u) << "write readiness was reported with no write watch";

  EXPECT_EQ(drain(pair.a.get()), 1u);
  loopNonBlocking(evb, 1);
  const uint64_t drained = counts(watch).read_sets;
  loopNonBlocking(evb, 3);
  EXPECT_EQ(counts(watch).read_sets, drained) << "a drained socket was still reported readable";
  EXPECT_LE(drained, unread.read_sets + 1);
}

TEST(MvfstrEvbHost, EagainArmsOneWriteHandlerClearedAfterItFires) {
  auto pair = unixDgramPair(); // outlives the host and its handlers
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  IoPtr watch(moqx_mvfstr_probe_io_new(host.rustHost(), pair.a.get()));
  ASSERT_NE(watch, nullptr) << "IoHost::register failed";
  loopNonBlocking(evb, 3);
  const uint64_t registrations = host.readRegistrations();
  EXPECT_EQ(host.writeHandlersArmed(), 0u) << "a WRITE handler is armed before any EAGAIN";

  ASSERT_GT(fillUntilEagain(pair.a.get()), 0u) << "the socket never returned EAGAIN";
  EXPECT_EQ(moqx_mvfstr_probe_io_watch_writable(watch.get()), 0);
  loopNonBlocking(evb, 3);
  EXPECT_EQ(host.writeHandlersArmed(), 1u) << "EAGAIN did not arm exactly one WRITE handler";
  EXPECT_EQ(counts(watch).write_sets, 0u) << "the socket was reported writable while still full";

  EXPECT_GT(drain(pair.b.get()), 0u);
  ASSERT_TRUE(loopUntil(
      evb,
      [&] { return counts(watch).write_sets > 0; },
      2s
  )) << "the WRITE handler never reported the socket writable";
  EXPECT_EQ(host.writeHandlersArmed(), 0u) << "the WRITE handler stayed armed after it fired";
  loopNonBlocking(evb, 5);
  EXPECT_EQ(counts(watch).write_sets, 1u)
      << "the socket was reported writable again with no new EAGAIN";
  EXPECT_EQ(host.readRegistrations(), registrations)
      << "arming the WRITE handler registered the read handler again";
}

TEST(MvfstrEvbHost, ReadReportsWhileTheWriteHandlerIsArmedArmNoSecondOne) {
  constexpr uint64_t kIterations = 5;
  auto pair = unixDgramPair(); // outlives the host and its handlers
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  IoPtr watch(moqx_mvfstr_probe_io_new(host.rustHost(), pair.a.get()));
  ASSERT_NE(watch, nullptr) << "IoHost::register failed";
  loopNonBlocking(evb, 3);
  const uint64_t registrations = host.readRegistrations();

  ASSERT_GT(fillUntilEagain(pair.a.get()), 0u) << "the socket never returned EAGAIN";
  EXPECT_EQ(moqx_mvfstr_probe_io_watch_writable(watch.get()), 0);
  // Inbound data waits while the send queue is full, as ACKs do on a blocked relay socket.
  ASSERT_TRUE(sendByte(pair.b.get()));
  ASSERT_TRUE(waitReadable(pair.a.get()));
  loopNonBlocking(evb, kIterations);
  EXPECT_GE(counts(watch).read_sets, kIterations - 1)
      << "the readable socket was not reported in each loop iteration";
  EXPECT_EQ(counts(watch).write_sets, 0u) << "the socket was reported writable while still full";
  EXPECT_EQ(host.writeHandlersArmed(), 1u)
      << "read reports while the WRITE handler was armed did not leave exactly one armed";
  EXPECT_EQ(host.readRegistrations(), registrations)
      << "read reports while the WRITE handler was armed registered the read handler again";

  EXPECT_EQ(drain(pair.a.get()), 1u);
  EXPECT_GT(drain(pair.b.get()), 0u);
  ASSERT_TRUE(loopUntil(
      evb,
      [&] { return counts(watch).write_sets > 0; },
      2s
  )) << "the WRITE handler never reported the socket writable";
  EXPECT_EQ(host.writeHandlersArmed(), 0u) << "the WRITE handler stayed armed after it fired";
  loopNonBlocking(evb, kIterations);
  EXPECT_EQ(counts(watch).write_sets, 1u)
      << "the socket was reported writable again with no new EAGAIN";
}

TEST(MvfstrEvbHost, WriteHandlerRegistrationFailureIsReportedInTheNextLoopIteration) {
  auto pair = unixDgramPair(); // outlives the host and its handlers
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  IoPtr watch(moqx_mvfstr_probe_io_new(host.rustHost(), pair.a.get()));
  ASSERT_NE(watch, nullptr) << "IoHost::register failed";
  loopNonBlocking(evb, 3);

  // The registered fd now names /dev/null: dup2 closed the socket, so epoll dropped it, and folly
  // can no longer add a WRITE handler for the fd (epoll refuses /dev/null).
  Fd devnull(::open("/dev/null", O_RDWR | O_CLOEXEC));
  ASSERT_GE(devnull.get(), 0);
  ASSERT_EQ(::dup2(devnull.get(), pair.a.get()), pair.a.get());

  // The watch is asked for from a loop callback, as a backend asks from inside a pump.
  int rc = -1;
  uint64_t pumpsAtWatch = 0;
  uint64_t iterationAtWatch = 0;
  evb.runInLoop([&] {
    rc = moqx_mvfstr_probe_io_watch_writable(watch.get());
    pumpsAtWatch = host.pumpCount();
    iterationAtWatch = host.iteration();
  });
  evb.loopOnce(EVLOOP_NONBLOCK);
  EXPECT_EQ(rc, 0);
  EXPECT_EQ(host.writeHandlersArmed(), 0u) << "folly registered a WRITE handler for /dev/null";
  EXPECT_EQ(host.pumpCount(), pumpsAtWatch)
      << "the failed registration was reported by a pump in the same loop iteration, so a backend "
         "that keeps meeting EAGAIN would keep the loop from returning to epoll";

  evb.loopOnce(EVLOOP_NONBLOCK);
  EXPECT_EQ(host.pumpCount(), pumpsAtWatch + 1)
      << "the failed registration was not reported by one pump in the next loop iteration";
  EXPECT_EQ(moqx_mvfstr_probe_last_iteration(host.rustHost()), iterationAtWatch + 1);
  EXPECT_EQ(counts(watch).write_sets, 1u) << "the failed watch was not reported as writable";
}

// --- yield_to_io ---

TEST(MvfstrEvbHost, YieldToIoCompletesOnlyAfterAnEpollPass) {
  constexpr uint32_t kRounds = 5;
  auto marker = udpPair(); // an fd kept readable; outlives the loop and its handlers
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  YieldPtr rounds(moqx_mvfstr_probe_yield_new(host.rustHost(), kRounds));
  ASSERT_NE(rounds, nullptr);

  // The kept-readable fd's persistent READ handler marks every epoll pass.
  ASSERT_TRUE(sendByte(marker.b.get()));
  ASSERT_TRUE(waitReadable(marker.a.get()));
  ReadMarker passes(evb, marker.a.get(), [&] { moqx_mvfstr_probe_yield_mark(rounds.get()); });

  ASSERT_TRUE(loopUntil(
      evb,
      [&] { return counts(rounds).completed == kRounds; },
      5s
  )) << counts(rounds).completed
     << " of " << kRounds << " yields completed";
  EXPECT_EQ(counts(rounds).without_epoll_pass, 0u)
      << "a yield_to_io completed without an epoll pass";
}

// --- Threads ---

TEST(MvfstrEvbHost, ProcessThreadCountIsUnchangedAfterStartingFourHosts) {
  constexpr int kHosts = 4;
  std::vector<std::unique_ptr<folly::ScopedEventBaseThread>> threads;
  std::vector<SocketPair> sockets;
  for (int i = 0; i < kHosts; ++i) {
    threads.push_back(
        std::make_unique<folly::ScopedEventBaseThread>("evb-host-" + std::to_string(i))
    );
    sockets.push_back(udpPair());
  }
  auto onHost = [&](int i, const std::function<void()>& fn) {
    threads[i]->getEventBase()->runInEventBaseThreadAndWait(fn);
  };
  const size_t before = threadCount();
  ASSERT_GT(before, static_cast<size_t>(kHosts))
      << "harness: cannot count the process's threads in /proc/self/task";

  struct Started {
    std::unique_ptr<MvfstrEvbHost> host;
    StormPtr storm;
    SleepPtr sleep;
    IoPtr io;
  };
  std::vector<Started> started(kHosts);
  SCOPE_EXIT {
    for (int i = 0; i < kHosts; ++i) {
      onHost(i, [&] {
        started[i].io.reset();
        started[i].sleep.reset();
        started[i].storm.reset();
        started[i].host.reset();
      });
    }
  };
  for (int i = 0; i < kHosts; ++i) {
    onHost(i, [&] {
      auto& s = started[i];
      s.host = std::make_unique<MvfstrEvbHost>(*threads[i]->getEventBase());
      if (const moqx_mvfstr_host* rust = s.host->rustHost()) {
        s.storm.reset(moqx_mvfstr_probe_storm_new(rust, 1));
        s.sleep.reset(moqx_mvfstr_probe_sleep_new(rust, 10, 300'000));
        s.io.reset(moqx_mvfstr_probe_io_new(rust, sockets[i].a.get()));
      }
    });
    ASSERT_NE(started[i].host->rustHost(), nullptr) << kNoHost;
    ASSERT_TRUE(started[i].storm && started[i].sleep && started[i].io);
  }

  // Each host runs a task, ten 300 us sleeps, a wake from this thread and a socket read report.
  auto sleepsDone = [&] {
    bool all = true;
    for (int i = 0; i < kHosts; ++i) {
      onHost(i, [&] { all = all && moqx_mvfstr_probe_sleep_done(started[i].sleep.get()) == 10; });
    }
    return all;
  };
  ASSERT_TRUE(waitFor(
      [&] {
        return std::all_of(started.begin(), started.end(), [](const Started& s) {
          return counts(s.storm).parked == 1;
        });
      },
      5s
  )) << "a host's task never parked";
  for (auto& s : started) {
    EXPECT_EQ(moqx_mvfstr_probe_storm_wake(s.storm.get(), 0, 1), 1u);
    ASSERT_TRUE(sendByte(sockets[&s - started.data()].b.get()));
  }
  ASSERT_TRUE(waitFor(
      [&] {
        return std::all_of(started.begin(), started.end(), [](const Started& s) {
          return counts(s.storm).ran == 1;
        });
      },
      5s
  )) << "a host's task woken from this thread never ran";
  ASSERT_TRUE(waitFor(sleepsDone, 5s)) << "a host's sleeps never completed";
  ASSERT_TRUE(waitFor(
      [&] {
        bool all = true;
        for (int i = 0; i < kHosts; ++i) {
          onHost(i, [&] { all = all && counts(started[i].io).read_sets > 0; });
        }
        return all;
      },
      5s
  )) << "a host never reported its socket readable";

  EXPECT_EQ(threadCount(), before)
      << "starting " << kHosts << " hosts changed the process's thread count";
}

// --- evb_iteration ---

TEST(MvfstrEvbHost, EvbIterationAdvancesByExactlyOnePerLoopIterationIncludingBlockingOnes) {
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  loopNonBlocking(evb, 1);

  const uint64_t start = host.iteration();
  loopNonBlocking(evb, 1000);
  EXPECT_EQ(host.iteration(), start + 1000) << "over 1000 non-blocking loop iterations";

  // Iterations that block in epoll until a folly timeout fires 5 ms later.
  for (int i = 0; i < 20; ++i) {
    bool fired = false;
    auto timeout = folly::AsyncTimeout::make(evb, [&]() noexcept { fired = true; });
    timeout->scheduleTimeout(std::chrono::milliseconds(5));
    const auto t0 = Clock::now();
    for (int loops = 0; !fired && loops < 100; ++loops) {
      const uint64_t before = host.iteration();
      evb.loopOnce();
      EXPECT_EQ(host.iteration(), before + 1) << "a blocking iteration, timeout " << i;
    }
    ASSERT_TRUE(fired) << "timeout " << i;
    EXPECT_GE(Clock::now() - t0, 4ms) << "the loop did not wait in epoll for timeout " << i;
  }

  // Pumps carry the counter: one after a spawn, one after a wake from another thread that ends a
  // blocked iteration.
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  StormPtr storm(moqx_mvfstr_probe_storm_new(host.rustHost(), 1));
  ASSERT_NE(storm, nullptr);
  evb.loopOnce(EVLOOP_NONBLOCK);
  EXPECT_EQ(counts(storm).parked, 1u);
  EXPECT_EQ(moqx_mvfstr_probe_last_iteration(host.rustHost()), host.iteration())
      << "the pump's evb_iteration is not the host's iteration count";

  loopNonBlocking(evb, 3);
  std::thread waker([&] {
    std::this_thread::sleep_for(10ms);
    moqx_mvfstr_probe_storm_wake(storm.get(), 0, 1);
  });
  {
    LoopKicker kicker(evb, 2s);
    evb.loopOnce();
  }
  waker.join();
  EXPECT_EQ(counts(storm).ran, 1u);
  EXPECT_EQ(moqx_mvfstr_probe_last_iteration(host.rustHost()), host.iteration())
      << "the pump's evb_iteration is not the host's iteration count";
}

TEST(MvfstrEvbHost, IdleHostLoopStillBlocks) {
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  // A live host with a parked task and a counter that moves.
  StormPtr storm(moqx_mvfstr_probe_storm_new(host.rustHost(), 1));
  ASSERT_NE(storm, nullptr);
  ASSERT_TRUE(loopUntil(
      evb,
      [&] { return counts(storm).parked == 1; },
      5s
  )) << "the task never parked";
  const uint64_t settled = host.iteration();
  loopNonBlocking(evb, 3);
  ASSERT_EQ(host.iteration(), settled + 3) << "the host does not count loop iterations";

  // 200 ms of loopForever with nothing to do, then terminateLoopSoon from another thread.
  const uint64_t before = host.iteration();
  std::thread stopper([&] {
    std::this_thread::sleep_for(200ms);
    evb.terminateLoopSoon();
  });
  const auto cpu0 = threadCpuTime();
  evb.loopForever();
  const auto cpu = threadCpuTime() - cpu0;
  stopper.join();
  const uint64_t iterations = host.iteration() - before;

  EXPECT_LE(iterations, 3u) << "the idle host's loop ran " << iterations
                            << " iterations in 200 ms instead of blocking in epoll";
  EXPECT_LT(cpu, 50ms) << "the idle host's loop used "
                       << std::chrono::duration_cast<std::chrono::microseconds>(cpu).count()
                       << " us of CPU in 200 ms";
}

// --- Wake storm ---

TEST(MvfstrEvbHost, WakeStormOnTheProductionQueueRunsEveryTaskExactlyOnceOnTheOwnerThread) {
  constexpr uint64_t kTasks = 1'000'000;
  constexpr uint64_t kThreads = 4;
  constexpr uint64_t kPerThread = kTasks / kThreads;
  folly::EventBase evb;
  MvfstrEvbHost host(evb);
  ASSERT_NE(host.rustHost(), nullptr) << kNoHost;
  StormPtr storm(moqx_mvfstr_probe_storm_new(host.rustHost(), kTasks));
  ASSERT_NE(storm, nullptr);
  ASSERT_TRUE(loopUntil(
      evb,
      [&] { return counts(storm).parked == kTasks; },
      120s
  )) << counts(storm).parked
     << " of " << kTasks << " tasks parked";

  std::atomic<uint64_t> finished{0};
  std::vector<uint64_t> woken(kThreads, 0);
  std::vector<std::thread> producers;
  for (uint64_t t = 0; t < kThreads; ++t) {
    producers.emplace_back([&, t] {
      woken[t] = moqx_mvfstr_probe_storm_wake(storm.get(), t * kPerThread, kPerThread);
      finished.fetch_add(1);
    });
  }
  while (finished.load() < kThreads) {
    evb.loopOnce(EVLOOP_NONBLOCK);
  }
  for (auto& producer : producers) {
    producer.join();
  }
  EXPECT_EQ(std::accumulate(woken.begin(), woken.end(), uint64_t{0}), kTasks)
      << "the producers found fewer stored wakers than tasks";

  evb.loopOnce(EVLOOP_NONBLOCK); // one loop iteration after the last wake
  const auto after = counts(storm);
  EXPECT_EQ(after.ran, kTasks) << after.ran << " of " << kTasks
                               << " woken tasks ran within one loop iteration of the last wake";
  EXPECT_EQ(after.reran, 0u) << "a task was polled after it completed";
  EXPECT_EQ(after.off_owner, 0u) << "a task was polled off the owner thread";
}

} // namespace
