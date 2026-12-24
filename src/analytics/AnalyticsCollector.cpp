/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/AnalyticsCollector.h"

#include <utility>
#include <vector>

#include <fmt/format.h>
#include <folly/ScopeGuard.h>
#include <folly/coro/Result.h>
#include <folly/coro/Sleep.h>
#include <folly/coro/Timeout.h>
#include <folly/coro/WithCancellation.h>
#include <folly/io/IOBufQueue.h>
#include <folly/logging/xlog.h>

#include "SessionUidExtension.h"
#include "admin/JsonWriter.h"

namespace openmoq::moqx::analytics {

namespace {

std::string toString(folly::IOBufQueue& queue) {
  auto buf = queue.move();
  return buf ? buf->to<std::string>() : std::string();
}

void writeRecordHead(
    admin::JsonWriter& w,
    std::chrono::system_clock::time_point time,
    int64_t severityNumber,
    std::string_view severityText,
    std::string_view eventName
) {
  w.field("timeUnixNano", logging::otlpUnixNanos(time));
  w.field("observedTimeUnixNano", logging::otlpUnixNanos(std::chrono::system_clock::now()));
  w.field("severityNumber", severityNumber);
  w.field("severityText", severityText);
  w.field("eventName", eventName);
}

void writeBody(admin::JsonWriter& w, std::string_view text) {
  w.key("body");
  w.beginObject();
  w.field("stringValue", text);
  w.endObject();
}

// The access log and the text log report their losses under the same event name and attribute.
std::string encodeDropReport(uint64_t count) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 256);
  admin::JsonWriter w(app);
  w.beginObject();
  writeRecordHead(w, std::chrono::system_clock::now(), 13, "WARN", "LOG_DROPPED");
  writeBody(
      w,
      fmt::format(
          "dropped {} analytics records: the queue was full or the collector refused them",
          count
      )
  );
  w.key("attributes");
  w.beginArray();
  logging::writeOtlpIntAttribute(w, "dropped", int64_t(count));
  w.endArray();
  w.endObject();
  return toString(queue);
}

} // namespace

folly::Expected<std::unique_ptr<AnalyticsCollector>, std::string>
AnalyticsCollector::make(folly::EventBase& evb, AnalyticsCollectorOptions options) {
  auto exporter = logging::OtlpLogExporter::make(options.exporter);
  if (exporter.hasError()) {
    return folly::makeUnexpected(std::move(exporter.error()));
  }
  options.envelope.scope = std::string(kScope);
  (*exporter)->setEnvelope(options.envelope);
  return std::unique_ptr<AnalyticsCollector>(
      new AnalyticsCollector(evb, std::move(options), std::move(*exporter))
  );
}

AnalyticsCollector::AnalyticsCollector(
    folly::EventBase& evb,
    AnalyticsCollectorOptions options,
    std::unique_ptr<logging::OtlpLogExporter> exporter
)
    : evb_(evb), options_(std::move(options)), exporter_(std::move(exporter)) {}

AnalyticsCollector::~AnalyticsCollector() {
  XCHECK(!sending_) << "shutdown() must finish before the collector is destroyed";
}

void AnalyticsCollector::clientReport(ClientReport report) {
  const size_t size = report.body.size();
  if (postedBytes_.load(std::memory_order_relaxed) + size > options_.queueBytes) {
    postedDropped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  postedBytes_.fetch_add(size, std::memory_order_relaxed);
  evb_.runInEventBaseThread([this, size, report = std::move(report)] {
    postedBytes_.fetch_sub(size, std::memory_order_relaxed);
    enqueue(encode(report));
  });
}

std::string AnalyticsCollector::encode(const ClientReport& report) const {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, report.body.size() + 512);
  admin::JsonWriter w(app);
  w.beginObject();
  writeRecordHead(w, report.arrival, 9, "INFO", kMetricReportEvent);
  writeBody(w, logging::otlpText(report.body));
  w.key("attributes");
  w.beginArray();
  w.beginObject();
  w.field("key", std::string_view("report.relay"));
  w.key("value");
  w.beginObject();
  w.field("boolValue", false);
  w.endObject();
  w.endObject();
  logging::writeOtlpIntAttribute(w, "relay.session.id", int64_t(report.sessionId));
  if (options_.sessionUid) {
    logging::writeOtlpStringAttribute(w, "session_uid", sessionUidText(report.sessionUid));
  }
  w.endArray();
  w.endObject();
  return toString(queue);
}

void AnalyticsCollector::lose(uint64_t count) {
  lostTotal_ += count;
  lostUnreported_ += count;
}

void AnalyticsCollector::enqueue(std::string record) {
  lose(postedDropped_.exchange(0, std::memory_order_relaxed));
  if (closed_ || shuttingDown_) {
    lose(1);
    return;
  }
  queuedBytes_ += record.size();
  queue_.push_back(std::move(record));
  while (queue_.size() > options_.queueRecords || queuedBytes_ > options_.queueBytes) {
    queuedBytes_ -= queue_.front().size();
    queue_.pop_front();
    lose(1);
  }
  if (!sending_ && !queue_.empty()) {
    sending_ = true;
    idle_.reset();
    loopEnded_ = folly::CancellationSource();
    folly::coro::co_withExecutor(&evb_, sendLoop()).start();
  }
}

folly::coro::Task<void> AnalyticsCollector::pause(std::chrono::milliseconds delay) {
  auto sleep = folly::coro::co_withCancellation(wake_.getToken(), folly::coro::sleep(delay));
  co_await folly::coro::co_awaitTry(std::move(sleep));
}

folly::coro::Task<void> AnalyticsCollector::sendLoop() {
  SCOPE_EXIT {
    sending_ = false;
    idle_.post();
    loopEnded_.requestCancellation();
  };
  co_await pause(options_.flushInterval);
  while (!queue_.empty()) {
    std::vector<std::string> batch;
    uint64_t reported = 0;
    const auto now = std::chrono::steady_clock::now();
    if (lostUnreported_ && now - lastDropReport_ >= options_.dropReportInterval) {
      XLOG(WARN) << "dropped " << lostUnreported_ << " analytics records";
      reported = std::exchange(lostUnreported_, 0);
      lastDropReport_ = now;
      batch.push_back(encodeDropReport(reported));
    }
    size_t bytes = 0;
    uint64_t records = 0;
    while (!queue_.empty() && records < options_.batchRecords &&
           (records == 0 || bytes + queue_.front().size() <= options_.batchBytes)) {
      bytes += queue_.front().size();
      batch.push_back(std::move(queue_.front()));
      queue_.pop_front();
      ++records;
    }
    queuedBytes_ -= bytes;
    const auto sent = co_await sendBatch(std::move(batch));
    if (sent.outcome == SendOutcome::Sent) {
      lose(sent.rejected);
      continue;
    }
    lose(records);
    // Counted when they were lost; only the report of them is owed again.
    lostUnreported_ += reported;
    if (sent.outcome == SendOutcome::Abandoned) {
      lose(queue_.size());
      queue_.clear();
      queuedBytes_ = 0;
    }
  }
}

folly::coro::Task<AnalyticsCollector::SendResult>
AnalyticsCollector::sendBatch(std::vector<std::string> batch) {
  const auto giveUp = std::chrono::steady_clock::now() + options_.retryLimit;
  for (;;) {
    folly::Try<logging::OtlpExportResult> result;
    if (shuttingDown_) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          shutdownDeadline_ - std::chrono::steady_clock::now()
      );
      if (remaining.count() <= 0) {
        co_return SendResult{SendOutcome::Abandoned};
      }
      auto send = folly::coro::timeout(exporter_->send(batch, batch.size()), remaining);
      result = co_await folly::coro::co_awaitTry(std::move(send));
    } else {
      auto send = folly::coro::co_withCancellation(
          sendCancel_.getToken(),
          exporter_->send(batch, batch.size())
      );
      result = co_await folly::coro::co_awaitTry(std::move(send));
    }
    std::chrono::milliseconds retryAfter{0};
    if (result.hasValue()) {
      if (result->status == logging::OtlpExportStatus::Ok) {
        backoff_.reset();
        co_return SendResult{SendOutcome::Sent, result->rejected};
      }
      if (result->status == logging::OtlpExportStatus::Failed) {
        co_return SendResult{SendOutcome::Lost};
      }
      retryAfter = result->retryAfter;
    }
    if (shuttingDown_) {
      co_return SendResult{SendOutcome::Abandoned};
    }
    const auto delay = backoff_.next(retryAfter);
    if (std::chrono::steady_clock::now() + delay >= giveUp) {
      co_return SendResult{SendOutcome::Lost};
    }
    co_await pause(delay);
  }
}

folly::coro::Task<void> AnalyticsCollector::shutdown(std::chrono::milliseconds limit) {
  shuttingDown_ = true;
  shutdownDeadline_ = std::chrono::steady_clock::now() + limit;
  wake_.requestCancellation();
  if (sending_) {
    auto wait = folly::coro::co_withCancellation(loopEnded_.getToken(), folly::coro::sleep(limit));
    co_await folly::coro::co_awaitTry(std::move(wait));
    if (sending_) {
      // A POST that began before the shutdown is still running.
      sendCancel_.requestCancellation();
      co_await idle_;
    }
  }
  closed_ = true;
  exporter_->close();
  lose(postedDropped_.exchange(0, std::memory_order_relaxed));
  if (lostUnreported_) {
    XLOG(WARN) << "dropped " << lostUnreported_ << " analytics records";
  }
}

} // namespace openmoq::moqx::analytics
