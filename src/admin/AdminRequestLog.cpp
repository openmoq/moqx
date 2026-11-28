/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/AdminRequestLog.h"

#include <folly/Conv.h>
#include <folly/logging/xlog.h>
#include <proxygen/httpserver/Filters.h>
#include <proxygen/lib/http/HTTPMessage.h>

#include "logging/access/AccessLogSessionContext.h"
#include "logging/access/MoqxAccessLog.h"

namespace openmoq::moqx::admin {

namespace {

class AdminRequestLogFilter : public proxygen::Filter {
public:
  AdminRequestLogFilter(
      proxygen::RequestHandler* upstream,
      const proxygen::HTTPMessage& msg,
      std::shared_ptr<AdminRequestLog> log
  )
      : Filter(upstream), log_(std::move(log)) {
    record_.time = std::chrono::system_clock::now();
    record_.method = msg.getMethodString();
    record_.path = msg.getPath();
    record_.peer = msg.getClientAddress();
  }

  void onBody(std::unique_ptr<folly::IOBuf> body) noexcept override {
    if (body) {
      record_.bytesIn += body->computeChainDataLength();
    }
    Filter::onBody(std::move(body));
  }

  void sendHeaders(proxygen::HTTPMessage& msg) noexcept override {
    record_.status = msg.getStatusCode();
    Filter::sendHeaders(msg);
  }

  void sendBody(std::unique_ptr<folly::IOBuf> body) noexcept override {
    if (body) {
      record_.bytesOut += body->computeChainDataLength();
    }
    Filter::sendBody(std::move(body));
  }

  void sendAbort(folly::Optional<proxygen::ErrorCode> errorCode) noexcept override {
    record_.error = proxygen::kErrorStreamAbort;
    Filter::sendAbort(errorCode);
  }

  void requestComplete() noexcept override {
    write();
    Filter::requestComplete();
  }

  void onError(proxygen::ProxygenError err) noexcept override {
    record_.error = err;
    // proxygen answers these itself after this call, when the response has not started.
    if (!record_.status) {
      if (err == proxygen::kErrorTimeout) {
        record_.status = 408;
      } else if (err == proxygen::kErrorRead) {
        record_.status = 400;
      }
    }
    write();
    Filter::onError(err);
  }

private:
  void write() {
    auto elapsed = std::chrono::steady_clock::now() - start_;
    record_.latencyMs = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    log_->write(record_);
  }

  std::shared_ptr<AdminRequestLog> log_;
  std::chrono::steady_clock::time_point start_{std::chrono::steady_clock::now()};
  AdminRequestRecord record_;
};

} // namespace

std::string formatAdminRequest(const AdminRequestRecord& record) {
  auto line = folly::to<std::string>(
      "admin ",
      record.method,
      " ",
      record.path,
      " status=",
      record.status ? folly::to<std::string>(*record.status) : "-",
      " peer=",
      record.peer.isInitialized() ? record.peer.describe() : "-",
      " ms=",
      record.latencyMs,
      " bytes_in=",
      record.bytesIn,
      " bytes_out=",
      record.bytesOut
  );
  if (record.error) {
    folly::toAppend(" error=", proxygen::getErrorString(*record.error), &line);
  }
  return line;
}

void XlogAdminRequestLog::write(const AdminRequestRecord& record) {
  if (record.error) {
    XLOG(ERR) << formatAdminRequest(record);
  } else {
    XLOG(INFO) << formatAdminRequest(record);
  }
}

void AccessLogAdminRequestLog::write(const AdminRequestRecord& record) {
  XlogAdminRequestLog::write(record);
  using logging::AccessLogEvent;
  auto isError = record.error || !record.status || *record.status >= 400;
  auto mask = log_->eventMask(log_->gateAdmin(), AccessLogEvent::ADMIN, isError);
  if (mask == 0) {
    return;
  }
  auto info = std::make_shared<logging::AccessLogSessionInfo>();
  if (record.peer.isInitialized()) {
    info->peer = record.peer.describe();
    info->peerTrunc = logging::truncatePeerAddress(record.peer);
  }
  info->path = record.path;
  auto out = std::make_unique<logging::AccessLogRecord>();
  out->event = AccessLogEvent::ADMIN;
  out->time = record.time;
  out->session = std::move(info);
  out->status = isError ? logging::AccessLogStatus::Error : logging::AccessLogStatus::Ok;
  out->latencyMs = record.latencyMs;
  out->method = record.method;
  if (record.status) {
    out->httpStatus = *record.status;
  }
  out->bytesIn = record.bytesIn;
  out->bytesOut = record.bytesOut;
  if (record.error) {
    out->errorClass = proxygen::getErrorString(*record.error);
  }
  log_->submit(std::move(out), mask);
}

std::shared_ptr<AdminRequestLog>
makeAdminRequestLog(std::shared_ptr<logging::MoqxAccessLog> accessLog) {
  if (accessLog && accessLog->enabled() && accessLog->gateAdmin().matched != 0) {
    return std::make_shared<AccessLogAdminRequestLog>(std::move(accessLog));
  }
  return std::make_shared<XlogAdminRequestLog>();
}

proxygen::RequestHandler* AdminRequestLogFilterFactory::onRequest(
    proxygen::RequestHandler* upstream,
    proxygen::HTTPMessage* msg
) noexcept {
  return new AdminRequestLogFilter(upstream, *msg, log_);
}

} // namespace openmoq::moqx::admin
