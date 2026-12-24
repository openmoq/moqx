/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/SessionTrackFilter.h"

#include <string>
#include <vector>

#include "analytics/ClientReportCollection.h"
#include "analytics/SessionReports.h"

namespace openmoq::moqx::analytics {

namespace {

constexpr const char* kNoSuchTrack = "no such session track";

moxygen::RequestError doesNotExist(moxygen::RequestID requestID) {
  return moxygen::RequestError{
      .requestID = requestID,
      .errorCode = moxygen::RequestErrorCode::DOES_NOT_EXIST,
      .reasonPhrase = kNoSuchTrack,
  };
}

} // namespace

moxygen::FullTrackName sessionAnalyticsTrack() {
  return moxygen::FullTrackName{
      moxygen::TrackNamespace(std::vector<std::string>{std::string(kSessionNamespace)}),
      std::string(kAnalyticsTrack)
  };
}

folly::coro::Task<moxygen::Publisher::SubscribeResult> SessionTrackPublisherFilter::subscribe(
    moxygen::SubscribeRequest sub,
    std::shared_ptr<moxygen::TrackConsumer> consumer
) {
  if (inSessionNamespace(sub.fullTrackName.trackNamespace)) {
    if (reports_ && sub.fullTrackName == sessionAnalyticsTrack()) {
      return folly::coro::makeTask<SubscribeResult>(
          reports_->subscribe(std::move(sub), std::move(consumer))
      );
    }
    return folly::coro::makeTask<SubscribeResult>(folly::makeUnexpected(doesNotExist(sub.requestID))
    );
  }
  return downstream_->subscribe(std::move(sub), std::move(consumer));
}

folly::coro::Task<moxygen::Publisher::FetchResult> SessionTrackPublisherFilter::fetch(
    moxygen::Fetch fetch,
    std::shared_ptr<moxygen::FetchConsumer> consumer
) {
  if (inSessionNamespace(fetch.fullTrackName.trackNamespace)) {
    return folly::coro::makeTask<FetchResult>(folly::makeUnexpected(doesNotExist(fetch.requestID)));
  }
  return downstream_->fetch(std::move(fetch), std::move(consumer));
}

folly::coro::Task<moxygen::Publisher::SubscribeNamespaceResult>
SessionTrackPublisherFilter::subscribeNamespace(
    moxygen::SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> handle
) {
  if (inSessionNamespace(subNs.trackNamespacePrefix)) {
    return folly::coro::makeTask<SubscribeNamespaceResult>(
        folly::makeUnexpected(doesNotExist(subNs.requestID))
    );
  }
  return downstream_->subscribeNamespace(std::move(subNs), std::move(handle));
}

folly::coro::Task<moxygen::Publisher::SubscribeTracksResult>
SessionTrackPublisherFilter::subscribeTracks(
    moxygen::SubscribeTracks subTracks,
    std::shared_ptr<TracksPublishHandle> handle
) {
  if (inSessionNamespace(subTracks.trackNamespacePrefix)) {
    return folly::coro::makeTask<SubscribeTracksResult>(
        folly::makeUnexpected(doesNotExist(subTracks.requestID))
    );
  }
  return downstream_->subscribeTracks(std::move(subTracks), std::move(handle));
}

folly::coro::Task<moxygen::Publisher::TrackStatusResult>
SessionTrackPublisherFilter::trackStatus(const moxygen::TrackStatus req) {
  if (inSessionNamespace(req.fullTrackName.trackNamespace)) {
    return folly::coro::makeTask<TrackStatusResult>(folly::makeUnexpected(doesNotExist(req.requestID
    )));
  }
  return downstream_->trackStatus(req);
}

void SessionTrackPublisherFilter::goaway(moxygen::Goaway goaway) {
  downstream_->goaway(std::move(goaway));
}

moxygen::Subscriber::PublishResult SessionTrackSubscriberFilter::publish(
    moxygen::PublishRequest pub,
    std::shared_ptr<moxygen::SubscriptionHandle> handle
) {
  if (inSessionNamespace(pub.fullTrackName.trackNamespace)) {
    if (collection_ && pub.fullTrackName == sessionAnalyticsTrack()) {
      return collection_->published(std::move(pub), std::move(handle));
    }
    return folly::makeUnexpected(moxygen::PublishError{
        .requestID = pub.requestID,
        .errorCode = moxygen::PublishErrorCode::UNINTERESTED,
        .reasonPhrase = "session tracks are not accepted",
    });
  }
  return downstream_->publish(std::move(pub), std::move(handle));
}

folly::coro::Task<moxygen::Subscriber::PublishNamespaceResult>
SessionTrackSubscriberFilter::publishNamespace(
    moxygen::PublishNamespace pubNs,
    std::shared_ptr<PublishNamespaceCallback> callback
) {
  if (inSessionNamespace(pubNs.trackNamespace)) {
    return folly::coro::makeTask<PublishNamespaceResult>(
        folly::makeUnexpected(moxygen::PublishNamespaceError{
            .requestID = pubNs.requestID,
            .errorCode = moxygen::PublishNamespaceErrorCode::UNINTERESTED,
            .reasonPhrase = "session namespaces are not accepted",
        })
    );
  }
  return downstream_->publishNamespace(std::move(pubNs), std::move(callback));
}

void SessionTrackSubscriberFilter::goaway(moxygen::Goaway goaway) {
  downstream_->goaway(std::move(goaway));
}

} // namespace openmoq::moqx::analytics
