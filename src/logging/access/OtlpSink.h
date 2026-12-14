/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include <folly/Expected.h>
#include <folly/ssl/OpenSSLPtrTypes.h>
#include <proxygen/lib/utils/URL.h>

#include "logging/access/AccessLogSink.h"
#include "logging/otlp/OtlpHeaders.h"

namespace proxygen::coro {
class HTTPCoroSessionPool;
class HTTPSourceReader;
} // namespace proxygen::coro

namespace openmoq::moqx::logging {

struct OtlpSinkOptions {
  // An OTLP/HTTP logs endpoint, such as http://collector:4318/v1/logs.
  std::string endpoint;
  std::chrono::milliseconds timeout{5000};
  // Variable names to send. Empty sends every variable that applies to the record's class.
  std::vector<std::string> fields;
  // Sent with every POST. The config resolver checks them; the values are never logged.
  OtlpHeaders headers;
  // A PEM CA bundle that replaces the system trust store for an https endpoint.
  std::string caCert;
};

// Exports records as OpenTelemetry log records, in OTLP/HTTP JSON. Each POST carries up to
// one batch. Variables become typed attributes, and the relay's identity and vars become
// resource attributes.
class OtlpSink : public AccessLogSink {
public:
  // Fails on an invalid endpoint or field, or a CA bundle that does not load.
  static folly::Expected<std::unique_ptr<OtlpSink>, std::string> make(
      AccessLogSinkOptions options,
      std::shared_ptr<const AccessLogRelayInfo> relayInfo,
      OtlpSinkOptions otlp
  );
  ~OtlpSink() override;

protected:
  size_t addRecord(const AccessLogRecord& record, const AccessLogRenderContext& ctx) override;
  folly::coro::Task<AccessLogSinkWriteResult> writePending() override;
  size_t maxRecordsPerWrite() const override;
  void dropRecords(size_t first, size_t count) override;
  folly::coro::Task<void> closeOutput() override;

private:
  struct Response;

  OtlpSink(
      AccessLogSinkOptions options,
      std::shared_ptr<const AccessLogRelayInfo> relayInfo,
      proxygen::URL url,
      std::chrono::milliseconds timeout,
      std::vector<const AccessLogVar*> vars,
      OtlpHeaders headers,
      std::vector<folly::ssl::X509UniquePtr> caCerts
  );
  folly::coro::Task<void> makePool();
  static proxygen::coro::HTTPSourceReader makeReader(Response& response);
  folly::coro::Task<Response> post(std::string body);

  proxygen::URL url_;
  std::chrono::milliseconds timeout_;
  std::vector<const AccessLogVar*> vars_;
  OtlpHeaders headers_;
  // Parsed once, and added to the trust store of each TLS context. Empty for the system store.
  std::vector<folly::ssl::X509UniquePtr> caCerts_;
  // The request body up to the log records array.
  std::string bodyPrefix_;
  // One JSON LogRecord per pending record.
  std::deque<std::string> records_;
  // Made on the access log's executor by the first write whose name lookup succeeds. The pool
  // reconnects to that address.
  std::unique_ptr<proxygen::coro::HTTPCoroSessionPool> pool_;
};

} // namespace openmoq::moqx::logging
