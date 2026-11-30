/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Executor.h>
#include <folly/coro/Collect.h>
#include <folly/coro/Task.h>
#include <folly/logging/xlog.h>
#include <vector>

namespace openmoq::moqx {

// Starts fn(inputs[i]) on execs[i] for every i at once, then waits for all of them, so a busy
// thread delays the barrier but not the other threads' work. Results are in executor order.
// The awaitable form lets the main EventBase keep handling signals while it waits.
//
// - Use T = folly::Unit for "no result".
// - fn only builds the lazy task, on the caller's thread. It must return a coroutine whose
//   state lives in its parameters: a capturing lambda coroutine dangles once the lambda dies.
// - Never await this from one of execs.
template <typename T, typename In, typename Fn>
folly::coro::Task<std::vector<T>>
forEachExec(std::vector<folly::Executor::KeepAlive<>> execs, std::vector<In> inputs, Fn fn) {
  XCHECK_EQ(execs.size(), inputs.size()) << "Executors and inputs must have the same size";
  std::vector<folly::coro::TaskWithExecutor<T>> tasks;
  tasks.reserve(execs.size());
  for (size_t i = 0; i < execs.size(); ++i) {
    tasks.push_back(folly::coro::co_withExecutor(std::move(execs[i]), fn(std::move(inputs[i]))));
  }
  co_return co_await folly::coro::collectAllRange(std::move(tasks));
}

} // namespace openmoq::moqx
