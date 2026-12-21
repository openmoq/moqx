/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/DependentRequestTracker.h"

#include <moxygen/MoQSession.h>

#include <folly/coro/Error.h>
#include <folly/logging/xlog.h>

#include <algorithm>

using namespace moxygen;

namespace openmoq::moqx {

namespace {
constexpr size_t kMinPrune = 16;
} // namespace

void DependentRequestTracker::ParentRequest::done() {
  if (!active_) {
    return;
  }
  active_ = false;
  owner_->releaseParent(*this);
}

void DependentRequestTracker::ParentRequest::revoke() {
  if (!active_) {
    return;
  }
  active_ = false;
  owner_->revokeParent(*this);
}

std::unique_ptr<DependentRequestTracker::ParentRequest>
DependentRequestTracker::addParent(ChildRequest::Type childType, TrackNamespace prefix) {
  auto parent = std::make_unique<ParentRequest>(shared_from_this(), childType, prefix);
  parentsByPrefix_[static_cast<size_t>(childType)][std::move(prefix)].push_back(parent.get());
  return parent;
}

folly::coro::Task<Publisher::SubscribeResult> DependentRequestTracker::sendSubscribe(
    const FullTrackName& ftn,
    std::weak_ptr<TrackConsumer> consumer,
    folly::coro::Task<Publisher::SubscribeResult> send
) {
  if (exempt_) {
    return send;
  }
  auto child = admitChild(ChildRequest::Type::Subscribe, ftn);
  if (!child) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(folly::makeUnexpected(SubscribeError{
        MoQSession::failedLocalRequestID(),
        SubscribeErrorCode::INTERNAL_ERROR,
        "publisher is not authorized for the namespace"
    }));
  }
  return awaitSubscribeOk(std::move(child), std::move(consumer), std::move(send));
}

folly::coro::Task<Publisher::SubscribeResult> DependentRequestTracker::awaitSubscribeOk(
    std::shared_ptr<ChildRequest> child,
    std::weak_ptr<TrackConsumer> consumer,
    folly::coro::Task<Publisher::SubscribeResult> send
) {
  auto attempt = co_await folly::coro::co_awaitTry(std::move(send));
  if (attempt.hasException()) {
    child->state_ = ChildRequest::State::Ended;
    co_yield folly::coro::co_error(std::move(attempt.exception()));
  }
  auto result = std::move(attempt.value());
  if (result.hasError()) {
    child->state_ = ChildRequest::State::Ended;
    co_return result;
  }
  if (child->state_ == ChildRequest::State::Ended) {
    auto requestID = result.value()->subscribeOk().requestID;
    result.value()->unsubscribe();
    co_return folly::makeUnexpected(SubscribeError{
        requestID,
        SubscribeErrorCode::INTERNAL_ERROR,
        "publisher authorization ended"
    });
  }
  child->handle_ = result.value();
  child->consumer_ = std::move(consumer);
  child->state_ = ChildRequest::State::Active;
  co_return result;
}

Subscriber::PublishResult DependentRequestTracker::sendPublish(
    const FullTrackName& ftn,
    std::weak_ptr<Publisher::SubscriptionHandle> handle,
    folly::FunctionRef<Subscriber::PublishResult()> send
) {
  if (exempt_) {
    return send();
  }
  auto child = admitChild(ChildRequest::Type::Publish, ftn);
  if (!child) {
    return folly::makeUnexpected(PublishError{
        MoQSession::failedLocalRequestID(),
        PublishErrorCode::INTERNAL_ERROR,
        "subscriber is not authorized for the track"
    });
  }
  auto result = [&] {
    try {
      return send();
    } catch (...) {
      child->state_ = ChildRequest::State::Ended;
      throw;
    }
  }();
  if (result.hasError()) {
    child->state_ = ChildRequest::State::Ended;
    return result;
  }
  child->handle_ = std::move(handle);
  child->consumer_ = result.value().consumer;
  child->state_ = ChildRequest::State::Active;
  return result;
}

void DependentRequestTracker::endChildBothWays(ChildRequest& child) {
  child.state_ = ChildRequest::State::Ended;
  auto handle = child.handle_.lock();
  auto consumer = child.consumer_.lock();
  const bool subscribe = child.type_ == ChildRequest::Type::Subscribe;
  XLOG(INFO) << "Ending " << (subscribe ? "SUBSCRIBE" : "PUBLISH") << " for " << child.ftn_
             << ": the authorization it depends on ended";
  if (handle) {
    handle->unsubscribe();
  }
  if (consumer) {
    // The relay passes a SUBSCRIBE's PUBLISH_DONE on to subscribers who are still authorized.
    (void)consumer->publishDone(
        subscribe
            ? PublishDone{RequestID(0), PublishDoneStatusCode::INTERNAL_ERROR, 0, "publisher authorization ended"}
            : PublishDone{RequestID(0), PublishDoneStatusCode::EXPIRED, 0, "subscriber authorization expired"}
    );
  }
}

void DependentRequestTracker::pruneFinishedChildren(ParentRequest& parent) {
  std::erase_if(parent.children_, [](const auto& child) { return child->finished(); });
  parent.pruneAt_ = std::max(kMinPrune, 2 * parent.children_.size());
}

void DependentRequestTracker::addChild(ParentRequest& parent, std::shared_ptr<ChildRequest> child) {
  parent.children_.push_back(std::move(child));
  if (parent.children_.size() >= parent.pruneAt_) {
    pruneFinishedChildren(parent);
  }
}

DependentRequestTracker::ParentRequest* DependentRequestTracker::findCoveringParent(
    ChildRequest::Type type,
    const TrackNamespace& ns
) const {
  const auto& parents = parentsByPrefix_[static_cast<size_t>(type)];
  TrackNamespace prefix = ns;
  while (true) {
    if (auto it = parents.find(prefix); it != parents.end()) {
      return it->second.front();
    }
    if (prefix.trackNamespace.empty()) {
      return nullptr;
    }
    prefix.trackNamespace.pop_back();
  }
}

std::shared_ptr<ChildRequest>
DependentRequestTracker::admitChild(ChildRequest::Type type, const FullTrackName& ftn) {
  auto* parent = findCoveringParent(type, ftn.trackNamespace);
  if (!parent) {
    return nullptr;
  }
  auto child = std::make_shared<ChildRequest>(type, ftn);
  addChild(*parent, child);
  return child;
}

std::vector<std::shared_ptr<ChildRequest>>
DependentRequestTracker::releaseParent(ParentRequest& parent) {
  auto children = std::move(parent.children_);
  removeParent(parent);
  std::vector<std::shared_ptr<ChildRequest>> uncovered;
  for (auto& child : children) {
    if (child->finished()) {
      continue;
    }
    if (auto* other = findCoveringParent(child->type_, child->ftn_.trackNamespace)) {
      addChild(*other, std::move(child));
    } else {
      uncovered.push_back(std::move(child));
    }
  }
  return uncovered;
}

void DependentRequestTracker::revokeParent(ParentRequest& parent) {
  auto ending = releaseParent(parent);
  // Ending a child can call back into the tracker, so the list is settled first.
  for (auto& child : ending) {
    if (child->state_ == ChildRequest::State::Active) {
      endChildBothWays(*child);
    } else {
      child->state_ = ChildRequest::State::Ended;
    }
  }
}

void DependentRequestTracker::removeParent(const ParentRequest& parent) {
  auto& parents = parentsByPrefix_[static_cast<size_t>(parent.childType_)];
  auto it = parents.find(parent.prefix_);
  if (it == parents.end()) {
    return;
  }
  std::erase_if(it->second, [&](const ParentRequest* p) { return p == &parent; });
  if (it->second.empty()) {
    parents.erase(it);
  }
}

} // namespace openmoq::moqx
