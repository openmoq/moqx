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
  auto bytes = addRecord(record, AccessLogRenderContext{*relayInfo_, nextSeq_++});
  pending_.push_back({record.dropped.value_or(0), bytes});
  pendingBytes_ += bytes;
}

void AccessLogSink::dropBacklog() {
  // Drops the oldest records, except those in a write or partly written. They show up as seq
  // gaps.
  size_t firstRecord = writing_ ? inFlight_ : (partial_ ? 1 : 0);
  size_t excessRecords = 0;
  size_t remainingBytes = pendingBytes_;
  while (remainingBytes > options_.maxBacklogBytes && firstRecord + excessRecords < pending_.size()
  ) {
    const auto& entry = pending_[firstRecord + excessRecords];
    // The next LOG_DROPPED line includes the count of a dropped one.
    lostSinceReport_ += entry.dropped ? entry.dropped : 1;
    remainingBytes -= entry.bytes;
    ++excessRecords;
  }
  if (!excessRecords) {
    return;
  }
  erasePending(firstRecord, excessRecords);
  dropRecords(firstRecord, excessRecords);
  stats_.dropped += excessRecords;
}

void AccessLogSink::erasePending(size_t first, size_t count) {
  auto begin = pending_.begin() + first;
  auto end = begin + count;
  for (auto it = begin; it != end; ++it) {
    pendingBytes_ -= it->bytes;
  }
  pending_.erase(begin, end);
}

folly::coro::Task<AccessLogWriteStatus> AccessLogSink::flush() {
  if (writing_ || pending_.empty() || std::chrono::steady_clock::now() < retryAt_) {
    co_return AccessLogWriteStatus::Ok;
  }
  writing_ = true;
  inFlight_ = std::min(pending_.size(), maxRecordsPerWrite());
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
      lostSinceReport_ += pending_[i].dropped ? pending_[i].dropped : 1;
      lostSummaries += pending_[i].dropped ? 1 : 0;
    }
    // The output can lose a LOG_DROPPED record again and again, so the sink does not replace a
    // lost one until an ordinary record follows.
    lostOnlySummaries = lostSummaries == result.records;
  } else {
    lostSinceReport_ += result.lost;
  }
  erasePending(0, result.records);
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
  pendingBytes_ = 0;
  partial_ = false;
  co_await closeOutput();
}

} // namespace openmoq::moqx::logging
