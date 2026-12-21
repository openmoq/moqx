/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <folly/Expected.h>
#include <folly/Unit.h>
#include <folly/coro/Task.h>
#include <folly/ssl/OpenSSLPtrTypes.h>
#include <proxygen/lib/utils/URL.h>

#include "admin/JsonWriter.h"
#include "config/CaCertFile.h"
#include "logging/otlp/OtlpHeaders.h"

namespace proxygen::coro {
class HTTPCoroSessionPool;
class HTTPSourceReader;
} // namespace proxygen::coro

namespace openmoq::moqx::logging {

struct OtlpExporterOptions {
  // An OTLP/HTTP logs endpoint, such as http://collector:4318/v1/logs.
  std::string endpoint;
  // Time limit for one POST, including the connection.
  std::chrono::milliseconds timeout{5000};
  // Sent with every POST. The caller checks them with otlpHeaderErrors(); the values are never
  // logged.
  OtlpHeaders headers;
  // A PEM CA bundle that replaces the system trust store for an https endpoint.
  std::string caCert;
  // PEM files with the client certificate chain and private key for an https endpoint that asks
  // for one. Set both or neither.
  std::string clientCert;
  std::string clientKey;
  // How long exports fail before the exporter logs a warning.
  std::chrono::milliseconds warnAfter{60000};
};

// Marks the thread as doing export work while it lives. An OtlpLogWriter drops the messages
// that such a thread logs, so a failing export cannot feed itself.
class OtlpExportThreadScope {
public:
  OtlpExportThreadScope();
  ~OtlpExportThreadScope();
  OtlpExportThreadScope(const OtlpExportThreadScope&) = delete;
  OtlpExportThreadScope& operator=(const OtlpExportThreadScope&) = delete;

  // Marks the calling thread until it exits.
  static void markThread();
  static bool active();

private:
  bool previous_;
};

// The resource and scope of every record that one exporter sends.
struct OtlpEnvelope {
  // service.instance.id. Empty leaves it out.
  std::string relayId;
  std::string bootId;
  std::string host;
  std::string version;
  // Resource attributes after service.*, host.name and moqx.boot_id.
  std::vector<std::pair<std::string, std::string>> attributes;
  std::string scope;
};

enum class OtlpExportStatus {
  Ok,
  // The batch can be sent again: a timeout, a connection error or a 429, 502, 503 or 504.
  Retry,
  // The collector refused the batch, so sending it again would fail again.
  Failed,
};

struct OtlpExportResult {
  OtlpExportStatus status{OtlpExportStatus::Ok};
  // From Retry-After.
  std::chrono::milliseconds retryAfter{0};
  // Records that a partialSuccess response rejected, at most the batch size.
  size_t rejected{0};
};

// Sends batches of OTLP/HTTP JSON log records to one collector. Each POST carries one batch,
// with the envelope's resource and scope. Not thread-safe: one EventBase thread makes every
// call after make(). Exports that keep failing are logged, but not to an otlp log handler.
class OtlpLogExporter {
public:
  // Fails on an invalid endpoint, or a CA bundle or client certificate that does not load.
  static folly::Expected<std::unique_ptr<OtlpLogExporter>, std::string>
  make(OtlpExporterOptions options);
  ~OtlpLogExporter();

  const proxygen::URL& url() const { return url_; }
  void setEnvelope(const OtlpEnvelope& envelope);
  bool hasEnvelope() const { return !bodyPrefix_.empty(); }

  // Sends records[0, count), each a JSON LogRecord object. A cancelled send throws.
  template <typename Records>
  folly::coro::Task<OtlpExportResult> send(const Records& records, size_t count) {
    std::string body = bodyPrefix_;
    for (size_t i = 0; i < count; ++i) {
      if (i) {
        body.push_back(',');
      }
      body += records[i];
    }
    body += bodySuffix_;
    return sendBody(std::move(body), count);
  }

  void close();

private:
  struct Response;

  // Changes when a file is rewritten or replaced. Zero for a missing file.
  struct FileVersion {
    uint64_t inode{0};
    // The inode change time in seconds. Unlike the modification time, tools cannot set it.
    int64_t changed{0};
    std::filesystem::file_time_type modified{};
    bool operator==(const FileVersion&) const = default;
  };
  static FileVersion fileVersion(const std::string& path);

  OtlpLogExporter(
      OtlpExporterOptions options,
      proxygen::URL url,
      std::vector<folly::ssl::X509UniquePtr> caCerts
  );
  folly::coro::Task<OtlpExportResult> sendBody(std::string body, size_t count);
  std::pair<FileVersion, FileVersion> clientCertVersions() const;
  // On an error, clientCert_ stays as it was.
  folly::Expected<folly::Unit, std::string> loadClientCert();
  // Loads the client certificate again when its files changed, and closes the connection so that
  // the next one uses it. A pair that does not load leaves the current one in use.
  void refreshClientCert();
  folly::coro::Task<void> makePool();
  static proxygen::coro::HTTPSourceReader makeReader(Response& response);
  folly::coro::Task<Response> post(std::string body);
  void exportFailed(std::string_view error);
  void exportSucceeded();

  proxygen::URL url_;
  // The endpoint for log messages: a query can hold a token.
  std::string urlWithoutQuery_;
  OtlpExporterOptions options_;
  // Parsed once, and added to the trust store of each TLS context. Empty for the system store.
  std::vector<folly::ssl::X509UniquePtr> caCerts_;
  // Empty without a client certificate.
  config::CertKeyPair clientCert_;
  // Of the certificate and key files that clientCert_ came from.
  std::pair<FileVersion, FileVersion> clientCertVersions_;
  // The first failure since the last export that worked.
  std::optional<std::chrono::steady_clock::time_point> failingSince_;
  std::optional<std::chrono::steady_clock::time_point> warnedAt_;
  // The request body up to the log records array, and after it.
  std::string bodyPrefix_;
  std::string bodySuffix_;
  // Made by the first send whose name lookup succeeds. The pool reconnects to that address.
  std::unique_ptr<proxygen::coro::HTTPCoroSessionPool> pool_;
};

// Proto3 JSON encodings that a LogRecord uses.
std::string otlpUnixNanos(std::chrono::system_clock::time_point time);
// Text for an OTLP string, which must be UTF-8: valid UTF-8 is kept, and each other byte is
// written as \xHH.
std::string otlpText(std::string_view text);
void writeOtlpStringAttribute(admin::JsonWriter& w, std::string_view key, std::string_view value);
void writeOtlpIntAttribute(admin::JsonWriter& w, std::string_view key, int64_t value);

} // namespace openmoq::moqx::logging
