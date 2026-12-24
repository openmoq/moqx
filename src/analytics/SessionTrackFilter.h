/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>
#include <string_view>

#include <moxygen/MoQTypes.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>

namespace openmoq::moqx::analytics {

// The first element of every session-level track's namespace.
inline constexpr std::string_view kSessionNamespace = ".session";
inline constexpr std::string_view kAnalyticsTrack = "analytics";

// Session-level tracks belong to one session: the relay never routes, caches or lists them.
inline bool inSessionNamespace(const moxygen::TrackNamespace& ns) {
  return !ns.trackNamespace.empty() && ns.trackNamespace.front() == kSessionNamespace;
}

moxygen::FullTrackName sessionAnalyticsTrack();

class ClientReportCollection;
class SessionReports;

// Answers a client's requests for session-level tracks before they reach the relay, and passes
// every other request on.
class SessionTrackPublisherFilter : public moxygen::Publisher {
public:
  // reports serves the session's `.session/analytics`; null when the relay does not serve it to
  // this session. The session owns it and outlives its own requests.
  explicit SessionTrackPublisherFilter(
      std::shared_ptr<moxygen::Publisher> downstream,
      SessionReports* reports = nullptr
  )
      : downstream_(std::move(downstream)), reports_(reports) {}

  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  ) override;

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override;

  folly::coro::Task<SubscribeNamespaceResult> subscribeNamespace(
      moxygen::SubscribeNamespace subNs,
      std::shared_ptr<NamespacePublishHandle> handle
  ) override;

  folly::coro::Task<SubscribeTracksResult> subscribeTracks(
      moxygen::SubscribeTracks subTracks,
      std::shared_ptr<TracksPublishHandle> handle = nullptr
  ) override;

  folly::coro::Task<TrackStatusResult> trackStatus(const moxygen::TrackStatus req) override;

  void goaway(moxygen::Goaway goaway) override;

private:
  std::shared_ptr<moxygen::Publisher> downstream_;
  SessionReports* reports_;
};

class SessionTrackSubscriberFilter : public moxygen::Subscriber {
public:
  // collection takes the client's PUBLISH of `.session/analytics`; null when the relay does not
  // collect this session's reports. The session owns it and outlives its own requests.
  explicit SessionTrackSubscriberFilter(
      std::shared_ptr<moxygen::Subscriber> downstream,
      ClientReportCollection* collection = nullptr
  )
      : downstream_(std::move(downstream)), collection_(collection) {}

  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::SubscriptionHandle> handle
  ) override;

  folly::coro::Task<PublishNamespaceResult> publishNamespace(
      moxygen::PublishNamespace pubNs,
      std::shared_ptr<PublishNamespaceCallback> callback
  ) override;

  void goaway(moxygen::Goaway goaway) override;

private:
  std::shared_ptr<moxygen::Subscriber> downstream_;
  ClientReportCollection* collection_;
};

} // namespace openmoq::moqx::analytics
