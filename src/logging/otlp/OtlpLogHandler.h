/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <folly/CancellationToken.h>
#include <folly/Expected.h>
#include <folly/coro/Baton.h>
#include <folly/coro/Task.h>
#include <folly/io/async/EventBase.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/AsyncLogWriter.h>
#include <folly/logging/LogFormatter.h>
#include <folly/logging/LogHandlerFactory.h>
#include <folly/logging/LogLevel.h>

#include "logging/LogOutputLimits.h"
#include "logging/otlp/OtlpLogExporter.h"

namespace folly {
class LogCategory;
class LogMessage;
} // namespace folly

namespace openmoq::moqx::logging {

// Parses `k=v,k2=v2`, the OTEL_EXPORTER_OTLP_HEADERS format: names and values are trimmed and
// percent-decoded. An error never quotes a value.
folly::Expected<OtlpHeaders, std::string> parseOtlpHeaderList(std::string_view text);

// The OpenTelemetry severity number and text of a folly level.
std::pair<int64_t, std::string_view> otlpSeverity(folly::LogLevel level);

// A message as an OTLP JSON LogRecord.
std::string encodeOtlpLogRecord(const folly::LogMessage& message);

class OtlpLogFormatter : public folly::LogFormatter {
public:
  std::string formatMessage(const folly::LogMessage& message, const folly::LogCategory*) override {
    return encodeOtlpLogRecord(message);
  }
};

// The relay's identity on the text log's resource, known once the config is loaded.
struct OtlpLogResource {
  std::string relayId;
  std::map<std::string, std::string> vars;
};

OtlpEnvelope otlpLogEnvelope(const OtlpLogResource& resource);

// Lets every otlp handler that the factory made, or makes later, send with this resource.
void setOtlpLogResource(OtlpLogResource resource);
// Flushes the otlp handlers that the factory made, then stops their sending.
void shutdownOtlpLogHandlers();

// Marks the thread as doing export work while it lives. An OtlpLogWriter drops the messages
// that such a thread logs, so a failing export cannot feed itself.
class OtlpExportThreadScope {
public:
  OtlpExportThreadScope();
  ~OtlpExportThreadScope();
  OtlpExportThreadScope(const OtlpExportThreadScope&) = delete;
  OtlpExportThreadScope& operator=(const OtlpExportThreadScope&) = delete;

private:
  bool previous_;
};

struct OtlpLogWriterOptions {
  // Messages per POST. A drop report is one more record on top.
  size_t batchRecords{512};
  // Before a pass of fewer than batchRecords messages, the wait for more.
  std::chrono::milliseconds flushInterval{1000};
  size_t maxBufferSize{kLogOutputBufferBytes};
};

// Sends the records of one OtlpLogWriter. Every call runs on the EventBase given to the
// constructor, so it needs no locks.
class OtlpSender {
public:
  OtlpSender(
      folly::EventBase& evb,
      std::unique_ptr<OtlpLogExporter> exporter,
      OtlpLogWriterOptions options
  );

  // Sends records, skipping empty ones, in batches, with a drop report first when messages were
  // lost. Retries a batch with backoff, except while a flush waits. records must outlive the call.
  folly::coro::Task<void> send(const std::vector<std::string>& records, size_t discarded);
  void setEnvelope(const OtlpEnvelope& envelope);
  // While a flush or shutdown waits, pauses end at once and a batch gets one attempt.
  void addFlushWaiter();
  void removeFlushWaiter();
  // Closes the connection; later sends drop their records.
  void close();

private:
  bool flushWaiting() const { return flushWaiters_ > 0; }
  // A sleep that a flush cuts short.
  folly::coro::Task<void> pause(std::chrono::milliseconds delay);
  folly::coro::Task<void> waitForEnvelope();

  folly::EventBase& evb_;
  std::unique_ptr<OtlpLogExporter> exporter_;
  const OtlpLogWriterOptions options_;
  LogRetryBackoff backoff_;
  // Messages lost since the last report: discarded, refused by the collector, or given up on.
  uint64_t lost_{0};
  // Posted by setEnvelope(), and by a flush, which sends with the default envelope.
  folly::coro::Baton envelopeReady_;
  // Cancelled while a flush waits, to cut pauses short.
  folly::CancellationSource wake_;
  size_t flushWaiters_{0};
  // An attempt failed while this flush waited: the collector is down, so the rest are dropped.
  bool flushGaveUp_{false};
  bool closed_{false};
};

// Sends OTLP log records to a collector. writeMessage() only queues: folly bounds the queue at
// maxBufferSize bytes and counts what it discards. folly's writer thread hands each batch of
// queued records to an OtlpSender on the writer's own export EventBase and waits; that wait is the
// back-pressure.
//
// The export EventBase is dedicated, and not main's or the access log's:
// - Deadlock: a thread that runs the export EventBase and calls flush(), for example through
//   XLOG(FATAL), would wait for performIO(), which waits for that EventBase. So the EventBase runs
//   on a thread marked as an export thread, where flush() returns at once.
// - Lost logs: an export thread's own messages are dropped. Marking main's thread or the access
//   log's would drop their messages from OTLP.
// - Lifetime: the handler is made inside folly::Init, before the config loads, and outlives main's
//   EventBase and the access log, so it can send their shutdown messages.
// - Cost: two sleeping threads per otlp handler, and a deployment usually has one.
class OtlpLogWriter : public folly::AsyncLogWriter {
public:
  OtlpLogWriter(std::unique_ptr<OtlpLogExporter> exporter, OtlpLogWriterOptions options);
  ~OtlpLogWriter() override;

  using folly::AsyncLogWriter::writeMessage;
  void writeMessage(std::string&& buffer, uint32_t flags = 0) override;
  // Cuts pauses short and gives each batch one attempt; a POST that is running finishes.
  void flush() override;
  bool ttyOutput() const override { return false; }

  // Until this is called, the writer holds messages, except that a flush sends them with the
  // default envelope.
  void setEnvelope(OtlpEnvelope envelope);
  // A final flush: stops folly's writer thread, sends what is left and closes the connection.
  // Later messages are dropped. The destructor calls it; calling it again does nothing more.
  void shutdown();

private:
  void performIO(const std::vector<std::string>& records, size_t numDiscarded) override;
  folly::EventBase* evb() { return thread_.getEventBase(); }

  folly::ScopedEventBaseThread thread_;
  // Made, used and destroyed on thread_'s EventBase.
  std::unique_ptr<OtlpSender> sender_;
  // Set on the EventBase. After shutdown(), folly's writer thread is gone, so flush() must not
  // wait for it.
  bool shutDown_{false};
};

// The `otlp` handler type: a folly StandardLogHandler with OtlpLogFormatter and OtlpLogWriter.
class OtlpLogHandlerFactory : public folly::LogHandlerFactory {
public:
  folly::StringPiece getType() const override { return "otlp"; }
  std::shared_ptr<folly::LogHandler> createHandler(const Options& options) override;
};

} // namespace openmoq::moqx::logging
