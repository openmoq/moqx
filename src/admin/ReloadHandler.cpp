/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/ReloadHandler.h"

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

void writeCertificates(JsonWriter& w, const reload::CertificateReloadResult& certificates) {
  w.beginObject();
  w.key("attempt");
  w.uintVal(certificates.attempt);
  w.key("status");
  w.strVal(certificates.status);
  w.key("listeners");
  w.beginArray();
  for (const auto& listener : certificates.listeners) {
    w.beginObject();
    w.key("listener");
    w.strVal(listener.listener);
    w.key("backend");
    w.strVal(listener.backend);
    w.key("status");
    w.strVal(listener.status);
    w.key("error");
    if (listener.error.empty()) {
      w.nullVal();
    } else {
      w.strVal(listener.error);
    }
    w.key("applied");
    if (listener.applied) {
      w.beginObject();
      w.key("generation");
      w.uintVal(listener.applied->generation);
      w.key("fingerprint_sha256");
      w.strVal(listener.applied->fingerprintSha256);
      w.key("expires_at");
      w.strVal(listener.applied->expiresAt);
      w.endObject();
    } else {
      w.nullVal();
    }
    w.endObject();
  }
  w.endArray();
  w.endObject();
}

void writeResult(JsonWriter& w, const reload::ReloadResult& r) {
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
  if (r.certificates) {
    w.key("certificates");
    writeCertificates(w, *r.certificates);
  }
  w.endObject();
}

ReloadHttpResponse resultResponse(uint16_t status, const reload::ReloadResult& r) {
  return {status, jsonBody([&](JsonWriter& w) { writeResult(w, r); })};
}

} // namespace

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
  return reloadInternalError();
}

ReloadHttpResponse reloadUnavailable(std::string_view reason) {
  return errorResponse(503, reason);
}

ReloadHttpResponse reloadStatusResponse(const reload::ReloadStatus& status) {
  return {200, jsonBody([&](JsonWriter& w) {
            w.beginObject();
            w.key("in_progress");
            w.boolVal(status.inProgress);
            w.key("shutting_down");
            w.boolVal(status.shuttingDown);
            w.key("last_result");
            if (status.lastResult) {
              writeResult(w, *status.lastResult);
            } else {
              w.nullVal();
            }
            w.endObject();
          })};
}

ReloadHttpResponse reloadInternalError() {
  return errorResponse(500, "internal error");
}

folly::coro::Task<void> respondToReload(
    reload::ConfigReloader& reloader,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken
) {
  ReloadHttpResponse resp;
  // Set when the request was refused rather than run: the reloader logs a run, not a refusal.
  std::string_view refused;
  try {
    // The run is already queued on main when submit() returns, and no lock is held while we wait.
    // No token is passed: we don't want to cancel the reload mid way.
    if (auto run = reloader.submit(); !run) {
      refused = "shutting down";
      resp = reloadUnavailable(refused);
    } else {
      auto result = co_await std::move(*run);
      if (result.outcome == reload::Outcome::Busy) {
        refused = "reload in progress";
      } else if (result.outcome == reload::Outcome::ShuttingDown) {
        refused = "shutting down";
      }
      resp = reloadResponse(result);
    }
  } catch (const std::exception& ex) {
    XLOG(ERR) << "Config reload request failed: " << ex.what();
    resp = reloadInternalError();
  }
  if (!refused.empty()) {
    XLOG(INFO) << "Config reload request refused: " << refused;
  }
  if (cancelToken.isCancellationRequested())
    co_return;
  proxygen::ResponseBuilder(downstream)
      .status(resp.status, proxygen::HTTPMessage::getDefaultReason(resp.status))
      .header("Content-Type", "application/json")
      .body(std::move(resp.body))
      .sendWithEOM();
}

void registerConfigReloadRoute(AdminServer& adminServer, reload::ConfigReloader& reloader) {
  adminServer.addRoute(
      "GET",
      "/config/reload",
      [&reloader](
          auto /*req*/,
          auto /*body*/,
          proxygen::ResponseHandler* downstream,
          folly::CancellationToken cancelToken,
          const auto& /*egress*/
      ) {
        if (cancelToken.isCancellationRequested()) {
          return;
        }
        auto response = reloadStatusResponse(reloader.status());
        proxygen::ResponseBuilder(downstream)
            .status(response.status, proxygen::HTTPMessage::getDefaultReason(response.status))
            .header("Content-Type", "application/json")
            .body(std::move(response.body))
            .sendWithEOM();
      }
  );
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
