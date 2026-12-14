/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/OtlpSink.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

#include <folly/String.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Timeout.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/json/json.h>
#include <gtest/gtest.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace openmoq::moqx::logging {
namespace {

using namespace std::chrono_literals;

// A scripted response. A hung response does not answer until the client closes.
struct Reply {
  int status{200};
  std::string headers;
  std::string body;
  bool hang{false};
  // Closes the connection partway through the body.
  bool truncate{false};
};

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using CertPtr = std::unique_ptr<X509, decltype(&X509_free)>;

KeyPtr makeKey() {
  return KeyPtr(EVP_EC_gen("P-256"), EVP_PKEY_free);
}

// A certificate for `cn`, signed by issuer or self-signed. A CA certificate can sign others,
// and a server certificate names 127.0.0.1.
CertPtr makeCert(
    EVP_PKEY* key,
    std::string_view cn,
    bool ca,
    X509* issuer = nullptr,
    EVP_PKEY* issuerKey = nullptr
) {
  static std::atomic<long> serial{1};
  CertPtr cert(X509_new(), X509_free);
  X509_set_version(cert.get(), 2);
  ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial++);
  X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60);
  X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
  X509_set_pubkey(cert.get(), key);
  X509_NAME* name = X509_NAME_new();
  X509_NAME_add_entry_by_txt(
      name,
      "CN",
      MBSTRING_ASC,
      reinterpret_cast<const unsigned char*>(std::string(cn).c_str()),
      -1,
      -1,
      0
  );
  X509_set_subject_name(cert.get(), name);
  X509_NAME_free(name);
  X509_set_issuer_name(
      cert.get(),
      issuer ? X509_get_subject_name(issuer) : X509_get_subject_name(cert.get())
  );
  X509V3_CTX ctx;
  X509V3_set_ctx(&ctx, issuer ? issuer : cert.get(), cert.get(), nullptr, nullptr, 0);
  auto add = [&](int nid, const char* value) {
    X509_EXTENSION* ext = X509V3_EXT_nconf_nid(nullptr, &ctx, nid, value);
    EXPECT_NE(ext, nullptr);
    X509_add_ext(cert.get(), ext, -1);
    X509_EXTENSION_free(ext);
  };
  if (ca) {
    add(NID_basic_constraints, "critical,CA:TRUE");
    add(NID_key_usage, "critical,keyCertSign,cRLSign");
  } else {
    add(NID_subject_alt_name, "IP:127.0.0.1");
  }
  EXPECT_GT(X509_sign(cert.get(), issuerKey ? issuerKey : key, EVP_sha256()), 0);
  return cert;
}

std::string pem(X509* cert) {
  BIO* bio = BIO_new(BIO_s_mem());
  PEM_write_bio_X509(bio, cert);
  char* data = nullptr;
  long len = BIO_get_mem_data(bio, &data);
  std::string out(data, len);
  BIO_free(bio);
  return out;
}

// A CA, a server certificate for 127.0.0.1 that it signed, and the CA's PEM in a file.
class TestPki {
public:
  TestPki()
      : caKey_(makeKey()), caCert_(makeCert(caKey_.get(), "moqx test CA", true)),
        serverKey_(makeKey()),
        serverCert_(makeCert(serverKey_.get(), "127.0.0.1", false, caCert_.get(), caKey_.get())) {
    static std::atomic<int> counter{0};
    caFile_ = std::filesystem::temp_directory_path() /
              fmt::format("moqx_otlp_ca_{}_{}.pem", ::getpid(), counter++);
    std::ofstream(caFile_) << pem(caCert_.get());
  }
  ~TestPki() {
    std::error_code ec;
    std::filesystem::remove(caFile_, ec);
  }

  std::string caFile() const { return caFile_.string(); }

  // Owned by the caller.
  SSL_CTX* serverContext() const {
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    EXPECT_EQ(SSL_CTX_use_certificate(ctx, serverCert_.get()), 1);
    EXPECT_EQ(SSL_CTX_use_PrivateKey(ctx, serverKey_.get()), 1);
    return ctx;
  }

private:
  KeyPtr caKey_;
  CertPtr caCert_;
  KeyPtr serverKey_;
  CertPtr serverCert_;
  std::filesystem::path caFile_;
};

// An HTTP/1.1 server on 127.0.0.1 that records each request body and headers and answers
// from a script, then with 200. With a TLS context, it serves HTTPS.
class FakeCollector {
public:
  explicit FakeCollector(SSL_CTX* tls = nullptr) : tls_(tls) {
    listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(::listen(listenFd_, 4), 0);
    socklen_t len = sizeof(addr);
    ::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { serve(); });
  }

  ~FakeCollector() {
    stopping_ = true;
    ::shutdown(listenFd_, SHUT_RDWR);
    ::close(listenFd_);
    thread_.join();
    if (tls_) {
      SSL_CTX_free(tls_);
    }
  }

  std::string endpoint() const {
    return fmt::format("{}://127.0.0.1:{}/v1/logs", tls_ ? "https" : "http", port_);
  }

  void script(Reply reply) {
    std::lock_guard g(mutex_);
    script_.push_back(std::move(reply));
  }

  size_t connections() const { return connections_; }
  // TLS connections whose handshake failed.
  size_t handshakeFailures() {
    std::lock_guard g(mutex_);
    return handshakeFailures_;
  }
  // Waits up to limit for a failed handshake, which the server sees after the client gives up.
  bool waitForHandshakeFailure(std::chrono::milliseconds limit) {
    std::unique_lock g(mutex_);
    return handshakeFailed_.wait_for(g, limit, [&] { return handshakeFailures_ > 0; });
  }

  std::vector<folly::dynamic> requests() {
    std::lock_guard g(mutex_);
    return requests_;
  }

  // Each request's headers, keyed by the lowercase name.
  std::vector<std::map<std::string, std::string>> requestHeaders() {
    std::lock_guard g(mutex_);
    return requestHeaders_;
  }

private:
  struct Connection {
    int fd{-1};
    SSL* ssl{nullptr};
  };

  void serve() {
    while (!stopping_) {
      int fd = ::accept(listenFd_, nullptr, nullptr);
      if (fd < 0) {
        return;
      }
      connections_++;
      Connection conn{.fd = fd};
      if (tls_) {
        conn.ssl = SSL_new(tls_);
        SSL_set_fd(conn.ssl, fd);
        if (SSL_accept(conn.ssl) != 1) {
          {
            std::lock_guard g(mutex_);
            handshakeFailures_++;
          }
          handshakeFailed_.notify_all();
          SSL_free(conn.ssl);
          ::close(fd);
          continue;
        }
      }
      while (handleRequest(conn)) {
      }
      if (conn.ssl) {
        SSL_shutdown(conn.ssl);
        SSL_free(conn.ssl);
      }
      ::close(fd);
    }
  }

  // Returns false when the connection should close.
  bool handleRequest(Connection& conn) {
    std::string data;
    size_t headerEnd;
    while ((headerEnd = data.find("\r\n\r\n")) == std::string::npos) {
      if (!readMore(conn, data)) {
        return false;
      }
    }
    size_t contentLength = 0;
    std::map<std::string, std::string> headers;
    std::vector<std::string_view> lines;
    folly::split("\r\n", std::string_view(data).substr(0, headerEnd), lines);
    for (size_t i = 1; i < lines.size(); ++i) {
      auto colon = lines[i].find(':');
      if (colon == std::string_view::npos) {
        continue;
      }
      std::string name(lines[i].substr(0, colon));
      folly::toLowerAscii(name);
      auto value = folly::trimWhitespace(lines[i].substr(colon + 1)).str();
      if (name == "content-length") {
        contentLength = std::stoul(value);
      }
      headers[name] = value;
    }
    while (data.size() < headerEnd + 4 + contentLength) {
      if (!readMore(conn, data)) {
        return false;
      }
    }
    Reply reply;
    {
      std::lock_guard g(mutex_);
      requests_.push_back(folly::parseJson(data.substr(headerEnd + 4, contentLength)));
      requestHeaders_.push_back(std::move(headers));
      if (!script_.empty()) {
        reply = std::move(script_.front());
        script_.pop_front();
      }
    }
    if (reply.hang) {
      std::string rest;
      while (readMore(conn, rest)) {
      }
      return false;
    }
    auto response = fmt::format(
        "HTTP/1.1 {} X\r\nContent-Length: {}\r\n{}\r\n{}",
        reply.status,
        reply.body.size() + (reply.truncate ? 10 : 0),
        reply.headers,
        reply.body
    );
    auto sent = conn.ssl ? SSL_write(conn.ssl, response.data(), int(response.size()))
                         : ::send(conn.fd, response.data(), response.size(), MSG_NOSIGNAL);
    return !reply.truncate && sent == ssize_t(response.size());
  }

  static bool readMore(Connection& conn, std::string& data) {
    char buf[4096];
    auto n = conn.ssl ? SSL_read(conn.ssl, buf, sizeof(buf)) : ::recv(conn.fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      return false;
    }
    data.append(buf, n);
    return true;
  }

  SSL_CTX* tls_{nullptr};
  int listenFd_{-1};
  uint16_t port_{0};
  std::atomic<bool> stopping_{false};
  std::atomic<size_t> connections_{0};
  std::mutex mutex_;
  std::condition_variable handshakeFailed_;
  size_t handshakeFailures_{0};
  std::deque<Reply> script_;
  std::vector<folly::dynamic> requests_;
  std::vector<std::map<std::string, std::string>> requestHeaders_;
  std::thread thread_;
};

std::shared_ptr<const AccessLogRelayInfo> testRelayInfo() {
  static const auto relayInfo = std::make_shared<const AccessLogRelayInfo>(AccessLogRelayInfo{
      .relayId = "edge-1",
      .host = "host-a",
      .vars = {{"region", "us-east-1"}},
  });
  return relayInfo;
}

std::unique_ptr<AccessLogRecord> request(uint64_t bytes, AccessLogStatus status) {
  auto r = std::make_unique<AccessLogRecord>();
  r->event = AccessLogEvent::SUBSCRIBE;
  r->time = std::chrono::system_clock::now();
  r->status = status;
  r->bytes = bytes;
  r->reason = "caf\xc3\xa9\\";
  return r;
}

// Runs the sink's writes on an EventBase thread, as the access log does.
class OtlpSinkTest : public ::testing::Test {
protected:
  std::unique_ptr<OtlpSink> makeSink(OtlpSinkOptions otlp = {}, size_t batchRecords = 256) {
    return makeSinkFor(collector_, std::move(otlp), batchRecords);
  }

  std::unique_ptr<OtlpSink>
  makeSinkFor(FakeCollector& collector, OtlpSinkOptions otlp, size_t batchRecords = 256) {
    if (otlp.endpoint.empty()) {
      otlp.endpoint = collector.endpoint();
    }
    AccessLogSinkOptions options;
    options.name = "otlp";
    options.batchRecords = batchRecords;
    auto sink = OtlpSink::make(std::move(options), testRelayInfo(), std::move(otlp));
    EXPECT_TRUE(sink.hasValue());
    return std::move(*sink);
  }

  AccessLogWriteStatus flush(AccessLogSink& sink) {
    return folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), sink.flush())
    );
  }

  void close(AccessLogSink& sink) {
    folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), sink.close(0)));
  }

  FakeCollector collector_;
  folly::ScopedEventBaseThread evb_;
};

// The attribute's typed value, keyed by the value type, such as intValue.
folly::dynamic attribute(const folly::dynamic& attributes, std::string_view key) {
  for (const auto& attr : attributes) {
    if (attr["key"].asString() == key) {
      return attr["value"];
    }
  }
  return nullptr;
}

TEST_F(OtlpSinkTest, RecordsArriveAsOtlpLogRecordsWithTypedAttributes) {
  auto sink = makeSink();
  sink->append(*request(1234, AccessLogStatus::Error), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& resourceLogs = requests[0]["resourceLogs"][0];
  const auto& resource = resourceLogs["resource"]["attributes"];
  EXPECT_EQ(attribute(resource, "service.instance.id")["stringValue"], "edge-1");
  EXPECT_EQ(attribute(resource, "host.name")["stringValue"], "host-a");
  EXPECT_EQ(attribute(resource, "region")["stringValue"], "us-east-1");
  const auto& logRecords = resourceLogs["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(logRecords.size(), 1u);
  const auto& rec = logRecords[0];
  EXPECT_EQ(rec["eventName"], "SUBSCRIBE");
  EXPECT_EQ(rec["severityText"], "ERROR");
  EXPECT_EQ(rec["severityNumber"], 17);
  EXPECT_TRUE(rec["timeUnixNano"].isString());
  EXPECT_EQ(attribute(rec["attributes"], "bytes")["intValue"], "1234");
  EXPECT_EQ(attribute(rec["attributes"], "seq")["intValue"], "1");
  // Free text prints a backslash and bytes outside printable ASCII as \xHH.
  EXPECT_EQ(attribute(rec["attributes"], "reason")["stringValue"], "caf\\xc3\\xa9\\x5c");
  // Relay-wide values are on the resource only.
  EXPECT_TRUE(attribute(rec["attributes"], "relay_id").isNull());
  EXPECT_TRUE(attribute(rec["attributes"], "time").isNull());
  EXPECT_EQ(resourceLogs["scopeLogs"][0]["scope"]["name"], "moqx.access");
  close(*sink);
}

TEST_F(OtlpSinkTest, ThePathWithItsQueryIsSentOnlyWhenListed) {
  auto session = std::make_shared<AccessLogSessionInfo>();
  session->path = "/moq";
  session->pathRaw = "/moq?token=secret";
  auto withPath = [&] {
    auto r = request(1, AccessLogStatus::Ok);
    r->session = session;
    return r;
  };
  auto byDefault = makeSink();
  byDefault->append(*withPath(), 0);
  flush(*byDefault);
  close(*byDefault);
  auto listed = makeSink(OtlpSinkOptions{.fields = {"path_raw"}});
  listed->append(*withPath(), 0);
  flush(*listed);
  close(*listed);

  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 2u);
  const auto& defaults =
      requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(attribute(defaults, "path")["stringValue"], "/moq");
  EXPECT_TRUE(attribute(defaults, "path_raw").isNull());
  const auto& selected =
      requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(attribute(selected, "path_raw")["stringValue"], "/moq?token=secret");
}

TEST_F(OtlpSinkTest, TheSessionUidIsSentOnlyWhenListed) {
  auto session = std::make_shared<AccessLogSessionInfo>();
  session->sessionId = 5;
  session->sessionUid = "0123456789abcdef";
  auto withUid = [&] {
    auto r = request(1, AccessLogStatus::Ok);
    r->session = session;
    return r;
  };
  auto byDefault = makeSink();
  byDefault->append(*withUid(), 0);
  flush(*byDefault);
  close(*byDefault);
  auto listed = makeSink(OtlpSinkOptions{.fields = {"session", "session_uid"}});
  listed->append(*withUid(), 0);
  flush(*listed);
  close(*listed);

  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 2u);
  const auto& defaults =
      requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(attribute(defaults, "session")["intValue"], "5");
  EXPECT_TRUE(attribute(defaults, "session_uid").isNull());
  const auto& selected =
      requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(attribute(selected, "session_uid")["stringValue"], "0123456789abcdef");
}

TEST_F(OtlpSinkTest, ARequestAndTheRequestsThatItCausedShareATrace) {
  auto downstream = std::make_shared<AccessLogSessionInfo>();
  downstream->sessionId = 17;
  auto upstream = std::make_shared<AccessLogSessionInfo>();
  upstream->sessionId = 3;
  auto line = [](std::shared_ptr<AccessLogSessionInfo> session, std::optional<uint64_t> id) {
    auto r = request(0, AccessLogStatus::Ok);
    r->session = std::move(session);
    r->requestID = id;
    return r;
  };
  auto rx = line(downstream, 4);
  auto tx = line(upstream, 12);
  tx->parentSession = 17;
  tx->parentRequestID = 4;
  auto rxEnd = line(downstream, 4);
  rxEnd->event = AccessLogEvent::UNSUBSCRIBE;
  auto unrelated = line(downstream, 6);
  auto txWithoutId = line(upstream, std::nullopt);
  txWithoutId->parentSession = 17;
  txWithoutId->parentRequestID = 4;
  auto withoutRequest = line(downstream, std::nullopt);

  auto sink = makeSink();
  for (const auto* r : {&rx, &tx, &rxEnd, &unrelated, &txWithoutId, &withoutRequest}) {
    sink->append(**r, 0);
  }
  flush(*sink);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& recs = requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(recs.size(), 6u);
  EXPECT_EQ(recs[0]["traceId"].asString().size(), 32u);
  EXPECT_EQ(recs[0]["spanId"].asString().size(), 16u);
  EXPECT_EQ(recs[1]["traceId"], recs[0]["traceId"]);
  EXPECT_NE(recs[1]["spanId"], recs[0]["spanId"]);
  EXPECT_EQ(recs[2]["spanId"], recs[0]["spanId"]);
  EXPECT_NE(recs[3]["traceId"], recs[0]["traceId"]);
  EXPECT_EQ(recs[4]["traceId"], recs[0]["traceId"]);
  EXPECT_EQ(recs[4].count("spanId"), 0u);
  EXPECT_EQ(recs[5].count("traceId"), 0u);
  close(*sink);
}

TEST_F(OtlpSinkTest, FieldsSelectTheAttributes) {
  auto sink = makeSink(OtlpSinkOptions{.fields = {"bytes"}});
  sink->append(*request(7, AccessLogStatus::Ok), 0);
  flush(*sink);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& attributes =
      requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  ASSERT_EQ(attributes.size(), 1u);
  EXPECT_EQ(attributes[0]["key"], "bytes");
  close(*sink);
}

TEST_F(OtlpSinkTest, AnUnknownFieldOrABadEndpointFails) {
  EXPECT_FALSE(OtlpSink::make(
                   {},
                   testRelayInfo(),
                   OtlpSinkOptions{.endpoint = "ftp://x/", .fields = {}}
  ).hasValue());
  EXPECT_FALSE(OtlpSink::make(
                   {},
                   testRelayInfo(),
                   OtlpSinkOptions{.endpoint = collector_.endpoint(), .fields = {"nope"}}
  )
                   .hasValue());
  EXPECT_FALSE(OtlpSink::make(
                   {},
                   testRelayInfo(),
                   OtlpSinkOptions{.endpoint = collector_.endpoint(), .fields = {"bytes", "bytes"}}
  )
                   .hasValue());
}

TEST_F(OtlpSinkTest, EachPostCarriesAtMostOneBatch) {
  auto sink = makeSink({}, /*batchRecords=*/2);
  for (int i = 0; i < 5; ++i) {
    sink->append(*request(i, AccessLogStatus::Ok), 0);
  }
  while (sink->hasPending()) {
    ASSERT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  }
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 3u);
  EXPECT_EQ(requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"].size(), 2u);
  EXPECT_EQ(requests[2]["resourceLogs"][0]["scopeLogs"][0]["logRecords"].size(), 1u);
  EXPECT_EQ(sink->stats().records, 5u);
  EXPECT_EQ(sink->stats().writeErrors, 0u);
  // The posts share one connection.
  EXPECT_EQ(collector_.connections(), 1u);
  close(*sink);
}

TEST_F(OtlpSinkTest, TooManyRequestsRetriesAfterRetryAfter) {
  collector_.script(Reply{.status = 429, .headers = "Retry-After: 3\r\n"});
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_TRUE(sink->hasPending());
  EXPECT_GT(sink->retryAt() - std::chrono::steady_clock::now(), 2s);
  close(*sink);
  // close() sent the record again.
  EXPECT_EQ(collector_.requests().size(), 2u);
  EXPECT_EQ(sink->stats().records, 1u);
}

TEST_F(OtlpSinkTest, ARefusedBatchIsDropped) {
  collector_.script(Reply{.status = 400});
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  sink->append(*request(2, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Failed);
  EXPECT_FALSE(sink->hasPending());
  EXPECT_EQ(sink->stats().dropped, 2u);
  EXPECT_EQ(sink->stats().writeErrors, 1u);
  close(*sink);
}

TEST_F(OtlpSinkTest, ARefusalWithATruncatedBodyIsStillDropped) {
  collector_.script(Reply{.status = 400, .body = "bad", .truncate = true});
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Failed);
  EXPECT_FALSE(sink->hasPending());
  EXPECT_EQ(sink->stats().dropped, 1u);
  close(*sink);
}

TEST_F(OtlpSinkTest, ACollectorNameThatDoesNotResolveRetries) {
  auto sink = makeSink(
      OtlpSinkOptions{.endpoint = "http://collector.invalid:4318/v1/logs", .timeout = 500ms}
  );
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  EXPECT_TRUE(sink->hasPending());
  // Every retry fails, so close() runs until its deadline.
  auto closeBy = [&]() -> folly::coro::Task<void> {
    co_await folly::coro::co_awaitTry(folly::coro::timeout(sink->close(0), 1s));
  };
  folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), closeBy()));
}

TEST_F(OtlpSinkTest, PartialSuccessCountsTheRejectedRecords) {
  collector_.script(Reply{.body = R"({"partialSuccess":{"rejectedLogRecords":"1"}})"});
  auto sink = makeSink();
  for (int i = 0; i < 3; ++i) {
    sink->append(*request(i, AccessLogStatus::Ok), 0);
  }
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  EXPECT_EQ(sink->stats().records, 2u);
  EXPECT_EQ(sink->stats().dropped, 1u);
  // The next record reports the loss.
  sink->append(*request(9, AccessLogStatus::Ok), 0);
  flush(*sink);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 2u);
  const auto& logRecords = requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(logRecords.size(), 2u);
  EXPECT_EQ(logRecords[0]["eventName"], "LOG_DROPPED");
  close(*sink);
}

TEST_F(OtlpSinkTest, AnOversizedResponseBodyIsNotParsed) {
  // Valid JSON that rejects one record, padded past the 64 KiB limit.
  collector_.script(
      Reply{.body = R"({"partialSuccess":{"rejectedLogRecords":"1"}})" + std::string(70 << 10, ' ')}
  );
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  EXPECT_EQ(sink->stats().records, 1u);
  EXPECT_EQ(sink->stats().dropped, 0u);
  close(*sink);
}

TEST_F(OtlpSinkTest, ARejectedLogDroppedRecordIsNotReplacedUntilAnotherRecordArrives) {
  for (int i = 0; i < 3; ++i) {
    collector_.script(Reply{.body = R"({"partialSuccess":{"rejectedLogRecords":"1"}})"});
  }
  auto sink = makeSink();
  // close() stores a LOG_DROPPED record for the queue's drops, and the collector rejects it.
  folly::coro::blockingWait(
      folly::coro::co_withExecutor(evb_.getEventBase(), sink->close(/*queueDropped=*/3))
  );
  ASSERT_EQ(collector_.requests().size(), 1u);
  EXPECT_EQ(sink->stats().dropped, 1u);
}

TEST_F(OtlpSinkTest, ACollectorThatDoesNotAnswerTimesOutAndRetries) {
  collector_.script(Reply{.hang = true});
  auto sink = makeSink(OtlpSinkOptions{.timeout = 200ms});
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  EXPECT_TRUE(sink->hasPending());
  close(*sink);
}

TEST_F(OtlpSinkTest, EveryPostCarriesTheConfiguredHeaders) {
  auto sink = makeSink(OtlpSinkOptions{
      .headers = {{"authorization", "Bearer abc"}, {"X-Scope-OrgID", "tenant-1"}},
  });
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  flush(*sink);
  sink->append(*request(2, AccessLogStatus::Ok), 0);
  flush(*sink);
  auto headers = collector_.requestHeaders();
  ASSERT_EQ(headers.size(), 2u);
  for (auto& h : headers) {
    EXPECT_EQ(h["authorization"], "Bearer abc");
    EXPECT_EQ(h["x-scope-orgid"], "tenant-1");
    EXPECT_EQ(h["content-type"], "application/json");
  }
  close(*sink);
}

TEST_F(OtlpSinkTest, ABadCaCertFails) {
  auto make = [&](OtlpSinkOptions otlp) {
    if (otlp.endpoint.empty()) {
      otlp.endpoint = collector_.endpoint();
    }
    return OtlpSink::make({}, testRelayInfo(), std::move(otlp));
  };
  TestPki pki;
  // A CA bundle needs https.
  EXPECT_TRUE(make(OtlpSinkOptions{.caCert = pki.caFile()}).hasError());
  auto missing = make(OtlpSinkOptions{
      .endpoint = "https://127.0.0.1:4318/v1/logs",
      .caCert = "/nonexistent/ca.pem",
  });
  ASSERT_TRUE(missing.hasError());
  EXPECT_NE(missing.error().find("/nonexistent/ca.pem"), std::string::npos);
  EXPECT_TRUE(make(OtlpSinkOptions{
                       .endpoint = "https://127.0.0.1:4318/v1/logs",
                       .caCert = pki.caFile(),
                   })
                  .hasValue());
}

TEST_F(OtlpSinkTest, AnHttpsCollectorIsVerifiedAgainstTheCaCert) {
  TestPki pki;
  FakeCollector https(pki.serverContext());
  auto sink = makeSinkFor(
      https,
      OtlpSinkOptions{.headers = {{"authorization", "Bearer abc"}}, .caCert = pki.caFile()}
  );
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  ASSERT_EQ(https.requests().size(), 1u);
  EXPECT_EQ(https.requestHeaders()[0]["authorization"], "Bearer abc");
  EXPECT_EQ(https.handshakeFailures(), 0u);
  close(*sink);
}

TEST_F(OtlpSinkTest, AnHttpsCollectorThatTheCaCertDidNotSignIsRefused) {
  TestPki pki;
  TestPki other;
  FakeCollector https(pki.serverContext());
  auto sink = makeSinkFor(https, OtlpSinkOptions{.timeout = 1s, .caCert = other.caFile()});
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_TRUE(sink->hasPending());
  EXPECT_TRUE(https.requests().empty());
  EXPECT_TRUE(https.waitForHandshakeFailure(5s));
  auto closeBy = [&]() -> folly::coro::Task<void> {
    co_await folly::coro::co_awaitTry(folly::coro::timeout(sink->close(0), 1s));
  };
  folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), closeBy()));
}

TEST_F(OtlpSinkTest, WithoutACaCertAnHttpsCollectorIsCheckedAgainstTheSystemTrustStore) {
  TestPki pki;
  FakeCollector https(pki.serverContext());
  auto sink = makeSinkFor(https, OtlpSinkOptions{.timeout = 1s});
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  // The client reached the handshake and refused the test CA's certificate.
  EXPECT_TRUE(https.waitForHandshakeFailure(5s));
  EXPECT_TRUE(https.requests().empty());
  auto closeBy = [&]() -> folly::coro::Task<void> {
    co_await folly::coro::co_awaitTry(folly::coro::timeout(sink->close(0), 1s));
  };
  folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), closeBy()));
}

} // namespace
} // namespace openmoq::moqx::logging
