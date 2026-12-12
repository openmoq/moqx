/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <limits>
#include <memory>
#include <string>

#include <folly/coro/Baton.h>
#include <folly/coro/Task.h>
#include <quic/common/CircularDeque.h>

#include "logging/LogOutputLimits.h"
#include "logging/access/AccessLogTransport.h"
#include "logging/access/AccessLogVars.h"

namespace openmoq::moqx::logging {

// A sink that is writing or waiting to retry keeps at most this many bytes of pending records.
inline constexpr size_t kMaxAccessLogBacklogBytes = kLogOutputBufferBytes;

struct AccessLogSinkOptions {
  std::string name;
  size_t batchRecords{256};
  std::chrono::milliseconds flushInterval{1000};
  size_t maxBacklogBytes{kMaxAccessLogBacklogBytes};
};

// Written and read on the access log's executor only.
struct AccessLogSinkStats {
  uint64_t records{0};
  // Records this sink encoded and then lost: retry backlog, refused by the output, or shutdown.
  uint64_t dropped{0};
  uint64_t writeErrors{0};
};

// What one writePending() call wrote.
struct AccessLogSinkWriteResult {
  AccessLogWriteStatus status{AccessLogWriteStatus::Ok};
  std::chrono::milliseconds retryAfter{0};
  // The oldest pending records that the write took, which the sink has removed.
  size_t records{0};
  // How many of those the output dropped. The sink adds them to its next LOG_DROPPED record.
  size_t lost{0};
  // The oldest record still pending is partly written.
  bool partial{false};
  // The write sent something, so the output is draining.
  bool progressed{false};
};

// One named output. The access log owns the sink and calls it on its executor. This class
// numbers records, reports drops, limits the backlog and schedules writes. A subclass keeps
// the pending records and writes them.
class AccessLogSink {
public:
  AccessLogSink(AccessLogSinkOptions options, std::shared_ptr<const AccessLogRelayInfo> relayInfo);
  virtual ~AccessLogSink() = default;

  const AccessLogSinkOptions& options() const { return options_; }
  const AccessLogSinkStats& stats() const { return stats_; }
  const AccessLogRelayInfo& relayInfo() const { return *relayInfo_; }

  // Assigns seq and stores the record. queueDropped is the access log's running count of
  // records it dropped. If anything was lost since this sink's last LOG_DROPPED record and
  // the sink is not writing or waiting to retry, it stores another first. A successful write
  // also stores one.
  void append(const AccessLogRecord& record, uint64_t queueDropped);

  bool batchFull() const { return pending_.size() >= options_.batchRecords; }
  bool hasPending() const { return !pending_.empty(); }
  // A flush() is waiting on writePending(). append() and reopen() can run meanwhile.
  bool writing() const { return writing_; }
  // flush() does not write before this time.
  std::chrono::steady_clock::time_point retryAt() const { return retryAt_; }
  // A retrying sink flushes at retryAt(), whatever its batch size.
  bool retrying() const { return retryAt_ != std::chrono::steady_clock::time_point{}; }

  // Returns at once if a write is already in progress.
  folly::coro::Task<AccessLogWriteStatus> flush();
  virtual void reopen() {}
  // Waits for a write in progress. Then stores a final LOG_DROPPED record if needed, flushes
  // until the output drains or a write fails, counts what is left as dropped, and closes the
  // output.
  folly::coro::Task<void> close(uint64_t queueDropped);

protected:
  // Adds a record after the pending ones and returns the bytes that it stored. A string_view
  // value is valid only during the call.
  virtual size_t addRecord(const AccessLogRecord& record, const AccessLogRenderContext& ctx) = 0;
  // Writes pending records, oldest first. Ok with records left asks to be called again soon.
  // While it is suspended, addRecord() and dropRecords() can run.
  virtual folly::coro::Task<AccessLogSinkWriteResult> writePending() = 0;
  // The most records that one writePending() takes. The backlog limit can drop the records after
  // them while it runs.
  virtual size_t maxRecordsPerWrite() const { return std::numeric_limits<size_t>::max(); }
  // Removes count records after the oldest `first`, which are in a write or partly written.
  virtual void dropRecords(size_t first, size_t count) = 0;
  // Discards the pending records and closes the output.
  virtual folly::coro::Task<void> closeOutput() = 0;

private:
  void reportDrops();
  void store(const AccessLogRecord& record);
  void dropBacklog();
  void erasePending(size_t first, size_t count);

  AccessLogSinkOptions options_;
  std::shared_ptr<const AccessLogRelayInfo> relayInfo_;
  AccessLogSinkStats stats_;
  // The access log's drop count at the last append().
  uint64_t queueDropped_{0};
  uint64_t queueDropsReported_{0};
  uint64_t lostSinceReport_{0};
  uint64_t nextSeq_{1};
  struct Pending {
    // The number of dropped records reported in a LOG_DROPPED record, or 0 for other records.
    uint64_t dropped;
    size_t bytes;
  };
  quic::CircularDeque<Pending> pending_;
  size_t pendingBytes_{0};
  // From the last write: the oldest pending record is partly written.
  bool partial_{false};
  bool writing_{false};
  // The number of oldest pending records that the current write can take.
  size_t inFlight_{0};
  folly::coro::Baton writeDone_{true};
  std::chrono::steady_clock::time_point retryAt_{};
  LogRetryBackoff backoff_;
};

} // namespace openmoq::moqx::logging
