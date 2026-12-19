/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/MoshScope.h"

#include "MoqxRelay.h"
#include "SafeTrackName.h"
#include "mosh/MoshNode.h"
#include "relay/CrossExecFilter.h"
#include "relay/NullConsumers.h"
#include "relay/PlainRouteCodec.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/SubscriberCrossExecFilter.h"

#include <folly/MapUtil.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQFilters.h>

using namespace moxygen;

namespace openmoq::moqx::mosh {

namespace {

constexpr std::chrono::milliseconds kRetryDelay{1000};
constexpr std::chrono::milliseconds kInstallLinger{5000};
// Above any local publisher's link cost, so the relay prefers a local route at the same depth.
constexpr uint64_t kRemoteRouteCost = uint64_t(1) << 20;

// The relay's consumer for a local PUBLISH. Its end withdraws the track's Announcement.
class LocalPublishConsumer : public NullTrackConsumer {
public:
  LocalPublishConsumer(
      std::weak_ptr<MoshScope> scope,
      folly::Executor* worker,
      FullTrackName ftn,
      uint64_t id
  )
      : scope_(std::move(scope)), worker_(worker), ftn_(std::move(ftn)), id_(id) {}

  folly::Expected<folly::Unit, MoQPublishError> publishDone(PublishDone) override {
    worker_->add(bindWeak(scope_, [ftn = ftn_, id = id_](MoshScope& scope) {
      scope.onLocalPublishDone(ftn, id);
    }));
    return folly::unit;
  }

private:
  std::weak_ptr<MoshScope> scope_;
  folly::Executor* worker_;
  FullTrackName ftn_;
  // Names this PUBLISH, so a replacement's Announcement survives the old one's end.
  uint64_t id_;
};

// The relay's handle on an installed track's upstream subscription. It reports the relay's
// forward state, so the Scope can withdraw the track when the relay stops forwarding it.
class InstalledTrackHandle : public SubscriptionHandleFilter {
public:
  InstalledTrackHandle(
      std::shared_ptr<SubscriptionHandle> upstream,
      std::weak_ptr<MoshScope> scope,
      folly::Executor* worker,
      FullTrackName ftn,
      uint64_t attempt
  )
      : SubscriptionHandleFilter(std::move(upstream)), scope_(std::move(scope)), worker_(worker),
        ftn_(std::move(ftn)), attempt_(attempt) {}

  // The relay unsubscribes when another publisher replaces this one.
  void unsubscribe(ResetStreamErrorCode code) override {
    SubscriptionHandleFilter::unsubscribe(code);
    worker_->add(bindWeak(scope_, [ftn = ftn_, attempt = attempt_](MoshScope& scope) {
      scope.onInstalledEnded(ftn, attempt);
    }));
  }
  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate update) override {
    if (update.forward) {
      worker_->add(bindWeak(
          scope_,
          [ftn = ftn_, attempt = attempt_, forward = *update.forward](MoshScope& scope) {
            scope.onInstalledForward(ftn, attempt, forward);
          }
      ));
    }
    return SubscriptionHandleFilter::requestUpdate(std::move(update));
  }

private:
  std::weak_ptr<MoshScope> scope_;
  folly::Executor* worker_;
  FullTrackName ftn_;
  uint64_t attempt_;
};

// Carries an installed track's Objects to the relay. The Scope clears the installation when the
// upstream subscription ends, so that a later reconcile can install the track again.
class InstalledTrackConsumer : public TrackConsumerFilter {
public:
  InstalledTrackConsumer(
      std::weak_ptr<MoshScope> scope,
      folly::Executor* worker,
      FullTrackName ftn,
      uint64_t attempt
  )
      : TrackConsumerFilter(std::make_shared<NullTrackConsumer>()), scope_(std::move(scope)),
        worker_(worker), ftn_(std::move(ftn)), attempt_(attempt) {}

  folly::Expected<folly::Unit, MoQPublishError> publishDone(PublishDone done) override {
    worker_->add(bindWeak(scope_, [ftn = ftn_, attempt = attempt_](MoshScope& scope) {
      scope.onInstalledEnded(ftn, attempt);
    }));
    return TrackConsumerFilter::publishDone(std::move(done));
  }

private:
  std::weak_ptr<MoshScope> scope_;
  folly::Executor* worker_;
  FullTrackName ftn_;
  uint64_t attempt_;
};

class MoshRouteCodec : public PlainRouteCodec {
public:
  std::optional<IngestedRoute> readRoute(
      const TrackRequestParameters& /*params*/,
      const ParticipantInfo& publisher
  ) const override {
    // The anonymous hop keeps it in the same tier as a local publisher's route, so cost decides.
    return IngestedRoute{
        .path = {kMoQClusterAnonHopId, kMoshHopId},
        .cost = publisher.routing.linkCost,
    };
  }
};

// A Source Node's publisher in the relay. Its requests name the node in MOSH_SOURCE, so the
// Scope sends them to that node.
class SourcePublisher : public Publisher {
public:
  SourcePublisher(std::weak_ptr<MoshScope> scope, SourceParam source)
      : scope_(std::move(scope)), source_(encodeSourceParam(source)) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    auto scope = scope_.lock();
    if (!scope) {
      co_return folly::makeUnexpected(doesNotExist(sub.requestID, "MOSH scope stopped"));
    }
    pin(sub.params);
    co_return co_await scope->subscribe(std::move(sub), std::move(consumer));
  }
  folly::coro::Task<FetchResult>
  fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) override {
    auto scope = scope_.lock();
    if (!scope) {
      co_return folly::makeUnexpected(doesNotExist(fetch.requestID, "MOSH scope stopped"));
    }
    pin(fetch.params);
    co_return co_await scope->fetch(std::move(fetch), std::move(consumer));
  }
  folly::coro::Task<TrackStatusResult> trackStatus(TrackStatus trackStatus) override {
    auto scope = scope_.lock();
    if (!scope) {
      co_return folly::makeUnexpected(doesNotExist(trackStatus.requestID, "MOSH scope stopped"));
    }
    pin(trackStatus.params);
    co_return co_await scope->trackStatus(std::move(trackStatus));
  }

private:
  void pin(TrackRequestParameters& params) const {
    params.eraseAllParamsOfType(kSourceParam);
    (void)params.insertParam(Parameter(kSourceParam, source_));
  }

  std::weak_ptr<MoshScope> scope_;
  std::string source_;
};

class OwnServeHandle : public SubscriptionHandleFilter {
public:
  OwnServeHandle(
      std::shared_ptr<SubscriptionHandle> inner,
      std::weak_ptr<MoshScope> scope,
      FullTrackName ftn,
      uint64_t id
  )
      : SubscriptionHandleFilter(std::move(inner)), scope_(std::move(scope)), ftn_(std::move(ftn)),
        id_(id) {}

  void unsubscribe(ResetStreamErrorCode code) override {
    SubscriptionHandleFilter::unsubscribe(code);
    if (auto scope = scope_.lock()) {
      scope->forgetOwnServe(ftn_, id_);
    }
  }

private:
  std::weak_ptr<MoshScope> scope_;
  FullTrackName ftn_;
  uint64_t id_;
};

// The relay's handle on a SUBSCRIBE that this Scope forwarded. The Scope does not install the
// track as a PUBLISH while one is live, because the relay already serves the track through it.
class ForwardedSubscribeHandle : public SubscriptionHandleFilter {
public:
  ForwardedSubscribeHandle(
      std::shared_ptr<SubscriptionHandle> inner,
      std::weak_ptr<MoshScope> scope,
      folly::Executor* worker,
      FullTrackName ftn
  )
      : SubscriptionHandleFilter(std::move(inner)), scope_(std::move(scope)), worker_(worker),
        ftn_(std::move(ftn)) {}
  ~ForwardedSubscribeHandle() override { release(); }

  void unsubscribe(ResetStreamErrorCode code) override {
    SubscriptionHandleFilter::unsubscribe(code);
    release();
  }

private:
  void release() {
    if (std::exchange(released_, true)) {
      return;
    }
    worker_->add(bindWeak(scope_, [ftn = std::move(ftn_)](MoshScope& scope) {
      scope.onForwardedSubscribeEnded(ftn);
    }));
  }

  std::weak_ptr<MoshScope> scope_;
  folly::Executor* worker_;
  FullTrackName ftn_;
  bool released_{false};
};

} // namespace

// What the service's relay delivers for a peer's request that names this node, on the worker. The
// Scope ends it once the node has no publisher of the track.
class MoshScope::OwnTrackConsumer : public TrackConsumerFilter {
public:
  OwnTrackConsumer(
      std::shared_ptr<TrackConsumer> downstream,
      std::weak_ptr<MoshScope> scope,
      FullTrackName ftn,
      uint64_t id
  )
      : TrackConsumerFilter(std::move(downstream)), scope_(std::move(scope)), ftn_(std::move(ftn)),
        id_(id) {}

  folly::Expected<folly::Unit, MoQPublishError> publishDone(PublishDone done) override {
    if (auto scope = scope_.lock()) {
      scope->forgetOwnServe(ftn_, id_);
    }
    return TrackConsumerFilter::publishDone(std::move(done));
  }

  // What the relay delivers afterwards goes nowhere.
  void end(std::string reason) {
    auto downstream = std::exchange(downstream_, std::make_shared<NullTrackConsumer>());
    downstream->publishDone(
        PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, std::move(reason)}
    );
  }

private:
  std::weak_ptr<MoshScope> scope_;
  FullTrackName ftn_;
  uint64_t id_;
};

ParticipantRouting moshRouting(uint64_t linkCost) {
  static const auto codec = std::make_shared<const MoshRouteCodec>();
  auto routing = plainRouting({.linkCost = linkCost});
  routing.codec = codec;
  routing.exclusion = RouteExclusion{.hop = kMoshHopId};
  return routing;
}

MoshScope::MoshScope(
    std::shared_ptr<MoqxRelay> relay,
    std::shared_ptr<MoshNode> node,
    uint64_t scopeId
)
    : relay_(relay), node_(std::move(node)), scopeId_(scopeId),
      crossExec_(relay->getRelayExec() != nullptr) {}

MoshScope::~MoshScope() = default;

folly::Executor* MoshScope::worker() const {
  return node_->worker();
}

void MoshScope::runLater(std::chrono::milliseconds delay, folly::Function<void(MoshScope&)> fn) {
  node_->evb()->runAfterDelay(bindWeak(weak_from_this(), std::move(fn)), delay.count());
}

Participant MoshScope::asParticipant() {
  auto self = shared_from_this();
  std::shared_ptr<Publisher> publisher = self;
  std::shared_ptr<Subscriber> subscriber = self;
  if (crossExec_) {
    publisher = std::make_shared<PublisherCrossExecFilter>(worker(), publisher);
    subscriber = std::make_shared<SubscriberCrossExecFilter>(worker(), subscriber);
  }
  return Participant(info_, std::move(publisher), std::move(subscriber), self, self);
}

std::shared_ptr<Publisher> MoshScope::relayPublisher() const {
  auto relay = stopped_ ? nullptr : relay_.lock();
  return relay ? relay->createPublisherFilter() : nullptr;
}

std::shared_ptr<Subscriber> MoshScope::relaySubscriber() const {
  auto relay = relay_.lock();
  return relay ? relay->createSubscriberFilter() : nullptr;
}

void MoshScope::start() {
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = makeSessionId();
  info->version = kVersionDraft22;
  info->executor = worker();
  info->address = "mosh";
  info->routing = moshRouting(kRemoteRouteCost);
  info->routing.fromPeering = true;
  info->routing.exclusion->session = info->sessionId;
  info_ = std::move(info);
  spawn(attachToRelay());
}

folly::coro::Task<void> MoshScope::attachToRelay() {
  auto relayPub = relayPublisher();
  if (!relayPub) {
    co_return;
  }
  ParticipantScope scope(asParticipant());
  SubscribeNamespace subNs;
  subNs.requestID = RequestID(nextRequestId_++);
  subNs.forward = false;
  subNs.options = SubscribeNamespaceOptions::NAMESPACE;
  auto ns = co_await relayPub->subscribeNamespace(std::move(subNs), shared_from_this());
  if (ns.hasError()) {
    XLOG(WARNING) << "MOSH local namespace subscribe failed: " << ns.error().reasonPhrase;
  } else if (stopped_) {
    ns.value()->unsubscribeNamespace(ResetStreamErrorCode::CANCELLED);
  } else {
    namespaceSub_ = std::move(ns.value());
  }

  SubscribeTracks subTracks;
  subTracks.requestID = RequestID(nextRequestId_++);
  subTracks.forward = false;
  auto tracks = co_await relayPub->subscribeTracks(std::move(subTracks), nullptr);
  if (tracks.hasError()) {
    XLOG(WARNING) << "MOSH local tracks subscribe failed: " << tracks.error().reasonPhrase;
  } else if (stopped_) {
    tracks.value()->unsubscribeTracks(ResetStreamErrorCode::CANCELLED);
  } else {
    tracksSub_ = std::move(tracks.value());
  }
}

void MoshScope::stop() {
  if (std::exchange(stopped_, true)) {
    return;
  }
  if (namespaceSub_) {
    namespaceSub_->unsubscribeNamespace(ResetStreamErrorCode::CANCELLED);
    namespaceSub_.reset();
  }
  if (tracksSub_) {
    tracksSub_->unsubscribeTracks(ResetStreamErrorCode::CANCELLED);
    tracksSub_.reset();
  }
  // The node keeps running for the other Scopes, so this one withdraws what it announced.
  for (const auto& [ftn, _] : localPublishes_) {
    node_->withdraw(scopeId_, {AnnounceKind::Track, ftn.trackNamespace, ftn.trackName});
  }
  localPublishes_.clear();
  for (const auto& ns : localNamespaces_) {
    node_->withdraw(scopeId_, {AnnounceKind::Namespace, ns, ""});
  }
  localNamespaces_.clear();
  for (auto& [_, source] : remoteSources_) {
    for (auto& entry : source.namespaces) {
      if (entry.second.handle) {
        entry.second.handle->publishNamespaceDone();
      }
    }
  }
  remoteSources_.clear();
  for (auto& [_, track] : remoteTracks_) {
    uninstallTrack(track, "MOSH stopped");
  }
  remoteTracks_.clear();
  interests_.clear();
  auto ownServes = std::move(ownServes_);
  for (auto& [_, serves] : ownServes) {
    for (auto& [id, serve] : serves) {
      serve.consumer->end("MOSH stopped");
      serve.handle->unsubscribe();
    }
  }
}

// ── This Scope's local names ─────────────────────────────────────────────────

void MoshScope::namespaceMsg(const TrackNamespace& ns) {
  if (stopped_ || isReservedNamespace(ns)) {
    return;
  }
  localNamespaces_.insert(ns);
  node_->announce(scopeId_, {AnnounceKind::Namespace, ns, ""});
}

void MoshScope::namespaceDoneMsg(const TrackNamespace& ns) {
  if (stopped_ || isReservedNamespace(ns)) {
    return;
  }
  localNamespaces_.erase(ns);
  node_->withdraw(scopeId_, {AnnounceKind::Namespace, ns, ""});
}

Subscriber::PublishResult
MoshScope::publish(PublishRequest pub, std::shared_ptr<moxygen::SubscriptionHandle> /*handle*/) {
  const auto ftn = pub.fullTrackName;
  const uint64_t id = nextAttempt_++;
  auto consumer = std::make_shared<LocalPublishConsumer>(weak_from_this(), worker(), ftn, id);
  if (!stopped_ && !isReservedNamespace(ftn.trackNamespace)) {
    localPublishes_[ftn] = id;
    node_->announce(scopeId_, {AnnounceKind::Track, ftn.trackNamespace, ftn.trackName});
    reconcileTrack(ftn);
  }
  PublishOk ok;
  ok.requestID = pub.requestID;
  ok.forward = false;
  return Subscriber::PublishConsumerAndReplyTask{
      std::move(consumer),
      folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok)),
      true
  };
}

void MoshScope::onLocalPublishDone(const FullTrackName& ftn, uint64_t id) {
  auto it = localPublishes_.find(ftn);
  // A replacement PUBLISH of the same name keeps the Announcement.
  if (it == localPublishes_.end() || it->second != id) {
    return;
  }
  localPublishes_.erase(it);
  node_->withdraw(scopeId_, {AnnounceKind::Track, ftn.trackNamespace, ftn.trackName});
  reconcileTrack(ftn);
}

// ── Other nodes' names ───────────────────────────────────────────────────────

void MoshScope::applyRemoteAnnouncements(
    const NodeRef& source,
    const AnnouncementMirror::Changes& changes
) {
  if (stopped_) {
    return;
  }
  // A changed Source Cost takes effect at the next resolution, which reads the mirrors.
  // Reserved names belong to each node and its sessions, so the Scope does not add a remote one.
  for (const auto& [scopeId, key, cost] : changes.added) {
    if (scopeId != scopeId_ || isReservedNamespace(key.trackNamespace)) {
      continue;
    }
    // A remote track is a PUBLISH only while a local track subscription covers it. The
    // namespace route brings this Scope a SUBSCRIBE for it at other times.
    addRemoteNamespace(source, key.trackNamespace);
    if (key.kind == AnnounceKind::Track) {
      addRemoteTrack({key.trackNamespace, key.trackName});
    }
  }
  for (const auto& [scopeId, key] : changes.removed) {
    if (scopeId != scopeId_ || isReservedNamespace(key.trackNamespace)) {
      continue;
    }
    if (key.kind == AnnounceKind::Track) {
      removeRemoteTrack({key.trackNamespace, key.trackName});
    }
    removeRemoteNamespace(source, key.trackNamespace);
  }
}

Participant MoshScope::sourceParticipant(const NodeRef& source) {
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = makeSessionId();
  info->version = kVersionDraft22;
  info->executor = worker();
  info->address = "mosh";
  // Not fromPeering: the relay merges a track's sources only when they are not peers.
  info->routing = moshRouting(kRemoteRouteCost);
  std::shared_ptr<Publisher> publisher =
      std::make_shared<SourcePublisher>(weak_from_this(), SourceParam{source, scopeId_});
  auto onExecutor = publisher;
  if (crossExec_) {
    publisher = std::make_shared<PublisherCrossExecFilter>(worker(), publisher);
  }
  return Participant(
      std::move(info),
      std::move(publisher),
      std::make_shared<Subscriber>(),
      std::move(onExecutor)
  );
}

void MoshScope::addRemoteNamespace(const NodeRef& source, const TrackNamespace& ns) {
  auto it = remoteSources_.find(source);
  if (it == remoteSources_.end()) {
    it = remoteSources_.emplace(source, RemoteSource{sourceParticipant(source), {}}).first;
  }
  auto& remote = it->second.namespaces[ns];
  if (remote.announcementCount++ > 0 || remote.pending || remote.handle) {
    return;
  }
  remote.pending = true;
  spawn(installNamespace(source, ns));
}

void MoshScope::removeRemoteNamespace(const NodeRef& source, const TrackNamespace& ns) {
  auto* remoteSource = folly::get_ptr(remoteSources_, source);
  auto* remote = remoteSource ? folly::get_ptr(remoteSource->namespaces, ns) : nullptr;
  if (!remote || remote->announcementCount == 0 || --remote->announcementCount > 0 ||
      remote->pending) {
    return;
  }
  auto handle = std::move(remote->handle);
  eraseNamespace(source, ns);
  if (handle) {
    handle->publishNamespaceDone();
  }
}

void MoshScope::eraseNamespace(const NodeRef& source, const TrackNamespace& ns) {
  auto it = remoteSources_.find(source);
  if (it == remoteSources_.end()) {
    return;
  }
  it->second.namespaces.erase(ns);
  if (it->second.namespaces.empty()) {
    remoteSources_.erase(it);
  }
}

folly::coro::Task<void> MoshScope::installNamespace(NodeRef source, TrackNamespace ns) {
  auto relaySub = relaySubscriber();
  auto* remoteSource = folly::get_ptr(remoteSources_, source);
  if (!relaySub || stopped_ || !remoteSource) {
    co_return;
  }
  ParticipantScope scope(remoteSource->participant);
  PublishNamespace pub;
  pub.requestID = RequestID(nextRequestId_++);
  pub.trackNamespace = ns;
  auto result = co_await relaySub->publishNamespace(std::move(pub), nullptr);
  remoteSource = folly::get_ptr(remoteSources_, source);
  auto* remote = remoteSource ? folly::get_ptr(remoteSource->namespaces, ns) : nullptr;
  if (result.hasError()) {
    XLOG(WARNING) << "MOSH namespace not installed: " << result.error().reasonPhrase;
    if (!remote) {
      co_return;
    }
    if (remote->announcementCount == 0 || stopped_) {
      eraseNamespace(source, ns);
      co_return;
    }
    // The entry stays pending, so a withdraw before the retry leaves the cleanup to it.
    runLater(kRetryDelay, [source, ns](MoshScope& self) {
      self.spawn(self.installNamespace(source, ns));
    });
    co_return;
  }
  if (!remote || remote->announcementCount == 0 || stopped_) {
    if (remote) {
      eraseNamespace(source, ns);
    }
    result.value()->publishNamespaceDone();
    co_return;
  }
  remote->pending = false;
  remote->handle = std::move(result.value());
}

// ── Remote tracks sent with PUBLISH ──────────────────────────────────────────

void MoshScope::addInterest(
    TracksInterestKey key,
    bool forward,
    std::shared_ptr<Publisher::TracksPublishHandle> handle,
    folly::Executor* exec
) {
  if (stopped_) {
    return;
  }
  auto prefix = key.prefix;
  interests_[std::move(key)] = TracksInterest{forward, std::move(handle), exec};
  reconcileTracksUnder(prefix);
}

void MoshScope::removeInterest(const TracksInterestKey& key) {
  if (interests_.erase(key) > 0) {
    reconcileTracksUnder(key.prefix);
  }
}

void MoshScope::reconcileTracksUnder(const TrackNamespace& prefix) {
  std::vector<FullTrackName> under;
  for (const auto& [ftn, _] : remoteTracks_) {
    if (ftn.trackNamespace.startsWith(prefix)) {
      under.push_back(ftn);
    }
  }
  for (const auto& ftn : under) {
    reconcileTrack(ftn);
  }
}

MoshScope::Coverage MoshScope::coverageOf(const FullTrackName& ftn) const {
  Coverage out;
  for (const auto& [key, interest] : interests_) {
    if (ftn.trackNamespace.startsWith(key.prefix)) {
      out.covered = true;
      out.forward = out.forward || interest.forward;
    }
  }
  return out;
}

void MoshScope::addRemoteTrack(const FullTrackName& ftn) {
  if (remoteTracks_[ftn].announcementCount++ == 0) {
    reconcileTrack(ftn);
  }
}

void MoshScope::removeRemoteTrack(const FullTrackName& ftn) {
  auto it = remoteTracks_.find(ftn);
  if (it != remoteTracks_.end() && it->second.announcementCount > 0 &&
      --it->second.announcementCount == 0) {
    reconcileTrack(ftn);
  }
}

void MoshScope::reconcileTrack(const FullTrackName& ftn) {
  auto it = remoteTracks_.find(ftn);
  if (it == remoteTracks_.end()) {
    return;
  }
  auto& track = it->second;
  // A local PUBLISH of the name serves it here, and the relay would let an install replace it.
  const bool local = localPublishes_.contains(ftn);
  // Ending a SUBSCRIBE_TRACKS leaves the subscriptions that its PUBLISHes made, so an installed
  // track stays while the relay forwards it.
  const bool wanted = !stopped_ && !local && track.announcementCount > 0 &&
                      (coverageOf(ftn).covered || (track.consumer && track.forward));
  if (wanted && !track.attempt && forwardedSubscribes_.contains(ftn)) {
    // The relay refuses a PUBLISH for a track that it already subscribes to through this Scope.
    // The subscriber can SUBSCRIBE to it instead.
    if (!std::exchange(track.skipped, true)) {
      sendPublishSkipped(ftn);
    }
  } else if (wanted && !track.attempt) {
    track.attempt = nextAttempt_++;
    spawn(installTrack(ftn, track.attempt));
  } else if (!wanted && track.attempt) {
    // An install lingers after its last interest ends, so a new subscriber can still join it.
    const auto now = std::chrono::steady_clock::now();
    const bool lingers = !stopped_ && !local && track.announcementCount > 0 && track.consumer &&
                         now - track.unwantedSince.value_or(now) < kInstallLinger;
    if (!lingers) {
      uninstallTrack(
          track,
          track.announcementCount == 0 ? "MOSH Announcement withdrawn"
                                       : "MOSH track no longer wanted"
      );
    } else if (!track.unwantedSince) {
      track.unwantedSince = now;
      runLater(kInstallLinger, [ftn](MoshScope& self) { self.reconcileTrack(ftn); });
    }
  }
  if (wanted) {
    track.unwantedSince.reset();
  }
  if (!track.attempt && track.announcementCount == 0) {
    remoteTracks_.erase(it);
  }
}

void MoshScope::uninstallTrack(RemoteTrack& track, std::string reason) {
  track.attempt = 0;
  track.unwantedSince.reset();
  track.forward = false;
  track.skipped = false;
  if (auto consumer = std::move(track.consumer)) {
    consumer->publishDone(
        PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, std::move(reason)}
    );
  }
  if (auto upstream = std::move(track.upstream)) {
    upstream->unsubscribe();
  }
}

void MoshScope::onInstalledForward(const FullTrackName& ftn, uint64_t attempt, bool forward) {
  auto it = remoteTracks_.find(ftn);
  if (it == remoteTracks_.end() || it->second.attempt != attempt) {
    return;
  }
  it->second.forward = forward;
  reconcileTrack(ftn);
}

void MoshScope::onInstalledEnded(const FullTrackName& ftn, uint64_t attempt) {
  auto it = remoteTracks_.find(ftn);
  if (it == remoteTracks_.end() || it->second.attempt != attempt) {
    return;
  }
  // The relay has already ended the track. A later reconcile may install it again.
  auto& track = it->second;
  track.attempt = 0;
  track.forward = false;
  track.consumer.reset();
  track.upstream.reset();
  runLater(kRetryDelay, [ftn](MoshScope& self) { self.reconcileTrack(ftn); });
}

void MoshScope::sendPublishSkipped(const FullTrackName& ftn) {
  for (const auto& [key, interest] : interests_) {
    if (!interest.handle || !ftn.trackNamespace.startsWith(key.prefix)) {
      continue;
    }
    interest.exec->add([handle = interest.handle,
                        suffix = makeNamespaceSuffix(ftn.trackNamespace, key.prefix.size()),
                        name = ftn.trackName] { handle->publishBlocked(suffix, name); });
  }
}

// A local track subscription turns a remote track Announcement into a PUBLISH. The Scope
// subscribes toward the source first, to learn what PUBLISH carries.
folly::coro::Task<void> MoshScope::installTrack(FullTrackName ftn, uint64_t attempt) {
  auto current = [&]() -> RemoteTrack* {
    auto it = remoteTracks_.find(ftn);
    return it != remoteTracks_.end() && it->second.attempt == attempt && !stopped_ ? &it->second
                                                                                   : nullptr;
  };
  // After a failure, the covering subscriptions get PUBLISH_SKIPPED once, and the track is
  // reconciled again later.
  auto failed = [&](std::string_view reason) {
    XLOG(DBG1) << "MOSH track " << safeName(ftn) << " not installed: " << reason;
    auto* track = current();
    if (!track) {
      return;
    }
    track->attempt = 0;
    if (!std::exchange(track->skipped, true)) {
      sendPublishSkipped(ftn);
    }
    runLater(kRetryDelay, [ftn](MoshScope& self) { self.reconcileTrack(ftn); });
  };
  const bool forward = coverageOf(ftn).forward;
  auto sub = SubscribeRequest::make(ftn, kDefaultPriority, std::nullopt, forward);
  sub.requestID = RequestID(nextRequestId_++);
  auto hop = route(ftn, sub.params);
  auto relaySub = relaySubscriber();
  if (hop.hasError() || !relaySub) {
    failed(hop.hasError() ? hop.error() : "no relay");
    co_return;
  }
  // Objects reach the null consumer until the relay's consumer replaces it.
  auto holder = std::make_shared<InstalledTrackConsumer>(weak_from_this(), worker(), ftn, attempt);
  auto upstream = co_await hop.value().publisher->subscribe(std::move(sub), holder);
  if (upstream.hasError()) {
    failed(upstream.error().reasonPhrase);
    co_return;
  }
  // Failures below end the raw subscription, which does not report back to this Scope.
  auto raw = std::move(upstream.value());
  if (!current()) {
    raw->unsubscribe();
    co_return;
  }
  std::shared_ptr<moxygen::SubscriptionHandle> handle =
      std::make_shared<InstalledTrackHandle>(raw, weak_from_this(), worker(), ftn, attempt);
  const auto& ok = handle->subscribeOk();
  PublishRequest pub;
  pub.requestID = RequestID(nextRequestId_++);
  pub.fullTrackName = ftn;
  pub.trackAlias = TrackAlias(pub.requestID.value);
  pub.groupOrder = ok.groupOrder;
  pub.largest = ok.largest;
  pub.forward = forward;
  pub.extensions = ok.extensions;
  ParticipantScope scope(asParticipant());
  auto published = relaySub->publish(std::move(pub), handle);
  if (published.hasError()) {
    raw->unsubscribe();
    failed(published.error().reasonPhrase);
    co_return;
  }
  holder->setDownstream(published->consumer);
  auto* track = current();
  if (!track) {
    published->consumer->publishDone(
        PublishDone{RequestID(0), PublishDoneStatusCode::TRACK_ENDED, 0, "MOSH track not wanted"}
    );
    raw->unsubscribe();
    co_return;
  }
  track->upstream = handle;
  track->consumer = published->consumer;
  track->forward = forward;
  track->skipped = false;
  auto reply = co_await std::move(published->reply);
  if (reply.hasValue() && reply.value().forward != forward && current()) {
    RequestUpdate update;
    update.requestID = RequestID(nextRequestId_++);
    update.forward = reply.value().forward;
    co_await handle->requestUpdate(std::move(update));
  }
}

// ── Requests from the relay ──────────────────────────────────────────────────

folly::Expected<Participant, std::string>
MoshScope::route(const FullTrackName& ftn, TrackRequestParameters& params) {
  if (stopped_) {
    return folly::makeUnexpected(std::string("MOSH scope stopped"));
  }
  return node_->routeRequest(scopeId_, ftn, params);
}

folly::coro::Task<Publisher::SubscribeResult>
MoshScope::serveOwn(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) {
  auto relay = relayPublisher();
  if (!relay) {
    co_return folly::makeUnexpected(doesNotExist(sub.requestID, "MOSH scope stopped"));
  }
  auto self = shared_from_this();
  const auto ftn = sub.fullTrackName;
  const auto id = nextAttempt_++;
  auto own = std::make_shared<OwnTrackConsumer>(std::move(consumer), weak_from_this(), ftn, id);
  ParticipantScope scope(asParticipant());
  auto result = co_await relay->subscribe(std::move(sub), CrossExecFilter::create(worker(), own));
  if (result.hasError() || stopped_) {
    co_return result;
  }
  ownServes_[ftn].emplace(id, OwnServe{own, result.value()});
  co_return std::make_shared<OwnServeHandle>(std::move(result.value()), weak_from_this(), ftn, id);
}

void MoshScope::forgetOwnServe(const FullTrackName& ftn, uint64_t id) {
  auto it = ownServes_.find(ftn);
  if (it != ownServes_.end() && it->second.erase(id) > 0 && it->second.empty()) {
    ownServes_.erase(it);
  }
}

void MoshScope::onTrackSources(const FullTrackName& ftn, const std::vector<SessionId>& sources) {
  auto it = ownServes_.find(ftn);
  if (it == ownServes_.end()) {
    return;
  }
  auto ownSession = [this](SessionId session) {
    if (info_ && info_->sessionId == session) {
      return true;
    }
    return std::any_of(remoteSources_.begin(), remoteSources_.end(), [&](const auto& source) {
      return source.second.participant.info->sessionId == session;
    });
  };
  if (!std::all_of(sources.begin(), sources.end(), ownSession)) {
    return;
  }
  // Only other nodes feed the track, so a request that names this node ends, and two nodes do
  // not keep the track alive for each other.
  auto serves = std::move(it->second);
  ownServes_.erase(it);
  for (auto& [_, serve] : serves) {
    serve.consumer->end("MOSH node has no publisher of the track");
    serve.handle->unsubscribe();
  }
}

folly::Expected<std::shared_ptr<Publisher>, std::string>
MoshScope::sourceRelay(FullTrackName& ftn, TrackRequestParameters& params) {
  if (stopped_) {
    return folly::makeUnexpected(std::string("MOSH scope stopped"));
  }
  return node_->sourceRelay(ftn, params);
}

folly::coro::Task<Publisher::SubscribeResult>
MoshScope::subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) {
  auto ftn = sub.fullTrackName;
  auto relay = sourceRelay(sub.fullTrackName, sub.params);
  if (relay.hasError()) {
    XLOG(DBG1) << "MOSH cannot route " << safeName(ftn) << ": " << relay.error();
    co_return folly::makeUnexpected(doesNotExist(sub.requestID, relay.error()));
  }
  auto self = shared_from_this();
  ++forwardedSubscribes_[ftn];
  ParticipantScope scope(node_->selfParticipant());
  auto result = co_await relay.value()->subscribe(std::move(sub), std::move(consumer));
  if (result.hasError()) {
    onForwardedSubscribeEnded(ftn);
    co_return result;
  }
  co_return std::make_shared<ForwardedSubscribeHandle>(
      std::move(result.value()),
      weak_from_this(),
      worker(),
      std::move(ftn)
  );
}

void MoshScope::onForwardedSubscribeEnded(const FullTrackName& ftn) {
  auto it = forwardedSubscribes_.find(ftn);
  if (it == forwardedSubscribes_.end() || --it->second > 0) {
    return;
  }
  forwardedSubscribes_.erase(it);
  reconcileTrack(ftn);
}

folly::coro::Task<Publisher::FetchResult>
MoshScope::fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) {
  auto relay = sourceRelay(fetch.fullTrackName, fetch.params);
  if (relay.hasError()) {
    co_return folly::makeUnexpected(doesNotExist(fetch.requestID, relay.error()));
  }
  auto self = shared_from_this();
  ParticipantScope scope(node_->selfParticipant());
  co_return co_await relay.value()->fetch(std::move(fetch), std::move(consumer));
}

folly::coro::Task<Publisher::TrackStatusResult> MoshScope::trackStatus(TrackStatus trackStatus) {
  auto relay = sourceRelay(trackStatus.fullTrackName, trackStatus.params);
  if (relay.hasError()) {
    co_return folly::makeUnexpected(doesNotExist(trackStatus.requestID, relay.error()));
  }
  auto self = shared_from_this();
  ParticipantScope scope(node_->selfParticipant());
  co_return co_await relay.value()->trackStatus(std::move(trackStatus));
}

} // namespace openmoq::moqx::mosh
