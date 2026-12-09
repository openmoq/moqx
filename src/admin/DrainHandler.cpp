/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/DrainHandler.h"

#include <cstdint>
#include <utility>
#include <vector>

#include <folly/CancellationToken.h>
#include <folly/coro/Task.h>
#include <folly/io/IOBuf.h>
#include <folly/io/IOBufQueue.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/json/json.h>
#include <folly/logging/xlog.h>
#include <proxygen/httpserver/ResponseBuilder.h>
#include <proxygen/lib/http/HTTPMessage.h>

#include "MoqxRelayContext.h"
#include "admin/AdminServer.h"
#include "admin/JsonWriter.h"

namespace openmoq::moqx::admin {

namespace {

template <typename F>
void respond(proxygen::ResponseHandler* downstream, uint16_t status, F&& write) {
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  folly::io::QueueAppender app{&queue, 1024};
  JsonWriter w{app};
  w.beginObject();
  write(w);
  w.endObject();
  app.write(static_cast<uint8_t>('\n'));
  proxygen::ResponseBuilder(downstream)
      .status(status, proxygen::HTTPMessage::getDefaultReason(status))
      .header("Content-Type", "application/json")
      .body(queue.move())
      .sendWithEOM();
}

void respondError(
    proxygen::ResponseHandler* downstream,
    uint16_t status,
    std::string_view message
) {
  respond(downstream, status, [&](JsonWriter& w) { w.field("error", message); });
}

std::string_view stateName(ServiceDrain::State state) {
  switch (state) {
  case ServiceDrain::State::Accepting:
    return "accepting";
  case ServiceDrain::State::Draining:
    return "draining";
  case ServiceDrain::State::Drained:
    return "drained";
  }
  return "unknown";
}

void respondStatus(
    proxygen::ResponseHandler* downstream,
    const std::vector<MoqxRelayContext::DrainStatus>& services
) {
  respond(downstream, 200, [&](JsonWriter& w) {
    w.key("services");
    w.beginObject();
    for (const auto& [service, status] : services) {
      w.key(service);
      w.beginObject();
      w.field("state", stateName(status.state));
      if (status.state != ServiceDrain::State::Accepting) {
        w.field("sessions", static_cast<uint64_t>(status.sessions));
        w.field("remaining_ms", static_cast<uint64_t>(status.remaining.count()));
        w.field("forced", static_cast<uint64_t>(status.forced));
      }
      w.endObject();
    }
    w.endObject();
  });
}

folly::coro::Task<void> runDrain(
    std::shared_ptr<MoqxRelayContext> context,
    folly::EventBase* mainEvb,
    DrainCommand command,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken
) {
  // The client's token is not passed on: a client that goes away does not cancel the drain.
  auto task = folly::coro::co_withExecutor(
      mainEvb,
      context->drain(std::move(command.service), std::move(command.request))
  );
  auto services = co_await folly::coro::co_awaitTry(std::move(task));
  if (cancelToken.isCancellationRequested()) {
    co_return;
  }
  if (services.hasException()) {
    XLOG(ERR) << "Drain request failed: " << services.exception().what();
    respondError(downstream, 500, "internal error");
  } else if (!services->has_value()) {
    respondError(downstream, 404, "unknown service");
  } else {
    respondStatus(downstream, **services);
  }
}

folly::coro::Task<void> runStatus(
    std::shared_ptr<MoqxRelayContext> context,
    folly::EventBase* mainEvb,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken
) {
  auto task = folly::coro::co_withExecutor(mainEvb, context->drainStatus());
  auto services = co_await folly::coro::co_awaitTry(std::move(task));
  if (cancelToken.isCancellationRequested()) {
    co_return;
  }
  if (services.hasException()) {
    XLOG(ERR) << "Drain status failed: " << services.exception().what();
    respondError(downstream, 500, "internal error");
  } else {
    respondStatus(downstream, *services);
  }
}

} // namespace

folly::Expected<DrainCommand, std::string>
parseDrainCommand(std::string_view body, const DrainRequest& defaults) {
  folly::dynamic json = folly::dynamic::object;
  try {
    if (!body.empty()) {
      json = folly::parseJson(body);
    }
  } catch (const std::exception&) {
    return folly::makeUnexpected("invalid JSON body");
  }
  if (!json.isObject()) {
    return folly::makeUnexpected("the body must be a JSON object");
  }

  DrainCommand command{.service = {}, .request = defaults};
  for (const auto& [key, value] : json.items()) {
    if (key == "service") {
      if (!value.isString() || value.getString().empty()) {
        return folly::makeUnexpected("service must be a non-empty string");
      }
      command.service = value.getString();
    } else if (key == "timeout_ms") {
      constexpr auto kMax = static_cast<int64_t>(config::DrainConfig::kMaxTimeoutMs);
      if (!value.isInt() || value.getInt() < 1 || value.getInt() > kMax) {
        return folly::makeUnexpected(
            "timeout_ms must be an integer from 1 to " + std::to_string(kMax)
        );
      }
      command.request.timeout = std::chrono::milliseconds(value.getInt());
    } else if (key == "destination") {
      if (!value.isString()) {
        return folly::makeUnexpected("destination must be a string");
      }
      if (auto error = drainDestinationError(value.getString())) {
        return folly::makeUnexpected("destination " + *error);
      }
      command.request.policy = std::make_shared<StaticDrainPolicy>(value.getString());
    } else {
      return folly::makeUnexpected("unknown field " + key.asString());
    }
  }
  if (command.request.timeout.count() == 0) {
    return folly::makeUnexpected("timeout_ms is required, because drain.timeout_ms is 0");
  }
  return command;
}

void registerDrainRoutes(
    AdminServer& adminServer,
    std::shared_ptr<MoqxRelayContext> context,
    folly::EventBase* mainEvb,
    DrainRequest defaults
) {
  adminServer.addRoute(
      "GET",
      "/drain",
      [context, mainEvb](
          auto /*req*/,
          auto /*body*/,
          proxygen::ResponseHandler* downstream,
          folly::CancellationToken cancelToken,
          const auto& /*egress*/
      ) {
        if (!context->ready()) {
          respondError(downstream, 503, "relay not ready");
          return;
        }
        folly::coro::co_withExecutor(
            folly::EventBaseManager::get()->getEventBase(),
            runStatus(context, mainEvb, downstream, std::move(cancelToken))
        )
            .start();
      }
  );
  adminServer.addRoute(
      "POST",
      "/drain",
      [context, mainEvb, defaults = std::move(defaults)](
          auto /*req*/,
          std::unique_ptr<folly::IOBuf> body,
          proxygen::ResponseHandler* downstream,
          folly::CancellationToken cancelToken,
          const auto& /*egress*/
      ) {
        auto command =
            parseDrainCommand(body ? body->moveToFbString().toStdString() : "", defaults);
        if (command.hasError()) {
          respondError(downstream, 400, command.error());
          return;
        }
        if (!context->ready()) {
          respondError(downstream, 503, "relay not ready");
          return;
        }
        folly::coro::co_withExecutor(
            folly::EventBaseManager::get()->getEventBase(),
            runDrain(context, mainEvb, std::move(*command), downstream, std::move(cancelToken))
        )
            .start();
      }
  );
}

} // namespace openmoq::moqx::admin
