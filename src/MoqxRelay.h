/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "MoqxCache.h"
#include "NamespaceTree.h"
#include "PendingRendezvousTree.h"
#include "SubscriptionRegistry.h"
#include "TracksTree.h"
#include "config/Config.h"
#include "peering/PeeringBackend.h"
#include "relay/ChannelSubscriber.h"
#include "relay/ExecBound.h"
#include "relay/ForwarderRef.h"
#include "relay/LocalForwarderRegistry.h"
#include "relay/Participant.h"
#include "relay/PropertyRanking.h"
#include "relay/RelayExecUtil.h"
#include "relay/RouteCodec.h"
#include "stats/TrackStatsRegistry.h"
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/relay/MoQForwarder.h>
#include <moxygen/util/TimedBaton.h>

#include <folly/futures/ThreadWheelTimekeeper.h>

#include <folly/Executor.h>
#include <folly/Function.h>
#include <folly/ThreadLocal.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace openmoq::moqx {

class CrossExecFilter;
class ServiceDrain;

// PUBLISH_DONE reason phrase when a PUBLISH replaces a subscription's track. The fabric
// participant reads it to tell a replacement from an ended track.
inline constexpr char kPublisherReplacedReason[] = "publisher replaced";

// Strips the first prefixLen labels off a namespace, yielding the suffix that a
// downstream subscriber (which subscribed with that prefix) should see.
moxygen::TrackNamespace makeNamespaceSuffix(const moxygen::TrackNamespace& src, size_t prefixLen);

// Visitor interface for relay state inspection.
// MoqxRelay::dumpState() calls these methods while walking internal state.
// Implement this to serialize state into any format without adding format
// dependencies to MoqxRelay itself.
//
// Section callbacks bracket each group of items so visitors never need to
// track whether a section was empty or infer ordering from call patterns.
class RelayStateVisitor {
public:
  virtual ~RelayStateVisitor() = default;

  // --- Downstream peer section ---
  virtual void onPeersBegin() = 0;
  // Called for each connected downstream peer relay.
  virtual void onPeer(
      std::string_view address,
      std::string_view authority,
      std::string_view relayID, // empty if peer didn't include one
      std::string_view listener // can be empty for outbound connections
  ) = 0;
  virtual void onPeersEnd() = 0;

  // --- Subscription section ---
  virtual void onSubscriptionsBegin() = 0;
  // Called for each track with an active subscription or publish.
  struct SubscriptionInfo {
    const moxygen::FullTrackName& ftn;
    bool isPublish;
    std::optional<moxygen::AbsoluteLocation> largest;
    uint64_t totalGroupsReceived{0};
    uint64_t totalObjectsReceived{0};
    std::string_view sourceAddress;
    bool active{false};
  };
  virtual void onSubscription(const SubscriptionInfo& info) = 0;
  virtual void onSubscriptionsEnd() = 0;

  // --- Namespace tree section ---
  virtual void onNamespaceTreeBegin() = 0;
  // Depth-first traversal. childKey is the map key in the parent's children
  // map; empty string for the root node.
  struct NamespaceRouteInfo {
    std::string address;
    std::string peerID;
    std::vector<uint64_t> path;
    uint64_t cost{0};
    bool fromPeering{false};
  };
  // routes are best first.
  virtual void beginNamespaceNode(
      std::string_view childKey,
      const moxygen::TrackNamespace& ns,
      size_t sessionCount,
      const std::vector<NamespaceRouteInfo>& routes
  ) = 0;
  virtual void endNamespaceNode() = 0;
  virtual void onNamespaceTreeEnd() = 0;

  // --- Cache section ---
  // Not called at all if the cache is disabled.
  virtual void onCacheBegin(size_t totalBytes, MoqxCache::TimePoint now) = 0;
  // Return false to stop the cache walk. The view does not outlive the call.
  virtual bool onCacheTrack(const MoqxCache::TrackStatsView& track) = 0;
  virtual void onCacheEnd() = 0;

  // False once the consumer is gone; the walk stops at the next section
  // boundary rather than formatting the rest for nobody.
  virtual bool alive() const = 0;
};

// The parts of a service's config the relay uses, fixed for its life. Outside MoqxRelay so its
// member defaults apply to the constructor's default argument.
struct MoqxRelayConfig {
  config::CacheConfig cache;
  // Tracks kept unpaused upstream until their publisher ends them.
  std::vector<config::ActiveTrackRule> activeTracks;
  // Sources merged into one track. Past it, a new PUBLISH removes the source idle longest.
  size_t maxPublishersPerTrack{2};
  // The subscriber priority of every SUBSCRIBE and FETCH that the relay sends upstream. Unset
  // means kDefaultUpstreamPriority.
  std::optional<uint8_t> upstreamPriority;
};

class MoqxRelay : public moxygen::Publisher,
                  public moxygen::Subscriber,
                  public std::enable_shared_from_this<MoqxRelay>,
                  public moxygen::MoQForwarder::Callback {
public:
  // Default for maxDeselected (tracks kept in deselected queue before eviction).
  // Set to 0 until pause/resume forwarding callbacks are wired in PropertyRanking;
  // a non-zero value without those callbacks is just topN+N with no benefit.
  static constexpr uint64_t kDefaultMaxDeselected = 0;
  static constexpr std::chrono::milliseconds kDefaultIdleTimeout{10'000};
  static constexpr std::chrono::milliseconds kDefaultActivityThreshold{2'000};
  // Max namespace/track matches a SUBSCRIBE_NAMESPACE or SUBSCRIBE_TRACKS may enumerate before
  // NAMESPACE_TOO_LARGE (draft 18+).
  static constexpr uint64_t kMaxNamespaceMatches = 1000;
  // Declared as MAX_TOP_TRACKS. moxygen closes the session of a peer that asks for more.
  // Below kMaxNamespaceMatches, so a filter from the wire never counts toward that limit.
  static constexpr uint64_t kMaxTopTracks = 100;
  static constexpr uint8_t kDefaultUpstreamPriority = 128;

  using Config = MoqxRelayConfig;

  // relayExec, when set, is owned by the relay and isolates all state on it;
  // null runs everything on the calling thread. useLocalForwarders (requires
  // relayExec) enables the per-thread local-forwarder data plane.
  explicit MoqxRelay(
      Config relayConfig = {},
      std::string relayID = {},
      std::shared_ptr<folly::Executor> relayExec = nullptr,
      bool useLocalForwarders = false,
      uint64_t maxDeselected = kDefaultMaxDeselected,
      std::chrono::milliseconds idleTimeout = kDefaultIdleTimeout,
      std::chrono::milliseconds activityThreshold = kDefaultActivityThreshold
  )
      : activeTracks_(std::move(relayConfig.activeTracks)),
        maxPublishersPerTrack_(relayConfig.maxPublishersPerTrack),
        upstreamPriority_(relayConfig.upstreamPriority.value_or(kDefaultUpstreamPriority)),
        relayID_(std::move(relayID)), ownedRelayExec_(std::move(relayExec)),
        relayExec_(ownedRelayExec_.get()), useLocalForwarders_(useLocalForwarders),
        maxDeselected_(maxDeselected), idleTimeout_(idleTimeout),
        activityThreshold_(activityThreshold) {
    const auto& cache = relayConfig.cache;
    if (relayExec_) {
      auto* follyExec = dynamic_cast<moxygen::MoQFollyExecutorImpl*>(relayExec_);
      XCHECK(follyExec) << "the relay executor must be EventBase-backed";
      relayEvb_ = follyExec->getBackingEventBase();
      // Park timers fire on the relay's own EventBase. Without a relay executor, they use
      // folly's global timekeeper thread.
      timekeeper_ = std::make_unique<folly::EventBaseThreadTimekeeper>(*relayEvb_);
    }
    if (cache.maxCachedTracks > 0) {
      cache_ = {
          new MoqxCache(cache.maxCachedTracks, cache.maxCachedGroupsPerTrack),
          DeleteOnEvb{relayEvb_}
      };
      cache_->setMaxCachedBytes(static_cast<size_t>(cache.maxCachedMb) * 1024 * 1024);
      cache_->setMinEvictionBytes(static_cast<size_t>(cache.minEvictionKb) * 1024);
      cache_->setDefaultMaxCacheDuration(cache.defaultMaxCacheDuration);
      cache_->setMaxAllowedCacheDuration(cache.maxCacheDuration);
    }
  }

  // Peering publishes bind their handle to this relay's executor. That executor
  // is destroyed before the subscription registry, so drop those handles first.
  ~MoqxRelay() override;

  folly::Executor* getRelayExec() const { return relayExec_; }
  const std::string& getRelayID() const { return relayID_; }

  // execs must cover every thread the data plane runs on (io threads plus
  // relayExec_).
  stats::TrackStatsRegistry& trackStatsRegistry() { return trackStats_; }
  const stats::TrackStatsRegistry& trackStatsRegistry() const { return trackStats_; }

  struct TrackMatch {
    struct Track {
      moxygen::FullTrackName ftn;
      size_t cachedBytes{0}; // payload bytes held in the cache
      bool active{false};    // matches Config::activeTracks
    };
    std::vector<Track> tracks;
    // Total matches before the limit was applied.
    size_t matched{0};
  };

  // Must run on the relay exec.
  TrackMatch
  matchTracks(const moxygen::TrackNamespace& nsPrefix, const std::string* trackName, size_t limit)
      const;

  void setAllowedNamespacePrefix(moxygen::TrackNamespace allowed) {
    allowedNamespacePrefix_ = std::move(allowed);
  }

  // Whether `ftn` matches Config::activeTracks. A subscription stores the answer when it is
  // created. Safe on any executor.
  bool isActiveTrack(const moxygen::FullTrackName& ftn) const;

  // Returns the per-session publish/subscribe handler: a local-forwarder or
  // cross-exec filter when relayExec_ is set, otherwise the relay itself.
  std::shared_ptr<moxygen::Publisher> createPublisherFilter();
  std::shared_ptr<moxygen::Subscriber> createSubscriberFilter();

  // Set before the relay serves requests.
  void setPeering(PeeringBackend* peering) { peering_ = peering; }

  const PeeringBackend* peering() const { return peering_; }

  // Serves a SUBSCRIBE that arrives before any publisher has announced the track.
  // The peering participant pulls the track so a publisher that starts later is
  // already being asked to forward. Relay executor only.
  void setPeeringFallback(Participant participant) { peeringFallback_ = std::move(participant); }
  void clearPeeringFallback() { peeringFallback_.reset(); }
  // Drops fabric publications while the executor their handles are bound to is
  // still alive. Registry destruction runs after that executor.
  void releaseFabricPublications();
  void setReciprocalPeerHandler(ReciprocalMoqtPeerHandler* handler) { reciprocal_ = handler; }
  void setDrain(std::shared_ptr<ServiceDrain> drain) { drain_ = std::move(drain); }
  // The service's drain, or null for a relay without a service.
  ServiceDrain* drain() const { return drain_.get(); }

  // Force-evicts a specific track unconditionally. Not thread-safe.
  size_t purge(const moxygen::FullTrackName& ftn) { return cache_ ? cache_->purge(ftn) : 0; }

  // Force-evicts all tracks in the given namespace unconditionally. Not thread-safe.
  size_t purge(const moxygen::TrackNamespace& ns) { return cache_ ? cache_->purge(ns) : 0; }

  // Force-evicts all cached tracks unconditionally. Not thread-safe.
  size_t purge() { return cache_ ? cache_->purge() : 0; }

  // True while relay state still holds a handle or an entry that a session owns. Run on the relay
  // executor.
  bool holdsSessionHandles() const {
    return registry_.holdsHandles() || !namespaceTree_.empty() || !tracksTree_.empty();
  }

  // Releases per-session relay state. The context calls it on the relay executor as a session
  // tears down.
  void onSessionEnd(moxygen::SessionId session);

  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest subReq,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  ) override;

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override;

  folly::coro::Task<SubscribeNamespaceResult> subscribeNamespace(
      moxygen::SubscribeNamespace subNs,
      std::shared_ptr<NamespacePublishHandle> namespacePublishHandle
  ) override;

  folly::coro::Task<SubscribeTracksResult> subscribeTracks(
      moxygen::SubscribeTracks subTracks,
      std::shared_ptr<TracksPublishHandle> tracksPublishHandle = nullptr
  ) override;

  folly::coro::Task<moxygen::Subscriber::PublishNamespaceResult>
  publishNamespace(moxygen::PublishNamespace pubNs, std::shared_ptr<moxygen::Subscriber::PublishNamespaceCallback>)
      override;

  PublishResult publish(
      moxygen::PublishRequest pubReq,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle = nullptr
  ) override;

  void goaway(moxygen::Goaway goaway) override {
    XLOG(INFO) << "Processing goaway uri=" << goaway.newSessionUri;
  }

  folly::coro::Task<moxygen::Publisher::TrackStatusResult> trackStatus(moxygen::TrackStatus req
  ) override;

  // Test accessors: the session of the best route, and the sessions of all routes, at the deepest
  // node covering ns.
  std::optional<moxygen::SessionId> findNamespacePublisher(const moxygen::TrackNamespace& ns) {
    auto publisher = namespaceTree_.findPublisher(ns);
    return publisher ? std::optional(publisher->info->sessionId) : std::nullopt;
  }
  std::vector<moxygen::SessionId> findNamespacePublishers(const moxygen::TrackNamespace& ns);

  // Sync cores of publishNamespace/publishNamespaceDone. Called by the
  // Subscriber coroutine interface and by MoqxRelayNamespaceHandle, which
  // passes the publisher explicitly.
  std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle> doPublishNamespace(
      moxygen::PublishNamespace pubNs,
      Participant publisher,
      std::shared_ptr<moxygen::Subscriber::PublishNamespaceCallback> callback,
      std::string peerID = {}
  );

  // Ends sessionId's route, if requestID is unset or names it.
  void doPublishNamespaceDone(
      const moxygen::TrackNamespace& trackNamespace,
      moxygen::SessionId sessionId,
      std::optional<moxygen::RequestID> requestID = std::nullopt
  );

  // Applies a REQUEST_UPDATE to one route, found by sessionId and the requestID of its
  // PUBLISH_NAMESPACE. Omitted parameters are unchanged.
  moxygen::Subscriber::PublishNamespaceHandle::RequestUpdateResult updatePublishNamespace(
      const moxygen::TrackNamespace& trackNamespace,
      moxygen::SessionId sessionId,
      moxygen::RequestID requestID,
      const moxygen::RequestUpdate& update
  );

  // Walks relay state by calling visitor methods. Synchronous throughout: it
  // iterates maps that a suspension would let another task mutate, so a visitor
  // must not block or suspend either.
  // Must run on the executor that owns relay state: getRelayExec(), or the
  // single io thread when there is none.
  void dumpState(RelayStateVisitor& visitor) const;

  // Runs fn on the relay executor, or inline in single-thread mode, where the
  // caller is on the one I/O thread. The fabric participant sets and clears the
  // peering fallback through this.
  void deferOnRelay(folly::Function<void()> fn);

  // Test accessor: check if a publish exists and return node/publish state
  struct PublishState {
    bool nodeExists{false};                      // true if tree node exists
    std::optional<moxygen::SessionId> publisher; // publish session if exists
  };
  PublishState findPublishState(const moxygen::FullTrackName& ftn);

  // Test accessor: pruning of a timed-out waiter's tree node happens
  // asynchronously, with no other externally observable signal that it
  // completed in time for a fast test to assert on.
  bool hasPendingRendezvousWaiters() const { return !pendingRendezvous_.empty(); }

private:
  class NamespaceSubscription;
  class TracksSubscription;
  class RelayIngestFilter;
  class LocalSubscribeFilter;
  class LocalPublishFilter;
  class ViewPublisher;
  class KeyedPublisher;
  class ViewBridgeHandle;
  // Publishes ftn's merged row, fed by the view row that pub created, as source.
  static folly::coro::Task<void> publishFromView(
      std::shared_ptr<MoqxRelay> relay,
      moxygen::PublishRequest pub,
      Participant source
  );

  // tracks says whether the subscription registered in tracksTree_ too.
  void unsubscribeNamespace(
      const moxygen::TrackNamespace& prefix,
      moxygen::SessionId session,
      bool tracks
  );

  // Draft 18+
  void unsubscribeTracks(const moxygen::TrackNamespace& prefix, moxygen::SessionId session);

  void onPublishDone(const moxygen::FullTrackName& ftn);

  // Deletes on the relay EventBase, which outlives the relay. ~MoqxRelay first releases every
  // relay chain on the calling thread, which queues their writeback deletes ahead of this one.
  struct DeleteOnEvb {
    folly::EventBase* evb;
    void operator()(MoqxCache* cache) const {
      if (evb) {
        evb->add([cache] { delete cache; });
      } else {
        delete cache;
      }
    }
  };

  // Before every member that can hold its writebacks, so it is destroyed after them.
  std::unique_ptr<MoqxCache, DeleteOnEvb> cache_;

  NamespaceTree namespaceTree_;

  // Every subscription that wants tracks, from SUBSCRIBE_TRACKS or SUBSCRIBE_NAMESPACE.
  TracksTree tracksTree_;

  void onEmpty(moxygen::MoQForwarder* forwarder) override;
  // RelayIngestFilter calls onPublishDone(ftn). This callback stays empty so a
  // publish is not torn down twice.
  void onPublishDone(moxygen::MoQForwarder* /*forwarder*/) override {}
  void forwardChanged(
      moxygen::MoQForwarder* forwarder,
      bool forward,
      moxygen::MoQForwarder::LargestPromise largest
  ) override;
  void newGroupRequested(moxygen::MoQForwarder* forwarder, uint64_t group) override;
  void fillRequested(
      moxygen::MoQForwarder* forwarder,
      std::shared_ptr<moxygen::TrackConsumer> consumer,
      moxygen::Fetch fetch
  ) override;

  // Must run on the requesting session's executor, inside its request context.
  void serveFill(std::shared_ptr<moxygen::TrackConsumer> consumer, moxygen::Fetch fetch);
  std::function<void(std::shared_ptr<moxygen::TrackConsumer>, moxygen::Fetch)> makeFillHandler();

  friend class WeakRelayForwarderCallback;

  // FTN-keyed impl variants — called by the MoQForwarder::Callback overrides
  // above (single-thread) or by WeakRelayForwarderCallback on relay exec.
  void onEmptyImpl(const moxygen::FullTrackName& ftn, const moxygen::MoQForwarder* source);
  void forwardChangedImpl(
      const moxygen::FullTrackName& ftn,
      const moxygen::MoQForwarder* source,
      bool forward,
      moxygen::MoQForwarder::LargestPromise largest
  );
  void newGroupRequestedImpl(
      const moxygen::FullTrackName& ftn,
      const moxygen::MoQForwarder* source,
      uint64_t group
  );

  // Posts the Largest from a resume's REQUEST_UPDATE_OK to the cache on relayExec_, and
  // completes the resume's LargestPromise there once the cache has it.
  folly::Function<
      void(moxygen::AbsoluteLocation, std::vector<moxygen::MoQForwarder::LargestPromise>)>
  cacheUpstreamLargestCallback(const moxygen::FullTrackName& ftn, ForwarderId source);
  void cacheUpstreamLargest(
      const moxygen::FullTrackName& ftn,
      const ForwarderId& source,
      moxygen::AbsoluteLocation value
  );

  struct PreparedPublish {
    std::shared_ptr<moxygen::MoQForwarder::Subscriber> subscriber;
    folly::coro::Task<folly::Expected<moxygen::PublishOk, moxygen::PublishError>> reply;
  };
  std::optional<PreparedPublish> startPublish(
      moxygen::Subscriber& publishTo,
      const Participant& subscriber,
      std::shared_ptr<moxygen::MoQForwarder> forwarder,
      bool forward,
      bool pinned
  );

  // This thread's registry, created on first use.
  LocalForwarderRegistry& localRegistry();

  ForwarderRef makeForwarderRef(
      const std::shared_ptr<moxygen::MoQForwarder>& forwarder,
      folly::Executor* publisherExec
  ) const;

  struct LocalForwarderBootstrap {
    std::shared_ptr<moxygen::MoQForwarder> localFwd;
    bool isNew{false};
    LocalForwarderRegistry* localReg{nullptr};
  };
  LocalForwarderBootstrap
  acquireLocalForwarder(const moxygen::FullTrackName& ftn, const InitialTrackState& initial);

  // In LF mode the ref supplies only the track name and owning exec; the forwarder
  // itself is resolved by name there, so it doesn't attach to a displaced one.
  bool addSubscriberAndPublish(
      const Participant& subscriber,
      const ForwarderRef& publisherRef,
      bool forward,
      bool pinned
  );

  struct ResolvedPublisher {
    ForwarderRef ref;
    ChannelSubscriber channelSub;
    InitialTrackState initial;
  };
  // Launch on track.exec: reads the publisher forwarder's state where it is stable to
  // initialize a new subscriber forwarder during publish fan-out.
  folly::coro::Task<std::optional<ResolvedPublisher>> resolvePublisherOnItsExec(TrackRef track);

  folly::coro::Task<void> addSubscriberAndPublishViaLocalForwarder(
      Participant::OnExecutor onExecutor,
      Participant subscriber,
      TrackRef track,
      bool forward,
      bool pinned
  );

  moxygen::Subscriber::PublishResult publishFromPublisherExec(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle,
      const Participant& publisher
  );

  // Called from publish path or first subscriber path on publisher's exec.
  // The displaced forwarder (if any) is released on the publisher's exec after the
  // new forwarder is registered with the relay's registry.
  enum class InstallKind { FromPublish, FromSubscribe };
  // `active`: the track matches activeTracks_, so a FromSubscribe forwarder outlives its
  // subscribers.
  // LocalForwarder: the chain that reports fwd's events to the relay. A forwarder with
  // removeOnEmpty leaves this thread's registry when its last subscriber does.
  void setForwarderCallback(
      const moxygen::FullTrackName& ftn,
      const std::shared_ptr<moxygen::MoQForwarder>& fwd,
      bool removeOnEmpty
  );
  // LocalForwarder: a pulled track's root forwarder that a PUBLISH joined stays when it empties,
  // as a published track's does.
  void keepRootWhenEmpty(const ForwarderRef& root);
  LocalForwarderRegistry::ParkResult installPublisherForwarder(
      const moxygen::FullTrackName& ftn,
      const std::shared_ptr<moxygen::MoQForwarder>& fwd,
      InstallKind kind,
      bool active = false
  );

  std::optional<moxygen::PublishError> validatePublishNamespace(
      const moxygen::FullTrackName& ftn,
      moxygen::RequestID requestID,
      bool emptyNamespaceAllowed
  ) const;

  static bool emptyNamespaceAllowed(const ParticipantInfo& participant);

  // A LocalForwarder PUBLISH's outcome on the relay, for its executor to finish.
  struct LocalPublish {
    folly::Expected<moxygen::PublishOk, moxygen::PublishError> result{
        folly::makeUnexpected(moxygen::PublishError{})
    };
    // The splice input the publisher writes to.
    std::shared_ptr<moxygen::TrackConsumer> consumer;
    // A forwarder this one displaced from its executor's registry.
    LocalForwarderRegistry::ParkTicket displaced;
  };
  // Joins a live track, or starts one: creates the pending entry and installs its forwarder on
  // the publisher's executor.
  folly::coro::Task<LocalPublish> publishOnRelayExec(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle,
      Participant publisher
  );

  // LocalForwarder mode's PUBLISH_OK, on the publisher's executor: joins a live track's splice
  // or starts the track, then points shell at the input.
  folly::coro::Task<folly::Expected<moxygen::PublishOk, moxygen::PublishError>> replyToLocalPublish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle,
      Participant publisher,
      std::shared_ptr<moxygen::TrackConsumerFilter> shell
  );

  // The splice that a local source of ftn joins, and whether joiner's session already feeds it.
  // Unset when joiner or one of the sources is a peer. A pending entry takes joiners too.
  struct JoinTarget {
    SubscriptionRegistry::SpliceView view;
    bool sameSession;
  };
  std::optional<JoinTarget>
  joinTarget(const moxygen::FullTrackName& ftn, const ParticipantInfo& joiner);
  // The splice a PUBLISH for a live published track joins. Unset when the PUBLISH takes the track
  // over instead.
  std::optional<folly::Expected<SubscriptionRegistry::SpliceView, moxygen::PublishError>>
  publishJoinTarget(const moxygen::PublishRequest& pub, const Participant& publisher);
  // Records the PUBLISH as the source feeding input. Unset if the entry was replaced since view.
  std::optional<folly::Expected<moxygen::PublishOk, moxygen::PublishError>> joinSpliceAsPublish(
      const moxygen::PublishRequest& pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle>& handle,
      const Participant& publisher,
      const SubscriptionRegistry::SpliceView& view,
      const TrackSplice::Input& input
  );
  // SingleThread and RelayExec modes, where the splice is on the relay executor.
  std::optional<moxygen::Subscriber::PublishResult> joinSpliceInline(
      moxygen::PublishRequest& pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle>& handle,
      const Participant& publisher
  );
  // An input of a splice, for a LocalForwarder PUBLISH to write from its own executor.
  struct LocalJoin {
    std::shared_ptr<moxygen::TrackConsumer> consumer;
    moxygen::PublishOk ok;
  };
  folly::coro::Task<std::optional<folly::Expected<LocalJoin, moxygen::PublishError>>>
  joinSpliceOnRelayExec(
      moxygen::PublishRequest& pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle>& handle,
      const Participant& publisher
  );
  // Drops the source feeding input, and records the first one left as the publisher.
  std::optional<SubscriptionRegistry::Source> removeSpliceSource(
      const moxygen::FullTrackName& ftn,
      const TrackSplice* splice,
      TrackSplice::InputId input
  );

  // TRACK_FILTER support

  // Build the filter chain for a track subscription: TopNFilter → RelayIngestFilter → (cache) →
  // forwarder. Used by both publish() and subscribe() paths to ensure consistent filter chain.
  SubscriptionRegistry::FilterChainResult buildFilterChain(
      const moxygen::FullTrackName& ftn,
      std::shared_ptr<moxygen::MoQForwarder> forwarder
  );

  // Puts a TrackSplice in front of a track's root, confined to exec, the root's executor. Each
  // source's publishDone drops it from the entry.
  std::shared_ptr<TrackSplice> makeSplice(
      const moxygen::FullTrackName& ftn,
      std::shared_ptr<moxygen::TrackConsumer> root,
      folly::Executor* exec
  );
  // makeSplice() for the entry's root, from the relay executor. Returns the first source's
  // consumer.
  std::shared_ptr<moxygen::TrackConsumer> spliceRoot(
      const moxygen::FullTrackName& ftn,
      std::shared_ptr<moxygen::TrackConsumer> root,
      folly::Executor* exec
  );
  // Drops and unsubscribes the source that addInput() evicted, if any.
  void dropEvictedSource(
      const moxygen::FullTrackName& ftn,
      const SubscriptionRegistry::SpliceView& view,
      const TrackSplice::Input& input
  );
  // Records source, which feeds an input of view's splice, unless the entry was replaced.
  SubscriptionRegistry::AddSource joinSplice(
      const moxygen::FullTrackName& ftn,
      const SubscriptionRegistry::SpliceView& view,
      SubscriptionRegistry::Source&& source,
      moxygen::GroupOrder groupOrder
  );
  // Drops the relay's SUBSCRIBEs to session from the track. A pending one completes as evicted.
  void dropPullsFrom(
      const moxygen::FullTrackName& ftn,
      const SubscriptionRegistry::SpliceView& view,
      moxygen::SessionId session
  );
  // Offers a pulled track that a PUBLISH joined to namespace subscribers, and keeps its root
  // when the root empties.
  void offerJoinedPull(const moxygen::FullTrackName& ftn);
  // The rest of a pending entry's setup, once a source is live. firstForward is the forward
  // state the first source asked for.
  void settleEntry(const moxygen::FullTrackName& ftn, bool firstForward);
  // settleEntry() after the first source failed and a source that joined kept the entry.
  void settleWithoutFirstSource(
      const moxygen::FullTrackName& ftn,
      const SubscriptionRegistry::SpliceRef& splice,
      bool forward
  );
  // Subscribes a track at each local route of its namespace that is not a source yet.
  // Subscribes ftn at each namespace publisher that does not feed it yet, except one session.
  void subscribeStandbys(
      const moxygen::FullTrackName& ftn,
      std::optional<moxygen::SessionId> except = std::nullopt
  );
  // Subscribes ftn at route. A route that replaces a costlier source takes an input past the
  // limit, and that source retires once route has joined.
  folly::coro::Task<void> subscribeStandby(
      moxygen::FullTrackName ftn,
      Participant route,
      std::optional<moxygen::SessionId> replaces = std::nullopt
  );
  // Retires ftn's source on session: its open subgroups end, and it is unsubscribed.
  void retireSource(const moxygen::FullTrackName& ftn, moxygen::SessionId session);
  // Retires ftn's source on replaced once the source on input replacement has caught up to it.
  void handOverSource(
      const moxygen::FullTrackName& ftn,
      moxygen::SessionId replaced,
      TrackSplice::InputId replacement,
      moxygen::AbsoluteLocation replacementStart
  );

  // Get or create the PropertyRanking for propertyType on node, the tracksTree_
  // node at ns. A new ranking registers the tracks already published under ns.
  std::shared_ptr<PropertyRanking> getOrCreateRanking(
      TracksTree::Node& node,
      uint64_t propertyType,
      const moxygen::TrackNamespace& ns
  );

  // Registers a track subscriber at prefix; a top-N subscriber also joins its ranking.
  void addTrackSubscriber(
      const moxygen::TrackNamespace& prefix,
      const Participant& subscriber,
      TrackSubscriberInfo info
  );

  // Called by PropertyRanking when a track enters a session's top-N selection.
  void
  onTrackSelected(const moxygen::FullTrackName& ftn, const Participant& subscriber, bool forward);

  // Called by PropertyRanking when a track is evicted from a session's deselected queue.
  void onTrackEvicted(const moxygen::FullTrackName& ftn, const Participant& subscriber);

  moxygen::TrackNamespace allowedNamespacePrefix_;
  const std::vector<config::ActiveTrackRule> activeTracks_;
  const size_t maxPublishersPerTrack_;
  const uint8_t upstreamPriority_;
  // Operational identity used by relay authentication and upstream routing.
  std::string relayID_;
  // Owned by the context, which keeps it alive while this relay serves requests.
  PeeringBackend* peering_{nullptr};
  std::optional<Participant> peeringFallback_;
  // Part of *peering_, or null.
  ReciprocalMoqtPeerHandler* reciprocal_{nullptr};
  std::shared_ptr<ServiceDrain> drain_;

  SubscriptionRegistry registry_;

  using NamespaceNode = NamespaceTree::NamespaceNode;
  // True when publisher is a session of the peer relay whose ID is peerID. False for an empty
  // peerID.
  bool publishedByPeer(moxygen::SessionId publisher, const std::string& peerID) const;
  // The route to advertise to one SUBSCRIBE_NAMESPACE. Null if none may be.
  const NamespaceNode::Route* advertisableRoute(
      const NamespaceNode& node,
      const ParticipantInfo& subscriber,
      const NamespaceNode::NamespaceSubscriberInfo& info
  ) const;
  // Drops sessionId as a source of the subscriptions under ns.
  void dropSubscriptionsFrom(const moxygen::TrackNamespace& ns, moxygen::SessionId sessionId);
  // Removes the source's splice input unless its entry was erased.
  void removeSurvivingInput(const SubscriptionRegistry::RemovedSource& removed);
  // Unsubscribes each matching source. A subscription left without one ends: its subscribers get
  // PUBLISH_DONE and subscribe again.
  void endSubscriptions(
      folly::FunctionRef<
          bool(const SubscriptionRegistry::EntryView&, const SubscriptionRegistry::Source&)> matches
  );
  // Ends the subscriptions under ns that the peering fallback serves without a route of
  // its own. A local publisher is not reached through the fallback.
  void endFallbackSubscriptions(const moxygen::TrackNamespace& ns);
  // Sends NAMESPACE, an update, or NAMESPACE_DONE so the subscription matches advertisableRoute.
  void reconcileAdvertisement(
      NamespaceNode& node,
      const ParticipantInfo& subscriber,
      const NamespaceNode::NamespaceSubscriberInfo& info
  );

  // Result of joinOrPrepareUpstreamSubscription (runs on relayExec_).
  struct StatefulSubscribeResult {
    folly::Executor* publisherExec{nullptr}; // owning executor of the publisher forwarder
    std::optional<SubscribeResult> error;    // set on failure

    // Set only for the FirstSubscriber path. Consumed by
    // attachNewLocalForwarderOnRelayExec's publisherExec sortie (passive relay chain +
    // upstream subscribe). Pending destructor fires on abandoned move.
    struct FirstSubscriberSetup {
      std::shared_ptr<moxygen::MoQForwarder> publisherForwarder;
      Participant upstream;
      moxygen::SubscribeRequest upstreamSubReq;
      std::shared_ptr<moxygen::TrackConsumer> upstreamConsumer;
      SubscriptionRegistry::PendingEntry pending;
      moxygen::RequestID clientRequestID;
      bool active{false}; // the track matches activeTracks_
    };
    std::optional<FirstSubscriberSetup> firstSetup;
  };

  folly::coro::Task<StatefulSubscribeResult> joinOrPrepareUpstreamSubscription(
      moxygen::SubscribeRequest subReq,
      std::optional<RouteExclusion> exclusion
  );

  // Widens Next Group Start upstream to start after the SUBSCRIBE_OK's Largest. Launch it only
  // after the first subscriber's start is resolved. Later subscribers wait on `largest`.
  // TODO: an OK without LARGEST_OBJECT (an older moqx upstream) releases them at the
  // SUBSCRIBE_OK's Largest, missing the objects published during the widen.
  struct PendingWiden {
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>> handle;
    moxygen::RequestUpdate update;
    std::vector<moxygen::MoQForwarder::LargestPromise> largest;
    folly::Function<
        void(moxygen::AbsoluteLocation, std::vector<moxygen::MoQForwarder::LargestPromise>)>
        onLargest;

    void launch() &&;
  };

  struct UpstreamOk {
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>> handle;
    moxygen::RequestID requestID;
    moxygen::Extensions extensions;
    std::optional<moxygen::AbsoluteLocation> largest;
    bool requestedForward;
    moxygen::GroupOrder groupOrder;
    // Set when the subscription is Next Group Start and the track has objects.
    std::optional<PendingWiden> widen;
  };

  folly::coro::Task<folly::Expected<UpstreamOk, moxygen::SubscribeError>>
  subscribeUpstreamAndApplyOk(
      moxygen::Publisher& upstream,
      folly::Executor* upstreamExec,
      moxygen::SubscribeRequest upstreamSubReq,
      std::shared_ptr<moxygen::TrackConsumer> upstreamConsumer,
      std::shared_ptr<moxygen::MoQForwarder> publisherFwd,
      moxygen::RequestID clientRequestID
  );

  std::optional<moxygen::SubscribeError> completeUpstreamSubscription(
      const moxygen::FullTrackName& ftn,
      UpstreamOk& upstreamOk,
      SubscriptionRegistry::PendingEntry& pending,
      moxygen::RequestID clientRequestID
  );

  // Output of attachNewLocalForwarderOnRelayExec, read on the subscriberExec tail. The relay
  // chain filter is not exposed (setDownstream/teardown happen inside attach); the tail
  // needs only ownsRelayChain to gate the sawOnEmpty teardown.
  struct PublisherAttachment {
    ForwarderRef publisherRef;
    bool ownsRelayChain{false}; // firstSetup path installed the passive relay chain
    bool active{false};         // set with ownsRelayChain: the track matches activeTracks_
    std::shared_ptr<moxygen::MoQForwarder::Callback> finalCallback;
    // Captured off the publisher forwarder on its own exec, the only race-free place.
    InitialTrackState initial;
    // The Largest the subscriber's SUBSCRIBE_OK reports and its fill ends at. Later
    // objects reach it live.
    std::optional<moxygen::AbsoluteLocation> joiningLargest;
    // Set when the subscriber shares publisherExec and joined the publisher forwarder.
    std::shared_ptr<moxygen::MoQForwarder::Subscriber> directPublisherSub;
    std::optional<PendingWiden> widen;
    std::optional<SubscribeResult> error; // set => bail
  };

  folly::coro::Task<PublisherAttachment> attachNewLocalForwarderOnRelayExec(
      const moxygen::SubscribeRequest& subReq,
      LocalForwarderRegistry* subscriberReg,
      folly::Executor* subscriberExec,
      std::shared_ptr<CrossExecFilter> crossExecFilter,
      bool forward,
      moxygen::SessionId subscriberId,
      std::optional<RouteExclusion> exclusion,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  );

  folly::coro::Task<SubscribeResult> subscribeFromSubscriberExec(
      moxygen::SubscribeRequest subReq,
      std::shared_ptr<moxygen::TrackConsumer> consumer,
      ParticipantInfo subscriber
  );

  // Answers from this thread's local forwarder (race-free); nullopt defers to trackStatusImpl.
  std::optional<moxygen::Publisher::TrackStatusResult>
  trackStatusOnSubscriberExec(const moxygen::TrackStatus& req);

  // Rewrites a joining fetch to a standalone fetch against this thread's local forwarder. Returns
  // the setup or resume to wait for before resolving again, and a ready future otherwise.
  folly::Expected<folly::SemiFuture<folly::Unit>, moxygen::FetchError>
  resolveJoiningFetchOnSubscriberExec(moxygen::Fetch& fetch, const ParticipantInfo& subscriber);

  bool onRelayExec() const { return !relayEvb_ || relayEvb_->isInEventBaseThread(); }
  // Impl methods — run on relayExec_ when set, or inline when relayExec_==nullptr.
  folly::coro::Task<SubscribeResult>
  subscribeImpl(moxygen::SubscribeRequest subReq, std::shared_ptr<moxygen::TrackConsumer> consumer);
  folly::coro::Task<FetchResult>
  fetchImpl(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer);
  folly::coro::Task<SubscribeNamespaceResult> subscribeNamespaceImpl(
      moxygen::SubscribeNamespace subNs,
      std::shared_ptr<NamespacePublishHandle> namespacePublishHandle
  );
  folly::coro::Task<moxygen::Subscriber::PublishNamespaceResult> publishNamespaceImpl(
      moxygen::PublishNamespace pubNs,
      std::shared_ptr<moxygen::Subscriber::PublishNamespaceCallback> callback
  );
  folly::coro::Task<moxygen::Publisher::TrackStatusResult> trackStatusImpl(moxygen::TrackStatus req
  );
  // Must be scheduled on the publisher exec; looks the forwarder up in tlForwarders_ by FTN.
  // nullopt means no active sub, defer upstream.
  folly::coro::Task<std::optional<moxygen::TrackStatusOk>>
  readPublisherForwarderStatus(moxygen::TrackStatus req);

  // A PUBLISH that starts its track, between beginPublication() and completePublication().
  struct Publication {
    // The splice input the publisher writes to.
    std::shared_ptr<moxygen::TrackConsumer> consumer;
    SubscriptionRegistry::PendingEntry pending;
    bool active;
  };
  // Creates the track's pending entry, replacing any other, and its splice on rootExec.
  folly::Expected<Publication, moxygen::PublishError> beginPublication(
      const moxygen::PublishRequest& pub,
      const Participant& publisher,
      std::shared_ptr<moxygen::MoQForwarder> forwarder,
      const ForwarderRef& publisherRef,
      folly::Executor* rootExec
  );
  // Once the forwarder is installed: records the PUBLISH as the first source, then registers the
  // track with the namespace tree and rankings and offers it to namespace subscribers. Fails if
  // another publication replaced the entry meanwhile.
  folly::Expected<moxygen::PublishOk, moxygen::PublishError> completePublication(
      const moxygen::PublishRequest& pub,
      std::shared_ptr<moxygen::Publisher::SubscriptionHandle>& handle,
      const Participant& publisher,
      const ForwarderRef& publisherRef,
      Publication& publication
  );
  // Records ftn as published by publisher in the namespace tree and the top-N rankings.
  void registerPublication(
      const moxygen::FullTrackName& ftn,
      const Participant& publisher,
      const moxygen::Extensions& extensions
  );
  struct Offered {
    uint64_t forwardingSubscribers{0};
    bool trackFilterSubscribers{false};
  };
  // PUBLISHes ftn, fed by root, to each namespace subscriber other than publisher.
  Offered offerPublication(
      const moxygen::FullTrackName& ftn,
      const Participant& publisher,
      const ForwarderRef& root
  );
  // Tells each source with a handle the forward state the track wants, unless it was told already.
  void syncForward(
      const moxygen::FullTrackName& ftn,
      moxygen::MoQForwarder::LargestPromise largest = {}
  );

  // True when this session must leave the track alone: a subscribe to it is still
  // in flight, or this session already holds it. Consulted only for the fabric
  // participant. A client or cluster publish still replaces the forwarder.
  // Relay executor only.
  bool trackServedBy(const moxygen::FullTrackName& ftn, moxygen::SessionId session) const;

  std::shared_ptr<folly::Executor> ownedRelayExec_;
  std::unique_ptr<folly::EventBaseThreadTimekeeper> timekeeper_;
  folly::Executor* relayExec_{nullptr};
  folly::EventBase* relayEvb_{nullptr}; // relayExec_'s EventBase
  // Key for the relay chain's channel on each publisher forwarder.
  const moxygen::SessionId relayChannelId_{makeSessionId()};
  // Only set in single-threaded mode (relayExec_ == null); used as the
  // coroutine start executor for fire-and-forget tasks like doSubscribeUpdate.
  folly::Executor* sessionExec_{nullptr};

  void maybeSetSessionExec(const ParticipantInfo& requester) {
    if (!relayExec_ && !sessionExec_) {
      sessionExec_ = requester.executor;
    }
  }

  folly::Executor* relayExec() const { return relayExec_ ? relayExec_ : sessionExec_; }

  // The relay's execution mode, derived from relayExec_/useLocalForwarders_:
  //   SingleThread   - relayExec_ == nullptr: everything inline on the I/O thread.
  //   RelayExec      - relayExec_ set, useLocalForwarders_ == false: relay state
  //                    isolated on relayExec_; sessions hop via cross-exec filters.
  //   LocalForwarder - relayExec_ set, useLocalForwarders_ == true: per-thread
  //                    local forwarders shortcut the data plane.
  enum class Mode { SingleThread, RelayExec, LocalForwarder };
  Mode mode() const {
    if (!relayExec_) {
      return Mode::SingleThread;
    }
    return useLocalForwarders_ ? Mode::LocalForwarder : Mode::RelayExec;
  }

  // Whether exclusion rules out sourceId as the upstream for ns. sourceId is unset only
  // while a finished publisher's subscribers drain.
  bool excludesSource(
      const std::optional<RouteExclusion>& exclusion,
      const moxygen::TrackNamespace& ns,
      std::optional<moxygen::SessionId> sourceId
  ) const;
  // A requester excluded from an existing subscription's source.
  bool excludedFromSubscription(
      const std::optional<RouteExclusion>& exclusion,
      const moxygen::FullTrackName& ftn
  ) const {
    return excludesSource(exclusion, ftn.trackNamespace, registry_.upstreamSessionId(ftn));
  }
  // Whether a SUBSCRIBE for ftn under exclusion would be refused. Runs on relayExec_.
  folly::coro::Task<bool> refusedByExclusion(RouteExclusion exclusion, moxygen::FullTrackName ftn) {
    if (registry_.exists(ftn)) {
      co_return excludedFromSubscription(exclusion, ftn);
    }
    co_return !namespaceTree_.findPublisher(ftn.trackNamespace, exclusion) &&
        namespaceTree_.findPublisher(ftn.trackNamespace);
  }

  // A published namespace wins. Otherwise the peering fallback, unless this
  // requester is that participant.
  std::optional<Participant>
  resolvePublisher(const moxygen::TrackNamespace& ns, const RouteExclusion& exclusion);

  std::shared_ptr<moxygen::Publisher> findUpstreamPublisher(
      const moxygen::TrackNamespace& ns,
      const std::optional<RouteExclusion>& exclusion = std::nullopt
  ) {
    auto publisher = routePublisher(ns, exclusion.value_or(RouteExclusion{}));
    return publisher ? publisher->publisher : nullptr;
  }
  // The best route's participant for a row's namespace, by view (see rowSources).
  std::optional<Participant>
  routePublisher(const moxygen::TrackNamespace& ns, const RouteExclusion& exclusion);
  // The participants that a row pulls: its namespace's routes, or for a view row only the routes
  // that feed the view. A merged row pulls each view's row in place of that view's routes.
  struct RowSource {
    Participant participant;
    uint64_t cost;
  };
  // Cheapest first.
  std::vector<RowSource> rowSources(const moxygen::FullTrackName& ftn);
  // route itself, or for a route that feeds a view, the relay's own row for that view.
  Participant viewSource(const Participant& route);
  // route, asked for the part of view that it reaches if it reads view keys.
  Participant keyedSource(const Participant& route, const std::vector<uint64_t>& view);
  // On relayExec_: one session per view, so a merged row pulls each view once.
  folly::F14FastMap<std::string, moxygen::SessionId> viewSessions_;

  bool useLocalForwarders_{false};
  folly::ThreadLocalPtr<LocalForwarderRegistry> tlForwarders_;

  stats::TrackStatsRegistry trackStats_;

  uint64_t maxDeselected_{kDefaultMaxDeselected};

  // === Pending rendezvous (draft 18+ SUBSCRIBE with RENDEZVOUS_TIMEOUT) ===
  // Subscribers waiting on a namespace/track that isn't published yet. Woken by
  // doPublishNamespace()/publishWithParticipant() when matching content arrives;
  // otherwise each waiter's baton times out.
  PendingRendezvousTree pendingRendezvous_;

  // Existence check, then park. Callers screen first. Must run on relayExec_ (inline
  // in SingleThread mode): touches registry_/namespaceTree_/pendingRendezvous_.
  folly::coro::Task<std::optional<moxygen::SubscribeError>> rendezvousWithPublisherOrTimeout(
      const moxygen::SubscribeRequest& subReq,
      std::chrono::milliseconds timeout
  );

  std::chrono::milliseconds idleTimeout_{kDefaultIdleTimeout};
  std::chrono::milliseconds activityThreshold_{kDefaultActivityThreshold};
};

// Creates a NamespacePublishHandle that bridges NAMESPACE/NAMESPACE_DONE
// messages from a peer relay into relay->doPublishNamespace(). When relayExec
// is non-null, callbacks are dispatched to it so relay state is only mutated
// on the relay executor thread. The peering backend uses it for both the upstream
// handshake and the reciprocal SUBSCRIBE_NAMESPACE.
std::shared_ptr<moxygen::Publisher::NamespacePublishHandle> makeNamespaceBridgeHandle(
    std::weak_ptr<MoqxRelay> relay,
    Participant publisher,
    std::string peerID = {},
    folly::Executor* relayExec = nullptr
);

} // namespace openmoq::moqx
