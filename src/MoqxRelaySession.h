/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <folly/SocketAddress.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQRelaySession.h>

#include "analytics/SessionReports.h"

namespace openmoq::moqx {

class MoqxRelay;

namespace logging {
class AccessLogSessionContext;
}
namespace analytics {
class ClientReportCollection;
}

// A session accepted on one of the relay's listeners. Carries the listener's name and, once SETUP
// succeeds, the relay of the service it was bound to.
class MoqxRelaySession : public moxygen::MoQRelaySession {
public:
  template <typename... Args>
  explicit MoqxRelaySession(std::string listener, Args&&... args)
      : moxygen::MoQRelaySession(std::forward<Args>(args)...), listener_(std::move(listener)) {}

  // Records the local address that the peer connected to, before wt moves into the session.
  template <typename... Args>
  static std::shared_ptr<MoqxRelaySession>
  make(std::string listener, folly::MaybeManagedPtr<proxygen::WebTransport> wt, Args&&... args) {
    auto local = wt ? wt->getLocalAddress() : folly::SocketAddress();
    auto session = std::make_shared<MoqxRelaySession>(
        std::move(listener),
        std::move(wt),
        std::forward<Args>(args)...
    );
    session->localAddress_ = std::move(local);
    return session;
  }

  // Empty for outbound connections.
  static std::string_view listenerOf(const moxygen::MoQSession& session) {
    const auto* accepted = dynamic_cast<const MoqxRelaySession*>(&session);
    return accepted ? std::string_view(accepted->listener_) : std::string_view();
  }

  const folly::SocketAddress& localAddress() const { return localAddress_; }

  // Null for a session that was not accepted by a listener (an upstream connection), and
  // when the access log is off.
  static std::shared_ptr<logging::AccessLogSessionContext>
  accessLogContextOf(const moxygen::MoQSession& session) {
    const auto* accepted = dynamic_cast<const MoqxRelaySession*>(&session);
    return accepted ? accepted->accessLogContext_ : nullptr;
  }

  void setAccessLogContext(std::shared_ptr<logging::AccessLogSessionContext> context) {
    accessLogContext_ = std::move(context);
  }

  // Records the service's relay chosen at SETUP, which happens once per session. Call on the
  // session's executor.
  void bindRelay(std::shared_ptr<MoqxRelay> relay) {
    XDCHECK(!relay_) << "SETUP bound this session twice";
    relay_ = std::move(relay);
  }

  // The relay recorded at SETUP; null for failed SETUP, outbound sessions, and sessions that
  // are not MoqxRelaySession. Call on the session's executor.
  static MoqxRelay* relayOf(const moxygen::MoQSession& session) {
    const auto* accepted = dynamic_cast<const MoqxRelaySession*>(&session);
    return accepted ? accepted->relay_.get() : nullptr;
  }

  // As relayOf, but hands the relay over so the session stops keeping it alive.
  static std::shared_ptr<MoqxRelay> takeRelay(moxygen::MoQSession& session) {
    auto* accepted = dynamic_cast<MoqxRelaySession*>(&session);
    return accepted ? std::move(accepted->relay_) : nullptr;
  }

  // Call on the session's executor.
  void setClientReports(std::shared_ptr<analytics::ClientReportCollection> reports) {
    clientReports_ = std::move(reports);
  }

  // Ends the collection of the client's reports, if there is one. Call on the session's executor.
  static void stopClientReports(moxygen::MoQSession& session);

  // Serves the session's `.session/analytics`. Call on the session's executor.
  analytics::SessionReports* setSessionReports(std::unique_ptr<analytics::SessionReports> reports);
  static void stopSessionReports(moxygen::MoQSession& session);

  // Writes the GOAWAY to the access log and ends the analytics track in both directions, which
  // would hold the session open, then sends the GOAWAY.
  void goaway(moxygen::Goaway goaway) override;

private:
  std::string listener_;
  std::shared_ptr<logging::AccessLogSessionContext> accessLogContext_;
  folly::SocketAddress localAddress_;
  std::shared_ptr<MoqxRelay> relay_;
  // Shared with the session's subscription state, which holds it as the track's consumer.
  std::shared_ptr<analytics::ClientReportCollection> clientReports_;
  std::unique_ptr<analytics::SessionReports> sessionReports_;
};

} // namespace openmoq::moqx
