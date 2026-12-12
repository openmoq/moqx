/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogHandler.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/Indestructible.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/Synchronized.h>
#include <folly/coro/Result.h>
#include <folly/io/async/AsyncTimeout.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/xlog.h>

#include "admin/JsonWriter.h"
#include "logging/ProcessInfo.h"
#include "moqx/Version.h"

namespace openmoq::moqx::logging {

namespace {

constexpr size_t kMaxQueuedBytes = 64 << 20;
constexpr std::chrono::milliseconds kMinRetry{1000};
constexpr std::chrono::milliseconds kMaxRetry{30000};
constexpr std::chrono::milliseconds kFlushLimit{2000};
constexpr std::chrono::milliseconds kPoll{5};
constexpr std::string_view kScope = "moqx.log";
constexpr std::string_view kCategory = "moqx.logging.otlp";

// Set on export threads. The messages that their own work logs, such as the HTTP client's, are
// not sent, so a failing export cannot feed itself.
thread_local bool tExportThread = false;

// The handlers that the factory made, and the envelope once the config is loaded. Locked only
// when a handler is made, started or shut down.
struct Registry {
  std::optional<OtlpEnvelope> envelope;
  // Strong refs until shutdownOtlpLogHandlers(), so a logging config update never destroys a
  // handler while it holds LoggerDB's locks: the destructor waits for the export thread, which
  // can need them.
  std::vector<std::shared_ptr<OtlpLogHandler>> handlers;
};

folly::Synchronized<Registry>& registry() {
  static folly::Indestructible<folly::Synchronized<Registry>> instance;
  return *instance;
}

// The length of the UTF-8 sequence at s[i], or 0 if it is not valid UTF-8.
size_t utf8Length(std::string_view s, size_t i) {
  auto c = static_cast<unsigned char>(s[i]);
  if (c < 0x80) {
    return 1;
  }
  size_t n;
  uint32_t min;
  if ((c & 0xe0) == 0xc0) {
    n = 2;
    min = 0x80;
  } else if ((c & 0xf0) == 0xe0) {
    n = 3;
    min = 0x800;
  } else if ((c & 0xf8) == 0xf0) {
    n = 4;
    min = 0x10000;
  } else {
    return 0;
  }
  if (i + n > s.size()) {
    return 0;
  }
  uint32_t cp = c & (0x7f >> n);
  for (size_t k = 1; k < n; ++k) {
    auto b = static_cast<unsigned char>(s[i + k]);
    if ((b & 0xc0) != 0x80) {
      return 0;
    }
    cp = (cp << 6) | (b & 0x3f);
  }
  if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
    return 0;
  }
  return n;
}

// OTLP JSON must be UTF-8. A byte that is not part of a UTF-8 sequence prints as \xHH.
std::string utf8Text(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (auto n = utf8Length(s, i)) {
      out.append(s.substr(i, n));
      i += n;
    } else {
      out += fmt::format("\\x{:02x}", static_cast<unsigned char>(s[i]));
      ++i;
    }
  }
  return out;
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

template <typename T>
folly::Expected<T, std::string> positive(const std::string& name, const std::string& value) {
  auto parsed = folly::tryTo<T>(value);
  if (!parsed || *parsed == 0) {
    return folly::makeUnexpected(name + " must be a positive integer");
  }
  return *parsed;
}

int hexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

std::optional<std::string> percentDecode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '%') {
      out.push_back(s[i]);
      continue;
    }
    if (i + 2 >= s.size()) {
      return std::nullopt;
    }
    int hi = hexValue(s[i + 1]);
    int lo = hexValue(s[i + 2]);
    if (hi < 0 || lo < 0) {
      return std::nullopt;
    }
    out.push_back(char(hi * 16 + lo));
    i += 2;
  }
  return out;
}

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
    auto name = percentDecode(folly::trimWhitespace(entry.substr(0, eq)));
    auto value = percentDecode(folly::trimWhitespace(entry.substr(eq + 1)));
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

folly::Expected<OtlpLogHandlerOptions, std::string>
parseOtlpLogHandlerOptions(const folly::LogHandlerFactory::Options& options, const GetEnv& getEnv) {
  OtlpLogHandlerOptions out;
  for (const auto& [name, value] : options) {
    if (name == "endpoint") {
      out.exporter.endpoint = value;
    } else if (name == "headers_env") {
      const char* text = getEnv(value.c_str());
      if (!text) {
        return folly::makeUnexpected("headers_env: " + value + " is not set");
      }
      auto headers = parseOtlpHeaderList(text);
      if (headers.hasError()) {
        return folly::makeUnexpected("headers_env: " + value + ": " + headers.error());
      }
      out.exporter.headers = std::move(*headers);
    } else if (name == "ca_file") {
      out.exporter.caFile = value;
    } else if (name == "timeout_ms") {
      auto ms = positive<uint32_t>(name, value);
      if (ms.hasError()) {
        return folly::makeUnexpected(ms.error());
      }
      out.exporter.timeout = std::chrono::milliseconds(*ms);
    } else if (name == "batch_records") {
      auto records = positive<uint32_t>(name, value);
      if (records.hasError()) {
        return folly::makeUnexpected(records.error());
      }
      out.batchRecords = *records;
    } else if (name == "flush_ms") {
      auto ms = positive<uint32_t>(name, value);
      if (ms.hasError()) {
        return folly::makeUnexpected(ms.error());
      }
      out.flushInterval = std::chrono::milliseconds(*ms);
    } else if (name == "queue_limit") {
      auto records = positive<uint32_t>(name, value);
      if (records.hasError()) {
        return folly::makeUnexpected(records.error());
      }
      out.queueLimit = *records;
    } else if (name == "level") {
      try {
        out.level = folly::stringToLogLevel(value);
      } catch (const std::exception&) {
        return folly::makeUnexpected("level: unknown log level '" + value + "'");
      }
    } else {
      return folly::makeUnexpected("unknown option '" + name + "'");
    }
  }
  if (out.exporter.endpoint.empty()) {
    return folly::makeUnexpected(std::string("endpoint is required"));
  }
  return out;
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
  w.field("stringValue", utf8Text(message.getMessage()));
  w.endObject();
  w.key("attributes");
  w.beginArray();
  writeOtlpStringAttribute(w, "code.filepath", utf8Text(message.getFileName()));
  writeOtlpIntAttribute(w, "code.lineno", int64_t(message.getLineNumber()));
  if (!message.getFunctionName().empty()) {
    writeOtlpStringAttribute(w, "code.function", utf8Text(message.getFunctionName()));
  }
  writeOtlpIntAttribute(w, "thread.id", int64_t(message.getThreadID()));
  if (const auto* category = message.getCategory()) {
    writeOtlpStringAttribute(w, "log.category", utf8Text(category->getName()));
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
  for (const auto& handler : locked->handlers) {
    handler->start(envelope);
  }
}

void shutdownOtlpLogHandlers() {
  auto locked = registry().wlock();
  auto envelope = locked->envelope ? *locked->envelope : otlpLogEnvelope({});
  for (const auto& handler : locked->handlers) {
    if (!handler->started() && handler->hasQueued()) {
      handler->start(envelope);
    }
    handler->shutdown();
  }
  locked->handlers.clear();
}

OtlpLogHandler::OtlpLogHandler(
    OtlpLogHandlerOptions options,
    std::unique_ptr<OtlpLogExporter> exporter,
    folly::LogHandlerConfig config
)
    : options_(std::move(options)), config_(std::move(config)), queue_(options_.queueLimit),
      exporter_(std::move(exporter)) {}

OtlpLogHandler::~OtlpLogHandler() {
  shutdown();
  // Runs the callbacks still queued on the thread, which see stopped_.
  thread_.reset();
}

void OtlpLogHandler::handleMessage(const folly::LogMessage& message, const folly::LogCategory*) {
  if (tExportThread || message.getLevel() < options_.level) {
    return;
  }
  auto record = encodeOtlpLogRecord(message);
  auto bytes = record.size();
  if (queuedBytes_.fetch_add(bytes, std::memory_order_relaxed) + bytes > kMaxQueuedBytes ||
      !queue_.write(std::move(record))) {
    queuedBytes_.fetch_sub(bytes, std::memory_order_relaxed);
    dropped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  // A full batch does not wait for the timer.
  if (size_t(queue_.sizeGuess()) == options_.batchRecords) {
    if (auto* evb = evb_.load(std::memory_order_acquire)) {
      evb->runInEventBaseThread([this] { kick(); });
    }
  }
}

void OtlpLogHandler::start(const OtlpEnvelope& envelope) {
  if (thread_) {
    return;
  }
  thread_ = std::make_unique<folly::ScopedEventBaseThread>("moqx-otlp-log");
  auto* evb = thread_->getEventBase();
  evb->runInEventBaseThreadAndWait([&] {
    tExportThread = true;
    exporter_->setEnvelope(envelope);
    timer_ = folly::AsyncTimeout::make(*evb, [this]() noexcept { onTimer(); });
    timer_->scheduleTimeout(options_.flushInterval);
  });
  evb_.store(evb, std::memory_order_release);
}

void OtlpLogHandler::onTimer() noexcept {
  kick();
  if (!stopped_) {
    timer_->scheduleTimeout(options_.flushInterval);
  }
}

void OtlpLogHandler::kick() {
  if (exporting_ || stopped_) {
    return;
  }
  exporting_ = true;
  folly::coro::co_withExecutor(
      evb_.load(std::memory_order_relaxed),
      folly::coro::co_withCancellation(cancel_.getToken(), exportLoop())
  )
      .start();
}

void OtlpLogHandler::fillPending() {
  if (!pending_.empty()) {
    return;
  }
  auto dropped = dropped_.load(std::memory_order_relaxed);
  if (dropped > reported_) {
    pendingReport_ = dropped - reported_;
    reported_ = dropped;
    pending_.push_back(encodeDropReport(pendingReport_));
  }
  std::string record;
  while (pending_.size() < options_.batchRecords && queue_.read(record)) {
    queuedBytes_.fetch_sub(record.size(), std::memory_order_relaxed);
    pending_.push_back(std::move(record));
  }
}

void OtlpLogHandler::losePending(size_t lost) {
  // A lost report is counted again by the next one.
  if (pendingReport_) {
    reported_ -= pendingReport_;
  }
  if (lost) {
    dropped_.fetch_add(lost, std::memory_order_relaxed);
  }
}

folly::coro::Task<void> OtlpLogHandler::exportLoop() {
  SCOPE_EXIT {
    exporting_ = false;
  };
  while (!stopped_) {
    // A flush does not wait for the retry delay.
    bool flushing = flushDone_ < flushRequested_;
    if (!flushing && std::chrono::steady_clock::now() < retryAt_) {
      co_return;
    }
    fillPending();
    if (pending_.empty()) {
      flushDone_ = flushRequested_;
      co_return;
    }
    auto count = pending_.size();
    auto result = co_await folly::coro::co_awaitTry(exporter_->send(pending_, count));
    if (result.hasException()) {
      // Cancelled by shutdown().
      co_return;
    }
    if (result->status == OtlpExportStatus::Ok) {
      retryDelay_ = {};
      retryAt_ = {};
      if (result->rejected) {
        dropped_.fetch_add(result->rejected, std::memory_order_relaxed);
      }
      pending_.clear();
      pendingReport_ = 0;
      continue;
    }
    if (result->status == OtlpExportStatus::Failed) {
      losePending(count - (pendingReport_ ? 1 : 0));
      pending_.clear();
      pendingReport_ = 0;
    }
    retryDelay_ = std::min(std::max({result->retryAfter, kMinRetry, retryDelay_ * 2}), kMaxRetry);
    retryAt_ = std::chrono::steady_clock::now() + retryDelay_;
    flushDone_ = flushRequested_;
    co_return;
  }
}

void OtlpLogHandler::flush() {
  auto* evb = evb_.load(std::memory_order_acquire);
  if (!evb || tExportThread) {
    return;
  }
  uint64_t target = 0;
  evb->runInEventBaseThreadAndWait([&] {
    target = ++flushRequested_;
    kick();
  });
  auto deadline = std::chrono::steady_clock::now() + kFlushLimit;
  for (;;) {
    bool done = false;
    evb->runInEventBaseThreadAndWait([&] { done = stopped_ || flushDone_ >= target; });
    if (done || std::chrono::steady_clock::now() >= deadline) {
      return;
    }
    std::this_thread::sleep_for(kPoll);
  }
}

void OtlpLogHandler::shutdown() {
  auto* evb = evb_.load(std::memory_order_acquire);
  if (!evb || shutDown_) {
    return;
  }
  shutDown_ = true;
  flush();
  evb->runInEventBaseThreadAndWait([this] {
    stopped_ = true;
    timer_.reset();
    cancel_.requestCancellation();
  });
  auto deadline = std::chrono::steady_clock::now() + kFlushLimit;
  for (bool idle = false; !idle && std::chrono::steady_clock::now() < deadline;) {
    evb->runInEventBaseThreadAndWait([&] { idle = !exporting_; });
    if (!idle) {
      std::this_thread::sleep_for(kPoll);
    }
  }
  evb->runInEventBaseThreadAndWait([this] { exporter_->close(); });
}

void OtlpLogHandler::runOnExportThread(const std::function<void()>& fn) {
  auto* evb = evb_.load(std::memory_order_acquire);
  XCHECK(evb);
  evb->runInEventBaseThreadAndWait(fn);
}

std::shared_ptr<folly::LogHandler> OtlpLogHandlerFactory::createHandler(const Options& options) {
  auto parsed = parseOtlpLogHandlerOptions(options);
  if (parsed.hasError()) {
    throw std::invalid_argument(parsed.error());
  }
  auto exporter = OtlpLogExporter::make(parsed->exporter);
  if (exporter.hasError()) {
    throw std::invalid_argument(exporter.error());
  }
  auto handler = std::make_shared<OtlpLogHandler>(
      std::move(*parsed),
      std::move(*exporter),
      folly::LogHandlerConfig(getType(), options)
  );
  auto locked = registry().wlock();
  locked->handlers.push_back(handler);
  if (locked->envelope) {
    handler->start(*locked->envelope);
  }
  return handler;
}

} // namespace openmoq::moqx::logging
