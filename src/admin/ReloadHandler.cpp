/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/ReloadHandler.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <folly/Executor.h>
#include <folly/coro/Task.h>
#include <folly/io/IOBuf.h>
#include <folly/io/IOBufQueue.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/logging/xlog.h>
#include <proxygen/httpserver/ResponseBuilder.h>
#include <proxygen/lib/http/HTTPMessage.h>

#include "admin/AdminServer.h"
#include "admin/JsonWriter.h"
#include "reload/ConfigReloader.h"

namespace openmoq::moqx::admin {

namespace {

struct ReloadHttpResponse {
  uint16_t status{500};
  std::unique_ptr<folly::IOBuf> body; // JSON, newline-terminated
};

template <typename F> std::unique_ptr<folly::IOBuf> jsonBody(F&& write) {
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  folly::io::QueueAppender app{&queue, 1024};
  JsonWriter w{app};
  write(w);
  app.write(static_cast<uint8_t>('\n'));
  return queue.move();
}

ReloadHttpResponse errorResponse(uint16_t status, std::string_view message) {
  return {status, jsonBody([&](JsonWriter& w) {
            w.beginObject();
            w.key("error");
            w.strVal(message);
            w.endObject();
          })};
}

void writeOptional(JsonWriter& w, const std::string* value) {
  if (value) {
    w.strVal(*value);
  } else {
    w.nullVal();
  }
}

void writeCertificates(JsonWriter& w, const std::vector<reload::ListenerCertificateResult>& rows) {
  w.key("certificates");
  w.beginArray();
  for (const auto& c : rows) {
    w.beginObject();
    w.key("listener");
    w.strVal(c.listener);
    w.key("status");
    w.strVal(reload::certificateStatusName(c.status));
    w.key("fingerprint_sha256");
    writeOptional(w, c.serving ? &c.serving->fingerprintSha256 : nullptr);
    w.key("expires_at");
    writeOptional(w, c.serving ? &c.serving->expiresAt : nullptr);
    w.key("error");
    writeOptional(w, c.error.empty() ? nullptr : &c.error);
    w.endObject();
  }
  w.endArray();
}

ReloadHttpResponse resultResponse(uint16_t status, const reload::ReloadResult& r) {
  return {status, jsonBody([&](JsonWriter& w) {
            w.beginObject();
            w.key("generation");
            w.uintVal(r.generation);
            w.key("applied");
            w.beginArray();
            for (const auto& name : r.applied) {
              w.strVal(name);
            }
            w.endArray();
            w.key("ignored");
            w.beginArray();
            for (const auto& c : r.ignored) {
              w.beginObject();
              w.key("path");
              w.strVal(c.path);
              w.key("reason");
              w.strVal(c.reason);
              w.endObject();
            }
            w.endArray();
            w.key("errors");
            w.beginArray();
            for (const auto& e : r.errors) {
              w.beginObject();
              w.key("service");
              if (e.service.empty()) {
                w.nullVal();
              } else {
                w.strVal(e.service);
              }
              w.key("message");
              w.strVal(e.message);
              w.endObject();
            }
            w.endArray();
            w.key("warnings");
            w.beginArray();
            for (const auto& warning : r.warnings) {
              w.strVal(warning);
            }
            w.endArray();
            if (!r.certificates.empty()) {
              writeCertificates(w, r.certificates);
            }
            w.endObject();
          })};
}

ReloadHttpResponse reloadResponse(const reload::ReloadResult& result) {
  switch (result.outcome) {
  case reload::Outcome::Completed:
    return resultResponse(200, result);
  case reload::Outcome::LoadFailed:
    return resultResponse(400, result);
  case reload::Outcome::Busy:
    return errorResponse(409, "reload in progress");
  case reload::Outcome::ShuttingDown:
    return errorResponse(503, "shutting down");
  }
  return errorResponse(500, "internal error");
}

} // namespace

folly::coro::Task<void> respondToReload(
    reload::ConfigReloader& reloader,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken
) {
  ReloadHttpResponse resp;
  try {
    // The client's token is not passed on: a client that goes away does not cancel the reload.
    if (auto run = reloader.submit(); !run) {
      XLOG(INFO) << "Config reload refused: shutting down";
      resp = errorResponse(503, "shutting down");
    } else {
      resp = reloadResponse(co_await std::move(*run));
    }
  } catch (const std::exception& ex) {
    XLOG(ERR) << "Config reload request failed: " << ex.what();
    resp = errorResponse(500, "internal error");
  }
  if (cancelToken.isCancellationRequested()) {
    co_return;
  }
  proxygen::ResponseBuilder(downstream)
      .status(resp.status, proxygen::HTTPMessage::getDefaultReason(resp.status))
      .header("Content-Type", "application/json")
      .body(std::move(resp.body))
      .sendWithEOM();
}

void registerConfigReloadRoute(AdminServer& adminServer, reload::ConfigReloader& reloader) {
  adminServer.addRoute(
      "POST",
      "/config/reload",
      [&reloader](
          auto /*req*/,
          auto /*body*/,
          proxygen::ResponseHandler* downstream,
          folly::CancellationToken cancelToken,
          const auto& /*egress*/
      ) {
        auto* adminEvb = folly::EventBaseManager::get()->getEventBase();
        folly::coro::co_withExecutor(
            adminEvb,
            respondToReload(reloader, downstream, std::move(cancelToken))
        )
            .start();
      }
  );
}

} // namespace openmoq::moqx::admin
