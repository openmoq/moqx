/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <folly/Expected.h>
#include <folly/coro/Task.h>
#include <folly/ssl/OpenSSLPtrTypes.h>
#include <proxygen/lib/utils/URL.h>

#include "admin/JsonWriter.h"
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
// with the envelope's resource and scope. Not thread-safe: one thread at a time makes every call
// after make(), and every send runs on the same EventBase.
class OtlpLogExporter {
public:
  // Fails on an invalid endpoint, or a CA bundle that does not load.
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

  OtlpLogExporter(
      OtlpExporterOptions options,
      proxygen::URL url,
      std::vector<folly::ssl::X509UniquePtr> caCerts
  );
  folly::coro::Task<OtlpExportResult> sendBody(std::string body, size_t count);
  folly::coro::Task<void> makePool();
  static proxygen::coro::HTTPSourceReader makeReader(Response& response);
  folly::coro::Task<Response> post(std::string body);

  proxygen::URL url_;
  std::chrono::milliseconds timeout_;
  OtlpHeaders headers_;
  // Parsed once, and added to the trust store of each TLS context. Empty for the system store.
  std::vector<folly::ssl::X509UniquePtr> caCerts_;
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
