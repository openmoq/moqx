/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/ServiceDrain.h"

#include "MoqxRelaySession.h"
#include "logging/access/AccessLogSessionContext.h"
#include "relay/ExecutorCheck.h"

#include <algorithm>
#include <utility>

#include <folly/coro/Collect.h>
#include <folly/coro/CurrentExecutor.h>
#include <folly/logging/xlog.h>
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>

namespace openmoq::moqx {

namespace {

using Clock = std::chrono::steady_clock;

std::chrono::milliseconds timeLeft(Clock::time_point deadline) {
  return std::max(
      std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()),
      std::chrono::milliseconds(0)
  );
}

void goaway(MoqxRelaySession& session, std::string uri, std::chrono::milliseconds timeout) {
  if (auto log = MoqxRelaySession::accessLogContextOf(session)) {
    log->write(logging::AccessLogEvent::GOAWAY, false, [&](logging::AccessLogRecord& record) {
      record.dir = logging::AccessLogDir::Tx;
      record.goawayUri = uri;
    });
  }
  moxygen::Goaway msg;
  msg.newSessionUri = std::move(uri);
  // 0 would tell the client that there is no deadline.
  msg.timeout = static_cast<uint64_t>(std::max<int64_t>(timeout.count(), 1));
  session.goaway(std::move(msg));
}

} // namespace

folly::coro::Task<void>
ServiceDrain::begin(std::vector<folly::EventBase*> ioEvbs, DrainRequest request) {
  auto self = shared_from_this();
  if (deadline_) {
    co_await started_;
    co_return;
  }
  deadline_ = Clock::now() + request.timeout;
  ioEvbs_ = std::move(ioEvbs);
  XLOG(INFO) << "Draining service '" << service_ << "' for up to " << request.timeout.count()
             << "ms";
  std::vector<folly::coro::TaskWithExecutor<folly::SemiFuture<folly::Unit>>> switches;
  switches.reserve(ioEvbs_.size());
  for (auto* evb : ioEvbs_) {
    switches.push_back(
        folly::coro::co_withExecutor(evb, beginOnThread(evb, request.policy, *deadline_))
    );
  }
  auto switched = folly::coro::collectAllRange(std::move(switches));
  threadsDrained_ = co_await std::move(switched);
  started_.post();
}

folly::coro::Task<folly::SemiFuture<folly::Unit>> ServiceDrain::beginOnThread(
    folly::EventBase* evb,
    std::shared_ptr<DrainPolicy> policy,
    Clock::time_point deadline
) {
  auto self = shared_from_this();
  auto& local = *threads_;
  // First, so that a session arriving during a yield below is new.
  local.draining = true;
  local.policy = std::move(policy);
  local.deadline = deadline;
  auto drained = local.drained.getSemiFuture();

  const auto sessions = sessionsOnThread();
  if (!sessions.empty()) {
    scheduleDeadline(evb, deadline);
  }
  size_t sent = 0;
  for (const auto& session : sessions) {
    if (session->isClosed()) {
      continue;
    }
    session->refuseNewRequests();
    goaway(
        *session,
        destination(*session, local, /*isNew=*/false).value_or(""),
        timeLeft(deadline)
    );
    if (++sent % kMaxGoawaysPerLoop == 0) {
      co_await folly::coro::co_reschedule_on_current_executor;
    }
  }
  // The last session may have ended during a yield, or there were none.
  maybeDrained(local);
  co_return drained;
}

folly::SemiFuture<folly::Unit> ServiceDrain::drained() {
  return folly::collectAll(std::exchange(threadsDrained_, {})).unit();
}

folly::coro::Task<ServiceDrain::Status> ServiceDrain::status() {
  auto self = shared_from_this();
  Status status;
  if (!deadline_) {
    co_return status;
  }
  std::vector<folly::coro::TaskWithExecutor<std::pair<size_t, size_t>>> reads;
  reads.reserve(ioEvbs_.size());
  for (auto* evb : ioEvbs_) {
    reads.push_back(folly::coro::co_withExecutor(evb, countsOnThread()));
  }
  auto collected = folly::coro::collectAllRange(std::move(reads));
  const auto counts = co_await std::move(collected);
  for (const auto& [sessions, forced] : counts) {
    status.sessions += sessions;
    status.forced += forced;
  }
  if (status.sessions > 0 || !started_.ready()) {
    status.state = State::Draining;
    status.remaining = timeLeft(*deadline_);
  } else {
    status.state = State::Drained;
  }
  co_return status;
}

folly::coro::Task<std::pair<size_t, size_t>> ServiceDrain::countsOnThread() const {
  const auto& local = *threads_;
  co_return std::pair{local.sessions.size(), local.forced};
}

void ServiceDrain::scheduleDeadline(folly::EventBase* evb, Clock::time_point deadline) {
  // Internal, so a pending timer does not hold up the I/O pool's shutdown.
  evb->runAfterDelay(
      [weak = weak_from_this()] {
        if (auto self = weak.lock()) {
          self->closeRemaining();
        }
      },
      static_cast<uint32_t>(timeLeft(deadline).count()),
      folly::TimeoutManager::InternalEnum::INTERNAL
  );
}

void ServiceDrain::closeRemaining() {
  const auto sessions = sessionsOnThread();
  if (sessions.empty()) {
    return;
  }
  XLOG(INFO) << "Drain deadline passed for service '" << service_ << "', closing "
             << sessions.size() << " session(s) on this I/O thread";
  for (const auto& session : sessions) {
    session->close(moxygen::SessionCloseErrorCode::GOAWAY_TIMEOUT);
  }
}

// Strong references, because goaway() and close() can end a session and remove it from the set.
std::vector<std::shared_ptr<MoqxRelaySession>> ServiceDrain::sessionsOnThread() const {
  const auto& tracked = threads_->sessions;
  std::vector<std::shared_ptr<MoqxRelaySession>> sessions;
  sessions.reserve(tracked.size());
  for (auto* session : tracked) {
    sessions.push_back(std::static_pointer_cast<MoqxRelaySession>(session->shared_from_this()));
  }
  return sessions;
}

std::optional<std::string>
ServiceDrain::destination(MoqxRelaySession& session, const ThreadState& local, bool isNew) const {
  if (!local.policy) {
    return std::nullopt;
  }
  DrainSession info;
  info.service = service_;
  info.authority = session.getAuthority();
  info.path = session.getPath();
  info.peer = session.getPeerAddress();
  info.isRelayPeer = moxygen::MoQClusterExtension::isNegotiated(session);
  info.isNew = isNew;
  auto uri = local.policy->destinationFor(info);
  if (uri) {
    if (auto error = drainDestinationError(*uri)) {
      XLOG_EVERY_MS(ERR, 1000) << "Drain destination for service '" << service_ << "' " << *error
                               << ": " << *uri;
      return std::nullopt;
    }
  }
  return uri;
}

void ServiceDrain::maybeDrained(ThreadState& local) {
  if (local.sessions.empty() && !local.drained.isFulfilled()) {
    local.drained.setValue();
  }
}

ServiceDrain::Admission ServiceDrain::admit(const std::shared_ptr<MoqxRelaySession>& session) {
  XDCHECK(onExecutor(session->getExecutor())) << "SETUP off the session's executor";
  auto& local = *threads_;
  if (!local.draining) {
    local.sessions.insert(session.get());
    return Admission::Serve;
  }
  auto uri = destination(*session, local, /*isNew=*/true);
  if (!uri) {
    return Admission::Refuse;
  }
  session->refuseNewRequests();
  // GOAWAY must follow SETUP, which completes after this returns. Only the GOAWAY is left to
  // deliver, and the drain's deadline may have passed.
  session->getExecutor()->add([session, uri = std::move(*uri)]() mutable {
    if (!session->isClosed()) {
      goaway(*session, std::move(uri), session->getMoqSettings().drainFlushTimeout);
    }
  });
  return Admission::Redirect;
}

void ServiceDrain::onSessionEnd(MoqxRelaySession& session) {
  XDCHECK(onExecutor(session.getExecutor())) << "teardown off the session's executor";
  auto& local = *threads_;
  if (local.sessions.erase(&session) == 0 || !local.draining) {
    return;
  }
  const auto& result = session.getCloseResult();
  if (result && result->error == moxygen::SessionCloseErrorCode::GOAWAY_TIMEOUT) {
    ++local.forced;
  }
  maybeDrained(local);
}

} // namespace openmoq::moqx
