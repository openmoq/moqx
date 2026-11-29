/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/AccessLogSink.h"

#include <algorithm>
#include <folly/coro/Result.h>
#include <folly/coro/Sleep.h>
#include <folly/logging/xlog.h>

#include "relay/SessionConfined.h"

namespace openmoq::moqx::logging {

namespace {

constexpr std::chrono::milliseconds kMinRetry{1000};
constexpr std::chrono::milliseconds kMaxRetry{30000};
constexpr std::chrono::milliseconds kDrainRetry{10};
// A sink that is writing or waiting to retry keeps at most this many batches. Older records
// are dropped and show up as seq gaps.
constexpr size_t kMaxRetainedBatches = 4;

} // namespace

AccessLogSink::AccessLogSink(
    AccessLogSinkOptions options,
    std::shared_ptr<const AccessLogRelayInfo> relayInfo
)
    : options_(std::move(options)), relayInfo_(std::move(relayInfo)) {
  XCHECK(relayInfo_);
}

void AccessLogSink::append(const AccessLogRecord& record, uint64_t queueDropped) {
  queueDropped_ = queueDropped;
  // While the sink writes or waits to retry, the drop count grows. The next successful write
  // reports it.
  bool waiting = writing_ || retrying();
  if (!waiting) {
    reportDrops();
  }
  store(record);
  if (waiting) {
    dropBacklog();
  }
}

void AccessLogSink::reportDrops() {
  // Every sink reports the queue's drops, because the queue does not keep the masks of the
  // records that it dropped.
  auto lost = queueDropped_ - queueDropsReported_ + lostSinceReport_;
  if (!lost) {
    return;
  }
  queueDropsReported_ = queueDropped_;
  lostSinceReport_ = 0;
  AccessLogRecord drop;
  drop.event = AccessLogEvent::LOG_DROPPED;
  drop.time = std::chrono::system_clock::now();
  drop.dropped = lost;
  store(drop);
}

void AccessLogSink::store(const AccessLogRecord& record) {
  addRecord(record, AccessLogRenderContext{*relayInfo_, nextSeq_++});
  pending_.push_back(record.dropped.value_or(0));
}

void AccessLogSink::dropBacklog() {
  auto limit = std::max<size_t>(options_.batchRecords, 1) * kMaxRetainedBatches;
  if (pending_.size() <= limit) {
    return;
  }
  // Records in a write or partly written stay pending.
  size_t first = writing_ ? inFlight_ : (partial_ ? 1 : 0);
  auto excess = std::min(pending_.size() - limit, pending_.size() - first);
  if (!excess) {
    return;
  }
  auto begin = pending_.begin() + first;
  auto end = begin + excess;
  for (auto it = begin; it != end; ++it) {
    // The next LOG_DROPPED line includes the count of a dropped one.
    lostSinceReport_ += *it ? *it : 1;
  }
  pending_.erase(begin, end);
  dropRecords(first, excess);
  stats_.dropped += excess;
}

folly::coro::Task<AccessLogWriteStatus> AccessLogSink::flush() {
  if (writing_ || pending_.empty() || std::chrono::steady_clock::now() < retryAt_) {
    co_return AccessLogWriteStatus::Ok;
  }
  writing_ = true;
  inFlight_ = pending_.size();
  writeDone_.reset();
  auto written = co_await folly::coro::co_awaitTry(writePending());
  writing_ = false;
  inFlight_ = 0;
  writeDone_.post();
  if (written.hasException()) {
    co_yield folly::coro::co_error(std::move(written.exception()));
  }
  auto result = std::move(*written);
  XDCHECK_LE(result.records, pending_.size());
  XDCHECK_LE(result.lost, result.records);
  XDCHECK(result.status != AccessLogWriteStatus::Ok || result.records > 0);
  bool lostOnlySummaries = false;
  if (result.lost == result.records) {
    // The next LOG_DROPPED record also counts the losses that a lost one reported.
    size_t lostSummaries = 0;
    for (size_t i = 0; i < result.records; ++i) {
      lostSinceReport_ += pending_[i] ? pending_[i] : 1;
      lostSummaries += pending_[i] ? 1 : 0;
    }
    // The output can lose a LOG_DROPPED record again and again, so the sink does not replace a
    // lost one until an ordinary record follows.
    lostOnlySummaries = lostSummaries == result.records;
  } else {
    lostSinceReport_ += result.lost;
  }
  pending_.erase(pending_.begin(), pending_.begin() + result.records);
  partial_ = result.partial;
  stats_.records += result.records - result.lost;
  stats_.dropped += result.lost;
  switch (result.status) {
  case AccessLogWriteStatus::Ok:
    retryDelay_ = {};
    if (!lostOnlySummaries) {
      reportDrops();
    }
    // A sink that sends part of its records per write is due again at once.
    retryAt_ = pending_.empty() ? std::chrono::steady_clock::time_point{}
                                : std::chrono::steady_clock::now();
    break;
  case AccessLogWriteStatus::Retry:
  case AccessLogWriteStatus::Failed:
    stats_.writeErrors++;
    if (result.status == AccessLogWriteStatus::Retry && result.progressed) {
      // A write that sent bytes shows that the reader is draining the output.
      retryDelay_ = {};
      retryAt_ = std::chrono::steady_clock::now() + kDrainRetry;
    } else {
      retryDelay_ = std::min(std::max({result.retryAfter, kMinRetry, retryDelay_ * 2}), kMaxRetry);
      retryAt_ = std::chrono::steady_clock::now() + retryDelay_;
    }
    dropBacklog();
    break;
  }
  co_return result.status;
}

folly::coro::Task<void> AccessLogSink::close(uint64_t queueDropped) {
  co_await writeDone_;
  queueDropped_ = queueDropped;
  reportDrops();
  // Retry a full output until it drains or the stop deadline cancels the loop. A
  // cancelled flush leaves its lines pending, and they count as dropped below.
  while (!pending_.empty()) {
    retryAt_ = {};
    auto status = co_await folly::coro::co_awaitTry(flush());
    if (!status.hasValue() || *status == AccessLogWriteStatus::Failed || pending_.empty()) {
      break;
    }
    if (*status != AccessLogWriteStatus::Ok &&
        (co_await folly::coro::co_awaitTry(folly::coro::sleep(kDrainRetry))).hasException()) {
      break;
    }
  }
  stats_.dropped += pending_.size();
  pending_.clear();
  partial_ = false;
  co_await closeOutput();
}

} // namespace openmoq::moqx::logging
