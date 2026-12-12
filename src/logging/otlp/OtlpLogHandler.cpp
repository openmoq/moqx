/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogHandler.h"

#include <cstdlib>
#include <stdexcept>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/Indestructible.h>
#include <folly/String.h>
#include <folly/Synchronized.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Result.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/StandardLogHandler.h>
#include <folly/logging/StandardLogHandlerFactory.h>

#include "admin/JsonWriter.h"
#include "logging/ProcessInfo.h"
#include "moqx/Version.h"

namespace openmoq::moqx::logging {

namespace {

constexpr std::string_view kScope = "moqx.log";
constexpr std::string_view kCategory = "moqx.logging.otlp";

thread_local bool tExportThread = false;

// The writers that the factory made, and the envelope once the config is loaded.
struct Registry {
  std::optional<OtlpEnvelope> envelope;
  // Strong refs until shutdownOtlpLogHandlers(). A writer's destructor sends what is left, which
  // can log, and a logging config update must not run that while it holds LoggerDB's locks.
  std::vector<std::shared_ptr<OtlpLogWriter>> writers;
};

folly::Synchronized<Registry>& registry() {
  static folly::Indestructible<folly::Synchronized<Registry>> instance;
  return *instance;
}

std::string toString(folly::IOBufQueue& queue) {
  auto buf = queue.move();
  return buf ? buf->to<std::string>() : std::string();
}

std::string encodeDropReport(uint64_t count) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 256);
  admin::JsonWriter w(app);
  auto now = otlpUnixNanos(std::chrono::system_clock::now());
  w.beginObject();
  w.field("timeUnixNano", now);
  w.field("observedTimeUnixNano", now);
  w.field("severityNumber", int64_t(13));
  w.field("severityText", std::string_view("WARN"));
  w.key("body");
  w.beginObject();
  w.field(
      "stringValue",
      fmt::format(
          "dropped {} log messages: the otlp handler's queue was full or the collector "
          "refused them",
          count
      )
  );
  w.endObject();
  w.key("attributes");
  w.beginArray();
  writeOtlpStringAttribute(w, "log.category", kCategory);
  writeOtlpIntAttribute(w, "moqx.dropped_messages", int64_t(count));
  w.endArray();
  w.endObject();
  return toString(queue);
}

template <typename T> T positive(folly::StringPiece name, folly::StringPiece value) {
  auto parsed = folly::tryTo<T>(value);
  if (!parsed || *parsed == 0) {
    throw std::invalid_argument(fmt::format("{} must be a positive integer", name));
  }
  return *parsed;
}

class OtlpWriterFactory : public folly::StandardLogHandlerFactory::WriterFactory {
public:
  bool processOption(folly::StringPiece name, folly::StringPiece value) override {
    if (name == "endpoint") {
      exporter_.endpoint = value.str();
    } else if (name == "headers_env") {
      const char* text = std::getenv(value.str().c_str());
      if (!text) {
        throw std::invalid_argument(
            fmt::format("environment variable '{}' (headers_env) is not set", value)
        );
      }
      auto headers = parseOtlpHeaderList(text);
      if (headers.hasError()) {
        throw std::invalid_argument(fmt::format("{} (headers_env): {}", value, headers.error()));
      }
      exporter_.headers = std::move(*headers);
    } else if (name == "ca_cert") {
      exporter_.caCert = value.str();
    } else if (name == "timeout_ms") {
      exporter_.timeout = std::chrono::milliseconds(positive<uint32_t>(name, value));
    } else if (name == "batch_records") {
      writer_.batchRecords = positive<uint32_t>(name, value);
    } else if (name == "flush_ms") {
      writer_.flushInterval = std::chrono::milliseconds(positive<uint32_t>(name, value));
    } else if (name == "max_buffer_size") {
      writer_.maxBufferSize = positive<size_t>(name, value);
    } else {
      return false;
    }
    return true;
  }

  std::shared_ptr<folly::LogWriter> createWriter() override {
    if (exporter_.endpoint.empty()) {
      throw std::invalid_argument("endpoint is required");
    }
    auto exporter = OtlpLogExporter::make(exporter_);
    if (exporter.hasError()) {
      throw std::invalid_argument(exporter.error());
    }
    auto writer = std::make_shared<OtlpLogWriter>(std::move(*exporter), writer_);
    auto locked = registry().wlock();
    locked->writers.push_back(writer);
    if (locked->envelope) {
      writer->setEnvelope(*locked->envelope);
    }
    return writer;
  }

private:
  OtlpExporterOptions exporter_;
  OtlpLogWriterOptions writer_;
};

class OtlpFormatterFactory : public folly::StandardLogHandlerFactory::FormatterFactory {
public:
  bool processOption(folly::StringPiece, folly::StringPiece) override { return false; }
  std::shared_ptr<folly::LogFormatter>
  createFormatter(const std::shared_ptr<folly::LogWriter>&) override {
    return std::make_shared<OtlpLogFormatter>();
  }
};

} // namespace

folly::Expected<OtlpHeaders, std::string> parseOtlpHeaderList(std::string_view text) {
  OtlpHeaders headers;
  std::vector<std::string_view> entries;
  folly::split(',', text, entries);
  size_t index = 0;
  for (auto entry : entries) {
    ++index;
    if (folly::trimWhitespace(entry).empty()) {
      continue;
    }
    auto eq = entry.find('=');
    if (eq == std::string_view::npos) {
      return folly::makeUnexpected(fmt::format("entry {} is not name=value", index));
    }
    auto name = folly::tryUriUnescape<std::string>(folly::trimWhitespace(entry.substr(0, eq)));
    auto value = folly::tryUriUnescape<std::string>(folly::trimWhitespace(entry.substr(eq + 1)));
    if (!name || !value) {
      return folly::makeUnexpected(fmt::format("entry {} has a bad percent escape", index));
    }
    if (!headers.emplace(std::move(*name), std::move(*value)).second) {
      return folly::makeUnexpected(fmt::format("entry {} repeats a name", index));
    }
  }
  if (auto errors = otlpHeaderErrors(headers); !errors.empty()) {
    return folly::makeUnexpected(errors.front());
  }
  return headers;
}

std::pair<int64_t, std::string_view> otlpSeverity(folly::LogLevel level) {
  using folly::LogLevel;
  if (level >= LogLevel::CRITICAL) {
    return {21, "FATAL"};
  }
  if (level >= LogLevel::ERR) {
    return {17, "ERROR"};
  }
  if (level >= LogLevel::WARN) {
    return {13, "WARN"};
  }
  if (level >= LogLevel::INFO) {
    return {9, "INFO"};
  }
  // DEBUG4 (8) is the most severe debug number, and DBG0 the least verbose debug level.
  if (level >= LogLevel::DBG0) {
    return {8, "DEBUG"};
  }
  if (level >= LogLevel::DBG1) {
    return {7, "DEBUG"};
  }
  if (level >= LogLevel::DBG2) {
    return {6, "DEBUG"};
  }
  return {5, "DEBUG"};
}

std::string encodeOtlpLogRecord(const folly::LogMessage& message) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 512);
  admin::JsonWriter w(app);
  auto [severityNumber, severityText] = otlpSeverity(message.getLevel());
  w.beginObject();
  w.field("timeUnixNano", otlpUnixNanos(message.getTimestamp()));
  w.field("observedTimeUnixNano", otlpUnixNanos(std::chrono::system_clock::now()));
  w.field("severityNumber", severityNumber);
  w.field("severityText", severityText);
  w.key("body");
  w.beginObject();
  w.field("stringValue", otlpText(message.getMessage()));
  w.endObject();
  w.key("attributes");
  w.beginArray();
  writeOtlpStringAttribute(w, "code.filepath", otlpText(message.getFileName()));
  writeOtlpIntAttribute(w, "code.lineno", int64_t(message.getLineNumber()));
  if (!message.getFunctionName().empty()) {
    writeOtlpStringAttribute(w, "code.function", otlpText(message.getFunctionName()));
  }
  writeOtlpIntAttribute(w, "thread.id", int64_t(message.getThreadID()));
  if (const auto* category = message.getCategory()) {
    writeOtlpStringAttribute(w, "log.category", otlpText(category->getName()));
  }
  w.endArray();
  w.endObject();
  return toString(queue);
}

OtlpEnvelope otlpLogEnvelope(const OtlpLogResource& resource) {
  OtlpEnvelope envelope{
      .relayId = resource.relayId,
      .bootId = bootId(),
      .host = hostName(),
      .version = std::string(kVersion),
      .scope = std::string(kScope),
  };
  for (const auto& [name, value] : resource.vars) {
    envelope.attributes.emplace_back(name, value);
  }
  return envelope;
}

void setOtlpLogResource(OtlpLogResource resource) {
  auto envelope = otlpLogEnvelope(resource);
  auto locked = registry().wlock();
  locked->envelope = envelope;
  for (const auto& writer : locked->writers) {
    writer->setEnvelope(envelope);
  }
}

void shutdownOtlpLogHandlers() {
  auto locked = registry().wlock();
  for (const auto& writer : locked->writers) {
    writer->shutdown();
  }
  locked->writers.clear();
}

OtlpExportThreadScope::OtlpExportThreadScope() : previous_(tExportThread) {
  tExportThread = true;
}

OtlpExportThreadScope::~OtlpExportThreadScope() {
  tExportThread = previous_;
}

OtlpLogWriter::OtlpLogWriter(
    std::unique_ptr<OtlpLogExporter> exporter,
    OtlpLogWriterOptions options
)
    : options_(options), exporter_(std::move(exporter)) {
  setMaxBufferSize(options_.maxBufferSize);
}

OtlpLogWriter::~OtlpLogWriter() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  wake_.notify_all();
  // Stops folly's writer thread, then sends what is left from this thread.
  cleanup();
  OtlpExportThreadScope exportThread;
  closeExporter();
}

void OtlpLogWriter::writeMessage(std::string&& buffer, uint32_t flags) {
  if (!tExportThread) {
    folly::AsyncLogWriter::writeMessage(std::move(buffer), flags);
  }
}

void OtlpLogWriter::flush() {
  // folly flushes on FATAL; flushing from the writer thread would wait for itself.
  if (tExportThread) {
    return;
  }
  {
    std::lock_guard lock(mutex_);
    ++flushesWaiting_;
  }
  wake_.notify_all();
  folly::AsyncLogWriter::flush();
  std::lock_guard lock(mutex_);
  --flushesWaiting_;
}

void OtlpLogWriter::setEnvelope(OtlpEnvelope envelope) {
  {
    std::lock_guard lock(mutex_);
    envelope_ = std::move(envelope);
    envelopeChanged_ = true;
  }
  wake_.notify_all();
}

void OtlpLogWriter::shutdown() {
  flush();
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  wake_.notify_all();
  // A pass that sees stopping_ closes the connection.
  folly::AsyncLogWriter::flush();
}

void OtlpLogWriter::performIO(const std::vector<std::string>& records, size_t numDiscarded) {
  OtlpExportThreadScope exportThread;
  if (stopped_) {
    return;
  }
  lost_ += numDiscarded;
  // flush() adds empty entries to mark its place.
  std::vector<std::string_view> pending;
  for (const auto& record : records) {
    if (!record.empty()) {
      pending.push_back(record);
    }
  }
  if (!pending.empty() || lost_ > 0) {
    applyEnvelope();
    // A pass without messages sends one report-only batch.
    size_t next = 0;
    do {
      std::string report;
      std::vector<std::string_view> batch;
      uint64_t reported = lost_;
      if (reported > 0) {
        report = encodeDropReport(reported);
        batch.push_back(report);
        lost_ = 0;
      }
      while (batch.size() < options_.batchRecords && next < pending.size()) {
        batch.push_back(pending[next++]);
      }
      if (!sendBatch(batch)) {
        // The batch's messages and the losses its report counted go in the next report.
        lost_ += batch.size() - (reported > 0 ? 1 : 0) + reported;
        bool hurry;
        {
          std::lock_guard lock(mutex_);
          hurry = hurryLocked();
        }
        if (hurry) {
          lost_ += pending.size() - next;
          break;
        }
        if (next < pending.size()) {
          waitFor(backoff_.next());
        }
      }
    } while (next < pending.size());
    if (pending.size() < options_.batchRecords) {
      waitFor(options_.flushInterval);
    }
  }
  bool stopping;
  {
    std::lock_guard lock(mutex_);
    stopping = stopping_;
  }
  if (stopping) {
    closeExporter();
  }
}

void OtlpLogWriter::applyEnvelope() {
  std::optional<OtlpEnvelope> envelope;
  {
    std::unique_lock lock(mutex_);
    wake_.wait(lock, [&] { return envelope_.has_value() || hurryLocked(); });
    if (envelopeChanged_) {
      envelope = envelope_;
      envelopeChanged_ = false;
    }
  }
  if (envelope) {
    exporter_->setEnvelope(*envelope);
    envelopeApplied_ = true;
  } else if (!envelopeApplied_ && !exporter_->hasEnvelope()) {
    exporter_->setEnvelope(otlpLogEnvelope({}));
  }
}

bool OtlpLogWriter::sendBatch(const std::vector<std::string_view>& batch) {
  for (;;) {
    auto result = folly::coro::blockingWait(
        folly::coro::co_awaitTry(exporter_->send(batch, batch.size())),
        &evb_
    );
    if (result.hasException()) {
      return false;
    }
    if (result->status == OtlpExportStatus::Ok) {
      backoff_.reset();
      lost_ += result->rejected;
      return true;
    }
    if (result->status == OtlpExportStatus::Failed) {
      return false;
    }
    {
      std::lock_guard lock(mutex_);
      if (hurryLocked()) {
        return false;
      }
    }
    waitFor(backoff_.next(result->retryAfter));
  }
}

void OtlpLogWriter::waitFor(std::chrono::milliseconds delay) {
  std::unique_lock lock(mutex_);
  wake_.wait_for(lock, delay, [&] { return hurryLocked(); });
}

void OtlpLogWriter::closeExporter() {
  if (stopped_) {
    return;
  }
  stopped_ = true;
  exporter_->close();
  evb_.loop();
}

std::shared_ptr<folly::LogHandler> OtlpLogHandlerFactory::createHandler(const Options& options) {
  // sync_level would make the logging thread wait for the collector, and formatter is fixed.
  for (const char* name : {"sync_level", "formatter"}) {
    if (options.count(name)) {
      throw std::invalid_argument(fmt::format("the otlp handler does not take {}", name));
    }
  }
  OtlpWriterFactory writers;
  OtlpFormatterFactory formatters;
  return folly::StandardLogHandlerFactory::createHandler(getType(), &writers, &formatters, options);
}

} // namespace openmoq::moqx::logging
