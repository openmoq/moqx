/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/OtlpSink.h"

#include <algorithm>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/FileUtil.h>
#include <folly/IPAddress.h>
#include <folly/String.h>
#include <folly/coro/Result.h>
#include <folly/hash/SpookyHashV2.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/json/json.h>
#include <folly/logging/xlog.h>
#include <folly/portability/OpenSSL.h>
#include <folly/ssl/OpenSSLCertUtils.h>
#include <proxygen/lib/http/coro/client/CoroDNSResolver.h>
#include <proxygen/lib/http/coro/client/HTTPClient.h>
#include <proxygen/lib/http/coro/client/HTTPCoroSessionPool.h>

#include "admin/JsonWriter.h"
#include "config/PeerEndpoint.h"

#include "relay/SessionConfined.h"

namespace openmoq::moqx::logging {

namespace {

constexpr std::string_view kBodySuffix = "]}]}]}";
constexpr size_t kMaxResponseBody = 64 << 10;

// The relay-wide variables go on the resource, and the record's own fields carry the time
// and event. path_raw keeps the query, which can hold a token, so it is sent only when
// fields lists it.
constexpr std::string_view kNotAttributes[] =
    {"time", "msec", "event", "schema", "relay_id", "boot_id", "host", "moqx_version", "path_raw"};

std::string unixNanos(std::chrono::system_clock::time_point time) {
  return std::to_string(
      std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count()
  );
}

std::string
requestKey(std::string_view bootId, std::optional<uint64_t> session, uint64_t requestID) {
  return fmt::format("{}/{}/{}", bootId, session.value_or(0), requestID);
}

// Every line of one request shares a span. A request and the tx requests that name it as their
// parent share a trace.
void writeTraceIds(admin::JsonWriter& w, const AccessLogRecord& record, std::string_view bootId) {
  if (!record.session) {
    return;
  }
  std::string root;
  if (record.parentRequestID) {
    root = requestKey(bootId, record.parentSession, *record.parentRequestID);
  } else if (record.requestID) {
    root = requestKey(bootId, record.session->sessionId, *record.requestID);
  } else {
    return;
  }
  uint64_t high = 0;
  uint64_t low = 0;
  folly::hash::SpookyHashV2::Hash128(root.data(), root.size(), &high, &low);
  w.field("traceId", fmt::format("{:016x}{:016x}", high, low));
  if (record.requestID) {
    auto self = requestKey(bootId, record.session->sessionId, *record.requestID);
    w.field(
        "spanId",
        fmt::format("{:016x}", folly::hash::SpookyHashV2::Hash64(self.data(), self.size(), 0))
    );
  }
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
          // OTLP JSON must be UTF-8, and free text from a peer might not be.
          w.field(
              "stringValue",
              var.form == AccessLogTextForm::Escaped ? folly::backslashify(v, /*hex_style=*/true)
                                                     : std::string(v)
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

constexpr size_t kMaxCaFileBytes = 1024 * 1024;

folly::Expected<std::string, std::string> readCaFile(const std::string& path) {
  std::string pem;
  if (!folly::readFile(path.c_str(), pem, kMaxCaFileBytes + 1)) {
    return folly::makeUnexpected("cannot read ca_file '" + path + "'");
  }
  if (pem.size() > kMaxCaFileBytes) {
    return folly::makeUnexpected("ca_file '" + path + "' is larger than 1MB");
  }
  try {
    if (folly::ssl::OpenSSLCertUtils::readCertsFromBuffer(folly::StringPiece(pem)).empty()) {
      return folly::makeUnexpected("ca_file '" + path + "' holds no PEM certificate");
    }
  } catch (const std::exception&) {
    return folly::makeUnexpected("ca_file '" + path + "' holds a malformed certificate");
  }
  return folly::makeExpected<std::string>(std::move(pem));
}

// The URL's host without the brackets of an IPv6 literal.
std::string hostName(const proxygen::URL& url) {
  return std::string(config::stripIpv6Brackets(url.getHost()));
}

bool retryable(uint16_t status) {
  return status == 429 || status == 502 || status == 503 || status == 504;
}

} // namespace

struct OtlpSink::Response {
  uint16_t status{0};
  std::chrono::milliseconds retryAfter{0};
  // A 2xx body, or empty if it is longer than kMaxResponseBody. The reader drains every body,
  // so the connection stays usable.
  std::string body;
  size_t bodyLength{0};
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
      if (std::find(vars.begin(), vars.end(), var) != vars.end()) {
        return folly::makeUnexpected("duplicate field '" + name + "'");
      }
      vars.push_back(var);
    }
  }
  if (auto errors = otlpHeaderErrors(otlp.headers); !errors.empty()) {
    return folly::makeUnexpected("headers: " + errors.front());
  }
  std::string caPem;
  if (!otlp.caFile.empty()) {
    if (!url.isSecure()) {
      return folly::makeUnexpected(std::string("ca_file needs an https:// endpoint"));
    }
    auto pem = readCaFile(otlp.caFile);
    if (pem.hasError()) {
      return folly::makeUnexpected(std::move(pem.error()));
    }
    caPem = std::move(*pem);
  }
  return std::unique_ptr<OtlpSink>(new OtlpSink(
      std::move(options),
      std::move(relayInfo),
      std::move(url),
      otlp.timeout,
      std::move(vars),
      std::move(otlp.headers),
      std::move(caPem)
  ));
}

OtlpSink::OtlpSink(
    AccessLogSinkOptions options,
    std::shared_ptr<const AccessLogRelayInfo> relayInfo,
    proxygen::URL url,
    std::chrono::milliseconds timeout,
    std::vector<const AccessLogVar*> vars,
    OtlpHeaders headers,
    std::string caPem
)
    : AccessLogSink(std::move(options), std::move(relayInfo)), url_(std::move(url)),
      timeout_(timeout), vars_(std::move(vars)), headers_(std::move(headers)),
      caPem_(std::move(caPem)) {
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
  w.field("name", std::string_view("moqx.access"));
  w.field("version", relay.moqxVersion);
  w.endObject();
  w.key("logRecords");
  w.beginArray();
  bodyPrefix_ = toString(queue);
}

OtlpSink::~OtlpSink() = default;

size_t OtlpSink::addRecord(const AccessLogRecord& record, const AccessLogRenderContext& ctx) {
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
  writeTraceIds(w, record, relayInfo().bootId);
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
  return records_.back().size();
}

size_t OtlpSink::maxRecordsPerWrite() const {
  return std::max<size_t>(options().batchRecords, 1);
}

folly::coro::Task<AccessLogSinkWriteResult> OtlpSink::writePending() {
  auto count = std::min(records_.size(), maxRecordsPerWrite());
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
    // A pool that cannot open a connection may hold the collector's old address, so the next
    // write resolves the name again. A waiter gets Timeout when the address does not answer.
    auto* poolError =
        response.exception().get_exception<proxygen::coro::HTTPCoroSessionPool::Exception>();
    using PoolError = proxygen::coro::HTTPCoroSessionPool::Exception::Type;
    if (pool_ && poolError &&
        (poolError->type == PoolError::ConnectFailed || poolError->type == PoolError::Timeout)) {
      pool_->drain();
      pool_.reset();
    }
    written.status = AccessLogWriteStatus::Retry;
    co_return written;
  }
  if (response->status >= 200 && response->status < 300) {
    written.records = count;
    written.lost = std::min(rejectedRecords(response->body), count);
  } else if (retryable(response->status)) {
    written.status = AccessLogWriteStatus::Retry;
    written.retryAfter = response->retryAfter;
  } else {
    // The collector refuses the batch, so sending it again would fail again.
    written.status = AccessLogWriteStatus::Failed;
    written.records = count;
    written.lost = count;
  }
  records_.erase(records_.begin(), records_.begin() + written.records);
  co_return written;
}

folly::coro::Task<void> OtlpSink::makePool() {
  auto* evb = folly::EventBaseManager::get()->getExistingEventBase();
  XCHECK(evb);
  folly::SocketAddress address;
  auto ip = folly::IPAddress::tryFromString(hostName(url_));
  if (ip) {
    address = folly::SocketAddress(*ip, url_.getPort());
  } else {
    auto resolved =
        co_await proxygen::coro::CoroDNSResolver::resolveHost(evb, url_.getHost(), timeout_);
    address = std::move(resolved.primary);
    address.setPort(url_.getPort());
  }
  proxygen::coro::HTTPCoroSessionPool::PoolParams params;
  params.maxConnections = 1;
  params.connectTimeout = timeout_;
  auto connParams = proxygen::coro::HTTPCoroConnector::defaultConnectionParams();
  if (url_.isSecure()) {
    // HTTPClient::getConnParams() would load a CA file from a fixed path that Debian and Ubuntu
    // lack. SNI must be a host name, not an IP address.
    connParams.serverName = ip ? std::string() : url_.getHost();
    // Check the collector's certificate against the trust store and its name or IP.
    auto sslContext = proxygen::coro::HTTPCoroConnector::makeSSLContext(
        proxygen::coro::HTTPCoroConnector::defaultTLSParams()
    );
    // Each connection takes the context's verify mode and its expected name or IP.
    if (caPem_.empty()) {
      SSL_CTX_set_default_verify_paths(sslContext->getSSLCtx());
    } else {
      auto* store = SSL_CTX_get_cert_store(sslContext->getSSLCtx());
      for (const auto& cert :
           folly::ssl::OpenSSLCertUtils::readCertsFromBuffer(folly::StringPiece(caPem_))) {
        X509_STORE_add_cert(store, cert.get());
      }
    }
    auto* param = SSL_CTX_get0_param(sslContext->getSSLCtx());
    auto host = hostName(url_);
    if (!(ip ? X509_VERIFY_PARAM_set1_ip_asc(param, host.c_str())
             : X509_VERIFY_PARAM_set1_host(param, host.c_str(), host.size()))) {
      throw std::runtime_error("cannot set the expected certificate name '" + host + "'");
    }
    sslContext->authenticate(/*checkPeerCert=*/true, /*checkPeerName=*/false);
    connParams.sslContext = std::move(sslContext);
  }
  pool_ = std::make_unique<proxygen::coro::HTTPCoroSessionPool>(
      evb,
      address,
      params,
      connParams,
      proxygen::coro::HTTPClient::getSessionParams(timeout_)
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
        response.bodyLength += chunk.chainLength();
        auto buf = chunk.move();
        if (response.bodyLength > kMaxResponseBody) {
          response.body.clear();
        } else if (buf && response.status >= 200 && response.status < 300) {
          response.body += buf->to<std::string>();
        }
        return proxygen::coro::HTTPSourceReader::Continue;
      })
      .onError([&response](
                   proxygen::coro::HTTPSourceReader::ErrorContext,
                   const proxygen::coro::HTTPError& error
               ) {
        // Once the headers arrive, writePending() retries or drops by their status.
        if (!response.status) {
          throw std::runtime_error(error.msg);
        }
      });
  return reader;
}

// The coroutine keeps its arguments in named locals, because GCC 11 crashes on some
// temporaries in a co_await expression.
folly::coro::Task<OtlpSink::Response> OtlpSink::post(std::string body) {
  if (!pool_) {
    co_await makePool();
  }
  auto session = co_await pool_->getSessionWithReservation();
  Response response;
  auto reader = makeReader(response);
  proxygen::coro::HTTPClient::RequestHeaderMap headers(headers_.begin(), headers_.end());
  headers.emplace("Content-Type", "application/json");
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
