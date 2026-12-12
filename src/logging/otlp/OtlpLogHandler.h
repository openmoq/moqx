/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <folly/CancellationToken.h>
#include <folly/Expected.h>
#include <folly/MPMCQueue.h>
#include <folly/coro/Task.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogHandlerFactory.h>
#include <folly/logging/LogLevel.h>

#include "logging/otlp/OtlpLogExporter.h"

namespace folly {
class AsyncTimeout;
class EventBase;
class LogMessage;
class ScopedEventBaseThread;
} // namespace folly

namespace openmoq::moqx::logging {

struct OtlpLogHandlerOptions {
  OtlpExporterOptions exporter;
  size_t batchRecords{512};
  std::chrono::milliseconds flushInterval{1000};
  size_t queueLimit{16384};
  // Messages below this level are not sent.
  folly::LogLevel level{folly::LogLevel::MIN_LEVEL};
};

using GetEnv = std::function<const char*(const char*)>;

// Parses an `otlp` handler's options. headers_env names the variable that getEnv reads.
folly::Expected<OtlpLogHandlerOptions, std::string> parseOtlpLogHandlerOptions(
    const folly::LogHandlerFactory::Options& options,
    const GetEnv& getEnv = [](const char* name) { return std::getenv(name); }
);

// Parses `k=v,k2=v2`, the OTEL_EXPORTER_OTLP_HEADERS format: keys and values are trimmed and
// percent-decoded. An error never quotes a value.
folly::Expected<OtlpHeaders, std::string> parseOtlpHeaderList(std::string_view text);

// The OpenTelemetry severity number and text of a folly level.
std::pair<int64_t, std::string_view> otlpSeverity(folly::LogLevel level);

// A message as an OTLP JSON LogRecord.
std::string encodeOtlpLogRecord(const folly::LogMessage& message);

// The relay's identity on the text log's resource, known once the config is loaded.
struct OtlpLogResource {
  std::string relayId;
  std::map<std::string, std::string> vars;
};

OtlpEnvelope otlpLogEnvelope(const OtlpLogResource& resource);

// Starts the exports of every otlp handler that the factory made, and of those it makes later.
void setOtlpLogResource(OtlpLogResource resource);
// Flushes the otlp handlers that the factory made and stops their exports. A handler that has
// not started sends what it holds first, without the relay ID.
void shutdownOtlpLogHandlers();

// Sends log messages to an OTLP/HTTP collector. handleMessage() encodes the message and queues
// it, and never waits for the network. A thread of its own sends the queue in batches, once
// start() gives it the resource. Messages that arrive while the queue is full are dropped, and
// a WARN record in the handler's own output counts them.
class OtlpLogHandler : public folly::LogHandler {
public:
  OtlpLogHandler(
      OtlpLogHandlerOptions options,
      std::unique_ptr<OtlpLogExporter> exporter,
      folly::LogHandlerConfig config
  );
  ~OtlpLogHandler() override;

  void handleMessage(const folly::LogMessage& message, const folly::LogCategory* handlerCategory)
      override;
  // Waits up to 2 s for the queued messages to be sent.
  void flush() override;
  folly::LogHandlerConfig getConfig() const override { return config_; }

  // Starts the exports once. Not thread-safe with itself or shutdown().
  void start(const OtlpEnvelope& envelope);
  bool started() const { return evb_.load(std::memory_order_acquire) != nullptr; }
  bool hasQueued() const { return !queue_.isEmpty(); }
  // Flushes, then stops the exports. Later messages are queued until the queue is full.
  void shutdown();

  // Messages dropped because the queue was full or the collector lost them.
  uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }
  // Runs fn on the export thread and waits. For tests.
  void runOnExportThread(const std::function<void()>& fn);

private:
  void onTimer() noexcept;
  void kick();
  folly::coro::Task<void> exportLoop();
  void fillPending();
  void losePending(size_t lost);

  const OtlpLogHandlerOptions options_;
  const folly::LogHandlerConfig config_;
  folly::MPMCQueue<std::string> queue_;
  // Producers on any logging thread count and bound the queue and wake the export thread.
  std::atomic<size_t> queuedBytes_{0};
  std::atomic<uint64_t> dropped_{0};
  // Set once by start(). Valid until the destructor, so a producer can always wake it.
  std::atomic<folly::EventBase*> evb_{nullptr};
  std::unique_ptr<folly::ScopedEventBaseThread> thread_;

  // The rest is used on the export thread only.
  std::unique_ptr<OtlpLogExporter> exporter_;
  std::unique_ptr<folly::AsyncTimeout> timer_;
  folly::CancellationSource cancel_;
  // The batch being sent, oldest first.
  std::deque<std::string> pending_;
  // The drop count in the report at pending_.front(), or 0.
  uint64_t pendingReport_{0};
  uint64_t reported_{0};
  bool exporting_{false};
  bool stopped_{false};
  // Set by the thread that calls shutdown().
  bool shutDown_{false};
  std::chrono::steady_clock::time_point retryAt_{};
  std::chrono::milliseconds retryDelay_{0};
  uint64_t flushRequested_{0};
  uint64_t flushDone_{0};
};

// The `otlp` handler type. Handlers it makes start when setOtlpLogResource() is called.
class OtlpLogHandlerFactory : public folly::LogHandlerFactory {
public:
  folly::StringPiece getType() const override { return "otlp"; }
  std::shared_ptr<folly::LogHandler> createHandler(const Options& options) override;
};

} // namespace openmoq::moqx::logging
