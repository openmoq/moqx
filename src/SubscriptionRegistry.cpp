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

namespace {
bool anyLiveSource(const SubscriptionRegistry::Sources& sources) {
  return std::any_of(sources.begin(), sources.end(), [](const auto& source) {
    return static_cast<bool>(source.handle);
  });
}
} // namespace

// === PendingEntry ===

SubscriptionRegistry::PendingEntry::Completion SubscriptionRegistry::PendingEntry::complete(
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>>& handle,
    moxygen::RequestID requestID
) {
  active_ = false;
  return registry_->completeSubscription(ftn_, epoch_, handle, requestID);
}

bool SubscriptionRegistry::PendingEntry::fail() {
  if (!active_) {
    return false;
  }
  active_ = false;
  return registry_->dropFirstSource(ftn_, epoch_);
}

SubscriptionRegistry::PendingEntry::~PendingEntry() {
  fail();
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
    folly::FunctionRef<std::optional<FirstSource>(const std::shared_ptr<moxygen::MoQForwarder>&)>
        firstSource,
    std::optional<moxygen::AbsoluteLocation> largest,
    bool active
) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    auto forwarder = std::make_shared<moxygen::MoQForwarder>(ftn, largest);
    auto first = firstSource(forwarder);
    if (!first) {
      return NoPublisher{};
    }
    const EntryEpoch epoch = nextEpoch();
    forwarder->setCallback(std::move(callback));
    auto [consumer, topNFilter, chainHead, ingest] = chainBuilder(forwarder);
    auto [emplaceIt, inserted] = subscriptions_.emplace(
        std::piecewise_construct,
        std::forward_as_tuple(ftn),
        std::forward_as_tuple(std::move(first->forwarder), epoch)
    );
    emplaceIt->second.sources.push_back(Source{std::move(first->participant)});
    emplaceIt->second.topNFilter = topNFilter;
    emplaceIt->second.chainHead = chainHead;
    emplaceIt->second.ingest = ingest;
    emplaceIt->second.active = active;
    return FirstSubscriber{forwarder, std::move(consumer), PendingEntry{this, ftn, epoch}};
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

SubscriptionRegistry::PendingEntry::Completion SubscriptionRegistry::completeSubscription(
    const moxygen::FullTrackName& ftn,
    EntryEpoch epoch,
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>>& handle,
    moxygen::RequestID requestID
) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || it->second.epoch != epoch) {
    return PendingEntry::Completion::Gone;
  }
  auto& rsub = it->second;
  rsub.promise.setValue(folly::unit);
  auto first = std::find_if(rsub.sources.begin(), rsub.sources.end(), [](const Source& source) {
    return source.input == 0;
  });
  if (first == rsub.sources.end()) {
    return PendingEntry::Completion::Evicted;
  }
  first->requestID = requestID;
  first->handle = std::move(handle);
  return PendingEntry::Completion::Live;
}

bool SubscriptionRegistry::dropFirstSource(const moxygen::FullTrackName& ftn, EntryEpoch epoch) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || it->second.epoch != epoch) {
    return false;
  }
  auto& rsub = it->second;
  rsub.sources.erase(
      std::remove_if(
          rsub.sources.begin(),
          rsub.sources.end(),
          [](const Source& source) { return source.input == 0; }
      ),
      rsub.sources.end()
  );
  if (!rsub.sources.empty()) {
    rsub.promise.setValue(folly::unit);
    return true;
  }
  rsub.promise.setException(std::runtime_error("upstream subscribe failed"));
  subscriptions_.erase(it);
  return false;
}

SubscriptionRegistry::PublishEntry SubscriptionRegistry::createFromPublish(
    const moxygen::FullTrackName& ftn,
    FirstSource first,
    folly::FunctionRef<FilterChainResult()> chainBuilder,
    bool active
) {
  std::optional<Evicted> evicted;

  // Move out forwarder+handle before erasing to avoid use-after-free:
  // publishDone → onEmpty may fire during the erase.
  auto it = subscriptions_.find(ftn);
  if (it != subscriptions_.end()) {
    evicted = Evicted{
        std::move(it->second.forwarder),
        std::move(it->second.sources),
        it->second.topNFilter
    };
    subscriptions_.erase(it);
  }

  const EntryEpoch epoch = nextEpoch();
  auto [emplaceIt, inserted] = subscriptions_.emplace(
      std::piecewise_construct,
      std::forward_as_tuple(ftn),
      std::forward_as_tuple(std::move(first.forwarder), epoch)
  );
  auto& rsub = emplaceIt->second;
  rsub.sources.push_back(Source{
      .participant = std::move(first.participant),
      .isPublish = true,
  });
  rsub.isPublish = true;
  rsub.active = active;

  auto [consumer, topNFilter, chainHead, ingest] = chainBuilder();
  rsub.topNFilter = topNFilter;
  rsub.chainHead = chainHead;
  rsub.ingest = ingest;
  topNFilter->setActivityTarget(&rsub.lastObjectTime);

  return PublishEntry{std::move(consumer), std::move(evicted), PendingEntry{this, ftn, epoch}};
}

bool SubscriptionRegistry::holdsHandles() const {
  return std::any_of(subscriptions_.begin(), subscriptions_.end(), [](const auto& entry) {
    return anyLiveSource(entry.second.sources);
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
  const auto* source = rsub.sources.empty() ? nullptr : &rsub.sources.front();
  return UpstreamView{
      rsub.forwarder,
      source ? source->participant.publisher : nullptr,
      anyLiveSource(rsub.sources),
      source ? source->requestID : moxygen::RequestID(0),
      rsub.forwarder.ownerExec(),
      rsub.isPublish,
      rsub.promise.isFulfilled(),
      rsub.active
  };
}

std::optional<moxygen::SessionId>
SubscriptionRegistry::upstreamSessionId(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || it->second.sources.empty()) {
    return std::nullopt;
  }
  return it->second.sources.front().participant.info->sessionId;
}

std::optional<SubscriptionRegistry::FetchView>
SubscriptionRegistry::getFetchView(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    return std::nullopt;
  }
  const auto& rsub = it->second;
  if (rsub.sources.empty()) {
    return FetchView{rsub.forwarder, nullptr, moxygen::RequestID(0), rsub.promise.isFulfilled()};
  }
  const auto& source = rsub.sources.front();
  return FetchView{
      rsub.forwarder,
      source.participant.publisher,
      source.requestID,
      rsub.promise.isFulfilled()
  };
}

std::optional<SubscriptionRegistry::SpliceView>
SubscriptionRegistry::getSpliceView(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || !it->second.splice.id) {
    return std::nullopt;
  }
  const auto& rsub = it->second;
  return SpliceView{rsub.splice, rsub.epoch, rsub.isPublish, rsub.forwarding.value_or(false)};
}

void SubscriptionRegistry::setSplice(const moxygen::FullTrackName& ftn, SpliceRef splice) {
  if (auto it = subscriptions_.find(ftn); it != subscriptions_.end()) {
    it->second.splice = std::move(splice);
  }
}

void SubscriptionRegistry::setPublished(const moxygen::FullTrackName& ftn) {
  if (auto it = subscriptions_.find(ftn); it != subscriptions_.end()) {
    it->second.isPublish = true;
  }
}

void SubscriptionRegistry::setForwarding(const moxygen::FullTrackName& ftn, bool forwarding) {
  if (auto it = subscriptions_.find(ftn); it != subscriptions_.end()) {
    it->second.forwarding = forwarding;
  }
}

void SubscriptionRegistry::setGroupOrder(
    const moxygen::FullTrackName& ftn,
    moxygen::GroupOrder groupOrder
) {
  if (auto it = subscriptions_.find(ftn); it != subscriptions_.end() && !it->second.groupOrder) {
    it->second.groupOrder = groupOrder;
  }
}

bool SubscriptionRegistry::wantedForward(const moxygen::FullTrackName& ftn, bool fallback) const {
  auto it = subscriptions_.find(ftn);
  return it != subscriptions_.end() ? it->second.forwarding.value_or(fallback) : fallback;
}

bool SubscriptionRegistry::settleForward(const moxygen::FullTrackName& ftn, bool firstForward) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    return firstForward;
  }
  auto& rsub = it->second;
  for (auto& source : rsub.sources) {
    if (source.input == 0) {
      source.forward = firstForward;
    }
  }
  if (!rsub.forwarding) {
    rsub.forwarding = firstForward;
  }
  return *rsub.forwarding;
}

SubscriptionRegistry::AddSource SubscriptionRegistry::addSource(
    const moxygen::FullTrackName& ftn,
    EntryEpoch epoch,
    Source&& source,
    moxygen::GroupOrder groupOrder
) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || it->second.epoch != epoch) {
    return AddSource::EntryReplaced;
  }
  auto& rsub = it->second;
  // Group order only sets a subscription's default priority, so the track keeps its first.
  if (!rsub.groupOrder) {
    rsub.groupOrder = groupOrder;
  } else if (*rsub.groupOrder != groupOrder) {
    XLOG(WARN) << "Source of " << ftn << " sends groups in another order than the track's";
  }
  rsub.sources.push_back(std::move(source));
  return AddSource::Added;
}

std::optional<SubscriptionRegistry::Source> SubscriptionRegistry::removeSource(
    const moxygen::FullTrackName& ftn,
    const TrackSplice* splice,
    TrackSplice::InputId input
) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end() || it->second.splice.id != splice) {
    return std::nullopt;
  }
  auto& sources = it->second.sources;
  auto source = std::find_if(sources.begin(), sources.end(), [&](const Source& s) {
    return s.input == input;
  });
  if (source == sources.end()) {
    return std::nullopt;
  }
  auto removed = std::move(*source);
  sources.erase(source);
  return removed;
}

const SubscriptionRegistry::Source*
SubscriptionRegistry::firstSource(const moxygen::FullTrackName& ftn) const {
  auto it = subscriptions_.find(ftn);
  return it != subscriptions_.end() && !it->second.sources.empty() ? &it->second.sources.front()
                                                                   : nullptr;
}

ForwarderRef SubscriptionRegistry::onPublisherTerminated(const moxygen::FullTrackName& ftn) {
  auto it = subscriptions_.find(ftn);
  if (it == subscriptions_.end()) {
    return {};
  }
  auto& rsub = it->second;
  rsub.sources.clear();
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

namespace {
// An entry whose chain predates ingest counting reports zeros rather than
// forcing every caller to null-check.
const IngestCounters& ingestOr(const std::shared_ptr<IngestCounters>& p) {
  static const IngestCounters kNone;
  return p ? *p : kNone;
}
} // namespace

SubscriptionRegistry::EntryView
SubscriptionRegistry::viewOf(const moxygen::FullTrackName& ftn, const RelaySubscription& rsub) {
  return EntryView{
      ftn,
      rsub.forwarder,
      folly::Range<const Source*>(rsub.sources.data(), rsub.sources.size()),
      rsub.isPublish,
      rsub.lastObjectTime,
      ingestOr(rsub.ingest),
      rsub.active
  };
}

std::vector<SubscriptionRegistry::RemovedSource> SubscriptionRegistry::removeSourcesIf(
    folly::FunctionRef<bool(const EntryView&, const Source&)> matches
) {
  std::vector<RemovedSource> removed;
  for (auto it = subscriptions_.begin(); it != subscriptions_.end();) {
    auto& rsub = it->second;
    if (!rsub.promise.isFulfilled()) {
      ++it;
      continue;
    }
    folly::small_vector<size_t, 1> hits;
    const auto view = viewOf(it->first, rsub);
    for (size_t i = 0; i < rsub.sources.size(); ++i) {
      if (matches(view, rsub.sources[i])) {
        hits.push_back(i);
      }
    }
    if (hits.empty()) {
      ++it;
      continue;
    }
    // Back to front, so each erase leaves the remaining indices valid.
    for (auto hit = hits.rbegin(); hit != hits.rend(); ++hit) {
      auto source = rsub.sources.begin() + *hit;
      removed.push_back(RemovedSource{
          it->first,
          rsub.forwarder,
          rsub.splice,
          std::move(*source),
          rsub.isPublish,
          rsub.active,
          false
      });
      rsub.sources.erase(source);
    }
    if (rsub.sources.empty()) {
      removed.back().entryErased = true;
      it = subscriptions_.erase(it);
    } else {
      ++it;
    }
  }
  return removed;
}

void SubscriptionRegistry::forEach(folly::FunctionRef<void(const EntryView&)> fn) const {
  for (const auto& [ftn, rsub] : subscriptions_) {
    fn(viewOf(ftn, rsub));
  }
}

} // namespace openmoq::moqx
