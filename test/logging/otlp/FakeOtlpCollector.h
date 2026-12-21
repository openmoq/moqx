/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <folly/String.h>
#include <folly/json/json.h>
#include <folly/ssl/OpenSSLCertUtils.h>
#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace openmoq::moqx::logging::test {

// A scripted response. A hung response does not answer until the client closes.
struct Reply {
  int status{200};
  std::string headers;
  std::string body;
  bool hang{false};
  // Closes the connection partway through the body.
  bool truncate{false};
  // Closes the connection after the response, as an idle timeout would.
  bool close{false};
};

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using CertPtr = std::unique_ptr<X509, decltype(&X509_free)>;

inline KeyPtr makeKey() {
  return KeyPtr(EVP_EC_gen("P-256"), EVP_PKEY_free);
}

// Too short for OpenSSL to use in TLS.
inline KeyPtr makeShortKey() {
  return KeyPtr(EVP_RSA_gen(512), EVP_PKEY_free);
}

// A certificate for `cn`, signed by issuer or self-signed. A CA certificate can sign others,
// and a server certificate names 127.0.0.1.
inline CertPtr makeCert(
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

// What `write` puts in a memory BIO.
template <typename Write> std::string bioText(Write write) {
  BIO* bio = BIO_new(BIO_s_mem());
  write(bio);
  char* data = nullptr;
  long len = BIO_get_mem_data(bio, &data);
  std::string out(data, len);
  BIO_free(bio);
  return out;
}

inline std::string pem(X509* cert) {
  return bioText([&](BIO* bio) { PEM_write_bio_X509(bio, cert); });
}

inline std::string pem(EVP_PKEY* key) {
  return bioText([&](BIO* bio) {
    PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
  });
}

// A CA and what it signed: a server certificate for 127.0.0.1, and a client certificate. The
// CA's and client's PEM are in files.
class TestPki {
public:
  TestPki()
      : caKey_(makeKey()), caCert_(makeCert(caKey_.get(), "moqx test CA", true)),
        serverKey_(makeKey()),
        serverCert_(makeCert(serverKey_.get(), "127.0.0.1", false, caCert_.get(), caKey_.get())) {
    static std::atomic<int> counter{0};
    dir_ = std::filesystem::temp_directory_path() /
           fmt::format("moqx_otlp_pki_{}_{}", ::getpid(), counter++);
    std::filesystem::create_directory(dir_);
    std::ofstream(caFile()) << pem(caCert_.get());
    issueClientCert("client-1");
  }
  ~TestPki() {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  std::string caFile() const { return dir_ / "ca.pem"; }
  std::string clientCertFile() const { return dir_ / "client.pem"; }
  std::string clientKeyFile() const { return dir_ / "client-key.pem"; }

  // Replaces the client's files with a key and a certificate for `cn`. The new files have a later
  // modification time, unless keepTime is set.
  void issueClientCert(std::string_view cn, KeyPtr key = makeKey(), bool keepTime = false) {
    auto cert = makeCert(key.get(), cn, false, caCert_.get(), caKey_.get());
    writeClientFile(clientCertFile(), pem(cert.get()), keepTime);
    writeClientFile(clientKeyFile(), pem(key.get()), keepTime);
  }
  void writeClientFile(const std::string& path, const std::string& text, bool keepTime = false) {
    const auto next = path + ".new";
    std::ofstream(next) << text;
    if (!keepTime) {
      fileTime_ += std::chrono::seconds(1);
    }
    std::filesystem::last_write_time(next, fileTime_);
    std::filesystem::rename(next, path);
  }

  // Owned by the caller. With requireClientCert, a client needs a certificate that the CA signed.
  SSL_CTX* serverContext(bool requireClientCert = false) const {
    SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
    EXPECT_EQ(SSL_CTX_use_certificate(ctx, serverCert_.get()), 1);
    EXPECT_EQ(SSL_CTX_use_PrivateKey(ctx, serverKey_.get()), 1);
    if (requireClientCert) {
      X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), caCert_.get());
      SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    }
    return ctx;
  }

private:
  KeyPtr caKey_;
  CertPtr caCert_;
  KeyPtr serverKey_;
  CertPtr serverCert_;
  std::filesystem::path dir_;
  std::filesystem::file_time_type fileTime_{std::filesystem::file_time_type::clock::now()};
};

// An HTTP/1.1 server on 127.0.0.1 that records each request body and headers and answers
// from a script, then with 200. With a TLS context, it serves HTTPS.
class FakeOtlpCollector {
public:
  explicit FakeOtlpCollector(SSL_CTX* tls = nullptr) : tls_(tls) {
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

  ~FakeOtlpCollector() {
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

  // The client certificate's CN on each TLS connection, or empty without one.
  std::vector<std::string> clientNames() {
    std::lock_guard g(mutex_);
    return clientNames_;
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
        std::lock_guard g(mutex_);
        clientNames_.push_back(clientName(conn.ssl));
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

  static std::string clientName(SSL* ssl) {
    CertPtr cert(SSL_get1_peer_certificate(ssl), X509_free);
    return cert ? folly::ssl::OpenSSLCertUtils::getCommonName(*cert).value_or("") : "";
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
    return !reply.truncate && !reply.close && sent == ssize_t(response.size());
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
  std::vector<std::string> clientNames_;
  std::vector<std::map<std::string, std::string>> requestHeaders_;
  std::thread thread_;
};

} // namespace openmoq::moqx::logging::test
