/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "SubscriptionRegistry.h"

#include <folly/logging/xlog.h>

#include <algorithm>

#include "relay/SessionConfined.h"

namespace openmoq::moqx {

// === UpstreamSubscribePending ===

bool SubscriptionRegistry::UpstreamSubscribePending::complete(
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>> handle,
    moxygen::RequestID requestID,
    std::shared_ptr<const ParticipantInfo> upstream,
    std::shared_ptr<moxygen::Publisher> publisher
) {
  active_ = false;
  return registry_->completeSubscription(
      ftn_,
      epoch_,
      std::move(handle),
      requestID,
      std::move(upstream),
      std::move(publisher)
  );
}

SubscriptionRegistry::UpstreamSubscribePending::~UpstreamSubscribePending() {
  if (active_) {
    registry_->failAndRemove(ftn_, epoch_);
  }
}

// === SubscriptionRegistry ===

std::variant<
    SubscriptionRegistry::FirstSubscriber,
    folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>,
    SubscriptionRegistry::NoPublisher>
SubscriptionRegistry::getOrCreateFromSubscribe(
    const moxygen::FullTrackName& ftn,
    std::shared_ptr<moxygen::MoQForwarder::Callback> callback,
    folly::FunctionRef<FilterChainResult(std::shared_ptr<moxygen::MoQForwarder>)> chainBuilder,
    folly::FunctionRef<std::optional<ForwarderRef>(const std::shared_ptr<moxygen::MoQForwarder>&)>
        refMaker,
    std::optional<moxygen::AbsoluteLocation> largest
) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    auto forwarder = std::make_shared<moxygen::MoQForwarder>(ftn, largest);
    auto ref = refMaker(forwarder);
    if (!ref) {
      return NoPublisher{};
    }
    const EntryEpoch epoch = nextEpoch();
    forwarder->setCallback(std::move(callback));
    auto [consumer, topNFilter, chainHead, ingest] = chainBuilder(forwarder);
    auto [emplaceIt, inserted] = subscriptions_.emplace(
        std::piecewise_construct,
        std::forward_as_tuple(ftn),
        std::forward_as_tuple(*std::move(ref), nullptr, epoch)
    );
    emplaceIt->second.topNFilter = topNFilter;
    emplaceIt->second.chainHead = chainHead;
    emplaceIt->second.ingest = ingest;
    return FirstSubscriber{
        forwarder,
        std::move(consumer),
        UpstreamSubscribePending{this, ftn, epoch}
    };
  }

  // Subsequent subscriber: await in a proper coroutine function (not a lambda)
  // so the parameters live in the heap-allocated coroutine frame, not on the
  // stack of getOrCreateFromSubscribe.
  return awaitSubsequent(this, ftn, it->second.promise.getFuture());
}

folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber> SubscriptionRegistry::awaitSubsequent(
    SubscriptionRegistry* registry,
    moxygen::FullTrackName ftn,
    folly::coro::Future<folly::Unit> future
) {
  co_await std::move(future);                    // throws on first-subscriber failure
  auto sit = registry->subscriptions_.find(ftn); // MUST re-find after suspension
  if (sit == registry->subscriptions_.end()) {
    XLOG(ERR) << "Subscription is GONE for " << ftn;
    co_yield folly::coro::co_error(std::runtime_error("subscription gone"));
  }
  co_return SubsequentSubscriber{sit->second.forwarder};
}

bool SubscriptionRegistry::completeSubscription(
    const moxygen::FullTrackName& ftn,
    EntryEpoch epoch,
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>> handle,
    moxygen::RequestID requestID,
    std::shared_ptr<const ParticipantInfo> upstream,
    std::shared_ptr<moxygen::Publisher> publisher
) {
  if (revokedEpochs_.erase(epoch) > 0) {
    // The publisher accepted a subscription it may no longer serve.
    handle.post([](const auto& upstreamHandle) { upstreamHandle->unsubscribe(); });
    return false;
  }
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || it->second.epoch != epoch) {
    return false;
  }
  auto& rsub = it->second;
  rsub.pendingUpstream.reset();
  rsub.pendingClaim = ForwarderRef{};
  rsub.handle = std::move(handle);
  rsub.requestID = requestID;
  rsub.upstream = std::move(upstream);
  rsub.publisher = std::move(publisher);
  rsub.promise.setValue(folly::unit);
  return true;
}

void SubscriptionRegistry::failAndRemove(const moxygen::FullTrackName& ftn, EntryEpoch epoch) {
  revokedEpochs_.erase(epoch);
  auto it = subscriptions_.find(ftn);
  if (it != subscriptions_.end() && it->second.epoch == epoch) {
    it->second.promise.setException(std::runtime_error("upstream subscribe failed"));
    subscriptions_.erase(it);
  }
}

SubscriptionRegistry::PublishEntry SubscriptionRegistry::createFromPublish(
    const moxygen::FullTrackName& ftn,
    ForwarderRef forwarder,
    std::shared_ptr<const ParticipantInfo> publisherInfo,
    std::shared_ptr<moxygen::Publisher> publisher,
    moxygen::RequestID requestID,
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle,
    folly::FunctionRef<FilterChainResult()> chainBuilder
) {
  std::optional<Evicted> evicted;

  // Move out forwarder+handle before erasing to avoid use-after-free:
  // publishDone → onEmpty may fire during the erase.
  auto it = subscriptions_.find(ftn);
  if (it != subscriptions_.end()) {
    evicted = Evicted{
        std::move(it->second.forwarder),
        std::move(it->second.handle),
        it->second.topNFilter
    };
    subscriptions_.erase(it);
  }

  auto* publisherExec = publisherInfo->executor;
  auto [emplaceIt, inserted] = subscriptions_.emplace(
      std::piecewise_construct,
      std::forward_as_tuple(ftn),
      std::forward_as_tuple(std::move(forwarder), std::move(publisherInfo), nextEpoch())
  );
  auto& rsub = emplaceIt->second;
  rsub.promise.setValue(folly::unit);
  rsub.requestID = requestID;
  rsub.handle = {std::move(handle), publisherExec};
  rsub.publisher = std::move(publisher);
  rsub.isPublish = true;

  auto [consumer, topNFilter, chainHead, ingest] = chainBuilder();
  rsub.topNFilter = topNFilter;
  rsub.chainHead = chainHead;
  rsub.ingest = ingest;
  topNFilter->setActivityTarget(&rsub.lastObjectTime);

  return PublishEntry{std::move(consumer), std::move(evicted)};
}

bool SubscriptionRegistry::holdsHandles() const {
  return std::any_of(subscriptions_.begin(), subscriptions_.end(), [](const auto& entry) {
    return static_cast<bool>(entry.second.handle);
  });
}

bool SubscriptionRegistry::exists(const moxygen::FullTrackName& ftn) const {
  return subscriptions_.find(ftn) != subscriptions_.end();
}

ForwarderRef SubscriptionRegistry::getForwarderRef(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  return it != subscriptions_.end() ? it->second.forwarder : ForwarderRef{};
}

std::optional<SubscriptionRegistry::TopNView>
SubscriptionRegistry::getTopNView(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    return std::nullopt;
  }
  return TopNView{
      it->second.forwarder,
      it->second.topNFilter,
      it->second.chainHead,
      it->second.lastObjectTime
  };
}

std::optional<SubscriptionRegistry::UpstreamView>
SubscriptionRegistry::getUpstreamView(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    return std::nullopt;
  }
  const auto& rsub = it->second;
  return UpstreamView{
      rsub.forwarder,
      rsub.publisher,
      static_cast<bool>(rsub.handle),
      rsub.requestID,
      rsub.upstream ? rsub.upstream->executor : nullptr,
      rsub.isPublish,
      rsub.promise.isFulfilled()
  };
}

std::optional<moxygen::SessionId>
SubscriptionRegistry::upstreamSessionId(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || !it->second.upstream) {
    return std::nullopt;
  }
  return it->second.upstream->sessionId;
}

std::optional<SubscriptionRegistry::FetchView>
SubscriptionRegistry::getFetchView(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    return std::nullopt;
  }
  const auto& rsub = it->second;
  return FetchView{rsub.forwarder, rsub.publisher, rsub.requestID, rsub.promise.isFulfilled()};
}

ForwarderRef SubscriptionRegistry::onPublisherTerminated(const moxygen::FullTrackName& ftn) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    return {};
  }
  auto& rsub = it->second;
  rsub.handle.reset();
  rsub.upstream.reset();
  rsub.publisher.reset();
  // Non-LF only: the entry's ref is owned there, so reading inline is legal.
  auto forwarder = rsub.forwarder.getIfOwned();
  XCHECK(forwarder) << "onPublisherTerminated on a remote-owned entry: " << ftn;
  if (forwarder->empty()) {
    subscriptions_.erase(it);
    return {};
  }
  return rsub.forwarder;
}

void SubscriptionRegistry::remove(const moxygen::FullTrackName& ftn) {
  subscriptions_.erase(ftn);
}

bool SubscriptionRegistry::isCurrentChain(
    const moxygen::FullTrackName& ftn,
    const IngestCounters* ingest
) const {
  auto it = subscriptions_.find(ftn);
  return it != subscriptions_.end() && it->second.ingest.get() == ingest;
}

void SubscriptionRegistry::setPendingUpstream(
    const moxygen::FullTrackName& ftn,
    std::shared_ptr<const ParticipantInfo> upstream
) {
  if (auto it = subscriptions_.find(ftn); it != subscriptions_.end()) {
    it->second.pendingUpstream = std::move(upstream);
  }
}

void SubscriptionRegistry::setPendingClaim(const moxygen::FullTrackName& ftn, ForwarderRef claim) {
  if (auto it = subscriptions_.find(ftn); it != subscriptions_.end()) {
    it->second.pendingClaim = std::move(claim);
  }
}

std::vector<ForwarderRef> SubscriptionRegistry::revokePending(
    const moxygen::TrackNamespace& trackNamespace,
    moxygen::SessionId sessionId
) {
  std::vector<std::pair<moxygen::FullTrackName, EntryEpoch>> revoked;
  std::vector<ForwarderRef> forwarders;
  for (const auto& [ftn, rsub] : subscriptions_) {
    if (rsub.pendingUpstream && !rsub.promise.isFulfilled() &&
        rsub.pendingUpstream->sessionId == sessionId &&
        ftn.trackNamespace.startsWith(trackNamespace)) {
      revoked.emplace_back(ftn, rsub.epoch);
      forwarders.push_back(rsub.forwarder);
      if (rsub.pendingClaim) {
        forwarders.push_back(rsub.pendingClaim);
      }
    }
  }
  for (const auto& [ftn, epoch] : revoked) {
    failAndRemove(ftn, epoch);
    revokedEpochs_.insert(epoch);
  }
  return forwarders;
}

namespace {
// An entry whose chain predates ingest counting reports zeros rather than
// forcing every caller to null-check.
const IngestCounters& ingestOr(const std::shared_ptr<IngestCounters>& p) {
  static const IngestCounters kNone;
  return p ? *p : kNone;
}
} // namespace

void SubscriptionRegistry::removeIf(folly::FunctionRef<bool(const EntryView&)> predicate) {
  for (auto it = subscriptions_.begin(); it != subscriptions_.end();) {
    EntryView view{
        it->first,
        it->second.forwarder,
        it->second.upstream,
        it->second.isPublish,
        it->second.lastObjectTime,
        ingestOr(it->second.ingest)
    };
    if (predicate(view)) {
      it = subscriptions_.erase(it);
    } else {
      ++it;
    }
  }
}

void SubscriptionRegistry::forEachName(folly::FunctionRef<void(const moxygen::FullTrackName&)> fn
) const {
  for (const auto& [ftn, rsub] : subscriptions_) {
    fn(ftn);
  }
}

void SubscriptionRegistry::forEach(folly::FunctionRef<void(const EntryView&)> fn) const {
  for (const auto& [ftn, rsub] : subscriptions_) {
    fn(EntryView{
        ftn,
        rsub.forwarder,
        rsub.upstream,
        rsub.isPublish,
        rsub.lastObjectTime,
        ingestOr(rsub.ingest)
    });
  }
}

} // namespace openmoq::moqx
