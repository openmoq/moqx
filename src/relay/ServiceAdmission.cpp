/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/ServiceAdmission.h"

using namespace moxygen;

namespace openmoq::moqx {
namespace {

RequestError drainingError(RequestID id) {
  // GOING_AWAY requires GOAWAY, which this admission-only operation does not
  // send. INTERNAL_ERROR is the generic request failure on every supported draft.
  return {id, RequestErrorCode::INTERNAL_ERROR, "Service is draining"};
}

} // namespace

folly::coro::Task<Publisher::SubscribeResult>
AdmissionPublisherFilter::subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) {
  if (admission_->draining()) {
    return folly::coro::makeTask<SubscribeResult>(folly::makeUnexpected(drainingError(sub.requestID)
    ));
  }
  return downstream_->subscribe(std::move(sub), std::move(consumer));
}

folly::coro::Task<Publisher::FetchResult>
AdmissionPublisherFilter::fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) {
  if (admission_->draining()) {
    return folly::coro::makeTask<FetchResult>(folly::makeUnexpected(drainingError(fetch.requestID))
    );
  }
  return downstream_->fetch(std::move(fetch), std::move(consumer));
}

folly::coro::Task<Publisher::SubscribeNamespaceResult> AdmissionPublisherFilter::subscribeNamespace(
    SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> handle
) {
  if (admission_->draining()) {
    return folly::coro::makeTask<SubscribeNamespaceResult>(
        folly::makeUnexpected(drainingError(subNs.requestID))
    );
  }
  return downstream_->subscribeNamespace(std::move(subNs), std::move(handle));
}

folly::coro::Task<Publisher::SubscribeTracksResult> AdmissionPublisherFilter::subscribeTracks(
    SubscribeTracks subTracks,
    std::shared_ptr<TracksPublishHandle> handle
) {
  if (admission_->draining()) {
    return folly::coro::makeTask<SubscribeTracksResult>(
        folly::makeUnexpected(drainingError(subTracks.requestID))
    );
  }
  return downstream_->subscribeTracks(std::move(subTracks), std::move(handle));
}

folly::coro::Task<Publisher::TrackStatusResult>
AdmissionPublisherFilter::trackStatus(TrackStatus req) {
  if (admission_->draining()) {
    return folly::coro::makeTask<TrackStatusResult>(
        folly::makeUnexpected(drainingError(req.requestID))
    );
  }
  return downstream_->trackStatus(std::move(req));
}

Subscriber::PublishResult
AdmissionSubscriberFilter::publish(PublishRequest pub, std::shared_ptr<SubscriptionHandle> handle) {
  if (admission_->draining()) {
    return folly::makeUnexpected(drainingError(pub.requestID));
  }
  return downstream_->publish(std::move(pub), std::move(handle));
}

folly::coro::Task<Subscriber::PublishNamespaceResult> AdmissionSubscriberFilter::publishNamespace(
    PublishNamespace pubNs,
    std::shared_ptr<PublishNamespaceCallback> callback
) {
  if (admission_->draining()) {
    return folly::coro::makeTask<PublishNamespaceResult>(
        folly::makeUnexpected(drainingError(pubNs.requestID))
    );
  }
  return downstream_->publishNamespace(std::move(pubNs), std::move(callback));
}

} // namespace openmoq::moqx
