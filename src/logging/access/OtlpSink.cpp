/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/OtlpSink.h"

#include <algorithm>

#include <fmt/format.h>
#include <folly/String.h>
#include <folly/hash/SpookyHashV2.h>

#include "admin/JsonWriter.h"

#include "relay/SessionConfined.h"

namespace openmoq::moqx::logging {

namespace {

// The relay-wide variables go on the resource, and the record's own fields carry the time
// and event. path_raw keeps the query, which can hold a token, and session_uid links the
// session across systems, so they are sent only when fields lists them.
constexpr std::string_view kNotAttributes[] = {
    "time",
    "msec",
    "event",
    "schema",
    "relay_id",
    "boot_id",
    "host",
    "moqx_version",
    "path_raw",
    "session_uid"
};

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

} // namespace

folly::Expected<std::unique_ptr<OtlpSink>, std::string> OtlpSink::make(
    AccessLogSinkOptions options,
    std::shared_ptr<const AccessLogRelayInfo> relayInfo,
    OtlpSinkOptions otlp
) {
  auto exporter = OtlpLogExporter::make(OtlpExporterOptions{
      .endpoint = otlp.endpoint,
      .timeout = otlp.timeout,
      .headers = std::move(otlp.headers),
      .caFile = otlp.caCert,
  });
  if (exporter.hasError()) {
    return folly::makeUnexpected(std::move(exporter.error()));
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
  return std::unique_ptr<OtlpSink>(
      new OtlpSink(std::move(options), std::move(relayInfo), std::move(*exporter), std::move(vars))
  );
}

OtlpSink::OtlpSink(
    AccessLogSinkOptions options,
    std::shared_ptr<const AccessLogRelayInfo> relayInfo,
    std::unique_ptr<OtlpLogExporter> exporter,
    std::vector<const AccessLogVar*> vars
)
    : AccessLogSink(std::move(options), std::move(relayInfo)), exporter_(std::move(exporter)),
      vars_(std::move(vars)) {
  const auto& relay = AccessLogSink::relayInfo();
  OtlpEnvelope envelope{
      .relayId = relay.relayId,
      .bootId = relay.bootId,
      .host = relay.host,
      .version = relay.moqxVersion,
      .attributes = {{"moqx.schema", std::string(kAccessLogSchema)}},
      .scope = "moqx.access",
  };
  for (const auto& [name, value] : relay.vars) {
    envelope.attributes.emplace_back(name, value);
  }
  exporter_->setEnvelope(envelope);
}

OtlpSink::~OtlpSink() = default;

size_t OtlpSink::addRecord(const AccessLogRecord& record, const AccessLogRenderContext& ctx) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 1024);
  admin::JsonWriter w(app);
  auto [severityNumber, severityText] = severity(record);
  w.beginObject();
  w.field("timeUnixNano", otlpUnixNanos(record.time));
  w.field("observedTimeUnixNano", otlpUnixNanos(std::chrono::system_clock::now()));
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
  auto result = co_await exporter_->send(records_, count);
  AccessLogSinkWriteResult written;
  switch (result.status) {
  case OtlpExportStatus::Ok:
    written.records = count;
    written.lost = result.rejected;
    break;
  case OtlpExportStatus::Retry:
    written.status = AccessLogWriteStatus::Retry;
    written.retryAfter = result.retryAfter;
    break;
  case OtlpExportStatus::Failed:
    written.status = AccessLogWriteStatus::Failed;
    written.records = count;
    written.lost = count;
    break;
  }
  records_.erase(records_.begin(), records_.begin() + written.records);
  co_return written;
}

void OtlpSink::dropRecords(size_t first, size_t count) {
  records_.erase(records_.begin() + first, records_.begin() + first + count);
}

folly::coro::Task<void> OtlpSink::closeOutput() {
  records_.clear();
  exporter_->close();
  co_return;
}

} // namespace openmoq::moqx::logging
