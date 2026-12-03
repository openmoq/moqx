/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/DrainHandler.h"

#include "MoqxRelayContext.h"
#include "admin/AdminResponse.h"
#include "admin/AdminServer.h"

#include <folly/json/json.h>

namespace openmoq::moqx::admin {
namespace {

void respond(
    proxygen::ResponseHandler* downstream,
    const folly::Expected<MoqxRelayContext::DrainStatus, MoqxRelayContext::DrainError>& result
) {
  if (!result) {
    const bool unknown = result.error() == MoqxRelayContext::DrainError::UnknownService;
    sendError(
        downstream,
        unknown ? 404 : 400,
        unknown ? "unknown service\n" : "service required\n"
    );
    return;
  }
  folly::dynamic json = folly::dynamic::
      object("service", result->service)("state", result->admission.draining ? "draining" : "accepting")(
          "admitted_sessions",
          result->admission.admittedSessions
      );
  proxygen::ResponseBuilder(downstream)
      .status(200, proxygen::HTTPMessage::getDefaultReason(200))
      .header("Content-Type", "application/json")
      .body(folly::IOBuf::copyBuffer(folly::toJson(json) + "\n"))
      .sendWithEOM();
}

} // namespace

void registerDrainRoutes(AdminServer& server, std::shared_ptr<MoqxRelayContext> context) {
  server.addRoute(
      "GET",
      "/drain",
      [context](
          std::unique_ptr<proxygen::HTTPMessage> req,
          std::unique_ptr<folly::IOBuf> /*body*/,
          proxygen::ResponseHandler* downstream,
          folly::CancellationToken /*cancelToken*/,
          const std::shared_ptr<EgressGate>& /*egress*/
      ) { respond(downstream, context->drainStatus(req->getDecodedQueryParam("service"))); }
  );
  server.addRoute(
      "POST",
      "/drain",
      [context](
          std::unique_ptr<proxygen::HTTPMessage> /*req*/,
          std::unique_ptr<folly::IOBuf> body,
          proxygen::ResponseHandler* downstream,
          folly::CancellationToken /*cancelToken*/,
          const std::shared_ptr<EgressGate>& /*egress*/
      ) {
        std::string service;
        if (body && body->computeChainDataLength() != 0) {
          try {
            auto json = folly::parseJson(body->moveToFbString());
            if (!json.isObject() || json.size() > 1 ||
                (json.size() == 1 && !json.get_ptr("service"))) {
              sendError(downstream, 400, "expected an object containing only service\n");
              return;
            }
            if (auto* name = json.get_ptr("service")) {
              if (!name->isString()) {
                sendError(downstream, 400, "service must be a string\n");
                return;
              }
              service = name->asString();
            }
          } catch (const std::exception&) {
            sendError(downstream, 400, "invalid JSON drain request\n");
            return;
          }
        }
        // Commit synchronously before replying. The state belongs to the
        // service and survives disconnects and repeated admin requests.
        respond(downstream, context->beginDrain(service));
      }
  );
}

} // namespace openmoq::moqx::admin
