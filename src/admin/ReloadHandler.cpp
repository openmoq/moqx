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

#include "admin/AdminReloadState.h"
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
            w.endObject();
          })};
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

ReloadHttpResponse reloadInternalError() {
  return errorResponse(500, "internal error");
}

folly::coro::Task<void> respondToReload(
    const AdminReloadState& state,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken
) {
  ReloadHttpResponse resp;
  // Set when the request was refused rather than run: the reloader logs a run, not a refusal.
  std::string_view refused;
  try {
    if (state.shuttingDown()) {
      refused = "shutting down";
      resp = reloadUnavailable(refused);
    } else if (auto* reloader = state.reloader(); !reloader) {
      refused = "relay not ready";
      resp = reloadUnavailable(refused);
    } else {
      // No token is passed: we don't want to cancel the reload mid way
      auto result = co_await folly::coro::co_withExecutor(
          folly::getKeepAliveToken(reloader->mainEvb()),
          reloader->reload()
      );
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

void registerConfigReloadRoute(AdminServer& adminServer, const AdminReloadState& state) {
  adminServer.addRoute(
      "POST",
      "/config/reload",
      [&state](
          auto /*req*/,
          auto /*body*/,
          proxygen::ResponseHandler* downstream,
          folly::CancellationToken cancelToken,
          const auto& /*egress*/
      ) {
        auto* adminEvb = folly::EventBaseManager::get()->getEventBase();
        folly::coro::co_withExecutor(
            adminEvb,
            respondToReload(state, downstream, std::move(cancelToken))
        )
            .start();
      }
  );
}

} // namespace openmoq::moqx::admin
