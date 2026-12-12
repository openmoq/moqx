/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <folly/Expected.h>
#include <folly/io/async/EventBase.h>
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
  size_t batchRecords{512};
  // After a pass of fewer than batchRecords records, the wait before the next pass.
  std::chrono::milliseconds flushInterval{1000};
  size_t maxBufferSize{kLogOutputBufferBytes};
};

// Sends OTLP log records to a collector from folly's async log writer thread. writeMessage()
// only queues: folly bounds the queue at maxBufferSize bytes and counts what it discards. The
// writer thread drives the exporter on its own EventBase and, while the collector is down,
// retries a batch with backoff. When messages were lost since the last report, a pass starts
// with a WARN record that counts them.
class OtlpLogWriter : public folly::AsyncLogWriter {
public:
  OtlpLogWriter(std::unique_ptr<OtlpLogExporter> exporter, OtlpLogWriterOptions options);
  ~OtlpLogWriter() override;

  using folly::AsyncLogWriter::writeMessage;
  void writeMessage(std::string&& buffer, uint32_t flags = 0) override;
  // While a flush waits, a pass does not wait for the resource or a retry delay, and gives up on
  // its batches after one failed attempt.
  void flush() override;
  bool ttyOutput() const override { return false; }

  // Until this is called, the writer holds messages, except that a flush sends them without the
  // relay ID.
  void setEnvelope(OtlpEnvelope envelope);
  // Flushes, then closes the connection. Later messages are dropped.
  void shutdown();

private:
  void performIO(const std::vector<std::string>& records, size_t numDiscarded) override;
  void applyEnvelope();
  bool sendBatch(const std::vector<std::string_view>& batch);
  // True when a flush is waiting or the writer is stopping.
  bool hurryLocked() const { return flushesWaiting_ > 0 || stopping_; }
  void waitFor(std::chrono::milliseconds delay);
  void closeExporter();

  const OtlpLogWriterOptions options_;
  // The writer thread's: folly's, or the destructor's in cleanup().
  folly::EventBase evb_;
  std::unique_ptr<OtlpLogExporter> exporter_;
  LogRetryBackoff backoff_;
  // Messages lost since the last report: refused by the collector, or given up on.
  uint64_t lost_{0};
  bool envelopeApplied_{false};
  bool stopped_{false};

  // Guards the state below, which flush(), setEnvelope() and shutdown() share with the writer
  // thread. Taken per pass and per wait, not per message.
  std::mutex mutex_;
  std::condition_variable wake_;
  std::optional<OtlpEnvelope> envelope_;
  bool envelopeChanged_{false};
  size_t flushesWaiting_{0};
  bool stopping_{false};
};

// The `otlp` handler type: a folly StandardLogHandler with OtlpLogFormatter and OtlpLogWriter.
class OtlpLogHandlerFactory : public folly::LogHandlerFactory {
public:
  folly::StringPiece getType() const override { return "otlp"; }
  std::shared_ptr<folly::LogHandler> createHandler(const Options& options) override;
};

} // namespace openmoq::moqx::logging
