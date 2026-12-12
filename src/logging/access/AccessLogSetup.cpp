/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/AccessLogSetup.h"

#include <unistd.h>

#include <algorithm>

#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/logging/xlog.h>

#include "logging/access/FileTransport.h"
#include "logging/access/LineSink.h"
#include "logging/access/OtlpSink.h"
#include "moqx/Version.h"

#include "relay/SessionConfined.h"

namespace openmoq::moqx::logging {

namespace {

constexpr size_t kEventCount = size_t(AccessLogEvent::LOG_DROPPED) + 1;

std::string hostName() {
  // The POSIX limit. macOS does not define HOST_NAME_MAX.
  constexpr size_t kHostNameMax = 255;
  char buf[kHostNameMax + 1] = {};
  if (::gethostname(buf, sizeof(buf) - 1) != 0) {
    return {};
  }
  return buf;
}

} // namespace

AccessLogSinkSelection
makeAccessLogSinkSelection(const config::AccessLogSinkSelectionConfig& selection, size_t sink) {
  AccessLogSinkSelection result;
  result.sink = sink;
  for (size_t e = 0; e < kEventCount; ++e) {
    auto event = AccessLogEvent(e);
    if (event == AccessLogEvent::LOG_DROPPED) {
      continue;
    }
    auto message = accessLogMessage(event);
    bool take =
        selection.events.empty() && !message && accessLogClass(event) != AccessLogClass::Admin;
    for (const auto& name : selection.events) {
      if (parseAccessLogEvent(name) == event || (message && name == kAccessLogMessages) ||
          (!message && parseAccessLogClass(name) == accessLogClass(event))) {
        take = true;
        break;
      }
    }
    result.events[e] = take;
  }
  result.errorsOnly = selection.errorsOnly;
  result.unsampledErrors = selection.unsampledErrors;
  result.peerClasses = selection.peerClasses;
  return result;
}

AccessLogServices makeAccessLogServices(const config::Config& config) {
  AccessLogServices services;
  if (!config.logging || !config.logging->access) {
    return services;
  }
  const auto& sinks = config.logging->access->sinks;
  auto select = [&](const config::AccessLogSinkSelectionConfig& selection) {
    auto it = std::find_if(sinks.begin(), sinks.end(), [&](const auto& sink) {
      return sink.name == selection.name;
    });
    XCHECK(it != sinks.end()) << "the resolver checks sink names";
    return makeAccessLogSinkSelection(selection, size_t(it - sinks.begin()));
  };
  auto convert = [&](const config::AccessLogServiceConfig& accessLog) {
    AccessLogServiceOptions options;
    options.sessionSample = accessLog.sessionSample;
    options.periodicSample = accessLog.periodicSample;
    options.periodicInterval = std::chrono::milliseconds(accessLog.periodicIntervalMs);
    for (const auto& selection : accessLog.sinks) {
      options.sinks.push_back(select(selection));
    }
    return options;
  };
  services.defaults = convert(config.logging->access->serviceDefaults);
  for (const auto& [name, service] : config.services) {
    services.byName.emplace(name, convert(service.accessLog));
  }
  if (config.admin) {
    for (const auto& selection : config.admin->accessLogSinks) {
      services.admin.sinks.push_back(select(selection));
    }
  }
  return services;
}

folly::Expected<std::shared_ptr<MoqxAccessLog>, std::string>
makeAccessLog(const config::Config& config) {
  if (!config.logging || !config.logging->access || config.logging->access->sinks.empty()) {
    return std::make_shared<MoqxAccessLog>(
        std::make_shared<const AccessLogRelayInfo>(),
        std::vector<std::unique_ptr<AccessLogSink>>{},
        AccessLogServices{},
        0
    );
  }
  const auto& logging = *config.logging;
  const auto& access = *logging.access;

  auto relay = std::make_shared<const AccessLogRelayInfo>(AccessLogRelayInfo{
      .relayId = config.relayID,
      .bootId = fmt::format("{:016x}", folly::Random::rand64()),
      .host = hostName(),
      .moqxVersion = std::string(kVersion),
      .vars = access.vars,
  });

  std::vector<std::unique_ptr<AccessLogSink>> sinks;
  for (const auto& sinkConfig : access.sinks) {
    auto fail = [&](std::string_view error) {
      return folly::makeUnexpected(fmt::format("access log sink '{}': {}", sinkConfig.name, error));
    };
    AccessLogSinkOptions options;
    options.name = sinkConfig.name;
    options.batchRecords = sinkConfig.batchRecords;
    options.flushInterval = std::chrono::milliseconds(sinkConfig.flushMs);

    if (const auto* otlp = std::get_if<config::AccessLogOtlpOutput>(&sinkConfig.output)) {
      auto sink = OtlpSink::make(
          std::move(options),
          relay,
          OtlpSinkOptions{
              .endpoint = otlp->endpoint,
              .timeout = std::chrono::milliseconds(otlp->timeoutMs),
              .fields = otlp->fields,
              .headers = otlp->headers,
              .caCert = otlp->caCertFile,
          }
      );
      if (sink.hasError()) {
        return fail(sink.error());
      }
      sinks.push_back(std::move(*sink));
      continue;
    }

    auto encoder =
        makeTemplateEncoder(sinkConfig.classFormats, sinkConfig.eventFormats, access.vars);
    if (encoder.hasError()) {
      return fail(encoder.error());
    }

    std::unique_ptr<AccessLogTransport> transport;
    std::string error;
    const auto& file = std::get<config::AccessLogFileOutput>(sinkConfig.output);
    if (file.path == "-") {
      transport = StdoutTransport::open();
    } else {
      auto opened = FileTransport::open(file.path);
      if (opened.hasError()) {
        error = fmt::format("cannot open '{}': {}", file.path, opened.error());
      } else {
        transport = std::move(*opened);
      }
    }
    if (!transport) {
      return fail(error);
    }

    sinks.push_back(std::make_unique<LineSink>(
        std::move(options),
        relay,
        std::move(*encoder),
        std::move(transport)
    ));
  }
  return std::make_shared<MoqxAccessLog>(
      std::move(relay),
      std::move(sinks),
      makeAccessLogServices(config),
      access.queueLimit
  );
}

} // namespace openmoq::moqx::logging
