/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include <moxygen/MoQConsumers.h>
#include <moxygen/Publisher.h>
#include <moxygen/events/MoQExecutor.h>

namespace openmoq::moqx::analytics {

class ClientReportCollection;
class ReportSubscription;

// The relay's name as a report's reporter ID: characters other than letters, digits, `.`, `_`
// and `-` become `_`, followed by `.` and 8 random hex digits.
std::string makeReporterId(std::string_view relayId);

struct SessionReportSettings {
  std::string reporterId;
  std::chrono::milliseconds interval{2000};
};

// Serves one client session's `.session/analytics`: the relay's reports about that session,
// one per interval, as the objects of one open group on one stream. Every call runs on the
// session's executor.
class SessionReports {
public:
  // The settings must outlive the session. collection is null when the relay does not collect
  // this client's reports.
  SessionReports(
      const SessionReportSettings& settings,
      moxygen::MoQExecutor* exec,
      uint64_t sessionId,
      uint64_t sessionUid,
      std::shared_ptr<ClientReportCollection> collection
  );
  ~SessionReports();

  // Answers the client's SUBSCRIBE. A session has one subscription at a time.
  moxygen::Publisher::SubscribeResult
  subscribe(moxygen::SubscribeRequest sub, std::shared_ptr<moxygen::TrackConsumer> consumer);

  // Sends a last report with the session `draining`, then ends the track, so that it does not
  // hold a draining session open.
  void goaway();
  void stop();

private:
  const SessionReportSettings& settings_;
  moxygen::MoQExecutor* exec_;
  const uint64_t sessionId_;
  const uint64_t sessionUid_;
  std::shared_ptr<ClientReportCollection> collection_;
  // Shared with the session, which holds it as the subscription's handle.
  std::shared_ptr<ReportSubscription> subscription_;
  bool draining_{false};
};

} // namespace openmoq::moqx::analytics
