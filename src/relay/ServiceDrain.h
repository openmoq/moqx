/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "relay/DrainPolicy.h"

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <folly/ThreadLocal.h>
#include <folly/Unit.h>
#include <folly/container/F14Set.h>
#include <folly/coro/Baton.h>
#include <folly/coro/Task.h>
#include <folly/futures/Future.h>
#include <folly/futures/Promise.h>
#include <folly/io/async/EventBase.h>

namespace openmoq::moqx {

class MoqxRelaySession;

struct DrainRequest {
  std::chrono::milliseconds timeout;   // how long open sessions may stay; above 0
  std::shared_ptr<DrainPolicy> policy; // null: no destination
};

// Moves clients off one service. Open sessions get a GOAWAY with the time left, and close when it
// runs out. New ones are refused, or redirected when the policy has a destination for them. A
// drain cannot be undone.
//
// Each I/O thread tracks the sessions that it accepted and switches to draining by itself, so a
// session is either open when its thread switches, and counted, or new. Calls from outside the I/O
// threads run on the main EventBase.
class ServiceDrain : public std::enable_shared_from_this<ServiceDrain> {
public:
  enum class State { Accepting, Draining, Drained };

  // Every field but state is 0 while accepting.
  struct Status {
    State state{State::Accepting};
    size_t sessions{0};                     // still open, of those open when the drain started
    size_t forced{0};                       // closed by the deadline
    std::chrono::milliseconds remaining{0}; // until the deadline
  };

  explicit ServiceDrain(std::string service) : service_(std::move(service)) {}

  // On main. Completes once every I/O thread refuses or redirects new sessions and has sent its
  // GOAWAYs. A later call keeps the first call's deadline and policy. ioEvbs must be every thread
  // that accepts sessions.
  folly::coro::Task<void> begin(std::vector<folly::EventBase*> ioEvbs, DrainRequest request);

  // On main. Whether the drain can send new sessions to a destination instead of refusing them.
  bool redirects() const { return redirects_; }

  // On main, once begin() has completed. Completes when the last session open at the start has
  // ended, and fails if an I/O thread exits first. Call once.
  folly::SemiFuture<folly::Unit> drained();

  // On main. Reads each I/O thread's counts on that thread.
  folly::coro::Task<Status> status();

  enum class Admission { Serve, Redirect, Refuse };

  // On the session's executor, during SETUP, once the client is authorized. Serve tracks the
  // session until onSessionEnd(). After Redirect, the caller completes SETUP and GOAWAY follows.
  Admission admit(const std::shared_ptr<MoqxRelaySession>& session);

  // On the session's executor.
  void onSessionEnd(MoqxRelaySession& session);

private:
  using Clock = std::chrono::steady_clock;
  static constexpr size_t kMaxGoawaysPerLoop = 64;

  struct ThreadState {
    folly::F14FastSet<MoqxRelaySession*> sessions; // from admit() to onSessionEnd()
    bool draining{false};
    std::shared_ptr<DrainPolicy> policy;
    size_t forced{0};
    folly::Promise<folly::Unit> drained; // once sessions is empty after the switch
  };

  // Switches the calling I/O thread to draining and sends its GOAWAYs. The future completes when
  // the thread's last session ends.
  folly::coro::Task<folly::SemiFuture<folly::Unit>>
  beginOnThread(std::shared_ptr<DrainPolicy> policy, Clock::time_point deadline);
  // The calling I/O thread's open sessions and forced closes.
  folly::coro::Task<std::pair<size_t, size_t>> countsOnThread() const;
  std::optional<std::string>
  destination(MoqxRelaySession& session, const ThreadState& local, bool isNew) const;
  std::vector<std::shared_ptr<MoqxRelaySession>> sessionsOnThread() const;
  static void maybeDrained(ThreadState& local);

  const std::string service_;
  folly::ThreadLocal<ThreadState> threads_;
  // On main only.
  std::optional<Clock::time_point> deadline_;
  bool redirects_{false};
  std::vector<folly::EventBase*> ioEvbs_;
  std::vector<folly::SemiFuture<folly::Unit>> threadsDrained_;
  folly::coro::Baton started_;
};

} // namespace openmoq::moqx
