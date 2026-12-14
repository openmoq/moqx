/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogHandler.h"

#include <cstdlib>
#include <optional>
#include <stdexcept>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/Indestructible.h>
#include <folly/String.h>
#include <folly/Synchronized.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Result.h>
#include <folly/coro/Sleep.h>
#include <folly/coro/WithCancellation.h>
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
  // The access log's LOG_DROPPED record has the same event name and count attribute.
  w.field("eventName", std::string_view("LOG_DROPPED"));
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
  writeOtlpIntAttribute(w, "dropped", int64_t(count));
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

OtlpSender::OtlpSender(
    folly::EventBase& evb,
    std::unique_ptr<OtlpLogExporter> exporter,
    OtlpLogWriterOptions options
)
    : evb_(evb), exporter_(std::move(exporter)), options_(options) {}

folly::coro::Task<void>
OtlpSender::send(const std::vector<std::string>& records, size_t discarded) {
  evb_.dcheckIsInEventBaseThread();
  lost_ += discarded;
  if (closed_) {
    co_return;
  }
  if (!flushWaiting() && records.size() < options_.batchRecords) {
    // The next records gather in folly's other buffer meanwhile.
    co_await pause(options_.flushInterval);
  }
  if (!exporter_->hasEnvelope()) {
    co_await waitForEnvelope();
    if (!exporter_->hasEnvelope()) {
      exporter_->setEnvelope(otlpLogEnvelope({}));
    }
  }
  // flush() adds empty entries to mark its place.
  size_t next = 0;
  for (;;) {
    std::string report;
    std::vector<std::string_view> batch;
    const uint64_t reported = lost_;
    if (reported > 0) {
      report = encodeDropReport(reported);
      batch.push_back(report);
      lost_ = 0;
    }
    // The report does not count toward batchRecords, so each pass moves next forward.
    size_t messages = 0;
    for (; next < records.size() && messages < options_.batchRecords; ++next) {
      if (!records[next].empty()) {
        batch.push_back(records[next]);
        ++messages;
      }
    }
    if (batch.empty()) {
      break;
    }
    for (;;) {
      if (flushGaveUp_ && flushWaiting()) {
        lost_ += messages + reported;
        break;
      }
      auto result = co_await folly::coro::co_awaitTry(exporter_->send(batch, batch.size()));
      if (result.hasValue() && result->status == OtlpExportStatus::Ok) {
        lost_ += result->rejected;
        backoff_.reset();
        break;
      }
      const bool refused = result.hasValue() && result->status == OtlpExportStatus::Failed;
      if (flushWaiting() || !result.hasValue() || refused) {
        // A refused batch does not stop the others. One that timed out or could not connect
        // does, while the flush waits, so the flush takes about one timeout_ms.
        flushGaveUp_ = flushGaveUp_ || (flushWaiting() && !refused);
        lost_ += messages + reported;
        break;
      }
      co_await pause(backoff_.next(result->retryAfter));
    }
    if (next >= records.size()) {
      break;
    }
  }
}

void OtlpSender::setEnvelope(const OtlpEnvelope& envelope) {
  exporter_->setEnvelope(envelope);
  envelopeReady_.post();
}

void OtlpSender::addFlushWaiter() {
  ++flushWaiters_;
  wake_.requestCancellation();
  // coro::Baton is not cancellation-aware, so a flush posts it too.
  envelopeReady_.post();
}

void OtlpSender::removeFlushWaiter() {
  if (--flushWaiters_ == 0) {
    wake_ = folly::CancellationSource();
    flushGaveUp_ = false;
  }
}

void OtlpSender::close() {
  if (!closed_) {
    closed_ = true;
    exporter_->close();
  }
}

folly::coro::Task<void> OtlpSender::pause(std::chrono::milliseconds delay) {
  if (flushWaiting()) {
    co_return;
  }
  co_await folly::coro::co_awaitTry(
      folly::coro::co_withCancellation(wake_.getToken(), folly::coro::sleep(delay))
  );
}

folly::coro::Task<void> OtlpSender::waitForEnvelope() {
  if (!flushWaiting()) {
    co_await envelopeReady_;
  }
}

OtlpLogWriter::OtlpLogWriter(
    std::unique_ptr<OtlpLogExporter> exporter,
    OtlpLogWriterOptions options
)
    : thread_("moqx-otlp-log") {
  setMaxBufferSize(options.maxBufferSize);
  evb()->runInEventBaseThreadAndWait([&] {
    tExportThread = true;
    sender_ = std::make_unique<OtlpSender>(*evb(), std::move(exporter), options);
  });
}

OtlpLogWriter::~OtlpLogWriter() {
  shutdown();
  evb()->runInEventBaseThreadAndWait([this] { sender_.reset(); });
}

void OtlpLogWriter::writeMessage(std::string&& buffer, uint32_t flags) {
  if (!tExportThread) {
    folly::AsyncLogWriter::writeMessage(std::move(buffer), flags);
  }
}

void OtlpLogWriter::flush() {
  // Covers the export EventBase and folly's writer thread, which flush() would wait for.
  if (tExportThread) {
    return;
  }
  bool shutDown = false;
  evb()->runInEventBaseThreadAndWait([&] {
    shutDown = shutDown_;
    if (!shutDown) {
      sender_->addFlushWaiter();
    }
  });
  if (shutDown) {
    return;
  }
  folly::AsyncLogWriter::flush();
  evb()->runInEventBaseThreadAndWait([&] { sender_->removeFlushWaiter(); });
}

void OtlpLogWriter::setEnvelope(OtlpEnvelope envelope) {
  evb()->runInEventBaseThread([this, envelope = std::move(envelope)] {
    sender_->setEnvelope(envelope);
  });
}

void OtlpLogWriter::shutdown() {
  // The flush waiter is never removed.
  evb()->runInEventBaseThreadAndWait([&] {
    shutDown_ = true;
    sender_->addFlushWaiter();
  });
  // Stops folly's writer thread and sends what is left through performIO(). A second call sends
  // nothing, since the sender is closed by then.
  cleanup();
  evb()->runInEventBaseThreadAndWait([&] { sender_->close(); });
}

void OtlpLogWriter::performIO(const std::vector<std::string>& records, size_t numDiscarded) {
  OtlpExportThreadScope exportThread;
  folly::coro::blockingWait(
      folly::coro::co_withExecutor(evb(), sender_->send(records, numDiscarded))
  );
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
