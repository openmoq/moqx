/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelaySession.h"

#include "logging/access/AccessLogSessionContext.h"

namespace openmoq::moqx {

void MoqxRelaySession::goaway(moxygen::Goaway goaway) {
  if (accessLogContext_) {
    accessLogContext_
        ->write(logging::AccessLogEvent::GOAWAY, false, [&](logging::AccessLogRecord& record) {
          record.dir = logging::AccessLogDir::Tx;
          record.goawayUri = goaway.newSessionUri;
        });
  }
  moxygen::MoQRelaySession::goaway(std::move(goaway));
}

} // namespace openmoq::moqx
