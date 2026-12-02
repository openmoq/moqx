/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "auth/Auth.h"
#include "relay/DependentRequestTracker.h"

#include <moxygen/MoQVersions.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>
#include <moxygen/events/MoQExecutor.h>

#include <folly/coro/Task.h>
#include <memory>

namespace openmoq::moqx {

class ReciprocalMoqtPeerHandler;

// Per-session publisher-side auth gate: authorizes each request against the
// session's grants, then forwards to the downstream publisher.
class AuthPublisherFilter : public moxygen::Publisher {
public:
  AuthPublisherFilter(
      std::shared_ptr<moxygen::Publisher> downstream,
      std::shared_ptr<const auth::AuthTokenVerifier> verifier,
      std::shared_ptr<const std::vector<auth::Grants>> grants,
      const ReciprocalMoqtPeerHandler* reciprocal,
      moxygen::MoQExecutor* exec,
      uint64_t connectionId = 0,
      uint64_t draftVersion = moxygen::kVersionDraft18,
      std::shared_ptr<DependentRequestTracker> depTracker = nullptr
  )
      : downstream_(std::move(downstream)), verifier_(std::move(verifier)),
        grants_(std::move(grants)), reciprocal_(reciprocal), exec_(exec),
        connectionId_(connectionId), draftVersion_(draftVersion),
        depTracker_(std::move(depTracker)) {}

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
      std::shared_ptr<PublishBlockedHandle> publishBlockedHandle = nullptr
  ) override;

  folly::coro::Task<TrackStatusResult> trackStatus(const moxygen::TrackStatus req) override;

  void goaway(moxygen::Goaway g) override;

private:
  std::shared_ptr<moxygen::Publisher> downstream_;
  std::shared_ptr<const auth::AuthTokenVerifier> verifier_;
  std::shared_ptr<const std::vector<auth::Grants>> grants_;
  // Owned by the peering backend, which outlives every session. Null without reciprocal peering.
  const ReciprocalMoqtPeerHandler* reciprocal_;
  // The session's executor, which runs revalidation timers.
  moxygen::MoQExecutor* exec_;
  uint64_t connectionId_;
  // The session's negotiated version, which decides the reset codes it can carry.
  uint64_t draftVersion_;
  std::shared_ptr<DependentRequestTracker> depTracker_;
};

// Per-session subscriber-side auth gate: authorizes PUBLISH/PUBLISH_NAMESPACE,
// then forwards to the downstream subscriber.
class AuthSubscriberFilter : public moxygen::Subscriber {
public:
  AuthSubscriberFilter(
      std::shared_ptr<moxygen::Subscriber> downstream,
      std::shared_ptr<const auth::AuthTokenVerifier> verifier,
      std::shared_ptr<const std::vector<auth::Grants>> grants,
      moxygen::MoQExecutor* exec,
      uint64_t connectionId = 0,
      std::shared_ptr<DependentRequestTracker> depTracker = nullptr
  )
      : downstream_(std::move(downstream)), verifier_(std::move(verifier)),
        grants_(std::move(grants)), exec_(exec), connectionId_(connectionId),
        depTracker_(std::move(depTracker)) {}

  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::SubscriptionHandle> handle
  ) override;

  folly::coro::Task<PublishNamespaceResult> publishNamespace(
      moxygen::PublishNamespace pubNs,
      std::shared_ptr<PublishNamespaceCallback> callback
  ) override;

  void goaway(moxygen::Goaway g) override;

private:
  std::shared_ptr<moxygen::Subscriber> downstream_;
  std::shared_ptr<const auth::AuthTokenVerifier> verifier_;
  std::shared_ptr<const std::vector<auth::Grants>> grants_;
  // The session's executor, which runs revalidation timers.
  moxygen::MoQExecutor* exec_;
  uint64_t connectionId_;
  std::shared_ptr<DependentRequestTracker> depTracker_;
};

} // namespace openmoq::moqx
