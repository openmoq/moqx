/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/ReopenLogsHandler.h"

#include <folly/io/IOBuf.h>
#include <proxygen/httpserver/ResponseBuilder.h>
#include <proxygen/lib/http/HTTPMessage.h>

#include "admin/AdminServer.h"
#include "logging/access/MoqxAccessLog.h"

namespace openmoq::moqx::admin {

void registerReopenLogsRoute(
    AdminServer& adminServer,
    std::shared_ptr<logging::MoqxAccessLog> accessLog
) {
  adminServer.addRoute(
      "POST",
      "/reopen_logs",
      [accessLog = std::move(accessLog)](
          auto /*req*/,
          auto /*body*/,
          auto* downstream,
          auto /*cancelToken*/,
          const auto& /*egress*/
      ) {
        accessLog->reopen();
        proxygen::ResponseBuilder(downstream)
            .status(200, proxygen::HTTPMessage::getDefaultReason(200))
            .header("Content-Type", "application/json")
            .body(folly::IOBuf::copyBuffer("{}\n"))
            .sendWithEOM();
      }
  );
}

} // namespace openmoq::moqx::admin
