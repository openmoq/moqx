/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <atomic>
#include <mutex>
#include <unordered_set>

#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>

namespace openmoq::moqx {

// Shared by every listener and session serving one service. Closing admission is
// permanent for this process. It leaves already accepted request handles intact.
class ServiceAdmission {
public:
  struct Status {
    bool draining;
    size_t admittedSessions;
  };

  // Serialized with beginDrain(): a session is either counted or refused.
  // This runs before SETUP completes; count it until its session-end callback.
  bool accept(moxygen::SessionId id) {
    std::lock_guard lock(mutex_);
    if (draining_) {
      return false;
    }
    sessions_.insert(id);
    return true;
  }

  // A rejected SETUP may also reach onSessionEnd; erasing it is harmless.
  void end(moxygen::SessionId id) {
    std::lock_guard lock(mutex_);
    sessions_.erase(id);
  }

  Status beginDrain() {
    std::lock_guard lock(mutex_);
    draining_ = true;
    return {true, sessions_.size()};
  }

  Status status() const {
    std::lock_guard lock(mutex_);
    return {draining_, sessions_.size()};
  }

  bool draining() const { return draining_.load(); }

private:
  std::atomic<bool> draining_{false};
  mutable std::mutex mutex_;
  std::unordered_set<moxygen::SessionId, moxygen::SessionId::hash> sessions_;
};

// Gate new requests before they can queue work on a relay executor. Existing
// request handles (including updates, cancellation and media) bypass this gate.
class AdmissionPublisherFilter : public moxygen::Publisher {
public:
  AdmissionPublisherFilter(
      std::shared_ptr<moxygen::Publisher> downstream,
      std::shared_ptr<ServiceAdmission> admission
  )
      : downstream_(std::move(downstream)), admission_(std::move(admission)) {}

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
  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus req) override;
  void goaway(moxygen::Goaway goaway) override { downstream_->goaway(std::move(goaway)); }

private:
  std::shared_ptr<moxygen::Publisher> downstream_;
  std::shared_ptr<ServiceAdmission> admission_;
};

class AdmissionSubscriberFilter : public moxygen::Subscriber {
public:
  AdmissionSubscriberFilter(
      std::shared_ptr<moxygen::Subscriber> downstream,
      std::shared_ptr<ServiceAdmission> admission
  )
      : downstream_(std::move(downstream)), admission_(std::move(admission)) {}

  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::SubscriptionHandle> handle
  ) override;
  folly::coro::Task<PublishNamespaceResult> publishNamespace(
      moxygen::PublishNamespace pubNs,
      std::shared_ptr<PublishNamespaceCallback> callback
  ) override;
  void goaway(moxygen::Goaway goaway) override { downstream_->goaway(std::move(goaway)); }

private:
  std::shared_ptr<moxygen::Subscriber> downstream_;
  std::shared_ptr<ServiceAdmission> admission_;
};

} // namespace openmoq::moqx
