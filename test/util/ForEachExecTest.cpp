/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <folly/coro/BlockingWait.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/synchronization/SaturatingSemaphore.h>
#include <gtest/gtest.h>

#include "util/ForEachExec.h"

namespace openmoq::moqx {

namespace {

folly::coro::Task<std::thread::id> currentThread(int /*input*/) {
  co_return std::this_thread::get_id();
}

using Threads = std::vector<std::unique_ptr<folly::ScopedEventBaseThread>>;

Threads makeThreads(size_t n) {
  Threads threads;
  for (size_t i = 0; i < n; ++i) {
    threads.push_back(std::make_unique<folly::ScopedEventBaseThread>("for-each-exec"));
  }
  return threads;
}

std::vector<folly::Executor::KeepAlive<>> keepAlives(const Threads& threads) {
  std::vector<folly::Executor::KeepAlive<>> execs;
  for (const auto& thread : threads) {
    execs.push_back(folly::getKeepAliveToken(thread->getEventBase()));
  }
  return execs;
}

folly::coro::Task<folly::Unit> rendezvous(
    std::shared_ptr<std::atomic<size_t>> started,
    std::shared_ptr<folly::SaturatingSemaphore<true>> allStarted,
    size_t total
) {
  if (started->fetch_add(1) + 1 == total) {
    allStarted->post();
  }
  EXPECT_TRUE(allStarted->try_wait_for(std::chrono::seconds(10)));
  co_return folly::unit;
}

} // namespace

TEST(ForEachExecTest, RunsEachTaskOnItsOwnExecutorAndKeepsOrder) {
  auto threads = makeThreads(3);

  auto ids = folly::coro::blockingWait(forEachExec<std::thread::id>(
      keepAlives(threads),
      std::vector<int>{0, 1, 2},
      [](int in) { return currentThread(in); }
  ));

  ASSERT_EQ(ids.size(), threads.size());
  for (size_t i = 0; i < threads.size(); ++i) {
    EXPECT_EQ(ids[i], threads[i]->getThreadId()) << "result " << i << " is out of order";
  }
}

// Each task blocks until every task has started, so this only completes when the tasks run
// concurrently; a sequential barrier would hit the timeout.
TEST(ForEachExecTest, StartsAllTasksBeforeWaitingOnAny) {
  constexpr size_t kThreads = 4;
  auto threads = makeThreads(kThreads);
  auto started = std::make_shared<std::atomic<size_t>>(0);
  auto allStarted = std::make_shared<folly::SaturatingSemaphore<true>>();

  auto results = folly::coro::blockingWait(forEachExec<folly::Unit>(
      keepAlives(threads),
      std::vector<size_t>(kThreads, kThreads),
      [&](size_t total) { return rendezvous(started, allStarted, total); }
  ));

  EXPECT_EQ(results.size(), kThreads);
  EXPECT_EQ(started->load(), kThreads);
}

TEST(ForEachExecTest, EmptyTargetListCompletes) {
  auto results = folly::coro::blockingWait(forEachExec<std::thread::id>(
      std::vector<folly::Executor::KeepAlive<>>{},
      std::vector<int>{},
      [](int in) { return currentThread(in); }
  ));
  EXPECT_TRUE(results.empty());
}

// The caller's loop is not blocked while it waits, so work queued on it runs before the
// coroutine resumes. The work is always enqueued (never run inline) so a blocking forEachExec
// would leave the flag unset at resume.
TEST(ForEachExecTest, AwaitableFormKeepsCallerLoopRunning) {
  folly::ScopedEventBaseThread caller{"for-each-exec-caller"};
  auto threads = makeThreads(2);
  bool loopRanWhileWaiting{false};
  bool loopRanBeforeResume{false};

  auto run = [&]() -> folly::coro::Task<std::vector<std::thread::id>> {
    caller.getEventBase()->runInEventBaseThreadAlwaysEnqueue([&] { loopRanWhileWaiting = true; });
    auto ids = co_await forEachExec<std::thread::id>(
        keepAlives(threads),
        std::vector<int>{0, 1},
        [](int in) { return currentThread(in); }
    );
    loopRanBeforeResume = loopRanWhileWaiting;
    co_return ids;
  };

  auto ids = folly::coro::co_withExecutor(caller.getEventBase(), run()).start().get();

  EXPECT_EQ(ids.size(), 2);
  EXPECT_TRUE(loopRanBeforeResume);
}

} // namespace openmoq::moqx
