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

#include "logging/access/AccessLogSink.h"
#include "logging/otlp/OtlpLogExporter.h"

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
  // PEM files with the client certificate chain and private key for an https endpoint that asks
  // for one. Set both or neither.
  std::string clientCert;
  std::string clientKey;
};

// Exports records as OpenTelemetry log records through an OtlpLogExporter, with scope
// moqx.access. Each POST carries up to one batch. Variables become typed attributes, and the
// relay's identity and vars become resource attributes.
class OtlpSink : public AccessLogSink {
public:
  // Fails on an invalid endpoint, field or header, or a certificate file that does not load.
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
  OtlpSink(
      AccessLogSinkOptions options,
      std::shared_ptr<const AccessLogRelayInfo> relayInfo,
      std::unique_ptr<OtlpLogExporter> exporter,
      std::vector<const AccessLogVar*> vars
  );

  // Used on the access log's executor.
  std::unique_ptr<OtlpLogExporter> exporter_;
  std::vector<const AccessLogVar*> vars_;
  // One JSON LogRecord per pending record.
  std::deque<std::string> records_;
};

} // namespace openmoq::moqx::logging
