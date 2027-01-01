/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <folly/CancellationToken.h>
#include <folly/Expected.h>
#include <folly/coro/Baton.h>
#include <folly/coro/Task.h>
#include <folly/io/async/EventBase.h>

#include "analytics/AnalyticsSink.h"
#include "logging/LogOutputLimits.h"
#include "logging/otlp/OtlpLogExporter.h"

namespace openmoq::moqx::analytics {

struct AnalyticsCollectorOptions {
  logging::OtlpExporterOptions exporter;
  // The relay's resource. The collector sets the scope.
  logging::OtlpEnvelope envelope;
  // Sends each client report's session UID as the `session_uid` attribute.
  bool sessionUid{false};
  // What the queue holds while the collector is slow or down; past either, the oldest go.
  size_t queueRecords{16384};
  size_t queueBytes{32 << 20};
  // One POST.
  size_t batchRecords{256};
  size_t batchBytes{1 << 20};
  // From the first queued record to its POST.
  std::chrono::milliseconds flushInterval{1000};
  // How long a batch is retried before it is dropped.
  std::chrono::milliseconds retryLimit{std::chrono::minutes(5)};
  // The least time between two reports of lost records.
  std::chrono::milliseconds dropReportInterval{std::chrono::minutes(1)};
};

// Exports what the relay collects as OTLP log records in scope `moq.analytics`. The I/O threads
// only post to the EventBase given to make(); encoding, queueing and sending run there, so a slow
// collector never holds up a session.
class AnalyticsCollector final : public AnalyticsSink {
public:
  static constexpr std::string_view kScope = "moq.analytics";
  static constexpr std::string_view kMetricReportEvent = "moq.metric_report";

  // The EventBase must outlive the collector. Fails as OtlpLogExporter::make() does.
  static folly::Expected<std::unique_ptr<AnalyticsCollector>, std::string>
  make(folly::EventBase& evb, AnalyticsCollectorOptions options);
  ~AnalyticsCollector() override;

  // Any thread.
  void clientReport(ClientReport report) override;

  // Sends what is queued, one attempt per batch, for up to limit, then closes the connection.
  // Later records are dropped. Runs on the EventBase, once no other thread calls the collector.
  folly::coro::Task<void> shutdown(std::chrono::milliseconds limit);

  // Records lost so far: pushed out of a full queue, refused, or given up on.
  uint64_t lost() const { return lostTotal_ + postedDropped_.load(std::memory_order_relaxed); }

private:
  AnalyticsCollector(
      folly::EventBase& evb,
      AnalyticsCollectorOptions options,
      std::unique_ptr<logging::OtlpLogExporter> exporter
  );

  std::string encode(const ClientReport& report) const;
  void enqueue(std::string record);
  void lose(uint64_t count);
  folly::coro::Task<void> sendLoop();
  enum class SendOutcome {
    Sent,
    // Refused, or retried for retryLimit.
    Lost,
    // Failed while shutting down: the collector is down, so the queue goes too.
    Abandoned,
  };
  struct SendResult {
    SendOutcome outcome;
    // Of a sent batch, the records that the collector rejected.
    size_t rejected{0};
  };
  folly::coro::Task<SendResult> sendBatch(std::vector<std::string> batch);
  folly::coro::Task<void> pause(std::chrono::milliseconds delay);

  folly::EventBase& evb_;
  const AnalyticsCollectorOptions options_;
  std::unique_ptr<logging::OtlpLogExporter> exporter_;
  std::deque<std::string> queue_;
  size_t queuedBytes_{0};
  logging::LogRetryBackoff backoff_;
  uint64_t lostTotal_{0};
  // Lost since the last report.
  uint64_t lostUnreported_{0};
  std::chrono::steady_clock::time_point lastDropReport_;
  bool sending_{false};
  // Posted when sendLoop() ends.
  folly::coro::Baton idle_;
  // Cancelled by shutdown(), to cut pauses short.
  folly::CancellationSource wake_;
  // Cancelled when sendLoop() ends, to end shutdown()'s wait for it.
  folly::CancellationSource loopEnded_;
  // Cancelled at the shutdown deadline, to end a POST that began before the shutdown.
  folly::CancellationSource sendCancel_;
  // Atomic because the I/O threads update them: the bytes of the reports posted to the EventBase
  // and not yet queued, which count against queueBytes, and the reports refused over that limit.
  std::atomic<size_t> postedBytes_{0};
  std::atomic<uint64_t> postedDropped_{0};
  bool shuttingDown_{false};
  std::chrono::steady_clock::time_point shutdownDeadline_;
  bool closed_{false};
};

} // namespace openmoq::moqx::analytics
