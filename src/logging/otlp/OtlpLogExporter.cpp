/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogExporter.h"

#include <algorithm>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/FileUtil.h>
#include <folly/IPAddress.h>
#include <folly/Unicode.h>
#include <folly/coro/Result.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/json/json.h>
#include <folly/logging/xlog.h>
#include <folly/portability/OpenSSL.h>
#include <folly/ssl/OpenSSLCertUtils.h>
#include <proxygen/lib/http/coro/client/CoroDNSResolver.h>
#include <proxygen/lib/http/coro/client/HTTPClient.h>
#include <proxygen/lib/http/coro/client/HTTPCoroSessionPool.h>

#include "config/PeerEndpoint.h"

namespace openmoq::moqx::logging {

namespace {

constexpr size_t kMaxResponseBody = 64 << 10;
constexpr size_t kMaxCaFileBytes = 1024 * 1024;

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

std::string otlpUnixNanos(std::chrono::system_clock::time_point time) {
  return std::to_string(
      std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count()
  );
}

std::string otlpText(std::string_view text) {
  if (std::all_of(text.begin(), text.end(), [](unsigned char c) { return c < 0x80; })) {
    return std::string(text);
  }
  std::string out;
  out.reserve(text.size());
  const auto* p = reinterpret_cast<const unsigned char*>(text.data());
  const auto* end = p + text.size();
  while (p < end) {
    const auto* start = p;
    // On an invalid sequence, steps over one byte. A valid multi-byte sequence takes more.
    folly::utf8ToCodePoint(p, end, /*skipOnError=*/true);
    if (p - start == 1 && *start >= 0x80) {
      fmt::format_to(std::back_inserter(out), "\\x{:02x}", *start);
    } else {
      out.append(reinterpret_cast<const char*>(start), p - start);
    }
  }
  return out;
}

void writeOtlpStringAttribute(admin::JsonWriter& w, std::string_view key, std::string_view value) {
  w.beginObject();
  w.field("key", key);
  w.key("value");
  w.beginObject();
  w.field("stringValue", value);
  w.endObject();
  w.endObject();
}

void writeOtlpIntAttribute(admin::JsonWriter& w, std::string_view key, int64_t value) {
  w.beginObject();
  w.field("key", key);
  w.key("value");
  w.beginObject();
  // Proto3 JSON carries 64-bit integers as strings.
  w.field("intValue", std::to_string(value));
  w.endObject();
  w.endObject();
}

struct OtlpLogExporter::Response {
  uint16_t status{0};
  std::chrono::milliseconds retryAfter{0};
  // A 2xx body, or empty if it is longer than kMaxResponseBody. The reader drains every body,
  // so the connection stays usable.
  std::string body;
  size_t bodyLength{0};
};

folly::Expected<std::unique_ptr<OtlpLogExporter>, std::string>
OtlpLogExporter::make(OtlpExporterOptions options) {
  proxygen::URL url(options.endpoint);
  if (!url.isValid() || !url.hasHost() ||
      (url.getScheme() != "http" && url.getScheme() != "https")) {
    return folly::makeUnexpected("invalid OTLP endpoint '" + options.endpoint + "'");
  }
  if (auto errors = otlpHeaderErrors(options.headers); !errors.empty()) {
    return folly::makeUnexpected("headers: " + errors.front());
  }
  std::string caPem;
  if (!options.caFile.empty()) {
    if (!url.isSecure()) {
      return folly::makeUnexpected(std::string("ca_file needs an https:// endpoint"));
    }
    auto pem = readCaFile(options.caFile);
    if (pem.hasError()) {
      return folly::makeUnexpected(std::move(pem.error()));
    }
    caPem = std::move(*pem);
  }
  return std::unique_ptr<OtlpLogExporter>(
      new OtlpLogExporter(std::move(options), std::move(url), std::move(caPem))
  );
}

OtlpLogExporter::OtlpLogExporter(OtlpExporterOptions options, proxygen::URL url, std::string caPem)
    : url_(std::move(url)), timeout_(options.timeout), headers_(std::move(options.headers)),
      caPem_(std::move(caPem)) {}

OtlpLogExporter::~OtlpLogExporter() = default;

void OtlpLogExporter::setEnvelope(const OtlpEnvelope& envelope) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 512);
  admin::JsonWriter w(app);
  w.beginObject();
  w.key("resourceLogs");
  w.beginArray();
  w.beginObject();
  w.key("resource");
  w.beginObject();
  w.key("attributes");
  w.beginArray();
  writeOtlpStringAttribute(w, "service.name", "moqx");
  writeOtlpStringAttribute(w, "service.instance.id", envelope.relayId);
  writeOtlpStringAttribute(w, "service.version", envelope.version);
  writeOtlpStringAttribute(w, "host.name", envelope.host);
  writeOtlpStringAttribute(w, "moqx.boot_id", envelope.bootId);
  for (const auto& [name, value] : envelope.attributes) {
    writeOtlpStringAttribute(w, name, value);
  }
  w.endArray();
  w.endObject();
  w.key("scopeLogs");
  w.beginArray();
  w.beginObject();
  w.key("scope");
  w.beginObject();
  w.field("name", envelope.scope);
  w.field("version", envelope.version);
  w.endObject();
  w.key("logRecords");
  w.beginArray();
  bodyPrefix_ = toString(queue);
}

folly::coro::Task<OtlpExportResult> OtlpLogExporter::sendBody(std::string body, size_t count) {
  auto response = co_await folly::coro::co_awaitTry(post(std::move(body)));
  OtlpExportResult result;
  if (response.hasException()) {
    const auto& token = co_await folly::coro::co_current_cancellation_token;
    if (token.isCancellationRequested()) {
      co_yield folly::coro::co_error(std::move(response.exception()));
    }
    XLOG(DBG2) << "OTLP export to " << url_.getUrl() << " failed: " << response.exception().what();
    // A pool that cannot open a connection may hold the collector's old address, so the next
    // send resolves the name again. A waiter gets Timeout when the address does not answer.
    auto* poolError =
        response.exception().get_exception<proxygen::coro::HTTPCoroSessionPool::Exception>();
    using PoolError = proxygen::coro::HTTPCoroSessionPool::Exception::Type;
    if (pool_ && poolError &&
        (poolError->type == PoolError::ConnectFailed || poolError->type == PoolError::Timeout)) {
      pool_->drain();
      pool_.reset();
    }
    result.status = OtlpExportStatus::Retry;
    co_return result;
  }
  if (response->status >= 200 && response->status < 300) {
    result.rejected = std::min(rejectedRecords(response->body), count);
  } else if (retryable(response->status)) {
    result.status = OtlpExportStatus::Retry;
    result.retryAfter = response->retryAfter;
  } else {
    result.status = OtlpExportStatus::Failed;
  }
  co_return result;
}

folly::coro::Task<void> OtlpLogExporter::makePool() {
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

proxygen::coro::HTTPSourceReader OtlpLogExporter::makeReader(Response& response) {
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
        // Once the headers arrive, sendBody() decides by their status.
        if (!response.status) {
          throw std::runtime_error(error.msg);
        }
      });
  return reader;
}

// The coroutine keeps its arguments in named locals, because GCC 11 crashes on some
// temporaries in a co_await expression.
folly::coro::Task<OtlpLogExporter::Response> OtlpLogExporter::post(std::string body) {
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

void OtlpLogExporter::close() {
  if (pool_) {
    pool_->drain();
    pool_.reset();
  }
}

} // namespace openmoq::moqx::logging
