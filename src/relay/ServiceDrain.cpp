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

#include <folly/coro/Timeout.h>
#include <folly/io/async/Request.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQVersions.h>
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

// Asks policy where to send the session, then sends GOAWAY. Runs on the session's executor, after
// SETUP.
folly::coro::Task<void> goawayToDestination(
    std::string service,
    std::shared_ptr<DrainPolicy> policy,
    std::shared_ptr<MoqxRelaySession> session,
    Clock::time_point deadline,
    bool isNew
) {
  DrainSession info;
  info.service = service;
  info.authority = session->getAuthority();
  info.path = session->getPath();
  info.peer = session->getPeerAddress();
  info.isRelayPeer = moxygen::MoQClusterExtension::isNegotiated(*session);
  info.isNew = isNew;
  auto task =
      folly::coro::timeout(policy->destinationFor(std::move(info)), ServiceDrain::kPolicyTimeout);
  auto destination = co_await folly::coro::co_awaitTry(std::move(task));
  if (session->isClosed()) {
    co_return;
  }

  std::optional<std::string> uri;
  if (destination.hasException()) {
    XLOG_EVERY_MS(ERR, 1000) << "Drain policy failed for service '" << service
                             << "': " << destination.exception().what();
  } else if (destination->has_value()) {
    uri = newSessionUri(
        **destination,
        session->getPath(),
        session->isWebTransport(),
        moxygen::getDraftMajorVersion(session->getNegotiatedVersion())
    );
    if (!uri) {
      XLOG_EVERY_MS(ERR, 1000) << "Drain destination for service '" << service
                               << "' is not usable: " << **destination;
    }
  }
  if (!isNew) {
    goaway(*session, std::move(uri).value_or(""), timeLeft(deadline));
  } else if (uri) {
    // Only the GOAWAY is left to deliver, and the drain's deadline may have passed.
    goaway(*session, std::move(*uri), session->getMoqSettings().drainFlushTimeout);
  } else {
    session->close(moxygen::SessionCloseErrorCode::NO_ERROR);
  }
}

} // namespace

template <typename F> void ServiceDrain::advance(F change) {
  size_t forced = 0;
  {
    auto progress = progress_.wlock();
    change(*progress);
    if (progress->state != State::Draining || progress->threadsLeft > 0 || progress->sessions > 0) {
      return;
    }
    progress->state = State::Drained;
    forced = progress->forced;
  }
  XLOG(INFO) << "Service '" << service_ << "' drained, " << forced
             << " session(s) closed by the deadline";
  drained_.setValue();
}

void ServiceDrain::begin(
    const std::vector<folly::EventBase*>& ioEvbs,
    const DrainRequest& request
) {
  const auto deadline = Clock::now() + request.timeout;
  {
    auto progress = progress_.wlock();
    if (progress->state != State::Accepting) {
      return;
    }
    progress->state = State::Draining;
    progress->threadsLeft = ioEvbs.size();
    progress->deadline = deadline;
  }
  XLOG(INFO) << "Draining service '" << service_ << "' for up to " << request.timeout.count()
             << "ms";
  for (auto* evb : ioEvbs) {
    evb->runInEventBaseThread([self = shared_from_this(), evb, policy = request.policy, deadline] {
      self->beginOnThread(evb, policy, deadline);
    });
  }
  if (ioEvbs.empty()) {
    started_.post();
    advance([](Progress&) {});
  }
}

void ServiceDrain::beginOnThread(
    folly::EventBase* evb,
    std::shared_ptr<DrainPolicy> policy,
    Clock::time_point deadline
) {
  auto& local = *threads_;
  local.draining = true;
  local.policy = std::move(policy);
  local.deadline = deadline;
  const auto sessions = sessionsOnThread();

  // Counted before any GOAWAY, which can end a session.
  bool allStarted = false;
  advance([&](Progress& progress) {
    progress.sessions += sessions.size();
    allStarted = --progress.threadsLeft == 0;
  });
  if (allStarted) {
    started_.post();
  }
  if (sessions.empty()) {
    return;
  }
  scheduleDeadline(evb, deadline);
  for (const auto& session : sessions) {
    sendGoaway(session, /*isNew=*/false);
  }
}

void ServiceDrain::shorten(
    const std::vector<folly::EventBase*>& ioEvbs,
    std::chrono::milliseconds timeout
) {
  const auto deadline = Clock::now() + timeout;
  {
    auto progress = progress_.wlock();
    if (progress->state != State::Draining || progress->deadline <= deadline) {
      return;
    }
    progress->deadline = deadline;
  }
  for (auto* evb : ioEvbs) {
    evb->runInEventBaseThread([self = shared_from_this(), evb, deadline] {
      self->threads_->deadline = deadline;
      self->scheduleDeadline(evb, deadline);
    });
  }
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

void ServiceDrain::sendGoaway(const std::shared_ptr<MoqxRelaySession>& session, bool isNew) {
  const auto& local = *threads_;
  session->refuseNewRequests();
  if (!local.policy) {
    goaway(*session, "", timeLeft(local.deadline));
    return;
  }
  // The task outlives this call, so it starts without the caller's request context.
  folly::RequestContextScopeGuard guard;
  folly::coro::co_withExecutor(
      folly::getKeepAliveToken(session->getExecutor()),
      goawayToDestination(service_, local.policy, session, local.deadline, isNew)
  )
      .start();
}

ServiceDrain::Admission ServiceDrain::admit(const std::shared_ptr<MoqxRelaySession>& session) {
  XDCHECK(onExecutor(session->getExecutor())) << "SETUP off the session's executor";
  auto& local = *threads_;
  if (!local.draining) {
    local.sessions.insert(session.get());
    return Admission::Serve;
  }
  if (!local.policy) {
    return Admission::Refuse;
  }
  // The task runs once SETUP is complete, as GOAWAY requires.
  sendGoaway(session, /*isNew=*/true);
  return Admission::Redirect;
}

void ServiceDrain::onSessionEnd(MoqxRelaySession& session) {
  XDCHECK(onExecutor(session.getExecutor())) << "teardown off the session's executor";
  auto& local = *threads_;
  if (local.sessions.erase(&session) == 0 || !local.draining) {
    return;
  }
  const auto& result = session.getCloseResult();
  const bool forced = result && result->error == moxygen::SessionCloseErrorCode::GOAWAY_TIMEOUT;
  advance([forced](Progress& progress) {
    --progress.sessions;
    progress.forced += forced ? 1 : 0;
  });
}

ServiceDrain::Status ServiceDrain::status() const {
  auto progress = progress_.rlock();
  Status status;
  status.state = progress->state;
  status.sessions = progress->sessions;
  status.forced = progress->forced;
  if (progress->state == State::Draining) {
    status.remaining = timeLeft(progress->deadline);
  }
  return status;
}

folly::coro::Task<void> ServiceDrain::started() {
  auto self = shared_from_this();
  co_await started_;
}

} // namespace openmoq::moqx
