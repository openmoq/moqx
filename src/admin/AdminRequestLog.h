/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <folly/SocketAddress.h>
#include <proxygen/httpserver/RequestHandlerFactory.h>
#include <proxygen/lib/http/ProxygenErrorEnum.h>

namespace openmoq::moqx::admin {

// One admin HTTP request.
struct AdminRequestRecord {
  std::chrono::system_clock::time_point time;
  std::string method;
  // Without the query.
  std::string path;
  folly::SocketAddress peer;
  // Unset when the request ended before a response started.
  std::optional<uint16_t> status;
  uint64_t latencyMs{0};
  uint64_t bytesIn{0};
  uint64_t bytesOut{0};
  // Set when the request ended in an error instead of a complete response.
  std::optional<proxygen::ProxygenError> error;
};

// Takes the record of every admin request, on the admin server's thread.
class AdminRequestLog {
public:
  virtual ~AdminRequestLog() = default;
  virtual void write(const AdminRequestRecord& record) = 0;
};

// Writes one line per request: INFO, or ERR when the request ended in an error.
class XlogAdminRequestLog : public AdminRequestLog {
public:
  void write(const AdminRequestRecord& record) override;
};

std::string formatAdminRequest(const AdminRequestRecord& record);

// Wraps each admin request handler in a filter that writes the request's record when it ends.
class AdminRequestLogFilterFactory : public proxygen::RequestHandlerFactory {
public:
  explicit AdminRequestLogFilterFactory(std::shared_ptr<AdminRequestLog> log)
      : log_(std::move(log)) {}

  void onServerStart(folly::EventBase* /*evb*/) noexcept override {}
  void onServerStop() noexcept override {}
  proxygen::RequestHandler*
  onRequest(proxygen::RequestHandler* upstream, proxygen::HTTPMessage* msg) noexcept override;

private:
  std::shared_ptr<AdminRequestLog> log_;
};

} // namespace openmoq::moqx::admin
