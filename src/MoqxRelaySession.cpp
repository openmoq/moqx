/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelaySession.h"

#include "analytics/ClientReportCollection.h"
#include "logging/access/AccessLogSessionContext.h"

namespace openmoq::moqx {

void MoqxRelaySession::stopClientReports(moxygen::MoQSession& session) {
  auto* accepted = dynamic_cast<MoqxRelaySession*>(&session);
  if (accepted && accepted->clientReports_) {
    accepted->clientReports_->stop();
  }
}

analytics::SessionReports*
MoqxRelaySession::setSessionReports(std::unique_ptr<analytics::SessionReports> reports) {
  sessionReports_ = std::move(reports);
  return sessionReports_.get();
}

void MoqxRelaySession::stopSessionReports(moxygen::MoQSession& session) {
  auto* accepted = dynamic_cast<MoqxRelaySession*>(&session);
  if (accepted && accepted->sessionReports_) {
    accepted->sessionReports_->stop();
  }
}

void MoqxRelaySession::goaway(moxygen::Goaway goaway) {
  if (accessLogContext_) {
    accessLogContext_
        ->write(logging::AccessLogEvent::GOAWAY, false, [&](logging::AccessLogRecord& record) {
          record.dir = logging::AccessLogDir::Tx;
          record.goawayUri = goaway.newSessionUri;
        });
  }
  // First, so that the last report withdraws the relay's request.
  if (clientReports_) {
    clientReports_->drain();
  }
  if (sessionReports_) {
    sessionReports_->goaway();
  }
  moxygen::MoQRelaySession::goaway(std::move(goaway));
}

} // namespace openmoq::moqx
