/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Executor.h>
#include <folly/coro/Invoke.h>
#include <folly/coro/Task.h>

#include <functional>
#include <memory>
#include <utility>

namespace openmoq::moqx::mosh {

// Starts task on exec. owner stays alive until the task finishes.
template <typename Owner>
void spawnWith(folly::Executor* exec, std::shared_ptr<Owner> owner, folly::coro::Task<void> task) {
  folly::coro::co_withExecutor(
      folly::getKeepAliveToken(exec),
      folly::coro::co_invoke(
          [owner = std::move(owner), task = std::move(task)]() mutable -> folly::coro::Task<void> {
            co_await std::move(task);
          }
      )
  ).start();
}

// A callback that runs fn(owner, args...) while owner is alive, and does nothing after. fn may be
// a member function.
template <typename Owner, typename Fn> auto bindWeak(std::weak_ptr<Owner> owner, Fn fn) {
  return [owner = std::move(owner), fn = std::move(fn)](auto&&... args) mutable {
    if (auto locked = owner.lock()) {
      std::invoke(fn, *locked, std::forward<decltype(args)>(args)...);
    }
  };
}

} // namespace openmoq::moqx::mosh
