/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/OtlpSink.h"

#include <algorithm>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/coro/Result.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/json/json.h>
#include <folly/logging/xlog.h>
#include <proxygen/lib/http/coro/client/HTTPClient.h>
#include <proxygen/lib/http/coro/client/HTTPCoroSessionPool.h>

#include "admin/JsonWriter.h"

#include "relay/SessionConfined.h"

namespace openmoq::moqx::logging {

namespace {

constexpr std::string_view kBodySuffix = "]}]}]}";

// The relay-wide variables go on the resource, and the record's own fields carry the time
// and event.
constexpr std::string_view kNotAttributes[] =
    {"time", "msec", "event", "schema", "relay_id", "boot_id", "host", "moqx_version"};

std::string unixNanos(std::chrono::system_clock::time_point time) {
  return std::to_string(
      std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count()
  );
}

// OTLP JSON must be UTF-8, and free text from a peer might not be. Bytes above 0x7f print
// as \xHH.
std::string asciiText(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text) {
    if (c < 0x80) {
      out.push_back(char(c));
    } else {
      fmt::format_to(std::back_inserter(out), "\\x{:02x}", c);
    }
  }
  return out;
}

void writeStringAttribute(admin::JsonWriter& w, std::string_view key, std::string_view value) {
  w.beginObject();
  w.field("key", key);
  w.key("value");
  w.beginObject();
  w.field("stringValue", value);
  w.endObject();
  w.endObject();
}

void writeAttribute(
    admin::JsonWriter& w,
    const AccessLogVar& var,
    const AccessLogValue& value,
    const AccessLogRecord& record,
    const AccessLogRenderContext& ctx
) {
  w.beginObject();
  w.field("key", var.name);
  w.key("value");
  w.beginObject();
  std::visit(
      [&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, uint64_t>) {
          // Proto3 JSON carries 64-bit integers as strings.
          w.field("intValue", std::to_string(v));
        } else if constexpr (std::is_same_v<T, bool>) {
          w.field("boolValue", v);
        } else if constexpr (std::is_same_v<T, moxygen::AbsoluteLocation>) {
          w.field("stringValue", fmt::format("{}:{}", v.group, v.object));
        } else if constexpr (std::is_same_v<T, std::chrono::system_clock::time_point>) {
          std::string text;
          renderAccessLogVar(var, record, ctx, text);
          w.field("stringValue", text);
        } else if constexpr (!std::is_same_v<T, std::monostate>) {
          w.field(
              "stringValue",
              var.form == AccessLogTextForm::Escaped ? asciiText(v) : std::string_view(v)
          );
        }
      },
      value
  );
  w.endObject();
  w.endObject();
}

// The OpenTelemetry severity number and text.
std::pair<int64_t, std::string_view> severity(const AccessLogRecord& record) {
  if (record.event == AccessLogEvent::LOG_DROPPED) {
    return {13, "WARN"};
  }
  if (!record.status) {
    return {9, "INFO"};
  }
  switch (*record.status) {
  case AccessLogStatus::Ok:
    return {9, "INFO"};
  case AccessLogStatus::Rejected:
    return {13, "WARN"};
  case AccessLogStatus::Error:
  case AccessLogStatus::Aborted:
    return {17, "ERROR"};
  }
  return {9, "INFO"};
}

std::string toString(folly::IOBufQueue& queue) {
  auto buf = queue.move();
  return buf ? buf->to<std::string>() : std::string();
}

// The partialSuccess.rejectedLogRecords count in a response body, or 0.
size_t rejectedRecords(const std::string& body) {
  if (body.empty()) {
    return 0;
  }
  try {
    auto json = folly::parseJson(body);
    auto* partial = json.get_ptr("partialSuccess");
    auto* rejected = partial ? partial->get_ptr("rejectedLogRecords") : nullptr;
    if (!rejected) {
      return 0;
    }
    return rejected->isString() ? folly::to<size_t>(rejected->getString())
                                : size_t(rejected->asInt());
  } catch (const std::exception&) {
    return 0;
  }
}

proxygen::coro::HTTPClient::RequestHeaderMap jsonHeaders() {
  return {{"Content-Type", "application/json"}};
}

bool retryable(uint16_t status) {
  return status == 408 || status == 429 || status == 502 || status == 503 || status == 504;
}

} // namespace

struct OtlpSink::Response {
  uint16_t status{0};
  std::chrono::milliseconds retryAfter{0};
  std::string body;
};

folly::Expected<std::unique_ptr<OtlpSink>, std::string> OtlpSink::make(
    AccessLogSinkOptions options,
    std::shared_ptr<const AccessLogRelayInfo> relayInfo,
    OtlpSinkOptions otlp
) {
  proxygen::URL url(otlp.endpoint);
  if (!url.isValid() || !url.hasHost() ||
      (url.getScheme() != "http" && url.getScheme() != "https")) {
    return folly::makeUnexpected("invalid OTLP endpoint '" + otlp.endpoint + "'");
  }
  std::vector<const AccessLogVar*> vars;
  if (otlp.fields.empty()) {
    for (const auto& var : accessLogVars()) {
      if (std::find(std::begin(kNotAttributes), std::end(kNotAttributes), var.name) ==
          std::end(kNotAttributes)) {
        vars.push_back(&var);
      }
    }
  } else {
    for (const auto& name : otlp.fields) {
      const auto* var = findAccessLogVar(name);
      if (!var) {
        return folly::makeUnexpected("unknown field '" + name + "'");
      }
      vars.push_back(var);
    }
  }
  return std::unique_ptr<OtlpSink>(new OtlpSink(
      std::move(options),
      std::move(relayInfo),
      std::move(url),
      otlp.timeout,
      std::move(vars)
  ));
}

OtlpSink::OtlpSink(
    AccessLogSinkOptions options,
    std::shared_ptr<const AccessLogRelayInfo> relayInfo,
    proxygen::URL url,
    std::chrono::milliseconds timeout,
    std::vector<const AccessLogVar*> vars
)
    : AccessLogSink(std::move(options), std::move(relayInfo)), url_(std::move(url)),
      timeout_(timeout), vars_(std::move(vars)) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 512);
  admin::JsonWriter w(app);
  const auto& relay = AccessLogSink::relayInfo();
  w.beginObject();
  w.key("resourceLogs");
  w.beginArray();
  w.beginObject();
  w.key("resource");
  w.beginObject();
  w.key("attributes");
  w.beginArray();
  writeStringAttribute(w, "service.name", "moqx");
  writeStringAttribute(w, "service.instance.id", relay.relayId);
  writeStringAttribute(w, "service.version", relay.moqxVersion);
  writeStringAttribute(w, "host.name", relay.host);
  writeStringAttribute(w, "moqx.boot_id", relay.bootId);
  writeStringAttribute(w, "moqx.schema", kAccessLogSchema);
  for (const auto& [name, value] : relay.vars) {
    writeStringAttribute(w, name, value);
  }
  w.endArray();
  w.endObject();
  w.key("scopeLogs");
  w.beginArray();
  w.beginObject();
  w.key("scope");
  w.beginObject();
  w.field("name", "moqx.access");
  w.field("version", relay.moqxVersion);
  w.endObject();
  w.key("logRecords");
  w.beginArray();
  bodyPrefix_ = toString(queue);
}

OtlpSink::~OtlpSink() = default;

void OtlpSink::addRecord(const AccessLogRecord& record, const AccessLogRenderContext& ctx) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 1024);
  admin::JsonWriter w(app);
  auto [severityNumber, severityText] = severity(record);
  w.beginObject();
  w.field("timeUnixNano", unixNanos(record.time));
  w.field("observedTimeUnixNano", unixNanos(std::chrono::system_clock::now()));
  w.field("severityNumber", severityNumber);
  w.field("severityText", severityText);
  w.field("eventName", accessLogEventName(record.event));
  w.key("attributes");
  w.beginArray();
  for (const auto* var : vars_) {
    auto value = accessLogVarValue(*var, record, ctx);
    if (!std::holds_alternative<std::monostate>(value)) {
      writeAttribute(w, *var, value, record, ctx);
    }
  }
  w.endArray();
  w.endObject();
  records_.push_back(toString(queue));
}

folly::coro::Task<AccessLogSinkWriteResult> OtlpSink::writePending() {
  auto count = std::min(records_.size(), std::max<size_t>(options().batchRecords, 1));
  std::string body = bodyPrefix_;
  for (size_t i = 0; i < count; ++i) {
    if (i) {
      body.push_back(',');
    }
    body += records_[i];
  }
  body += kBodySuffix;

  auto response = co_await folly::coro::co_awaitTry(post(std::move(body)));
  AccessLogSinkWriteResult written;
  if (response.hasException()) {
    const auto& token = co_await folly::coro::co_current_cancellation_token;
    if (token.isCancellationRequested()) {
      co_yield folly::coro::co_error(std::move(response.exception()));
    }
    XLOG(DBG2) << "OTLP export to " << url_.getUrl() << " failed: " << response.exception().what();
    written.status = AccessLogWriteStatus::Retry;
    co_return written;
  }
  if (response->status >= 200 && response->status < 300) {
    written.rejected = std::min(rejectedRecords(response->body), count);
    written.records = count - written.rejected;
  } else if (retryable(response->status)) {
    written.status = AccessLogWriteStatus::Retry;
    written.retryAfter = response->retryAfter;
  } else {
    // The collector refuses the batch, so sending it again would fail again.
    written.status = AccessLogWriteStatus::Failed;
    written.rejected = count;
  }
  records_.erase(records_.begin(), records_.begin() + written.records + written.rejected);
  co_return written;
}

void OtlpSink::makePool() {
  auto* evb = folly::EventBaseManager::get()->getExistingEventBase();
  XCHECK(evb);
  proxygen::coro::HTTPCoroSessionPool::PoolParams params;
  params.maxConnections = 1;
  params.connectTimeout = timeout_;
  auto connParams = url_.isSecure() ? proxygen::coro::HTTPClient::getConnParams(
                                          proxygen::coro::HTTPClient::SecureTransportImpl::TLS,
                                          url_.getHost()
                                      )
                                    : proxygen::coro::HTTPCoroConnector::defaultConnectionParams();
  pool_ = std::make_unique<proxygen::coro::HTTPCoroSessionPool>(
      evb,
      url_.getHost(),
      url_.getPort(),
      params,
      connParams,
      proxygen::coro::HTTPClient::getSessionParams(timeout_),
      /*allowNameLookup=*/true
  );
}

proxygen::coro::HTTPSourceReader OtlpSink::makeReader(Response& response) {
  proxygen::coro::HTTPSourceReader reader;
  reader
      .onHeaders([&response](std::unique_ptr<proxygen::HTTPMessage> headers, bool isFinal, bool) {
        if (isFinal) {
          response.status = headers->getStatusCode();
          auto retryAfter =
              folly::tryTo<uint32_t>(headers->getHeaders().getSingleOrEmpty("Retry-After"));
          if (retryAfter) {
            response.retryAfter = std::chrono::seconds(*retryAfter);
          }
        }
        return proxygen::coro::HTTPSourceReader::Continue;
      })
      .onBody([&response](proxygen::coro::BufQueue chunk, bool) {
        if (auto buf = chunk.move()) {
          response.body += buf->to<std::string>();
        }
        return proxygen::coro::HTTPSourceReader::Continue;
      })
      .onError([](proxygen::coro::HTTPSourceReader::ErrorContext,
                  const proxygen::coro::HTTPError& error) { throw std::runtime_error(error.msg); });
  return reader;
}

// The coroutine keeps its arguments in named locals, because GCC 11 crashes on some
// temporaries in a co_await expression.
folly::coro::Task<OtlpSink::Response> OtlpSink::post(std::string body) {
  if (!pool_) {
    makePool();
  }
  auto session = co_await pool_->getSessionWithReservation();
  Response response;
  auto reader = makeReader(response);
  auto headers = jsonHeaders();
  std::optional<std::string> requestBody(std::move(body));
  co_await proxygen::coro::HTTPClient::request(
      std::move(session.session),
      std::move(session.reservation),
      proxygen::HTTPMethod::POST,
      url_,
      std::move(headers),
      std::move(reader),
      std::move(requestBody),
      timeout_
  );
  co_return response;
}

void OtlpSink::dropRecords(size_t first, size_t count) {
  records_.erase(records_.begin() + first, records_.begin() + first + count);
}

folly::coro::Task<void> OtlpSink::closeOutput() {
  records_.clear();
  if (pool_) {
    pool_->drain();
    pool_.reset();
  }
  co_return;
}

} // namespace openmoq::moqx::logging
