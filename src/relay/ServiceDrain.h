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
#include <string>
#include <vector>

#include <folly/Synchronized.h>
#include <folly/ThreadLocal.h>
#include <folly/Unit.h>
#include <folly/container/F14Set.h>
#include <folly/coro/Baton.h>
#include <folly/coro/Task.h>
#include <folly/futures/Future.h>
#include <folly/futures/SharedPromise.h>
#include <folly/io/async/EventBase.h>

namespace openmoq::moqx {

class MoqxRelaySession;

struct DrainRequest {
  std::chrono::milliseconds timeout;   // how long open sessions may stay; above 0
  std::shared_ptr<DrainPolicy> policy; // null: no destination
};

// Moves clients off one service. Open sessions get a GOAWAY, and are closed if they outlast the
// deadline. New ones are refused, or redirected when there is a policy. A drain cannot be undone.
//
// Each I/O thread tracks the sessions that it accepted and switches to draining by itself, so a
// session is either open when its thread switches, and counted, or new. Accepting a session
// touches no shared state.
class ServiceDrain : public std::enable_shared_from_this<ServiceDrain> {
public:
  static constexpr std::chrono::milliseconds kPolicyTimeout{1000};

  enum class State { Accepting, Draining, Drained };

  // Every field but state is 0 while accepting.
  struct Status {
    State state{State::Accepting};
    size_t sessions{0};                     // still open, of those open when the drain started
    size_t forced{0};                       // closed by the deadline
    std::chrono::milliseconds remaining{0}; // until the deadline
  };

  explicit ServiceDrain(std::string service) : service_(std::move(service)) {}

  // Any thread. Does nothing if a drain has started. Posts to ioEvbs without waiting, so a stuck
  // I/O thread does not block the caller. ioEvbs must be every thread that accepts sessions.
  void begin(const std::vector<folly::EventBase*>& ioEvbs, const DrainRequest& request);

  // Any thread, after begin(). Brings the deadline forward to timeout from now, if that is sooner.
  void shorten(const std::vector<folly::EventBase*>& ioEvbs, std::chrono::milliseconds timeout);

  // Any thread.
  Status status() const;

  // Completes once every I/O thread refuses or redirects new sessions, and has sent its GOAWAYs or,
  // with a policy, asked for their destinations. Await it after begin().
  folly::coro::Task<void> started();

  // Any thread. Completes when the last session open at the start has ended.
  folly::SemiFuture<folly::Unit> drained() { return drained_.getSemiFuture(); }

  enum class Admission { Serve, Redirect, Refuse };

  // On the session's executor, during SETUP, once the client is authorized. Serve tracks the
  // session until onSessionEnd(). After Redirect, the caller completes SETUP and GOAWAY follows.
  Admission admit(const std::shared_ptr<MoqxRelaySession>& session);

  // On the session's executor.
  void onSessionEnd(MoqxRelaySession& session);

private:
  using Clock = std::chrono::steady_clock;

  struct ThreadState {
    folly::F14FastSet<MoqxRelaySession*> sessions; // from admit() to onSessionEnd()
    bool draining{false};
    std::shared_ptr<DrainPolicy> policy;
    Clock::time_point deadline;
  };

  struct Progress {
    State state{State::Accepting};
    size_t threadsLeft{0}; // I/O threads that have not switched
    size_t sessions{0};
    size_t forced{0};
    Clock::time_point deadline;
  };

  void beginOnThread(
      folly::EventBase* evb,
      std::shared_ptr<DrainPolicy> policy,
      Clock::time_point deadline
  );
  void scheduleDeadline(folly::EventBase* evb, Clock::time_point deadline);
  void closeRemaining();
  void sendGoaway(const std::shared_ptr<MoqxRelaySession>& session, bool isNew);
  std::vector<std::shared_ptr<MoqxRelaySession>> sessionsOnThread() const;
  // Applies change to progress_, and ends the drain if nothing is left to wait for.
  template <typename F> void advance(F change);

  const std::string service_;
  folly::ThreadLocal<ThreadState> threads_;
  // Shared by the I/O threads and whoever starts or reads a drain. Unused until a drain starts.
  folly::Synchronized<Progress> progress_;
  folly::coro::Baton started_;
  folly::SharedPromise<folly::Unit> drained_;
};

} // namespace openmoq::moqx
