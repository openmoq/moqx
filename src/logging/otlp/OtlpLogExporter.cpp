/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogExporter.h"

#include <sys/stat.h>

#include <algorithm>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/IPAddress.h>
#include <folly/Unicode.h>
#include <folly/coro/Result.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/json/json.h>
#include <folly/logging/xlog.h>
#include <folly/portability/OpenSSL.h>
#include <proxygen/lib/http/coro/client/CoroDNSResolver.h>
#include <proxygen/lib/http/coro/client/HTTPClient.h>
#include <proxygen/lib/http/coro/client/HTTPCoroSessionPool.h>

#include "config/PeerEndpoint.h"

namespace openmoq::moqx::logging {

namespace {

constexpr size_t kMaxResponseBody = 64 << 10;
constexpr std::chrono::minutes kWarningInterval{1};

thread_local bool tExportThread = false;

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

// The URL's host without the brackets of an IPv6 literal.
std::string hostName(const proxygen::URL& url) {
  return std::string(config::stripIpv6Brackets(url.getHost()));
}

bool retryable(uint16_t status) {
  return status == 429 || status == 502 || status == 503 || status == 504;
}

folly::SSLContextPtr makeSSLContext() {
  return proxygen::coro::HTTPCoroConnector::makeSSLContext(
      proxygen::coro::HTTPCoroConnector::defaultTLSParams()
  );
}

// The context keeps its own references to the certificates and key.
void setClientCert(SSL_CTX* ctx, const config::CertKeyPair& pair) {
  bool ok = SSL_CTX_use_certificate(ctx, pair.certs.front().get()) == 1 &&
            SSL_CTX_use_PrivateKey(ctx, pair.key.get()) == 1;
  for (size_t i = 1; ok && i < pair.certs.size(); ++i) {
    ok = SSL_CTX_add1_chain_cert(ctx, pair.certs[i].get()) == 1;
  }
  if (!ok) {
    const auto* reason = ERR_reason_error_string(ERR_peek_last_error());
    auto error = fmt::format("OpenSSL refused the certificate: {}", reason ? reason : "unknown");
    ERR_clear_error();
    throw std::runtime_error(error);
  }
}

int64_t wholeSeconds(std::chrono::steady_clock::duration time) {
  return std::chrono::duration_cast<std::chrono::seconds>(time).count();
}

} // namespace

OtlpExportThreadScope::OtlpExportThreadScope() : previous_(tExportThread) {
  tExportThread = true;
}

OtlpExportThreadScope::~OtlpExportThreadScope() {
  tExportThread = previous_;
}

void OtlpExportThreadScope::markThread() {
  tExportThread = true;
}

bool OtlpExportThreadScope::active() {
  return tExportThread;
}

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
  std::vector<folly::ssl::X509UniquePtr> caCerts;
  if (!options.caCert.empty()) {
    if (!url.isSecure()) {
      return folly::makeUnexpected(std::string("ca_cert needs an https:// endpoint"));
    }
    auto certs = config::loadCaCertFile(options.caCert);
    if (certs.hasError()) {
      return folly::makeUnexpected("ca_cert: " + certs.error());
    }
    caCerts = std::move(*certs);
  }
  if (options.clientCert.empty() != options.clientKey.empty()) {
    return folly::makeUnexpected(std::string("client_cert and client_key must be set together"));
  }
  if (!options.clientCert.empty() && !url.isSecure()) {
    return folly::makeUnexpected(std::string("client_cert needs an https:// endpoint"));
  }
  std::unique_ptr<OtlpLogExporter> exporter(
      new OtlpLogExporter(std::move(options), std::move(url), std::move(caCerts))
  );
  if (auto loaded = exporter->loadClientCert(); loaded.hasError()) {
    return folly::makeUnexpected("client_cert: " + loaded.error());
  }
  return exporter;
}

OtlpLogExporter::OtlpLogExporter(
    OtlpExporterOptions options,
    proxygen::URL url,
    std::vector<folly::ssl::X509UniquePtr> caCerts
)
    : url_(std::move(url)),
      urlWithoutQuery_(
          fmt::format("{}://{}{}", url_.getScheme(), url_.getHostAndPort(), url_.getPath())
      ),
      options_(std::move(options)), caCerts_(std::move(caCerts)) {}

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
  if (!envelope.relayId.empty()) {
    writeOtlpStringAttribute(w, "service.instance.id", envelope.relayId);
  }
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

  // Closes what the prefix opened, from logRecords out.
  folly::IOBufQueue tail;
  folly::io::QueueAppender tailApp(&tail, 16);
  admin::JsonWriter closer(tailApp);
  closer.endArray();
  closer.endObject();
  closer.endArray();
  closer.endObject();
  closer.endArray();
  closer.endObject();
  bodySuffix_ = toString(tail);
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
    exportFailed(response.exception().what().toStdString());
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
    exportSucceeded();
    co_return result;
  }
  exportFailed(fmt::format("HTTP status {}", response->status));
  if (retryable(response->status)) {
    result.status = OtlpExportStatus::Retry;
    result.retryAfter = response->retryAfter;
  } else {
    result.status = OtlpExportStatus::Failed;
  }
  co_return result;
}

void OtlpLogExporter::exportFailed(std::string_view error) {
  const auto now = std::chrono::steady_clock::now();
  if (!failingSince_) {
    failingSince_ = now;
  }
  const auto failing = now - *failingSince_;
  if (failing < options_.warnAfter || (warnedAt_ && now - *warnedAt_ < kWarningInterval)) {
    return;
  }
  warnedAt_ = now;
  OtlpExportThreadScope notToOtlp;
  XLOG(WARN) << "OTLP exports to " << urlWithoutQuery_ << " have failed for "
             << wholeSeconds(failing) << " s: " << error;
}

void OtlpLogExporter::exportSucceeded() {
  if (failingSince_ && warnedAt_ && *warnedAt_ >= *failingSince_) {
    OtlpExportThreadScope notToOtlp;
    XLOG(INFO) << "OTLP exports to " << urlWithoutQuery_ << " work again after "
               << wholeSeconds(std::chrono::steady_clock::now() - *failingSince_) << " s";
  }
  failingSince_.reset();
}

OtlpLogExporter::FileVersion OtlpLogExporter::fileVersion(const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    return {};
  }
  std::error_code ec;
  return {
      .inode = uint64_t(st.st_ino),
      .changed = int64_t(st.st_ctime),
      .modified = std::filesystem::last_write_time(path, ec),
  };
}

std::pair<OtlpLogExporter::FileVersion, OtlpLogExporter::FileVersion>
OtlpLogExporter::clientCertVersions() const {
  return {fileVersion(options_.clientCert), fileVersion(options_.clientKey)};
}

folly::Expected<folly::Unit, std::string> OtlpLogExporter::loadClientCert() {
  if (options_.clientCert.empty()) {
    return folly::unit;
  }
  // Read before the files, so that a change during the load is seen by the next check.
  auto versions = clientCertVersions();
  auto loaded = config::loadCertKeyFiles(options_.clientCert, options_.clientKey);
  if (loaded.hasError()) {
    return folly::makeUnexpected(std::move(loaded.error()));
  }
  // OpenSSL can refuse a pair that parses, such as one with a short key.
  try {
    setClientCert(makeSSLContext()->getSSLCtx(), *loaded);
  } catch (const std::exception& e) {
    return folly::makeUnexpected(fmt::format("'{}': {}", options_.clientCert, e.what()));
  }
  clientCert_ = std::move(*loaded);
  clientCertVersions_ = versions;
  return folly::unit;
}

void OtlpLogExporter::refreshClientCert() {
  if (options_.clientCert.empty() || clientCertVersions() == clientCertVersions_) {
    return;
  }
  if (auto loaded = loadClientCert(); loaded.hasError()) {
    OtlpExportThreadScope notToOtlp;
    XLOG_EVERY_MS(WARN, 60000) << "OTLP exports to " << urlWithoutQuery_
                               << " keep the previous client certificate: " << loaded.error();
    return;
  }
  close();
}

folly::coro::Task<void> OtlpLogExporter::makePool() {
  auto* evb = folly::EventBaseManager::get()->getExistingEventBase();
  XCHECK(evb);
  folly::SocketAddress address;
  auto ip = folly::IPAddress::tryFromString(hostName(url_));
  if (ip) {
    address = folly::SocketAddress(*ip, url_.getPort());
  } else {
    auto resolved = co_await proxygen::coro::CoroDNSResolver::resolveHost(
        evb,
        url_.getHost(),
        options_.timeout
    );
    address = std::move(resolved.primary);
    address.setPort(url_.getPort());
  }
  proxygen::coro::HTTPCoroSessionPool::PoolParams params;
  params.maxConnections = 1;
  params.connectTimeout = options_.timeout;
  auto connParams = proxygen::coro::HTTPCoroConnector::defaultConnectionParams();
  if (url_.isSecure()) {
    // HTTPClient::getConnParams() would load a CA file from a fixed path that Debian and Ubuntu
    // lack. SNI must be a host name, not an IP address.
    connParams.serverName = ip ? std::string() : url_.getHost();
    // Check the collector's certificate against the trust store and its name or IP.
    auto sslContext = makeSSLContext();
    // Each connection takes the context's verify mode and its expected name or IP.
    if (caCerts_.empty()) {
      SSL_CTX_set_default_verify_paths(sslContext->getSSLCtx());
    } else {
      auto* store = SSL_CTX_get_cert_store(sslContext->getSSLCtx());
      for (const auto& cert : caCerts_) {
        X509_STORE_add_cert(store, cert.get());
      }
    }
    if (clientCert_.key) {
      setClientCert(sslContext->getSSLCtx(), clientCert_);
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
      proxygen::coro::HTTPClient::getSessionParams(options_.timeout)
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
  refreshClientCert();
  if (!pool_) {
    co_await makePool();
  }
  auto session = co_await pool_->getSessionWithReservation();
  Response response;
  auto reader = makeReader(response);
  proxygen::coro::HTTPClient::RequestHeaderMap headers(
      options_.headers.begin(),
      options_.headers.end()
  );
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
      options_.timeout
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
