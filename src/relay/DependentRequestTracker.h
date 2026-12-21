/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <moxygen/MoQConsumers.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>

#include <folly/Function.h>
#include <folly/container/F14Map.h>
#include <folly/coro/Task.h>

#include <array>
#include <memory>
#include <vector>

namespace openmoq::moqx {

// A request the relay sends a session because of a parent request that session sent it.
class ChildRequest {
public:
  // A SUBSCRIBE under a PUBLISH_NAMESPACE, or a PUBLISH under a SUBSCRIBE_TRACKS.
  enum class Type { Subscribe, Publish };

  ChildRequest(Type type, moxygen::FullTrackName ftn) : type_(type), ftn_(std::move(ftn)) {}

private:
  friend class DependentRequestTracker;
  enum class State { Pending, Active, Ended };

  bool finished() const {
    return state_ == State::Ended || (state_ == State::Active && handle_.expired());
  }

  Type type_;
  moxygen::FullTrackName ftn_;
  State state_{State::Pending};
  std::weak_ptr<moxygen::Publisher::SubscriptionHandle> handle_;
  std::weak_ptr<moxygen::TrackConsumer> consumer_;
};

// Admits a child only while an active parent covers its track, and ends it when that parent is
// revoked and no other covers it. Confined to the session's executor.
class DependentRequestTracker : public std::enable_shared_from_this<DependentRequestTracker> {
public:
  class ParentRequest {
  public:
    ParentRequest(
        std::shared_ptr<DependentRequestTracker> owner,
        ChildRequest::Type childType,
        moxygen::TrackNamespace prefix
    )
        : owner_(std::move(owner)), childType_(childType), prefix_(std::move(prefix)) {}
    ParentRequest(const ParentRequest&) = delete;
    ParentRequest& operator=(const ParentRequest&) = delete;
    ~ParentRequest() { done(); }

    // The parent ended normally. Its children move to another active parent that covers them,
    // or carry on untracked.
    void done();
    void revoke();

  private:
    friend class DependentRequestTracker;

    std::shared_ptr<DependentRequestTracker> owner_;
    ChildRequest::Type childType_;
    moxygen::TrackNamespace prefix_;
    bool active_{true};
    // Each child belongs to exactly one parent.
    std::vector<std::shared_ptr<ChildRequest>> children_;
    size_t pruneAt_{0};
  };

  std::unique_ptr<ParentRequest>
  addParent(ChildRequest::Type childType, moxygen::TrackNamespace prefix);

  // For a peer relay's session, whose children do not come from requests the peer sent.
  void exemptPeerSession() { exempt_ = true; }

  // `send` has not started. One revoked in flight fails and is unsubscribed on SUBSCRIBE_OK.
  folly::coro::Task<moxygen::Publisher::SubscribeResult> sendSubscribe(
      const moxygen::FullTrackName& ftn,
      std::weak_ptr<moxygen::TrackConsumer> consumer,
      folly::coro::Task<moxygen::Publisher::SubscribeResult> send
  );

  moxygen::Subscriber::PublishResult sendPublish(
      const moxygen::FullTrackName& ftn,
      std::weak_ptr<moxygen::Publisher::SubscriptionHandle> handle,
      folly::FunctionRef<moxygen::Subscriber::PublishResult()> send
  );

private:
  using ParentsByPrefix = folly::F14FastMap<
      moxygen::TrackNamespace,
      std::vector<ParentRequest*>,
      moxygen::TrackNamespace::hash>;

  static folly::coro::Task<moxygen::Publisher::SubscribeResult> awaitSubscribeOk(
      std::shared_ptr<ChildRequest> child,
      std::weak_ptr<moxygen::TrackConsumer> consumer,
      folly::coro::Task<moxygen::Publisher::SubscribeResult> send
  );
  // Unsubscribes, then sends PUBLISH_DONE the other way.
  static void endChildBothWays(ChildRequest& child);
  static void pruneFinishedChildren(ParentRequest& parent);
  static void addChild(ParentRequest& parent, std::shared_ptr<ChildRequest> child);

  // Looks up each prefix of ns, longest first.
  ParentRequest*
  findCoveringParent(ChildRequest::Type type, const moxygen::TrackNamespace& ns) const;
  // Null when no active parent covers ftn.
  std::shared_ptr<ChildRequest>
  admitChild(ChildRequest::Type type, const moxygen::FullTrackName& ftn);
  // Moves the parent's live children to the active parents that cover them; returns the rest.
  std::vector<std::shared_ptr<ChildRequest>> releaseParent(ParentRequest& parent);
  void revokeParent(ParentRequest& parent);
  void removeParent(const ParentRequest& parent);

  // Indexed by ChildRequest::Type.
  std::array<ParentsByPrefix, 2> parentsByPrefix_;
  bool exempt_{false};
};

} // namespace openmoq::moqx
