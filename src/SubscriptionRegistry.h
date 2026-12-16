/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "relay/ExecBound.h"
#include "relay/ForwarderRef.h"
#include "relay/Participant.h"
#include "relay/RecentGroupWindow.h"
#include "relay/TopNFilter.h"
#include "relay/TrackSplice.h"
#include <folly/Function.h>
#include <folly/Range.h>
#include <folly/container/F14Map.h>
#include <folly/coro/SharedPromise.h>
#include <folly/coro/Task.h>
#include <folly/small_vector.h>
#include <moxygen/relay/MoQForwarder.h>

#include <chrono>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace openmoq::moqx {

// Ingest counters for one track, maintained on the relay executor by
// MoqxRelay::RelayIngestFilter. /state reads these instead of the forwarder's
// own: in LocalForwarder mode the forwarder lives on another executor.
//
// shared_ptr, not a pointer into the entry: the filter chain can outlive its
// registry entry while a publisher drains.
struct IngestCounters {
  std::optional<moxygen::AbsoluteLocation> largest;
  uint64_t groups{0};
  uint64_t objects{0};

  // Once per incoming object, whatever the delivery mode.
  void record(uint64_t group, uint64_t object) {
    ++objects;
    if (recentGroups_.admit(group)) {
      ++groups;
    }
    moxygen::AbsoluteLocation loc{group, object};
    if (!largest || *largest < loc) {
      largest = loc;
    }
  }

private:
  RecentGroupWindow recentGroups_;
};

class SubscriptionRegistry {
public:
  // Names one entry for as long as it sits in the map, so a caller that suspends
  // can tell its own entry from one a reconnecting publisher put in its place.
  enum class EntryEpoch : uint64_t {};

  struct FilterChainResult {
    std::shared_ptr<moxygen::TrackConsumer> consumer;
    std::shared_ptr<TopNFilter> topNFilter;
    // Differs from consumer in LocalForwarder mode, where the relay chain
    // hangs off a channel subscriber rather than the publisher's writes.
    std::shared_ptr<moxygen::TrackConsumer> chainHead;
    std::shared_ptr<IngestCounters> ingest;
  };

  // One upstream feeding an entry: a PUBLISH, or the relay's SUBSCRIBE.
  struct Source {
    Participant participant;
    moxygen::RequestID requestID{0};
    // Bound to the participant's executor: the handle keeps the publisher's session alive.
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>> handle;
    // The source's input on the entry's splice.
    TrackSplice::InputId input{0};
    bool isPublish{false};
    // The forward state this source was last told.
    bool forward{false};
  };
  using Sources = folly::small_vector<Source, 1>;

  // What a new entry starts with: where its forwarder lives, and who feeds it. The source is
  // recorded at once, and PendingEntry::complete() fills in its handle.
  struct FirstSource {
    ForwarderRef forwarder;
    Participant participant;
  };

  // The window between creating an entry and its first source going live: a first SUBSCRIBE
  // waiting for SUBSCRIBE_OK, or a first PUBLISH installing its forwarder. complete() closes it
  // on success, and fail() or the destructor on failure. It does not undo addSubscriber().
  class PendingEntry {
  public:
    PendingEntry(SubscriptionRegistry* registry, moxygen::FullTrackName ftn, EntryEpoch epoch)
        : registry_(registry), ftn_(std::move(ftn)), epoch_(epoch) {}

    PendingEntry(PendingEntry&& o) noexcept
        : registry_(o.registry_), ftn_(std::move(o.ftn_)), epoch_(o.epoch_), active_(o.active_) {
      o.active_ = false;
    }

    PendingEntry& operator=(PendingEntry&&) = delete;
    PendingEntry(const PendingEntry&) = delete;
    PendingEntry& operator=(const PendingEntry&) = delete;

    // Re-finds by ftn and checks the epoch, so a reconnecting publisher that
    // replaced the entry during the caller's co_await suspension is not mistaken
    // for it. Fulfills the promise unless the entry is gone. Takes the handle only when the first
    // source is still there: a source that joined meanwhile can have evicted it.
    enum class Completion { Live, Evicted, Gone };
    Completion complete(
        ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>>& handle,
        moxygen::RequestID requestID
    );

    // Drops the first source. Returns true if a source that joined meanwhile keeps the entry
    // live. Otherwise fails the promise and erases the entry.
    bool fail();

    ~PendingEntry();

  private:
    SubscriptionRegistry* registry_;
    moxygen::FullTrackName ftn_;
    EntryEpoch epoch_;
    bool active_{true};
  };

  // === Subscribe path ===

  struct FirstSubscriber {
    // The only strong handle the caller gets; the entry itself holds a ForwarderRef.
    std::shared_ptr<moxygen::MoQForwarder> forwarder;
    std::shared_ptr<moxygen::TrackConsumer> consumer;
    PendingEntry pending;
  };

  struct SubsequentSubscriber {
    ForwarderRef forwarder;
  };

  // firstSource found no publisher to build a ref against; the map is untouched.
  struct NoPublisher {};

  // Synchronous. First path: creates entry, calls chainBuilder, returns
  // FirstSubscriber immediately. Subsequent path: returns a Task that
  // co_awaits the promise then re-finds (throws on first-subscriber failure).
  // firstSource runs only on the first path and owns the decision to proceed.
  std::variant<FirstSubscriber, folly::coro::Task<SubsequentSubscriber>, NoPublisher>
  getOrCreateFromSubscribe(
      const moxygen::FullTrackName& ftn,
      std::shared_ptr<moxygen::MoQForwarder::Callback> callback,
      folly::FunctionRef<FilterChainResult(std::shared_ptr<moxygen::MoQForwarder>)> chainBuilder,
      folly::FunctionRef<std::optional<FirstSource>(const std::shared_ptr<moxygen::MoQForwarder>&)>
          firstSource,
      std::optional<moxygen::AbsoluteLocation> largest = std::nullopt,
      bool active = false
  );

  // === Publish path ===

  struct Evicted {
    ForwarderRef forwarder;
    // Empty once the old publisher has terminated.
    Sources sources;
    // The old chain's filter, which still feeds the rankings until retired.
    std::shared_ptr<TopNFilter> topNFilter;
  };

  struct PublishEntry {
    std::shared_ptr<moxygen::TrackConsumer> consumer;
    std::optional<Evicted> evicted;
    // complete() gives the first source its handle.
    PendingEntry pending;
  };

  // Creates a pending entry and wires activity tracking. The first source's forwarder is what the
  // entry stores (remote in LF mode; owned otherwise). Evicts any prior entry before emplacing —
  // caller must call publishDone/unsubscribe on evicted data.
  PublishEntry createFromPublish(
      const moxygen::FullTrackName& ftn,
      FirstSource first,
      folly::FunctionRef<FilterChainResult()> chainBuilder,
      bool active = false
  );

  // === Splice inputs ===

  // The entry's splice. Its sources' consumers own it, so the entry does not keep the track's
  // chain alive. Lock it only on exec. make_shared keeps the address reserved while this lives,
  // so `id` cannot name a later splice.
  struct SpliceRef {
    std::weak_ptr<TrackSplice> splice;
    const TrackSplice* id{nullptr};
    folly::Executor* exec{nullptr};
  };

  // What a PUBLISH joining the entry's splice needs.
  struct SpliceView {
    SpliceRef splice;
    EntryEpoch epoch;
    bool isPublish;
    // The forward state the track wants, false until a subscriber or the first source sets it.
    bool forwarding;
  };
  // Unset without an entry, or before the entry has a splice.
  std::optional<SpliceView> getSpliceView(const moxygen::FullTrackName& ftn) const;
  void setSplice(const moxygen::FullTrackName& ftn, SpliceRef splice);
  void setForwarding(const moxygen::FullTrackName& ftn, bool forwarding);
  // The first source was told firstForward. The track wants that too unless a subscriber has
  // already set the forward state. Returns the forward state the track wants.
  bool settleForward(const moxygen::FullTrackName& ftn, bool firstForward);
  // Unless the track has one already.
  void setGroupOrder(const moxygen::FullTrackName& ftn, moxygen::GroupOrder groupOrder);
  // The forward state the track wants, or fallback if nothing has set it.
  bool wantedForward(const moxygen::FullTrackName& ftn, bool fallback) const;
  // Runs fn(source) on each source, which may change its forward state.
  template <typename Fn> void updateSources(const moxygen::FullTrackName& ftn, Fn fn) {
    if (auto it = subscriptions_.find(ftn); it != subscriptions_.end()) {
      for (auto& source : it->second.sources) {
        fn(source);
      }
    }
  }
  // A pulled track that a PUBLISH joined is published from then on: it outlives its subscribers.
  void setPublished(const moxygen::FullTrackName& ftn);
  enum class AddSource { Added, EntryReplaced };
  // groupOrder becomes the track's if the track does not have one yet. Leaves source as it is
  // unless it is added.
  AddSource addSource(
      const moxygen::FullTrackName& ftn,
      EntryEpoch epoch,
      Source&& source,
      moxygen::GroupOrder groupOrder
  );
  // Unset unless the entry's splice is `splice`. Leaves the entry in place even when it has no
  // source left; the track's end removes it.
  std::optional<Source> removeSource(
      const moxygen::FullTrackName& ftn,
      const TrackSplice* splice,
      TrackSplice::InputId input
  );
  // The source the namespace tree records as the track's publisher.
  const Source* firstSource(const moxygen::FullTrackName& ftn) const;

  // === Lookup ===

  bool exists(const moxygen::FullTrackName& ftn) const;
  bool holdsHandles() const;
  // Empty ref if there is no entry.
  ForwarderRef getForwarderRef(const moxygen::FullTrackName& ftn) const;

  struct TopNView {
    ForwarderRef forwarder;
    std::shared_ptr<TopNFilter> topNFilter; // may be null for subscribe-path tracks
    std::shared_ptr<moxygen::TrackConsumer> chainHead;
    std::chrono::steady_clock::time_point lastObjectTime;
  };
  std::optional<TopNView> getTopNView(const moxygen::FullTrackName& ftn) const;

  // For onEmpty / forwardChanged / newGroupRequested / trackStatus
  struct UpstreamView {
    ForwarderRef forwarder;
    std::shared_ptr<moxygen::Publisher> publisher;
    bool upstreamLive;
    moxygen::RequestID requestID;
    folly::Executor* publisherExec{nullptr}; // executor the publisher forwarder lives on
    bool isPublish;
    bool isReady; // promise fulfilled
    bool active;
  };
  std::optional<UpstreamView> getUpstreamView(const moxygen::FullTrackName& ftn) const;
  template <typename Fn> void forEachSource(const moxygen::FullTrackName& ftn, Fn fn) const {
    if (auto it = subscriptions_.find(ftn); it != subscriptions_.end()) {
      for (const auto& source : it->second.sources) {
        fn(source);
      }
    }
  }
  // Runs fn(handle) on each source's executor, for each source with a handle.
  template <typename Fn> void postToHandle(const moxygen::FullTrackName& ftn, Fn fn) const {
    forEachSource(ftn, [&](const Source& source) { source.handle.post(fn); });
  }
  // Starts fn(handle), a Task<void>, on each source's executor, for each source with a handle.
  template <typename Fn> void launchOnHandle(const moxygen::FullTrackName& ftn, Fn fn) const {
    forEachSource(ftn, [&](const Source& source) { source.handle.launch(fn); });
  }
  // The first source's session, also while the entry is pending.
  std::optional<moxygen::SessionId> upstreamSessionId(const moxygen::FullTrackName& ftn) const;

  // For fetch()
  struct FetchView {
    ForwarderRef forwarder;
    std::shared_ptr<moxygen::Publisher> publisher;
    moxygen::RequestID requestID;
    bool isReady;
  };
  std::optional<FetchView> getFetchView(const moxygen::FullTrackName& ftn) const;

  // === Lifecycle transitions ===

  // LF mode: replaces the entry's ref once ownership is anchored elsewhere (the
  // publisher exec's LocalForwarderRegistry), so the relay exec holds no strong ref.

  // Drops the sources. Erases if no subscribers remain (returns empty).
  // If subscribers remain, entry persists; caller must call remove() from onEmpty.
  ForwarderRef onPublisherTerminated(const moxygen::FullTrackName& ftn);

  // Called from onEmpty after handle->unsubscribe() (subscribe-mode), or after
  // a publisher-terminated entry's forwarder goes empty.
  void remove(const moxygen::FullTrackName& ftn);

  // True while ftn's entry is the one whose filter chain counts into ingest. A replaced
  // publisher's chain outlives its entry and must not end the one that took its place.
  bool isCurrentChain(const moxygen::FullTrackName& ftn, const IngestCounters* ingest) const;

  // === Iteration ===

  struct EntryView {
    const moxygen::FullTrackName& ftn;
    const ForwarderRef& forwarder;
    folly::Range<const Source*> sources;
    bool isPublish;
    std::chrono::steady_clock::time_point lastObjectTime;
    const IngestCounters& ingest;
    bool active;
  };

  struct RemovedSource {
    moxygen::FullTrackName ftn;
    ForwarderRef forwarder;
    SpliceRef splice;
    Source source;
    bool isPublish;
    bool active;
    // The entry had no source left, so it was erased.
    bool entryErased;
  };
  // Removes each source that matches, skipping pending entries. Callers act on the result after
  // the walk, since ending a track can call back into the registry.
  std::vector<RemovedSource>
  removeSourcesIf(folly::FunctionRef<bool(const EntryView&, const Source&)> matches);

  void forEach(folly::FunctionRef<void(const EntryView&)> fn) const;

private:
  struct RelaySubscription {
    RelaySubscription(ForwarderRef f, EntryEpoch e)
        : forwarder(std::move(f)), epoch(e), lastObjectTime(std::chrono::steady_clock::now()) {}
    // The publisher's filter chain can outlive this entry.
    ~RelaySubscription() {
      if (topNFilter) {
        topNFilter->setActivityTarget(nullptr);
      }
    }

    ForwarderRef forwarder;
    EntryEpoch epoch;
    // Empty after the publisher terminates.
    Sources sources;
    SpliceRef splice;
    // Unset until a subscriber or the first source sets it.
    std::optional<bool> forwarding;
    std::optional<moxygen::GroupOrder> groupOrder;
    folly::coro::SharedPromise<folly::Unit> promise;
    bool isPublish{false};
    // The track matches the relay's active_tracks, decided when the entry is created.
    bool active{false};
    std::shared_ptr<TopNFilter> topNFilter;
    std::shared_ptr<moxygen::TrackConsumer> chainHead;
    std::chrono::steady_clock::time_point lastObjectTime;
    std::shared_ptr<IngestCounters> ingest;
  };

  static EntryView viewOf(const moxygen::FullTrackName& ftn, const RelaySubscription& rsub);

  // Called by PendingEntry::complete().
  PendingEntry::Completion completeSubscription(
      const moxygen::FullTrackName& ftn,
      EntryEpoch epoch,
      ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>>& handle,
      moxygen::RequestID requestID
  );

  // Called by PendingEntry::fail().
  bool dropFirstSource(const moxygen::FullTrackName& ftn, EntryEpoch epoch);

  // Standalone coroutine for the subsequent-subscriber path. Parameters are
  // passed by value so they live in the heap-allocated coroutine frame rather
  // than in a lambda closure on the caller's stack.
  static folly::coro::Task<SubsequentSubscriber> awaitSubsequent(
      SubscriptionRegistry* registry,
      moxygen::FullTrackName ftn,
      folly::coro::Future<folly::Unit> future
  );

  EntryEpoch nextEpoch() { return static_cast<EntryEpoch>(++epochCounter_); }

  folly::F14NodeMap<moxygen::FullTrackName, RelaySubscription, moxygen::FullTrackName::hash>
      subscriptions_;
  // Confined to the relay executor, so a plain counter.
  uint64_t epochCounter_{0};
};

} // namespace openmoq::moqx
