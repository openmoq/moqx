/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelay.h"
#include "config/MatchRule.h"
#include "fabric/FabricParticipant.h"
#include "relay/ChannelSubscriber.h"
#include "relay/ClusterPath.h"
#include "relay/CrossExecFilter.h"
#include "relay/CrossExecForwarderCallback.h"
#include "relay/CrossExecSubscriptionHandle.h"
#include "relay/InitialTrackState.h"
#include "relay/LocalForwarderCallback.h"
#include "relay/NullConsumers.h"
#include "relay/PlainRouteCodec.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/SubscriberCrossExecFilter.h"
#include "relay/TrackEventCallback.h"
#include "relay/TrackSplice.h"
#include "relay/TrackStatsFilter.h"
#include "relay/TrackView.h"
#include "relay/WeakRelayForwarderCallback.h"
#include <algorithm>
#include <folly/container/F14Set.h>
#include <limits>
#include <moxygen/FillFetch.h>
#include <moxygen/MoQFilters.h>
#include <moxygen/MoQTrackProperties.h>
#include <moxygen/MoQVersions.h>

#include "SafeTrackName.h"
#include "relay/SessionConfined.h"

namespace {

// Fire-and-forget an upstream-update coroutine on exec — the
// co_withExecutor(getKeepAliveToken(exec), ...).start() idiom shared by the
// forwarder-callback update paths.
void launchUpdate(folly::Executor* exec, folly::coro::Task<void> task) {
  folly::coro::co_withExecutor(folly::getKeepAliveToken(exec), std::move(task)).start();
}

using LargestCallback = folly::Function<
    void(moxygen::AbsoluteLocation, std::vector<moxygen::MoQForwarder::LargestPromise>)>;

std::optional<moxygen::AbsoluteLocation> largestObjectParam(const moxygen::RequestOk& ok) {
  for (const auto& param : ok.requestSpecificParams) {
    if (param.key == folly::to_underlying(moxygen::TrackRequestParamKey::LARGEST_OBJECT) &&
        param.largestObject) {
      return param.largestObject;
    }
  }
  return std::nullopt;
}

// Free coroutines, not inline lambdas — captures would dangle past suspension.
// onLargest receives the Largest Object in the REQUEST_UPDATE_OK and completes largest.
folly::coro::Task<void> doRequestUpdate(
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle,
    moxygen::RequestUpdate update,
    std::vector<moxygen::MoQForwarder::LargestPromise> largest,
    LargestCallback onLargest
) {
  update.requestID = moxygen::RequestID(0);
  update.existingRequestID = handle->subscribeOk().requestID;
  auto res = co_await handle->requestUpdate(std::move(update));
  if (res.hasError()) {
    // A refused update ends the subscription with PUBLISH_DONE.
    XLOG(ERR) << "requestUpdate failed: " << res.error().reasonPhrase;
    co_return;
  }
  auto value = largestObjectParam(*res);
  if (value && onLargest) {
    onLargest(*value, std::move(largest));
  } else {
    for (auto& promise : largest) {
      promise.complete(value);
    }
  }
}

folly::coro::Task<void> doSubscribeUpdate(
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle,
    bool forward,
    moxygen::MoQForwarder::LargestPromise largest = {},
    LargestCallback onLargest = nullptr
) {
  moxygen::RequestUpdate update;
  update.forward = forward;
  std::vector<moxygen::MoQForwarder::LargestPromise> promises;
  promises.push_back(std::move(largest));
  return doRequestUpdate(
      std::move(handle),
      std::move(update),
      std::move(promises),
      std::move(onLargest)
  );
}

folly::coro::Task<void> doNewGroupRequestUpdate(
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle,
    uint64_t group
) {
  XLOG(DBG4) << "Sending NEW_GROUP_REQUEST update: " << group;
  moxygen::RequestUpdate update;
  update.requestID = moxygen::RequestID(0);
  update.existingRequestID = handle->subscribeOk().requestID;
  update.params.insertParam(moxygen::Parameter(
      folly::to_underlying(moxygen::TrackRequestParamKey::NEW_GROUP_REQUEST),
      group
  ));
  // The OK's Largest Object is ignored.
  auto res = co_await handle->requestUpdate(std::move(update));
  if (res.hasError()) {
    XLOG(ERR) << "NEW_GROUP_REQUEST update failed: " << res.error().reasonPhrase;
  }
}

// True when participant announced the route, or the route's path runs through participant's
// exclusion hop. The relay does not advertise such a route to participant.
bool touches(
    const openmoq::moqx::NamespaceTree::NamespaceNode::Route& route,
    const openmoq::moqx::ParticipantInfo& participant
) {
  if (route.participant.info->sessionId == participant.sessionId) {
    return true;
  }
  const auto& exclusion = participant.routing.exclusion;
  return exclusion && openmoq::moqx::clusterPathContains(route.path, exclusion->hop);
}

bool shouldForwardNamespace(moxygen::SubscribeNamespaceOptions options) {
  return options == moxygen::SubscribeNamespaceOptions::NAMESPACE ||
         options == moxygen::SubscribeNamespaceOptions::BOTH;
}

// Below draft 22, rejects a bounded subscription whose end group is already behind
// the forwarder's largest group (the client should FETCH instead). Draft 22 accepts
// it. Returns std::nullopt when the range is acceptable.
std::optional<moxygen::SubscribeError> checkRangeNotInPast(
    moxygen::MoQForwarder& fwd,
    const moxygen::SubscribeRequest& subReq,
    uint64_t subscriberVersion
) {
  if (moxygen::useFillFetch(subscriberVersion)) {
    return std::nullopt;
  }
  auto endGroup = subReq.filter.legacyEndGroup();
  if (fwd.largest() && endGroup && *endGroup < fwd.largest()->group) {
    return moxygen::SubscribeError{
        subReq.requestID,
        moxygen::SubscribeErrorCode::INVALID_RANGE,
        "Range in the past, use FETCH"
    };
  }
  return std::nullopt;
}

bool isNextGroupStart(const moxygen::LocationFilter& filter) {
  return filter.relativeStartGroupsBack() == 0;
}

// Derives the upstream SubscribeRequest from a downstream one: fetch from latest at
// upstream priority/default group order, session-assigned requestID, caller's forward.
moxygen::SubscribeRequest makeUpstreamSubReq(
    moxygen::SubscribeRequest base,
    bool forward,
    const openmoq::moqx::ParticipantInfo& upstream,
    uint8_t priority
) {
  // A downstream's RENDEZVOUS_TIMEOUT is for this hop only.
  if (moxygen::getDraftMajorVersion(upstream.version) >= 18) {
    base.params.eraseAllParamsOfType(moxygen::TrackRequestParamKey::RENDEZVOUS_TIMEOUT);
  }
  // A downstream's SUBGROUP_DELIVERY_TIMEOUT applies to its own subscription only.
  base.params.eraseAllParamsOfType(moxygen::TrackRequestParamKey::SUBGROUP_DELIVERY_TIMEOUT);
  base.priority = priority;
  base.groupOrder.reset();
  // Next Group Start goes upstream as is, so the rest of the current group cannot arrive ahead
  // of SUBSCRIBE_OK. The relay widens it afterward.
  if (!isNextGroupStart(base.filter)) {
    base.filter = moxygen::LocationFilter::nextObject();
  }
  // Downstream fills come from the cache and an upstream FETCH.
  base.fill.reset();
  base.forward = forward;
  base.requestID = moxygen::RequestID(0);
  base.fullTrackName = openmoq::moqx::wireName(base.fullTrackName);
  return base;
}
} // namespace

using namespace moxygen;

namespace openmoq::moqx {

TrackNamespace makeNamespaceSuffix(const TrackNamespace& src, size_t prefixLen) {
  return TrackNamespace(
      std::vector<std::string>(src.trackNamespace.begin() + prefixLen, src.trackNamespace.end())
  );
}

// === LocalSubscribeFilter and LocalPublishFilter ===

// LF-mode publish handler: overrides subscribe() to run subscribeFromSubscriberExec
// on the subscriber's executor (no relayExec_ hop). Other Publisher methods fall
// through to PublisherCrossExecFilter.
class MoqxRelay::LocalSubscribeFilter final : public PublisherCrossExecFilter {
public:
  LocalSubscribeFilter(folly::Executor* relayExec, std::shared_ptr<MoqxRelay> relay)
      : PublisherCrossExecFilter(relayExec, relay), relay_(std::move(relay)) {}

  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest subReq,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  ) override {
    const auto& subscriber = *requestParticipant().info;
    if (subReq.fullTrackName.trackNamespace.empty() &&
        !MoqxRelay::emptyNamespaceAllowed(subscriber)) {
      co_return folly::makeUnexpected(moxygen::SubscribeError{
          subReq.requestID,
          moxygen::SubscribeErrorCode::DOES_NOT_EXIST,
          "namespace required"
      });
    }
    // No executor hop: subscribeFromSubscriberExec starts on the subscriber's executor.
    co_return co_await relay_
        ->subscribeFromSubscriberExec(std::move(subReq), std::move(consumer), subscriber);
  }

  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus req) override {
    // Answer from the local forwarder on this exec; else hop to relayExec_ + upstream.
    if (auto local = relay_->trackStatusOnSubscriberExec(req)) {
      return folly::coro::makeTask<TrackStatusResult>(std::move(*local));
    }
    return PublisherCrossExecFilter::trackStatus(std::move(req));
  }

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    const auto& subscriber = *requestParticipant().info;
    auto setup = relay_->resolveJoiningFetchOnSubscriberExec(fetch, subscriber);
    if (setup.hasError()) {
      return folly::coro::makeTask<FetchResult>(folly::makeUnexpected(std::move(setup.error())));
    }
    if (!setup->isReady()) {
      return fetchAfterSetup(std::move(*setup), std::move(fetch), subscriber, std::move(consumer));
    }
    // Base filter wraps + hops to relayExec_.
    return PublisherCrossExecFilter::fetch(std::move(fetch), std::move(consumer));
  }

private:
  folly::coro::Task<FetchResult> fetchAfterSetup(
      folly::SemiFuture<folly::Unit> setup,
      moxygen::Fetch fetch,
      ParticipantInfo subscriber,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  ) {
    // A joining fetch pipelined behind its SUBSCRIBE resolves against the Largest from that
    // setup. The setup can finish before this task runs. Another SUBSCRIBE's setup may replace a
    // failed one.
    do {
      co_await folly::coro::co_awaitTry(std::move(setup));
      auto next = relay_->resolveJoiningFetchOnSubscriberExec(fetch, subscriber);
      if (next.hasError()) {
        co_return folly::makeUnexpected(std::move(next.error()));
      }
      setup = std::move(*next);
    } while (!setup.isReady());
    co_return co_await PublisherCrossExecFilter::fetch(std::move(fetch), std::move(consumer));
  }

  std::shared_ptr<MoqxRelay> relay_;
};

std::shared_ptr<moxygen::Publisher> MoqxRelay::createPublisherFilter() {
  switch (mode()) {
  case Mode::LocalForwarder:
    return std::make_shared<LocalSubscribeFilter>(relayExec_, shared_from_this());
  case Mode::RelayExec:
    return std::make_shared<PublisherCrossExecFilter>(relayExec_, shared_from_this());
  case Mode::SingleThread:
    break;
  }
  return shared_from_this();
}

// LF-mode subscribe handler: overrides publish() to create the publisher's local
// forwarder on its own executor (no cross-exec hop for data). Other Subscriber methods
// fall through to SubscriberCrossExecFilter.
class MoqxRelay::LocalPublishFilter final : public SubscriberCrossExecFilter {
public:
  LocalPublishFilter(folly::Executor* relayExec, std::shared_ptr<MoqxRelay> relay)
      : SubscriberCrossExecFilter(relayExec, relay), relay_(std::move(relay)) {}

  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::SubscriptionHandle> handle
  ) override {
    return relay_
        ->publishFromPublisherExec(std::move(pub), std::move(handle), requestParticipant());
  }

private:
  std::shared_ptr<MoqxRelay> relay_;
};

std::shared_ptr<moxygen::Subscriber> MoqxRelay::createSubscriberFilter() {
  switch (mode()) {
  case Mode::LocalForwarder:
    return std::make_shared<LocalPublishFilter>(relayExec_, shared_from_this());
  case Mode::RelayExec:
    return std::make_shared<SubscriberCrossExecFilter>(relayExec_, shared_from_this());
  case Mode::SingleThread:
    break;
  }
  return shared_from_this();
}

namespace {
// The PUBLISH_NAMESPACE handle for one route. Runs on the relay executor.
class NamespaceRouteHandle : public Subscriber::PublishNamespaceHandle {
public:
  NamespaceRouteHandle(
      std::weak_ptr<MoqxRelay> relay,
      TrackNamespace ns,
      SessionId sessionId,
      RequestID requestID
  )
      : relay_(std::move(relay)), ns_(std::move(ns)), sessionId_(sessionId), requestID_(requestID) {
    setPublishNamespaceOk({.requestID = requestID, .requestSpecificParams = {}});
  }

  void publishNamespaceDone(moxygen::ResetStreamErrorCode /*code*/) override {
    if (auto relay = relay_.lock()) {
      relay->doPublishNamespaceDone(ns_, sessionId_, requestID_);
    }
  }

  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate update) override {
    auto relay = relay_.lock();
    if (!relay) {
      co_return folly::makeUnexpected(
          RequestError{update.requestID, RequestErrorCode::INTERNAL_ERROR, "relay gone"}
      );
    }
    co_return relay->updatePublishNamespace(ns_, sessionId_, requestID_, update);
  }

private:
  std::weak_ptr<MoqxRelay> relay_;
  TrackNamespace ns_;
  SessionId sessionId_;
  RequestID requestID_;
};
} // namespace

// Bridges NAMESPACE/NAMESPACE_DONE messages from a peer relay directly into
// MoqxRelay::doPublishNamespace/doPublishNamespaceDone — no coroutine overhead,
// no handle map needed.
class MoqxRelayNamespaceHandle : public Publisher::NamespacePublishHandle {
public:
  MoqxRelayNamespaceHandle(
      std::weak_ptr<MoqxRelay> relay,
      Participant publisher,
      std::string peerID = {},
      folly::Executor* relayExec = nullptr
  )
      : relay_(std::move(relay)), publisher_(std::move(publisher)), peerID_(std::move(peerID)),
        relayExec_(relayExec) {}

  ~MoqxRelayNamespaceHandle() {
    auto relay = relay_.lock();
    if (!relay || activeNamespaces_.empty()) {
      return;
    }
    for (const auto& ns : activeNamespaces_) {
      runOnExec(relayExec_, [relay, ns, sessionId = publisher_.info->sessionId]() mutable {
        relay->doPublishNamespaceDone(ns, sessionId);
      });
    }
  }

  void namespaceMsg(const Namespace& ns) override {
    activeNamespaces_.insert(ns.trackNamespaceSuffix);
    PublishNamespace pubNs;
    pubNs.trackNamespace = ns.trackNamespaceSuffix;
    for (const auto& param : ns.params) {
      pubNs.params.insertParam(param);
    }
    runOnExec(
        relayExec_,
        [relay = relay_, pubNs = std::move(pubNs), publisher = publisher_, peerID = peerID_](
        ) mutable {
          if (auto r = relay.lock()) {
            r->doPublishNamespace(std::move(pubNs), publisher, nullptr, peerID);
          }
        }
    );
  }

  void namespaceMsg(const TrackNamespace& suffix) override {
    Namespace ns;
    ns.trackNamespaceSuffix = suffix;
    namespaceMsg(ns);
  }

  void namespaceDoneMsg(const TrackNamespace& suffix) override {
    activeNamespaces_.erase(suffix);
    runOnExec(
        relayExec_,
        [relay = relay_, suffix, sessionId = publisher_.info->sessionId]() mutable {
          if (auto r = relay.lock()) {
            r->doPublishNamespaceDone(suffix, sessionId);
          }
        }
    );
  }

private:
  std::weak_ptr<MoqxRelay> relay_;
  Participant publisher_;
  std::string peerID_;
  folly::Executor* relayExec_;
  folly::F14FastSet<TrackNamespace, TrackNamespace::hash> activeNamespaces_;
};

std::shared_ptr<Publisher::NamespacePublishHandle> makeNamespaceBridgeHandle(
    std::weak_ptr<MoqxRelay> relay,
    Participant publisher,
    std::string peerID,
    folly::Executor* relayExec
) {
  return std::make_shared<MoqxRelayNamespaceHandle>(
      std::move(relay),
      std::move(publisher),
      std::move(peerID),
      relayExec
  );
}

std::shared_ptr<Subscriber::PublishNamespaceHandle> MoqxRelay::doPublishNamespace(
    PublishNamespace pubNs,
    Participant publisher,
    std::shared_ptr<Subscriber::PublishNamespaceCallback> callback,
    std::string peerID
) {
  XLOG(DBG1) << __func__ << " ns=" << pubNs.trackNamespace;
  const auto sessionId = publisher.info->sessionId;
  auto route = publisher.info->routing.codec->readRoute(pubNs.params, *publisher.info);
  const bool fromPeering = publisher.info->routing.fromPeering;
  if (!route) {
    XLOG(DBG1) << "Dropping looped namespace ns=" << pubNs.trackNamespace;
    // Remove the route of a peer whose repeated NAMESPACE now loops.
    if (!callback) {
      doPublishNamespaceDone(pubNs.trackNamespace, sessionId);
    }
    return nullptr;
  }
  if (!pubNs.trackNamespace.startsWith(allowedNamespacePrefix_)) {
    return nullptr;
  }
  auto [nodePtr, nsSubscribers, replacedPublisher] = namespaceTree_.setPublisher(
      pubNs.trackNamespace,
      std::move(publisher),
      std::move(callback),
      std::move(peerID),
      pubNs.requestID,
      route->path,
      route->cost,
      fromPeering
  );
  if (replacedPublisher) {
    XLOG(WARNING) << "PublishNamespace: Existing session (" << replacedPublisher->value
                  << ") has already published trackNamespace=" << pubNs.trackNamespace;
    dropSubscriptionsFrom(pubNs.trackNamespace, *replacedPublisher);
  }
  if (!fromPeering) {
    endFallbackSubscriptions(pubNs.trackNamespace);
    // Each track under the namespace subscribes the routes that do not feed it yet.
    std::vector<FullTrackName> tracks;
    registry_.forEach([&](const SubscriptionRegistry::EntryView& e) {
      if (splitViewNamespace(e.ftn.trackNamespace).first.startsWith(pubNs.trackNamespace)) {
        tracks.push_back(e.ftn);
      }
    });
    for (const auto& ftn : tracks) {
      subscribeStandbys(ftn);
    }
  }
  for (auto& [subscriber, info] : nsSubscribers) {
    reconcileAdvertisement(*nodePtr, *subscriber.info, info);
  }

  pendingRendezvous_.wakeUnderNamespace(pubNs.trackNamespace);
  return std::make_shared<NamespaceRouteHandle>(
      weak_from_this(),
      pubNs.trackNamespace,
      sessionId,
      pubNs.requestID
  );
}

std::vector<SessionId> MoqxRelay::findNamespacePublishers(const TrackNamespace& ns) {
  std::vector<SessionId> publishers;
  if (const auto* node = namespaceTree_.findRouteNode(ns)) {
    for (const auto& route : node->routes()) {
      publishers.push_back(route.participant.info->sessionId);
    }
  }
  return publishers;
}

namespace {
// Ends a track whose publisher was replaced, for the subscribers it still has.
void endReplacedTrack(const ForwarderRef& forwarder, std::string reason = "upstream disconnect") {
  PublishDone done{
      RequestID(0),
      PublishDoneStatusCode::SUBSCRIPTION_ENDED,
      0, // filled in by session
      std::move(reason)
  };
  forwarder.post([done = std::move(done)](MoQForwarder& f) mutable {
    f.publishDone(std::move(done));
  });
}
} // namespace

void MoqxRelay::dropSubscriptionsFrom(const TrackNamespace& ns, SessionId sessionId) {
  auto removed = registry_.removeSourcesIf([&](const auto& e, const auto& source) {
    return e.ftn.trackNamespace.startsWith(ns) && source.participant.info->sessionId == sessionId;
  });
  for (auto& r : removed) {
    XLOG(DBG4) << "Dropping source of " << r.ftn;
    if (!r.entryErased) {
      // The track goes on, and the new announcement subscribes it again.
      r.source.handle.post([](const auto& handle) { handle->unsubscribe(); });
      removeSurvivingInput(r);
    }
    // A pulled active track outlives its subscribers, so the relay ends it here.
    if (r.entryErased && r.active && !r.isPublish) {
      r.source.handle.post([](const auto& handle) { handle->unsubscribe(); });
      endReplacedTrack(r.forwarder);
    }
  }
}

void MoqxRelay::endSubscriptions(
    folly::FunctionRef<
        bool(const SubscriptionRegistry::EntryView&, const SubscriptionRegistry::Source&)> matches
) {
  for (auto& r : registry_.removeSourcesIf(matches)) {
    r.source.handle.post([](const auto& handle) { handle->unsubscribe(); });
    removeSurvivingInput(r);
    if (r.entryErased) {
      XLOG(DBG1) << "Ending subscription to " << r.ftn;
      endReplacedTrack(r.forwarder);
    }
  }
}

void MoqxRelay::endFallbackSubscriptions(const TrackNamespace& ns) {
  if (!peeringFallback_) {
    return;
  }
  const auto fallback = peeringFallback_->info->sessionId;
  endSubscriptions([&](const auto& e, const SubscriptionRegistry::Source& source) {
    return !e.isPublish && e.ftn.trackNamespace.startsWith(ns) &&
           source.participant.info->sessionId == fallback &&
           !namespaceTree_.hasRouteAlongPath(e.ftn.trackNamespace, fallback, [](const auto&) {
             return true;
           });
  });
}

Subscriber::PublishNamespaceHandle::RequestUpdateResult MoqxRelay::updatePublishNamespace(
    const TrackNamespace& trackNamespace,
    SessionId sessionId,
    RequestID requestID,
    const RequestUpdate& update
) {
  XDCHECK(onRelayExec());
  auto fail = [&](RequestErrorCode code, std::string reason) {
    return folly::makeUnexpected(RequestError{update.requestID, code, std::move(reason)});
  };
  auto node = namespaceTree_.findNode(trackNamespace);
  const auto* route = node ? node->findRoute(sessionId) : nullptr;
  if (!route || route->requestID != requestID) {
    return fail(RequestErrorCode::INTERNAL_ERROR, "no such PUBLISH_NAMESPACE");
  }
  const auto& publisher = *route->participant.info;
  auto params = publisher.routing.codec->readRouteUpdate(update.params, publisher);
  if (!params) {
    doPublishNamespaceDone(trackNamespace, sessionId, requestID);
    return fail(RequestErrorCode::UNINTERESTED, "HOP_PATH contains this relay's hop ID");
  }
  auto path = params->path.empty() ? route->path : std::move(params->path);
  auto cost = params->cost.value_or(route->cost);
  auto result = namespaceTree_.updateRoute(trackNamespace, sessionId, requestID, path, cost);
  XCHECK(result.hasValue()) << "findRoute found this route on the same executor";
  if (result->replacedPublisher) {
    dropSubscriptionsFrom(trackNamespace, *result->replacedPublisher);
  }
  for (auto& [subscriber, info] : result->subscribers) {
    reconcileAdvertisement(*result->node, *subscriber.info, info);
  }
  RequestOk ok;
  ok.requestID = update.requestID;
  return ok;
}

bool MoqxRelay::excludesSource(
    const std::optional<RouteExclusion>& exclusion,
    const TrackNamespace& ns,
    std::optional<SessionId> sourceId
) const {
  if (!exclusion || !sourceId) {
    return false;
  }
  if (exclusion->session == *sourceId) {
    return true;
  }
  return namespaceTree_.hasRouteAlongPath(ns, *sourceId, [&](const NamespaceNode::Route& route) {
    return openmoq::moqx::clusterPathContains(route.path, exclusion->hop);
  });
}

const NamespaceTree::NamespaceNode::Route* MoqxRelay::advertisableRoute(
    const NamespaceNode& node,
    const ParticipantInfo& subscriber,
    const NamespaceNode::NamespaceSubscriberInfo& info
) const {
  return node.selectRoute([&](const NamespaceNode::Route& r) {
    return (info.peerID.empty() || r.peerID != info.peerID) && !touches(r, subscriber);
  });
}

void MoqxRelay::reconcileAdvertisement(
    NamespaceNode& node,
    const ParticipantInfo& subscriber,
    const NamespaceNode::NamespaceSubscriberInfo& info
) {
  if (!info.namespacePublishHandle) {
    return;
  }
  const NamespaceNode::AdvertisementKey key{subscriber.sessionId, info.trackNamespacePrefix.size()};
  const auto* route = advertisableRoute(node, subscriber, info);
  const auto* sent = node.findSubscriberAdvertisement(key);
  auto suffix = makeNamespaceSuffix(node.trackNamespace, info.trackNamespacePrefix.size());
  // The same advertisement, or the same non-zero origin, is the same publisher.
  // Moving to a different publisher withdraws the old advertisement first.
  auto samePublisher = [&] {
    return sent->routeSeq == route->seq || (!sent->path.empty() && !route->path.empty() &&
                                            sent->path.front() != kMoQClusterAnonHopId &&
                                            sent->path.front() == route->path.front());
  };
  if (sent && (!route || !samePublisher())) {
    info.namespacePublishHandle->namespaceDoneMsg(suffix);
    node.eraseSubscriberAdvertisement(key);
    sent = nullptr;
  }
  if (!route) {
    return;
  }
  if (sent && (!subscriber.routing.wantsUpdates ||
               (sent->path == route->path && sent->cost == route->cost))) {
    return;
  }
  Namespace ns;
  ns.trackNamespaceSuffix = std::move(suffix);
  subscriber.routing.codec->writeRoute(ns.params, subscriber, route->path, route->cost);
  info.namespacePublishHandle->namespaceMsg(ns);
  node.setSubscriberAdvertisement(
      key,
      NamespaceNode::Advertisement{route->seq, route->path, route->cost}
  );
}

folly::coro::Task<Subscriber::PublishNamespaceResult> MoqxRelay::publishNamespace(
    PublishNamespace pubNs,
    std::shared_ptr<Subscriber::PublishNamespaceCallback> callback
) {
  return publishNamespaceImpl(std::move(pubNs), std::move(callback));
}

folly::coro::Task<Subscriber::PublishNamespaceResult> MoqxRelay::publishNamespaceImpl(
    PublishNamespace pubNs,
    std::shared_ptr<Subscriber::PublishNamespaceCallback> callback
) {
  XDCHECK(onRelayExec());
  // TODO: store auth for forwarding on future SubscribeNamespace?
  auto requestID = pubNs.requestID;
  auto result = doPublishNamespace(std::move(pubNs), requestParticipant(), std::move(callback));
  if (!result) {
    co_return folly::makeUnexpected(
        PublishNamespaceError{requestID, PublishNamespaceErrorCode::UNINTERESTED, "bad namespace"}
    );
  }
  co_return result;
}

void MoqxRelay::doPublishNamespaceDone(
    const TrackNamespace& trackNamespace,
    SessionId sessionId,
    std::optional<RequestID> requestID
) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " ns=" << trackNamespace;
  auto result = namespaceTree_.unpublishNamespace(trackNamespace, sessionId, requestID);
  if (result.hasError()) {
    if (result.error() == NamespaceTree::Error::NodeNotFound) {
      XLOG(DBG1) << "Node already pruned for ns=" << trackNamespace;
    } else {
      XLOG(DBG1) << "Ignoring publishNamespaceDone for ns=" << trackNamespace
                 << " (no owner or non-owner session)";
    }
    return;
  }
  auto& node = *result.value().node;
  for (auto& [subscriber, info] : result.value().subscribers) {
    reconcileAdvertisement(node, *subscriber.info, info);
  }
}

MoqxRelay::~MoqxRelay() {
  // A fabric participant is detached on its worker before its relay is destroyed:
  // FabricBackend::stop queues the detach, and shutdown drains the IO executors.
  if (peeringFallback_) {
    auto peering = FabricParticipant::fromSubscriber(peeringFallback_->subscriber);
    XCHECK(!peering || peering->released())
        << "MoqxRelay destroyed with an attached moq-fabric participant";
  }
  releaseFabricPublications();
}

void MoqxRelay::releaseFabricPublications() {
  auto drop = [this] {
    auto removed =
        registry_.removeSourcesIf([](const auto&, const SubscriptionRegistry::Source& source) {
          // Cluster peers also set fromPeering, and they carry relay hops. Fabric
          // publications are the ones whose handle is bound to this relay.
          const auto& routing = source.participant.info->routing;
          return routing.fromPeering && !routing.relayHops;
        });
    // The publication's own publishDone no longer finds its entry to unpublish it.
    for (const auto& r : removed) {
      if (r.entryErased && r.isPublish) {
        namespaceTree_.unpublishTrack(r.ftn.trackNamespace, r.ftn.trackName);
      }
    }
  };
  // Run the drop on the relay executor when there is one, so an ExecBound
  // release posts while that executor can still drain it.
  if (relayEvb_ && !relayEvb_->isInEventBaseThread()) {
    relayEvb_->runInEventBaseThreadAndWait(std::move(drop));
    return;
  }
  drop();
}

void MoqxRelay::onPublishDone(const FullTrackName& ftn) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " ftn=" << ftn;

  auto upstreamView = registry_.getUpstreamView(ftn);
  if (upstreamView && upstreamView->isPublish) {
    namespaceTree_.unpublishTrack(ftn.trackNamespace, ftn.trackName);
  }

  if (mode() == Mode::LocalForwarder) {
    // The publisher forwarder is [Pub]-owned — never inspect it from relayExec_.
    // The entry only indexes a live publisher, so drop it outright.
    registry_.remove(ftn);
  } else {
    // Clears handle + upstream; erases if no subscribers remain.
    auto kept = registry_.onPublisherTerminated(ftn);
    if (!kept) {
      XLOG(DBG1) << "Publisher terminated with no subscribers, cleaning up " << ftn;
    }
  }
}

void MoqxRelay::deferOnRelay(folly::Function<void()> fn) {
  if (relayExec_) {
    relayExec_->add(std::move(fn));
  } else {
    fn();
  }
}

// Validates a publish namespace against allowedNamespacePrefix_ (UNINTERESTED)
// and non-emptiness (INTERNAL_ERROR, unless the negotiated draft allows it).
// Returns std::nullopt on success. Safe to call on any thread (reads only
// immutable config plus the caller-supplied emptyNamespaceAllowed).
std::optional<PublishError> MoqxRelay::validatePublishNamespace(
    const FullTrackName& ftn,
    RequestID requestID,
    bool emptyNamespaceAllowed
) const {
  if (!ftn.trackNamespace.startsWith(allowedNamespacePrefix_)) {
    return PublishError{requestID, PublishErrorCode::UNINTERESTED, "bad namespace"};
  }
  if (ftn.trackNamespace.empty() && !emptyNamespaceAllowed) {
    return PublishError{requestID, PublishErrorCode::INTERNAL_ERROR, "namespace required"};
  }
  return std::nullopt;
}

namespace {
void logActiveTrack(const FullTrackName& ftn) {
  XLOG(DBG1) << "Active track " << ftn << ": once flowing, not paused until its publisher ends it";
}
} // namespace

bool MoqxRelay::isActiveTrack(const FullTrackName& ftn) const {
  return std::any_of(activeTracks_.begin(), activeTracks_.end(), [&](const auto& rule) {
    return (!rule.namespaceSegments || config::matchesNamespace(
                                           ftn.trackNamespace.trackNamespace,
                                           rule.namespaceMatchMode,
                                           *rule.namespaceSegments
                                       )) &&
           (!rule.trackName ||
            config::matchesTrackName(ftn.trackName, rule.trackMatchMode, *rule.trackName));
  });
}

// Draft 18+ allows an empty track namespace (PUBLISH/SUBSCRIBE/FETCH/TRACK_STATUS).
bool MoqxRelay::emptyNamespaceAllowed(const ParticipantInfo& participant) {
  return getDraftMajorVersion(participant.version) >= 18;
}

// Chain and entry claim are one call: LocalForwarderCallback vacates the entry when the
// source ends, so a chain over a forwarder that does not hold it has nothing to remove.
LocalForwarderRegistry::ParkResult MoqxRelay::installPublisherForwarder(
    const FullTrackName& ftn,
    const std::shared_ptr<MoQForwarder>& fwd,
    InstallKind kind,
    bool active
) {
  auto& localReg = localRegistry();
  setForwarderCallback(ftn, fwd, /*removeOnEmpty=*/kind == InstallKind::FromSubscribe && !active);
  if (kind == InstallKind::FromPublish) {
    return localReg.replaceAndPark(ftn, fwd);
  }
  return {localReg.replace(ftn, fwd), LocalForwarderRegistry::ParkTicket{}};
}

void MoqxRelay::setForwarderCallback(
    const FullTrackName& ftn,
    const std::shared_ptr<MoQForwarder>& fwd,
    bool removeOnEmpty
) {
  auto relayAdapter = std::make_shared<WeakRelayForwarderCallback>(weak_from_this());
  auto crossExec =
      std::make_shared<CrossExecForwarderCallback>(relayExec_, std::move(relayAdapter), fwd);
  auto callback = std::make_shared<LocalForwarderCallback>(
      &localRegistry(),
      ftn,
      std::move(crossExec),
      removeOnEmpty
  );
  // Subscribers on this thread attach to fwd directly, so their fills come through here.
  callback->setFillHandler(makeFillHandler());
  fwd->setCallback(std::move(callback));
}

void MoqxRelay::keepRootWhenEmpty(const ForwarderRef& root) {
  if (mode() != Mode::LocalForwarder) {
    return;
  }
  root.post([relay = weak_from_this(), ftn = root.track().ftn](MoQForwarder& forwarder) {
    auto strong = relay.lock();
    if (!strong) {
      return;
    }
    auto fwd = strong->localRegistry().getIfReady(ftn);
    if (fwd.get() == &forwarder) {
      strong->setForwarderCallback(ftn, fwd, /*removeOnEmpty=*/false);
    }
  });
}

// Called from LocalPublishFilter::publish() on publisherExec. Creates the publisher's
// local forwarder and sets up the publisher forwarder on relayExec_.
bool MoqxRelay::trackServedBy(const FullTrackName& ftn, SessionId session) const {
  XDCHECK(onRelayExec());
  if (!registry_.exists(ftn)) {
    return false;
  }
  // A pending entry: its first source, still setting up, will feed the track. Callers apply
  // this only to the fabric participant.
  if (!registry_.getUpstreamView(ftn)->isReady) {
    return true;
  }
  return registry_.upstreamSessionId(ftn) == session;
}

Subscriber::PublishResult MoqxRelay::publishFromPublisherExec(
    PublishRequest pub,
    std::shared_ptr<Publisher::SubscriptionHandle> handle,
    const Participant& publisher
) {
  // Only the fabric participant. Cluster peers also set fromPeering, and they
  // negotiate relay hops; their PUBLISH still replaces. The fabric participant's
  // injected PUBLISH must not evict the pull it just started.
  const auto& routing = publisher.info->routing;
  if (routing.fromPeering && !routing.relayHops && onRelayExec() &&
      trackServedBy(pub.fullTrackName, publisher.info->sessionId)) {
    return folly::makeUnexpected(PublishError{
        pub.requestID,
        PublishErrorCode::INTERNAL_ERROR,
        "moq-fabric track already served"
    });
  }
  if (auto err = validatePublishNamespace(
          pub.fullTrackName,
          pub.requestID,
          emptyNamespaceAllowed(*publisher.info)
      )) {
    return folly::makeUnexpected(std::move(*err));
  }

  pub.fullTrackName = viewKey(pub.fullTrackName, routing.views);
  // The reply points the shell at a splice input. The session writes to it only after the reply.
  auto shell = std::make_shared<TrackConsumerFilter>(nullptr);
  auto reply = folly::coro::co_invoke(
      [relay = shared_from_this(),
       pub = std::move(pub),
       handle = std::move(handle),
       publisher,
       shell]() mutable -> folly::coro::Task<folly::Expected<PublishOk, PublishError>> {
        co_return co_await relay->replyToLocalPublish(
            std::move(pub),
            std::move(handle),
            std::move(publisher),
            std::move(shell)
        );
      }
  );
  return PublishConsumerAndReplyTask{std::move(shell), std::move(reply)};
}

folly::coro::Task<folly::Expected<PublishOk, PublishError>> MoqxRelay::replyToLocalPublish(
    PublishRequest pub,
    std::shared_ptr<Publisher::SubscriptionHandle> handle,
    Participant publisher,
    std::shared_ptr<TrackConsumerFilter> shell
) {
  const auto ftn = pub.fullTrackName;
  auto published = co_await folly::coro::co_withExecutor(
      folly::getKeepAliveToken(relayExec_),
      publishOnRelayExec(std::move(pub), std::move(handle), std::move(publisher))
  );
  // Back on the publisher's executor. The relay has registered the new forwarder, so the last
  // strong reference to a displaced one can go.
  (void)localRegistry().takeDisplaced(ftn, std::move(published.displaced));
  if (published.result.hasValue()) {
    shell->setDownstream(std::move(published.consumer));
  }
  co_return std::move(published.result);
}

folly::coro::Task<MoqxRelay::LocalPublish> MoqxRelay::publishOnRelayExec(
    PublishRequest pub,
    std::shared_ptr<Publisher::SubscriptionHandle> handle,
    Participant publisher
) {
  LocalPublish out;
  auto joined = co_await joinSpliceOnRelayExec(pub, handle, publisher);
  if (joined) {
    if (joined->hasError()) {
      out.result = folly::makeUnexpected(std::move(joined->error()));
    } else {
      out.consumer = std::move(joined->value().consumer);
      out.result = std::move(joined->value().ok);
    }
    co_return out;
  }

  const auto& ftn = pub.fullTrackName;
  auto* publisherExec = publisher.info->executor;
  auto forwarder = std::make_shared<MoQForwarder>(ftn);
  auto publisherRef = makeForwarderRef(forwarder, publisherExec);
  auto begun = beginPublication(pub, publisher, forwarder, publisherRef, publisherExec);
  if (begun.hasError()) {
    out.result = folly::makeUnexpected(std::move(begun.error()));
    co_return out;
  }
  auto topNView = registry_.getTopNView(ftn);
  XCHECK(topNView && topNView->chainHead) << "relay chain missing for " << ftn;
  auto relayChainFilter = CrossExecFilter::create(relayExec_, topNView->chainHead);
  co_await folly::coro::co_withExecutor(
      folly::getKeepAliveToken(publisherExec),
      folly::coro::co_invoke([&]() -> folly::coro::Task<void> {
        auto install = installPublisherForwarder(ftn, forwarder, InstallKind::FromPublish);
        install.claim.markReady(InitialTrackState{pub.largest, pub.extensions});
        // forward=true + passive=true: the relay chain observes every object but does not count
        // as a forwarding subscriber.
        forwarder->addSubscriber(
            relayChannelId_,
            /*forward=*/true,
            relayChainFilter,
            /*passive=*/true
        );
        out.displaced = std::move(install.displaced);
        co_return;
      })
  );
  out.result = completePublication(pub, handle, publisher, publisherRef, *begun);
  if (out.result.hasValue()) {
    out.consumer = std::move(begun->consumer);
  } else {
    endReplacedTrack(publisherRef, kPublisherReplacedReason);
  }
  co_return out;
}

// Publisher::publish entry point for SingleThread/RelayExec modes (LF mode uses
// publishFromPublisherExec instead).
Subscriber::PublishResult
MoqxRelay::publish(PublishRequest pub, std::shared_ptr<Publisher::SubscriptionHandle> handle) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " ftn=" << pub.fullTrackName;
  XCHECK(handle) << "Publish handle cannot be null";
  // The participant stays valid on relayExec_: RequestContext propagates
  // across the filter's executor hop. Validate before touching state.
  const auto& publisher = requestParticipant();
  if (auto err = validatePublishNamespace(
          pub.fullTrackName,
          pub.requestID,
          emptyNamespaceAllowed(*publisher.info)
      )) {
    return folly::makeUnexpected(std::move(*err));
  }
  XCHECK(mode() != Mode::LocalForwarder) << "publish() bypassed by LocalPublishFilter in LF mode";

  maybeSetSessionExec(*publisher.info);
  pub.fullTrackName = viewKey(pub.fullTrackName, publisher.info->routing.views);
  if (auto joined = joinSpliceInline(pub, handle, publisher)) {
    return std::move(*joined);
  }
  auto forwarder = std::make_shared<MoQForwarder>(pub.fullTrackName, pub.largest);
  forwarder->setExtensions(pub.extensions);
  auto publisherRef = makeForwarderRef(forwarder, publisher.info->executor);
  auto begun = beginPublication(pub, publisher, forwarder, publisherRef, relayExec());
  if (begun.hasError()) {
    return folly::makeUnexpected(std::move(begun.error()));
  }
  auto ok = completePublication(pub, handle, publisher, publisherRef, *begun);
  XCHECK(ok) << "the entry for " << pub.fullTrackName << " changed without a suspension";
  return PublishConsumerAndReplyTask{
      std::move(begun->consumer),
      folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(ok))
  };
}

folly::Expected<MoqxRelay::Publication, PublishError> MoqxRelay::beginPublication(
    const PublishRequest& pub,
    const Participant& publisher,
    std::shared_ptr<MoQForwarder> forwarder,
    const ForwarderRef& publisherRef,
    folly::Executor* rootExec
) {
  XDCHECK(onRelayExec());
  // Only the fabric participant. Cluster peers also set fromPeering, and they
  // negotiate relay hops; their PUBLISH still replaces. The fabric participant's
  // injected PUBLISH must not evict the pull it just started.
  const auto& routing = publisher.info->routing;
  if (routing.fromPeering && !routing.relayHops &&
      trackServedBy(pub.fullTrackName, publisher.info->sessionId)) {
    return folly::makeUnexpected(PublishError{
        pub.requestID,
        PublishErrorCode::INTERNAL_ERROR,
        "moq-fabric track already served"
    });
  }
  const bool active = isActiveTrack(pub.fullTrackName);
  // Handle duplicate publisher at relay level before registering in the tree.
  auto publishEntry = registry_.createFromPublish(
      pub.fullTrackName,
      {publisherRef, publisher},
      [&] { return buildFilterChain(pub.fullTrackName, std::move(forwarder)); },
      active
  );
  registry_.setGroupOrder(pub.fullTrackName, pub.groupOrder);
  if (cache_) {
    cache_->setTrackState(pub.fullTrackName, pub.largest, pub.extensions);
  }

  if (publishEntry.evicted) {
    XLOG(DBG1) << "New publisher for existing subscription";
    auto& evicted = *publishEntry.evicted;
    // No handle => previous publisher already terminated and onPublishDone() tore it down; skip.
    bool live = false;
    for (const auto& source : evicted.sources) {
      if (source.handle) {
        live = true;
        source.handle.post([](const auto& handle) { handle->unsubscribe(); });
      }
    }
    if (live) {
      endReplacedTrack(evicted.forwarder, kPublisherReplacedReason);
    }
  }

  // The replacement is a new track to the rankings. Retiring the old filter first lets it
  // register afresh, and keeps the old publisher's late publishDone from taking it out.
  if (publishEntry.evicted && publishEntry.evicted->topNFilter) {
    publishEntry.evicted->topNFilter->retire();
  }
  return Publication{
      spliceRoot(pub.fullTrackName, std::move(publishEntry.consumer), rootExec),
      std::move(publishEntry.pending),
      active
  };
}

folly::Expected<PublishOk, PublishError> MoqxRelay::completePublication(
    const PublishRequest& pub,
    std::shared_ptr<Publisher::SubscriptionHandle>& handle,
    const Participant& publisher,
    const ForwarderRef& publisherRef,
    Publication& publication
) {
  XDCHECK(onRelayExec());
  ExecBound<std::shared_ptr<Publisher::SubscriptionHandle>> bound(
      std::move(handle),
      publisher.info->executor
  );
  const auto completion = publication.pending.complete(bound, pub.requestID);
  if (completion == SubscriptionRegistry::PendingEntry::Completion::Gone) {
    XLOG(ERR) << "Publication replaced during its setup: " << pub.fullTrackName;
    return folly::makeUnexpected(
        PublishError{pub.requestID, PublishErrorCode::INTERNAL_ERROR, kPublisherReplacedReason}
    );
  }
  // A source that joined during the setup can have evicted this one. That source publishes the
  // track then.
  const Participant* registered = &publisher;
  if (completion == SubscriptionRegistry::PendingEntry::Completion::Evicted) {
    bound.post([](const auto& h) { h->unsubscribe(); });
    registered = &registry_.firstSource(pub.fullTrackName)->participant;
  }
  std::shared_ptr<MoQForwarder> chainForwarder;
  if (mode() != Mode::LocalForwarder) {
    chainForwarder = publisherRef.getIfOwned();
  }
  const bool active = publication.active;
  // A view row is the relay's own. Its merged row is the publication that others see.
  const bool viewRow = isViewNamespace(pub.fullTrackName.trackNamespace);
  if (!viewRow) {
    registerPublication(pub.fullTrackName, *registered, pub.extensions);
  }

  switch (mode()) {
  case Mode::SingleThread:
  case Mode::RelayExec:
    // Weak ref breaks the registry → forwarder → callback → relay cycle.
    XCHECK(chainForwarder) << "completePublication: null chainForwarder in non-LF mode";
    chainForwarder->setCallback(std::make_shared<WeakRelayForwarderCallback>(weak_from_this()));
    break;
  case Mode::LocalForwarder:
    // installPublisherForwarder already gave the forwarder its CrossExecForwarderCallback, which
    // reports onEmpty to relayExec_. Leave it.
    break;
  }

  const auto offered =
      viewRow ? Offered{} : offerPublication(pub.fullTrackName, *registered, publisherRef);

  // Forward if a direct subscriber is forwarding, or for any TRACK_FILTER subscriber
  // (PropertyRanking needs objects to evaluate property values for ranking).
  // When subscribers join later via subscribeNamespace, forwardChanged() sends REQUEST_UPDATE.
  // An active track forwards unless its publisher sent FORWARD=0; then it waits for a forwarding
  // subscriber, and a TRACK_FILTER subscriber counts only once it selects the track.
  const bool awaitForwarding = active && !pub.forward;
  // Outside LF mode, selections made while registering the track are already on the forwarder,
  // whose callback was not yet installed to report them.
  const bool forwarding = offered.forwardingSubscribers > 0 ||
                          (chainForwarder && chainForwarder->numForwardingSubscribers() > 0);
  // A subscriber that attached during the setup can have set the forward state already.
  const bool shouldForward = registry_.wantedForward(
      pub.fullTrackName,
      forwarding || (!awaitForwarding && (offered.trackFilterSubscribers || active))
  );
  if (active) {
    logActiveTrack(pub.fullTrackName);
  }
  registry_.settleForward(pub.fullTrackName, shouldForward);
  syncForward(pub.fullTrackName);

  if (viewRow) {
    auto source = viewSource(*registered);
    launchUpdate(
        source.info->executor,
        publishFromView(shared_from_this(), pub, std::move(source))
    );
  } else {
    // Wake any SUBSCRIBE that's parked waiting for this exact track (draft 18+
    // RENDEZVOUS_TIMEOUT).
    pendingRendezvous_.wakeForTrack(pub.fullTrackName);
  }
  subscribeStandbys(pub.fullTrackName);

  return PublishOk{
      pub.requestID,
      /*forward=*/shouldForward,
      kDefaultPriority,
      pub.groupOrder,
      LocationFilter::range(kLocationMin, {kLocationMax.group, 0})
  };
}

void MoqxRelay::registerPublication(
    const FullTrackName& ftn,
    const Participant& publisher,
    const Extensions& extensions
) {
  namespaceTree_.addPublish(ftn, publisher);
  auto topNFilter = registry_.getTopNView(ftn)->topNFilter;
  // Register the track with every top-N ranking covering it.
  tracksTree_.forEachRankingOnPath(
      ftn.trackNamespace,
      [&](uint64_t propertyType, const std::shared_ptr<PropertyRanking>& ranking) {
        auto initialPropertyValue = extensions.getIntExtension(propertyType);
        ranking->registerTrack(ftn, initialPropertyValue, publisher.info->sessionId);
        topNFilter->registerObserver(
            propertyType,
            PropertyObserver{
                .onValueChanged = [ranking,
                                   ftn](uint64_t value) { ranking->updateSortValue(ftn, value); },
                .onTrackEnded = [ranking, ftn]() { ranking->removeTrack(ftn); },
                .onActivity = [ranking]() { ranking->sweepIdle(); }
            }
        );
      }
  );
}

MoqxRelay::Offered MoqxRelay::offerPublication(
    const FullTrackName& ftn,
    const Participant& publisher,
    const ForwarderRef& root
) {
  const auto publisherId = publisher.info->sessionId;
  Offered offered;
  for (auto& [subscriber, info] : tracksTree_.subscribersCovering(ftn.trackNamespace)) {
    if (info.trackFilter) {
      // PropertyRanking selects these through onTrackSelected.
      offered.trackFilterSubscribers = true;
      continue;
    }
    if (subscriber.info->sessionId != publisherId && !publishedByPeer(publisherId, info.peerID)) {
      offered.forwardingSubscribers += info.forward ? 1 : 0;
      if (!addSubscriberAndPublish(subscriber, root, info.forward, /*pinned=*/true)) {
        XLOG(ERR) << "addSubscriberAndPublish failed for " << ftn;
        continue;
      }
    }
  }
  return offered;
}

void MoqxRelay::syncForward(const FullTrackName& ftn, MoQForwarder::LargestPromise largest) {
  auto upstreamView = registry_.getUpstreamView(ftn);
  if (!upstreamView) {
    return;
  }
  const bool forward = registry_.wantedForward(ftn, false);
  // The first source to resume completes the forwarder's LargestPromise. Every source's OK
  // reaches the cache. A forward=0 OK's Largest Object is ignored.
  registry_.updateSources(ftn, [&](SubscriptionRegistry::Source& source) {
    // A pending first source learns the forward state when it settles.
    if (!source.handle || source.forward == forward) {
      return;
    }
    source.forward = forward;
    LargestCallback onLargest =
        forward ? cacheUpstreamLargestCallback(ftn, upstreamView->forwarder.id()) : nullptr;
    source.handle.launch([forward,
                          largest = std::exchange(largest, {}),
                          onLargest = std::move(onLargest)](const auto& handle) mutable {
      return doSubscribeUpdate(handle, forward, std::move(largest), std::move(onLargest));
    });
  });
}

namespace {

folly::coro::Task<void> awaitPublishReply(
    std::shared_ptr<MoQForwarder> forwarder, // keeps subscriber's raw ref alive
    std::shared_ptr<MoQForwarder::Subscriber> subscriber,
    folly::coro::Task<folly::Expected<PublishOk, PublishError>> reply
) {
  // The track publisher holds `subscriber` as its handle, so drop the consumer and its
  // subgroups too or the pair leaks. unsubscribe() resets subgroups but keeps them.
  auto abandon = [&] {
    subscriber->unsubscribe();
    subscriber->subgroups.clear();
    subscriber->trackConsumer.reset();
  };
  auto result = co_await co_awaitTry(std::move(reply));
  if (result.hasException()) {
    XLOG(ERR) << "Publish reply exception for " << forwarder->fullTrackName()
              << " subscriber=" << subscriber.get() << ": " << result.exception().what();
    abandon();
    co_return;
  }
  if (result.value().hasError()) {
    XLOG(ERR) << "Publish reply error for " << forwarder->fullTrackName()
              << " subscriber=" << subscriber.get() << ": " << result.value().error().reasonPhrase;
    abandon();
    co_return;
  }
  XLOG(DBG1) << "Received PublishOk for " << forwarder->fullTrackName()
             << " subscriber=" << subscriber.get();
  const auto& ok = result.value().value();
  // A PUBLISH sent across executors learns its request ID here.
  if (subscriber->requestID == kAutoRequestID) {
    forwarder->setRequestID(subscriber, ok.requestID);
  }
  subscriber->onPublishOk(ok);
}

} // namespace

// Sync setup: add a subscriber → publish to subscriber → give the subscriber the PUBLISH's
// request ID and consumer. Returns nullopt and cleans up on any synchronous failure.
std::optional<MoqxRelay::PreparedPublish> MoqxRelay::startPublish(
    moxygen::Subscriber& publishTo,
    const Participant& subscriber,
    std::shared_ptr<MoQForwarder> forwarder,
    bool forward,
    bool pinned
) {
  // Added before publish(): a subscriber that moves off the track inside publish() must not
  // leave the forwarder empty. Its request ID follows once the session assigns one.
  auto fwdSubscriber = forwarder->makeSubscriber(subscriber.info->sessionId, forward);
  if (!fwdSubscriber || !forwarder->addSubscriber(fwdSubscriber, kAutoRequestID, nullptr)) {
    XLOG(ERR) << "startPublish: addSubscriber failed for " << forwarder->fullTrackName();
    return std::nullopt;
  }
  fwdSubscriber->pinned = pinned;
  std::shared_ptr<Publisher::SubscriptionHandle> peerHandle =
      std::make_shared<ParticipantSubscriptionHandle>(fwdSubscriber, subscriber);
  // relayExec_ owns the forwarder, but the session calls unsubscribe() on its own io
  // thread, so the handle has to hop before it reaches subscribers_.
  if (mode() == Mode::RelayExec) {
    peerHandle = std::make_shared<CrossExecSubscriptionHandle>(std::move(peerHandle), relayExec_);
  }
  auto pub = publishTo.publish(fwdSubscriber->getPublishRequest(), std::move(peerHandle));
  if (pub.hasError()) {
    XLOG(ERR) << "startPublish: publish failed: " << pub.error().reasonPhrase;
    fwdSubscriber->unsubscribe();
    return std::nullopt;
  }
  fwdSubscriber->trackConsumer = wrapWithTrackStats(
      trackStats_,
      forwarder->fullTrackName(),
      std::move(pub->consumer),
      stats::TrackDirection::Egress
  );
  // A PUBLISH sent across executors learns its request ID from PUBLISH_OK instead.
  if (pub->requestID != kAutoRequestID) {
    forwarder->setRequestID(fwdSubscriber, pub->requestID);
  }
  return PreparedPublish{std::move(fwdSubscriber), std::move(pub->reply)};
}

// In relay+local-forwarder mode: dispatches addSubscriberAndPublishViaLocalForwarder
// to subscriberExec. Otherwise: calls startPublish sync and fires reply async.
// Returns false on synchronous failure.
bool MoqxRelay::addSubscriberAndPublish(
    const Participant& subscriber,
    const ForwarderRef& publisherRef,
    bool forward,
    bool pinned
) {
  XCHECK(publisherRef) << "addSubscriberAndPublish: empty forwarder ref";
  if (mode() == Mode::LocalForwarder) {
    // TODO: we don't want to complete the publisher's replyTask until we've initiated
    // publish and attached the consumer for every SUB_NS subscriber.  So .start()
    // is not correct in LF mode.
    subscriber
        .runOnExecutor([this, subscriber, track = publisherRef.track(), forward, pinned](
                           Participant::OnExecutor onExecutor
                       ) mutable {
          return addSubscriberAndPublishViaLocalForwarder(
              std::move(onExecutor),
              std::move(subscriber),
              std::move(track),
              forward,
              pinned
          );
        })
        .start();
    return true;
  }
  auto forwarder = publisherRef.getIfOwned();
  XCHECK(forwarder) << "addSubscriberAndPublish: remote ref outside LocalForwarder mode";
  if (forwarder->hasSubscriber(subscriber.info->sessionId)) {
    return true; // the session gets the track once
  }
  auto p = startPublish(*subscriber.subscriber, subscriber, forwarder, forward, pinned);
  if (!p) {
    return false;
  }
  // On relayExec() so onPublishOk and detach() (from publishDone) cannot race.
  auto exec = relayExec();
  co_withExecutor(
      folly::getKeepAliveToken(exec),
      awaitPublishReply(forwarder, std::move(p->subscriber), std::move(p->reply))
  )
      .start();
  return true;
}

namespace {

// Tears down an aborted local-forwarder setup: drops the channel sub(s) on the publisher
// and drains subscriberLocalFwd via publishDone if given.  Only the first subscriber that
// owns the relay chain can remove the relay chain's channel sub.
// The drain runs inline, so a caller supplying subscriberLocalFwd must be on subscriberExec.
void teardownLocalForwarderOnFailure(
    const openmoq::moqx::ForwarderRef& publisherRef,
    SessionId subscriberChannelId,
    std::optional<SessionId> relayChannelId,
    const std::shared_ptr<MoQForwarder>& subscriberLocalFwd = nullptr,
    std::string publishDoneReason = {}
) {
  if (publisherRef) {
    publisherRef.post([subscriberChannelId, relayChannelId](MoQForwarder& pf) {
      removeChannelSubscriber(pf, subscriberChannelId);
      if (relayChannelId) {
        removeChannelSubscriber(pf, *relayChannelId);
      }
    });
  }
  if (subscriberLocalFwd) {
    subscriberLocalFwd->publishDone(PublishDone{
        RequestID(0),
        PublishDoneStatusCode::INTERNAL_ERROR,
        0,
        std::move(publishDoneReason)
    });
  }
}

// === MoQForwarder::Callback chain overview ===
//
// MoQForwarder fires three callbacks: onEmpty (last subscriber left),
// forwardChanged (forwarding subscriber count crossed zero), and
// newGroupRequested (subscriber issued a NEW_GROUP_REQUEST).
//
// Single-threaded mode:
//   forwarder.callback = MoqxRelay (direct, no hop)
//
// Multi-threaded — publisher forwarder (lives on publisherExec):
//   publisherFwd.callback =
//     LocalForwarderCallback(localReg, ftn,
//       CrossExecForwarderCallback(relayExec_,
//         WeakRelayForwarderCallback(relay)))
//
//   [publisherExec] LocalForwarderCallback: removes from localReg on onEmpty
//                 (removeOnEmpty=false when publish-initiated, true when subscribe-initiated)
//       ↓ (CrossExecForwarderCallback dispatches to relayExec_ fire-and-forget)
//   [relayExec_]  WeakRelayForwarderCallback: recovers relay via weak_ptr,
//                 calls onEmptyImpl / forwardChangedImpl / newGroupRequestedImpl
//
// Multi-threaded — local forwarder (lives on subscriberExec, subscribe path):
//   During setup window:
//     localFwd.callback = PendingForwarderCallback
//       captures events; replayed onto finalCallback after setup
//
//   After setup:
//     localFwd.callback =
//       LocalForwarderCallback(localReg, ftn,
//         CrossExecForwarderCallback(publisherExec,
//           ChannelForwarderCallback(channelSub, channelId, subscriberExec)))
//
//   [subscriberExec] LocalForwarderCallback: removes from localReg on onEmpty,
//                    passes through forwardChanged / newGroupRequested
//       ↓ (CrossExecForwarderCallback dispatches to publisherExec)
//   [publisherExec]    ChannelForwarderCallback:
//                      onEmpty → removeChannelSubscriber(publisherFwd, channelId)
//                                (may cascade into publisherFwd's own callback chain above)
//                      forwardChanged / newGroupRequested → launch background coro
//                                                           → requestUpdate(handle_)
//
// Weak-ptr discipline:
//   WeakRelayForwarderCallback holds weak_ptr<relay> to break the cycle
//   registry → forwarder → callback → relay → registry.
//   CrossExecForwarderCallback reads the track name from the forwarder that invoked it
//   — on the owner thread, where the forwarder is alive.

// Captures forwardChanged/newGroupRequested/onEmpty during setup (join→setCallback window)
// so they can be replayed once the real callback is installed.
class PendingForwarderCallback : public moxygen::MoQForwarder::Callback {
public:
  PendingForwarderCallback(
      openmoq::moqx::LocalForwarderRegistry* localReg,
      moxygen::FullTrackName ftn,
      openmoq::moqx::LocalForwarderCallback::FillHandler fillHandler
  )
      : localReg_(localReg), ftn_(std::move(ftn)), fillHandler_(std::move(fillHandler)) {}

  void forwardChanged(moxygen::MoQForwarder*, bool f, moxygen::MoQForwarder::LargestPromise largest)
      override {
    lastForward_ = f;
    lastLargest_ = std::move(largest);
  }
  // Served now: this runs on the same executor as the final callback.
  void fillRequested(
      moxygen::MoQForwarder*,
      std::shared_ptr<moxygen::TrackConsumer> consumer,
      moxygen::Fetch fetch
  ) override {
    fillHandler_(std::move(consumer), std::move(fetch));
  }
  void newGroupRequested(moxygen::MoQForwarder*, uint64_t g) override {
    maxGroup_ = std::max(maxGroup_.value_or(0), g);
  }
  void onEmpty(moxygen::MoQForwarder* forwarder) override {
    localReg_->remove(ftn_, forwarder);
    sawOnEmpty_ = true;
  }

  openmoq::moqx::LocalForwarderRegistry* localReg_;
  moxygen::FullTrackName ftn_;
  openmoq::moqx::LocalForwarderCallback::FillHandler fillHandler_;
  std::optional<bool> lastForward_;
  moxygen::MoQForwarder::LargestPromise lastLargest_;
  std::optional<uint64_t> maxGroup_;
  bool sawOnEmpty_{false};
};

// Runs on the publisher forwarder's executor (publisher's iothread). Propagates
// channel-subscriber lifecycle events to the publisher and upstream handle.
class ChannelForwarderCallback : public openmoq::moqx::TrackEventCallback {
public:
  ChannelForwarderCallback(
      ChannelSubscriber channelSub,
      moxygen::SessionId channelId,
      folly::Executor* subscriberExec
  )
      : channelSub_(std::move(channelSub)), channelId_(channelId), subscriberExec_(subscriberExec) {
  }

  // Called on publisherExec immediately after the channel subscriber is added.
  void setHandle(std::shared_ptr<moxygen::Publisher::SubscriptionHandle> h) {
    handle_ = std::move(h);
  }

  // Holds the last filter ref so onEmpty can defer its destruction to subscriberExec_,
  // letting in-flight this-capturing lambdas there run first (FIFO).
  void setFilter(std::shared_ptr<CrossExecFilter> filter) { crossExecFilter_ = std::move(filter); }

  void
  onEmpty(const moxygen::FullTrackName& /*ftn*/, const moxygen::MoQForwarder* /*source*/) override {
    channelSub_.detach(channelId_);
    // handle_ pins the chain (localFwd → callbacks → handle_ → CrossExecFilter → localFwd).
    // removeChannelSubscriber drops the publisher's ref but not this; in the replace
    // scenario it never ran, so reset handle_ unconditionally.
    handle_.reset();
    // Post filter destruction to subscriberExec_ so FIFO ordering guarantees
    // all previously-enqueued this-capturing lambdas run before the destructor.
    if (crossExecFilter_) {
      subscriberExec_->add([f = std::move(crossExecFilter_)]() {});
    }
  }

  // The channel's REQUEST_UPDATE_OK carries the publisher forwarder's Largest, which
  // waits for the publisher's own resume.
  void forwardChanged(
      const moxygen::FullTrackName&,
      const moxygen::MoQForwarder* /*source*/,
      bool forward,
      moxygen::MoQForwarder::LargestPromise largest
  ) override {
    if (!handle_) {
      return;
    }
    launchUpdate(channelSub_.exec(), doSubscribeUpdate(handle_, forward, std::move(largest)));
  }

  void newGroupRequested(
      const moxygen::FullTrackName&,
      const moxygen::MoQForwarder* /*source*/,
      uint64_t group
  ) override {
    if (!handle_) {
      return;
    }
    launchUpdate(channelSub_.exec(), doNewGroupRequestUpdate(handle_, group));
  }

  // publishDone drains the subscribers, so onEmpty follows and does the teardown.
  void onPublishDone(const moxygen::FullTrackName& /*ftn*/) override {}

private:
  ChannelSubscriber channelSub_;
  moxygen::SessionId channelId_;
  folly::Executor* subscriberExec_;
  std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle_;
  std::shared_ptr<CrossExecFilter> crossExecFilter_;
};

// Builds the local->publisher callback chain (Channel -> CrossExec -> LocalForwarder).
// channelCb is wired with the channel handle/filter later, on publisherExec.
// Must run on publisherExec: channelCb captures that thread at construction.
struct LocalToPublisherCallbacks {
  std::shared_ptr<ChannelForwarderCallback> channelCb;
  std::shared_ptr<moxygen::MoQForwarder::Callback> finalCallback;
};
LocalToPublisherCallbacks buildLocalToPublisherCallbacks(
    openmoq::moqx::LocalForwarderRegistry* localReg,
    moxygen::FullTrackName ftn,
    ChannelSubscriber channelSub,
    folly::Executor* subscriberExec,
    LocalForwarderCallback::FillHandler fillHandler
) {
  auto* publisherExec = channelSub.exec();
  auto channelCb = std::make_shared<ChannelForwarderCallback>(
      std::move(channelSub),
      localReg->channelId(),
      subscriberExec
  );
  auto crossExecCb = std::make_shared<CrossExecForwarderCallback>(publisherExec, channelCb);
  auto finalCallback =
      std::make_shared<LocalForwarderCallback>(localReg, std::move(ftn), std::move(crossExecCb));
  finalCallback->setFillHandler(std::move(fillHandler));
  return {std::move(channelCb), std::move(finalCallback)};
}

// Adds the local channel subscriber on publisherFwd and records its handle/filter on
// channelCb. Must run on publisherExec.
std::shared_ptr<moxygen::MoQForwarder::Subscriber> installChannelSubscriber(
    ChannelForwarderCallback& channelCb,
    moxygen::MoQForwarder& publisherFwd,
    moxygen::SessionId channelId,
    bool forward,
    const std::shared_ptr<CrossExecFilter>& crossExecFilter
) {
  auto chanHandle = publisherFwd.addSubscriber(channelId, forward, crossExecFilter);
  if (chanHandle) {
    channelCb.setHandle(chanHandle);
  }
  channelCb.setFilter(crossExecFilter);
  return chanHandle;
}

// Installs finalCallback on localFwd and replays any forwardChanged/newGroupRequested
// events captured during setup. Must run on subscriberExec.
void replayPendingFowarderEvents(
    moxygen::MoQForwarder* localFwd,
    const std::shared_ptr<moxygen::MoQForwarder::Callback>& finalCallback,
    PendingForwarderCallback& pendingCb,
    bool forward
) {
  localFwd->setCallback(finalCallback);
  // Completes on return if not forwarded. A PUBLISH caller keeps pendingCb until its reply.
  auto largest = std::move(pendingCb.lastLargest_);
  if (pendingCb.lastForward_ && *pendingCb.lastForward_ != forward) {
    finalCallback->forwardChanged(localFwd, *pendingCb.lastForward_, std::move(largest));
  }
  if (pendingCb.maxGroup_) {
    finalCallback->newGroupRequested(localFwd, *pendingCb.maxGroup_);
  }
}
} // namespace

folly::coro::Task<std::optional<MoqxRelay::ResolvedPublisher>>
MoqxRelay::resolvePublisherOnItsExec(TrackRef track) {
  auto* publisherReg = tlForwarders_.get();
  auto publisherFwd = publisherReg ? publisherReg->getIfReady(track.ftn) : nullptr;
  if (!publisherFwd) {
    co_return std::nullopt;
  }
  co_return ResolvedPublisher{
      ForwarderRef::remote(publisherFwd, folly::getKeepAliveToken(track.exec)),
      ChannelSubscriber(publisherFwd, track.exec),
      InitialTrackState::capture(*publisherFwd)
  };
}

// Runs on subscriberExec. Gets or creates the thread-local forwarder, wires it to the publisher
// forwarder as a channel subscriber (isNew path), and awaits the publish reply.
folly::coro::Task<void> MoqxRelay::addSubscriberAndPublishViaLocalForwarder(
    Participant::OnExecutor onExecutor,
    Participant subscriber,
    TrackRef track,
    bool forward,
    bool pinned
) {
  auto* subscriberExec = subscriber.info->executor;
  const auto& ftn = track.ftn;
  auto* publisherExec = track.exec;

  // Fast path: local forwarder already exists on this thread.
  if (auto* localReg = tlForwarders_.get()) {
    if (auto localFwd = localReg->getIfReady(ftn)) {
      if (localFwd->hasSubscriber(subscriber.info->sessionId)) {
        co_return; // the session gets the track once
      }
      auto p = startPublish(onExecutor.subscriber(), subscriber, localFwd, forward, pinned);
      if (p) {
        co_await awaitPublishReply(localFwd, std::move(p->subscriber), std::move(p->reply));
      }
      co_return;
    }
  }

  auto publisher = co_await folly::coro::co_withExecutor(
      folly::getKeepAliveToken(publisherExec),
      resolvePublisherOnItsExec(track)
  );
  if (!publisher) {
    co_return; // torn down before the hop landed
  }

  auto [localFwd, isNew, localReg] = acquireLocalForwarder(ftn, publisher->initial);
  if (!localFwd) {
    // Setup for this track is in flight on this thread; drop the fanout.
    co_return;
  }
  if (!isNew && localFwd->hasSubscriber(subscriber.info->sessionId)) {
    co_return;
  }

  auto p = startPublish(onExecutor.subscriber(), subscriber, localFwd, forward, pinned);
  if (!p) {
    if (isNew) {
      localReg->remove(ftn, localFwd.get());
    }
    co_return;
  }

  if (!isNew) {
    co_await awaitPublishReply(localFwd, std::move(p->subscriber), std::move(p->reply));
    co_return;
  }

  // isNew=true: wire localFwd into publisherFwd as a channel subscriber.
  auto pendingCb = std::make_shared<PendingForwarderCallback>(localReg, ftn, makeFillHandler());
  localFwd->setCallback(pendingCb);
  // deepCopyPayload=true (default): each subscriber thread owns its IOBuf chain,
  // avoiding cross-thread contention on the shared atomic refcount.
  auto crossExecFilter = CrossExecFilter::create(subscriberExec, localFwd);
  bool hasForwardingSub = (localFwd->numForwardingSubscribers() > 0);

  // Wire localFwd in as a channel subscriber on the publisher's exec
  auto finalCallback = co_await publisher->ref.co_with([&](MoQForwarder& publisherFwd) {
    auto cbs = buildLocalToPublisherCallbacks(
        localReg,
        ftn,
        std::move(publisher->channelSub),
        subscriberExec,
        makeFillHandler()
    );
    installChannelSubscriber(
        *cbs.channelCb,
        publisherFwd,
        localReg->channelId(),
        hasForwardingSub,
        crossExecFilter
    );
    return cbs.finalCallback;
  });

  // Natural unwind: back on subscriberExec.

  // attached=0: the publisher went away before the channel sub was installed.
  // sawOnEmpty=1: every subscriber cancelled while setup was in flight.
  if (!finalCallback || pendingCb->sawOnEmpty_) {
    auto reason = folly::to<std::string>(
        "local forwarder setup failed: attached=",
        finalCallback.has_value(),
        " sawOnEmpty=",
        pendingCb->sawOnEmpty_
    );
    XLOG(ERR) << reason << " ftn=" << ftn;
    teardownLocalForwarderOnFailure(
        publisher->ref,
        localReg->channelId(),
        /*relayChannelId=*/std::nullopt,
        localFwd,
        reason
    );
    co_return;
  }

  replayPendingFowarderEvents(localFwd.get(), *finalCallback, *pendingCb, hasForwardingSub);
  co_await awaitPublishReply(localFwd, std::move(p->subscriber), std::move(p->reply));
}

ForwarderRef MoqxRelay::makeForwarderRef(
    const std::shared_ptr<MoQForwarder>& forwarder,
    folly::Executor* publisherExec
) const {
  if (mode() == Mode::LocalForwarder) {
    return ForwarderRef::remote(forwarder, folly::getKeepAliveToken(publisherExec));
  }
  return ForwarderRef::owned(forwarder);
}

LocalForwarderRegistry& MoqxRelay::localRegistry() {
  if (!tlForwarders_.get()) {
    tlForwarders_.reset(new LocalForwarderRegistry());
  }
  return *tlForwarders_;
}

// Slow-path local-forwarder bootstrap shared by the publish and subscribe LF paths.
// Callers handle the fast path and install the PendingForwarderCallback themselves,
// because the timing differs.
MoqxRelay::LocalForwarderBootstrap
MoqxRelay::acquireLocalForwarder(const FullTrackName& ftn, const InitialTrackState& initial) {
  auto* localReg = &localRegistry();
  auto joined = localReg->join(ftn, [&] { return std::make_shared<MoQForwarder>(ftn); });
  if (auto* claim = std::get_if<LocalForwarderRegistry::Claim>(&joined)) {
    auto localFwd = claim->forwarder();
    claim->markReady(initial);
    return {std::move(localFwd), /*isNew=*/true, localReg};
  }
  auto* ready = std::get_if<LocalForwarderRegistry::Ready>(&joined);
  if (!ready) {
    // A setup on this thread owns the entry and cannot be joined mid-flight. Drop the
    // fanout rather than publishing over a subscribe that is still claiming the track.
    XLOG(WARNING) << "local forwarder setup in flight, dropping publish fanout for " << ftn;
    return {};
  }
  return {ready->forwarder, /*isNew=*/false, localReg};
}

class MoqxRelay::NamespaceSubscription : public Publisher::SubscribeNamespaceHandle {
public:
  NamespaceSubscription(
      std::shared_ptr<MoqxRelay> relay,
      SessionId session,
      SubscribeNamespaceOk ok,
      TrackNamespace trackNamespacePrefix,
      bool tracks
  )
      : Publisher::SubscribeNamespaceHandle(std::move(ok)), relay_(std::move(relay)),
        session_(session), trackNamespacePrefix_(std::move(trackNamespacePrefix)), tracks_(tracks) {
  }

  // A caller cancelled after registration drops the handle without unsubscribing.
  ~NamespaceSubscription() override { release(); }

  void unsubscribeNamespace(moxygen::ResetStreamErrorCode /*code*/) override { release(); }

  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate reqUpdate) override {
    co_return folly::makeUnexpected(RequestError{
        reqUpdate.requestID,
        RequestErrorCode::NOT_SUPPORTED,
        "REQUEST_UPDATE not supported for relay SUBSCRIBE_NAMESPACE"
    });
  }

private:
  void release() {
    if (relay_) {
      relay_->unsubscribeNamespace(trackNamespacePrefix_, session_, tracks_);
      relay_.reset();
    }
  }

  std::shared_ptr<MoqxRelay> relay_;
  SessionId session_;
  TrackNamespace trackNamespacePrefix_;
  // Only a PUBLISH or BOTH subscription made a tracks entry to remove.
  bool tracks_;
};

// Draft 18+: handle returned from subscribeTracks(). Calls unsubscribeTracks()
// on destruction / explicit cancel, mirroring NamespaceSubscription above.
class MoqxRelay::TracksSubscription : public Publisher::SubscribeTracksHandle {
public:
  TracksSubscription(
      std::shared_ptr<MoqxRelay> relay,
      SessionId session,
      RequestOk ok,
      TrackNamespace trackNamespacePrefix
  )
      : Publisher::SubscribeTracksHandle(std::move(ok)), relay_(std::move(relay)),
        session_(session), trackNamespacePrefix_(std::move(trackNamespacePrefix)) {}

  ~TracksSubscription() override { release(); }

  void unsubscribeTracks(moxygen::ResetStreamErrorCode /*code*/) override { release(); }

  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate reqUpdate) override {
    // MOQT lets REQUEST_UPDATE change a SUBSCRIBE_TRACKS' TRACK_NAMESPACE_PREFIX, but
    // MoQSession::onRequestUpdate() routes REQUEST_UPDATE only to SUBSCRIBE and FETCH.
    // Once moxygen fixes that, remove and re-add the subscription with the new prefix,
    // checking for overlaps.
    co_return folly::makeUnexpected(RequestError{
        reqUpdate.requestID,
        RequestErrorCode::NOT_SUPPORTED,
        "REQUEST_UPDATE not supported for relay SUBSCRIBE_TRACKS (moxygen limitation)"
    });
  }

private:
  void release() {
    if (relay_) {
      relay_->unsubscribeTracks(trackNamespacePrefix_, session_);
      relay_.reset();
    }
  }

  std::shared_ptr<MoqxRelay> relay_;
  SessionId session_;
  TrackNamespace trackNamespacePrefix_;
};

namespace {

// Records ingested objects for one subgroup. The group id is fixed at beginSubgroup.
class RelayIngestSubgroupFilter : public moxygen::SubgroupConsumerFilter {
public:
  RelayIngestSubgroupFilter(
      std::shared_ptr<IngestCounters> ingest,
      uint64_t groupID,
      std::shared_ptr<SubgroupConsumer> downstream
  )
      : moxygen::SubgroupConsumerFilter(std::move(downstream)), ingest_(std::move(ingest)),
        groupID_(groupID) {}

  folly::Expected<folly::Unit, MoQPublishError> object(
      uint64_t objectID,
      Payload payload,
      moxygen::Extensions extensions = moxygen::noExtensions(),
      bool finSubgroup = false
  ) override {
    ingest_->record(groupID_, objectID);
    return moxygen::SubgroupConsumerFilter::object(
        objectID,
        std::move(payload),
        std::move(extensions),
        finSubgroup
    );
  }

  folly::Expected<folly::Unit, MoQPublishError> beginObject(
      uint64_t objectID,
      uint64_t length,
      Payload initialPayload,
      moxygen::Extensions extensions = moxygen::noExtensions()
  ) override {
    ingest_->record(groupID_, objectID);
    return moxygen::SubgroupConsumerFilter::beginObject(
        objectID,
        length,
        std::move(initialPayload),
        std::move(extensions)
    );
  }

  // endOfGroup/endOfTrackAndGroup deliver a real status object, so they count.
  folly::Expected<folly::Unit, MoQPublishError> endOfGroup(uint64_t endOfGroupObjectID) override {
    ingest_->record(groupID_, endOfGroupObjectID);
    return moxygen::SubgroupConsumerFilter::endOfGroup(endOfGroupObjectID);
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfTrackAndGroup(uint64_t endOfTrackObjectID
  ) override {
    ingest_->record(groupID_, endOfTrackObjectID);
    return moxygen::SubgroupConsumerFilter::endOfTrackAndGroup(endOfTrackObjectID);
  }

private:
  std::shared_ptr<IngestCounters> ingest_;
  uint64_t groupID_;
};

} // namespace

// The relay executor's per-object observation point on the ingest path: counts
// what arrives for /state, and intercepts publishDone to clean up relay state.
// Both buildFilterChain branches install one, so these counters are the only
// source /state needs -- in LocalForwarder mode the forwarder itself is owned
// by another executor and cannot be read during the walk.
//
// Holds a weak_ptr to avoid a reference cycle: relay owns RelaySubscription
// which owns the filter chain (TopNFilter→RelayIngestFilter), so a strong
// relay ref here would prevent the relay from ever being destroyed.
class MoqxRelay::RelayIngestFilter : public TrackConsumerFilter {
public:
  RelayIngestFilter(
      std::weak_ptr<MoqxRelay> relay,
      FullTrackName ftn,
      std::shared_ptr<IngestCounters> ingest,
      std::shared_ptr<TrackConsumer> downstream
  )
      : TrackConsumerFilter(std::move(downstream)), relay_(std::move(relay)), ftn_(std::move(ftn)),
        ingest_(std::move(ingest)) {}

  folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError> beginSubgroup(
      uint64_t groupID,
      uint64_t subgroupID,
      moxygen::Priority priority,
      moxygen::BeginSubgroupOptions options = {}
  ) override {
    auto res = TrackConsumerFilter::beginSubgroup(groupID, subgroupID, priority, options);
    if (!res) {
      return res;
    }
    return std::static_pointer_cast<SubgroupConsumer>(
        std::make_shared<RelayIngestSubgroupFilter>(ingest_, groupID, std::move(res.value()))
    );
  }

  folly::Expected<folly::Unit, MoQPublishError>
  objectStream(const ObjectHeader& header, Payload payload, bool lastInGroup = false) override {
    ingest_->record(header.group, header.id);
    return TrackConsumerFilter::objectStream(header, std::move(payload), lastInGroup);
  }

  folly::Expected<folly::Unit, MoQPublishError>
  datagram(const ObjectHeader& header, Payload payload, bool lastInGroup = false) override {
    ingest_->record(header.group, header.id);
    return TrackConsumerFilter::datagram(header, std::move(payload), lastInGroup);
  }

  folly::Expected<folly::Unit, MoQPublishError> publishDone(PublishDone pubDone) override {
    // Notify relay that publisher is done - this will:
    // 1. Remove from nodePtr->publishes
    // 2. Clear subscription.handle
    if (auto relay = relay_.lock(); relay && relay->registry_.isCurrentChain(ftn_, ingest_.get())) {
      relay->onPublishDone(ftn_);
    }
    // Change the downstream code to something like "upstream ended"?
    return TrackConsumerFilter::publishDone(std::move(pubDone));
  }

private:
  std::weak_ptr<MoqxRelay> relay_;
  FullTrackName ftn_;
  std::shared_ptr<IngestCounters> ingest_;
};

std::shared_ptr<TrackSplice> MoqxRelay::makeSplice(
    const FullTrackName& ftn,
    std::shared_ptr<TrackConsumer> root,
    folly::Executor* exec
) {
  // Every session and the fabric worker run on an MoQExecutor. The splice's hold timer uses it.
  auto* timers = dynamic_cast<moxygen::MoQExecutor*>(exec);
  XCHECK(timers) << "the root executor for " << ftn << " is not an MoQExecutor";
  TrackSplice::Options options;
  options.maxInputs = maxPublishersPerTrack_;
  auto splice = TrackSplice::create(ftn, std::move(root), *timers, options);
  splice->setInputDoneCallback([relay = weak_from_this(),
                                relayExec = relayExec_,
                                ftn,
                                raw =
                                    splice.get()](TrackSplice::InputId input, const PublishDone&) {
    auto drop = [relay, ftn, raw, input] {
      if (auto strong = relay.lock()) {
        strong->removeSpliceSource(ftn, raw, input);
      }
    };
    // Inline on the relay executor, so the last source is gone before its publishDone ends the
    // track.
    if (!relayExec || isOnExecutor(relayExec)) {
      drop();
    } else {
      relayExec->add(std::move(drop));
    }
  });
  return splice;
}

std::shared_ptr<TrackConsumer> MoqxRelay::spliceRoot(
    const FullTrackName& ftn,
    std::shared_ptr<TrackConsumer> root,
    folly::Executor* exec
) {
  XDCHECK(onRelayExec());
  auto splice = makeSplice(ftn, std::move(root), exec);
  auto consumer = std::move(splice->addInput()->consumer);
  registry_.setSplice(ftn, {splice, splice.get(), exec});
  return consumer;
}

std::optional<SubscriptionRegistry::Source> MoqxRelay::removeSpliceSource(
    const FullTrackName& ftn,
    const TrackSplice* splice,
    TrackSplice::InputId input
) {
  XDCHECK(onRelayExec());
  auto removed = registry_.removeSource(ftn, splice, input);
  if (removed && registry_.getUpstreamView(ftn)->isPublish) {
    if (const auto* first = registry_.firstSource(ftn)) {
      namespaceTree_.addPublish(ftn, first->participant);
    }
  }
  // A track that goes on has a free input now. The source that left does not take it back.
  if (removed && registry_.firstSource(ftn)) {
    subscribeStandbys(ftn, removed->participant.info->sessionId);
  }
  return removed;
}

namespace {

folly::coro::Task<std::optional<TrackSplice::Input>>
addSpliceInput(SubscriptionRegistry::SpliceRef splice, bool evict = true, bool overflow = false) {
  co_return co_await folly::coro::co_withExecutor(
      folly::getKeepAliveToken(splice.exec),
      folly::coro::co_invoke(
          [weak = splice.splice, evict, overflow](
          ) -> folly::coro::Task<std::optional<TrackSplice::Input>> {
            auto locked = weak.lock();
            co_return locked ? locked->addInput(evict, overflow) : std::nullopt;
          }
      )
  );
}

// The input's consumer is released on the splice's executor too.
void removeSpliceInput(const SubscriptionRegistry::SpliceRef& splice, TrackSplice::Input input) {
  splice.exec->add([weak = splice.splice, input = std::move(input)]() mutable {
    if (auto locked = weak.lock()) {
      locked->removeInput(input.id);
    }
    input.consumer.reset();
  });
}

// What a source on sourceExec writes into an input of a splice on spliceExec.
std::shared_ptr<TrackConsumer> inputConsumerFor(
    std::shared_ptr<TrackConsumer> input,
    folly::Executor* spliceExec,
    folly::Executor* sourceExec
) {
  if (spliceExec == sourceExec) {
    return input;
  }
  return CrossExecFilter::create(spliceExec, std::move(input));
}

} // namespace

void MoqxRelay::removeSurvivingInput(const SubscriptionRegistry::RemovedSource& removed) {
  // An erased entry's track ends as a whole. One that survives keeps its other inputs.
  if (!removed.entryErased && removed.splice.id) {
    removeSpliceInput(
        removed.splice,
        TrackSplice::Input{removed.source.input, nullptr, std::nullopt}
    );
  }
}

void MoqxRelay::dropEvictedSource(
    const FullTrackName& ftn,
    const SubscriptionRegistry::SpliceView& view,
    const TrackSplice::Input& input
) {
  if (!input.evicted) {
    return;
  }
  if (auto evicted = removeSpliceSource(ftn, view.splice.id, *input.evicted)) {
    evicted->handle.post([](const auto& h) { h->unsubscribe(); });
  }
}

SubscriptionRegistry::AddSource MoqxRelay::joinSplice(
    const FullTrackName& ftn,
    const SubscriptionRegistry::SpliceView& view,
    SubscriptionRegistry::Source&& source,
    GroupOrder groupOrder
) {
  XDCHECK(onRelayExec());
  const auto input = source.input;
  auto added = registry_.addSource(ftn, view.epoch, std::move(source), groupOrder);
  if (added == SubscriptionRegistry::AddSource::Added) {
    XLOG(DBG1) << "Source joins " << ftn << " as input " << input;
  }
  return added;
}

std::optional<MoqxRelay::JoinTarget>
MoqxRelay::joinTarget(const FullTrackName& ftn, const ParticipantInfo& joiner) {
  XDCHECK(onRelayExec());
  // Peers do not merge with a track yet, as a joiner or as one of its sources.
  if (joiner.routing.fromPeering) {
    return std::nullopt;
  }
  auto view = registry_.getSpliceView(ftn);
  if (!view) {
    return std::nullopt;
  }
  bool sameSession = false;
  bool fromPeer = false;
  registry_.forEachSource(ftn, [&](const SubscriptionRegistry::Source& source) {
    sameSession = sameSession || source.participant.info->sessionId == joiner.sessionId;
    fromPeer = fromPeer || source.participant.info->routing.fromPeering;
  });
  if (fromPeer) {
    return std::nullopt;
  }
  return JoinTarget{std::move(*view), sameSession};
}

std::optional<folly::Expected<SubscriptionRegistry::SpliceView, PublishError>>
MoqxRelay::publishJoinTarget(const PublishRequest& pub, const Participant& publisher) {
  auto target = joinTarget(pub.fullTrackName, *publisher.info);
  if (!target) {
    return std::nullopt;
  }
  // Draft 22 lets one session publish a track more than once, and feed a track both ways.
  if (target->sameSession && getDraftMajorVersion(publisher.info->version) < 22) {
    bool published = false;
    registry_.forEachSource(pub.fullTrackName, [&](const SubscriptionRegistry::Source& source) {
      published = published || (source.isPublish &&
                                source.participant.info->sessionId == publisher.info->sessionId);
    });
    if (published) {
      return folly::makeUnexpected(PublishError{
          pub.requestID,
          PublishErrorCode::DUPLICATE_SUBSCRIPTION,
          "track already published on this session"
      });
    }
  }
  return std::move(target->view);
}

std::optional<folly::Expected<PublishOk, PublishError>> MoqxRelay::joinSpliceAsPublish(
    const PublishRequest& pub,
    std::shared_ptr<Publisher::SubscriptionHandle>& handle,
    const Participant& publisher,
    const SubscriptionRegistry::SpliceView& view,
    const TrackSplice::Input& input
) {
  const auto& ftn = pub.fullTrackName;
  // view was read before the hop to the splice, so the entry is read again here.
  const bool wasPublished =
      registry_.getUpstreamView(ftn) && registry_.getUpstreamView(ftn)->isPublish;
  const bool forward = registry_.wantedForward(ftn, false);
  auto added = joinSplice(
      ftn,
      view,
      {publisher,
       pub.requestID,
       {std::move(handle), publisher.info->executor},
       input.id,
       /*isPublish=*/true,
       forward},
      pub.groupOrder
  );
  if (added == SubscriptionRegistry::AddSource::EntryReplaced) {
    return std::nullopt;
  }
  if (getDraftMajorVersion(publisher.info->version) < 22) {
    // The PUBLISH takes over from the relay's SUBSCRIBE to the same session.
    dropPullsFrom(ftn, view, publisher.info->sessionId);
  }
  if (!wasPublished) {
    // The pulled track is published from now on, as if this PUBLISH had started it.
    registry_.setPublished(ftn);
    // Offered first, so that a subscriber that the registration moves off the pull finds its
    // offer in place. A pending pull is offered when it settles.
    if (registry_.getUpstreamView(ftn)->isReady) {
      offerJoinedPull(ftn);
    }
    registerPublication(ftn, publisher, pub.extensions);
  }
  if (cache_ && pub.largest) {
    cache_->updateLargest(ftn, *pub.largest);
  }
  return PublishOk{
      pub.requestID,
      forward,
      kDefaultPriority,
      pub.groupOrder,
      LocationFilter::range(kLocationMin, {kLocationMax.group, 0})
  };
}

std::optional<Subscriber::PublishResult> MoqxRelay::joinSpliceInline(
    PublishRequest& pub,
    std::shared_ptr<Publisher::SubscriptionHandle>& handle,
    const Participant& publisher
) {
  auto target = publishJoinTarget(pub, publisher);
  if (!target || target->hasError()) {
    return target ? std::make_optional<Subscriber::PublishResult>(
                        folly::makeUnexpected(std::move(target->error()))
                    )
                  : std::nullopt;
  }
  const auto& view = target->value();
  auto splice = view.splice.splice.lock();
  auto input = splice ? splice->addInput() : std::nullopt;
  if (!input) {
    return std::nullopt; // the track has ended, so this PUBLISH takes its place
  }
  dropEvictedSource(pub.fullTrackName, view, *input);
  auto ok = joinSpliceAsPublish(pub, handle, publisher, view, *input);
  XCHECK(ok) << "the entry for " << pub.fullTrackName << " changed without a suspension";
  if (ok->hasError()) {
    removeSpliceInput(view.splice, std::move(*input));
    return folly::makeUnexpected(std::move(ok->error()));
  }
  return PublishConsumerAndReplyTask{
      std::move(input->consumer),
      folly::coro::makeTask<folly::Expected<PublishOk, PublishError>>(std::move(*ok))
  };
}

folly::coro::Task<std::optional<folly::Expected<MoqxRelay::LocalJoin, PublishError>>>
MoqxRelay::joinSpliceOnRelayExec(
    PublishRequest& pub,
    std::shared_ptr<Publisher::SubscriptionHandle>& handle,
    const Participant& publisher
) {
  auto target = publishJoinTarget(pub, publisher);
  if (!target) {
    co_return std::nullopt;
  }
  if (target->hasError()) {
    co_return folly::makeUnexpected(std::move(target->error()));
  }
  auto view = std::move(target->value());
  auto input = co_await addSpliceInput(view.splice);
  if (!input) {
    co_return std::nullopt; // the track has ended, so this PUBLISH takes its place
  }
  dropEvictedSource(pub.fullTrackName, view, *input);
  auto ok = joinSpliceAsPublish(pub, handle, publisher, view, *input);
  if (!ok || ok->hasError()) {
    removeSpliceInput(view.splice, std::move(*input));
    if (!ok) {
      co_return std::nullopt; // a new publication took the name during the hop
    }
    co_return folly::makeUnexpected(std::move(ok->error()));
  }
  co_return LocalJoin{
      inputConsumerFor(std::move(input->consumer), view.splice.exec, publisher.info->executor),
      std::move(ok->value())
  };
}

void MoqxRelay::dropPullsFrom(
    const FullTrackName& ftn,
    const SubscriptionRegistry::SpliceView& view,
    SessionId session
) {
  std::vector<TrackSplice::InputId> inputs;
  registry_.forEachSource(ftn, [&](const SubscriptionRegistry::Source& source) {
    if (!source.isPublish && source.participant.info->sessionId == session) {
      inputs.push_back(source.input);
    }
  });
  for (auto input : inputs) {
    if (auto dropped = removeSpliceSource(ftn, view.splice.id, input)) {
      dropped->handle.post([](const auto& handle) { handle->unsubscribe(); });
      removeSpliceInput(view.splice, TrackSplice::Input{input, nullptr, std::nullopt});
    }
  }
}

void MoqxRelay::offerJoinedPull(const FullTrackName& ftn) {
  const SubscriptionRegistry::Source* publish = nullptr;
  registry_.forEachSource(ftn, [&](const SubscriptionRegistry::Source& source) {
    if (!publish && source.isPublish) {
      publish = &source;
    }
  });
  if (!publish) {
    return;
  }
  // Offering calls sessions, which can change the sources.
  const auto publisher = publish->participant;
  auto root = registry_.getForwarderRef(ftn);
  keepRootWhenEmpty(root);
  offerPublication(ftn, publisher, root);
}

void MoqxRelay::settleEntry(const FullTrackName& ftn, bool firstForward) {
  registry_.settleForward(ftn, firstForward);
  syncForward(ftn);
  if (registry_.getUpstreamView(ftn)->isPublish) {
    offerJoinedPull(ftn);
  }
  subscribeStandbys(ftn);
}

void MoqxRelay::settleWithoutFirstSource(
    const FullTrackName& ftn,
    const SubscriptionRegistry::SpliceRef& splice,
    bool forward
) {
  XLOG(DBG1) << "First source for " << ftn << " failed, and a source that joined carries it";
  removeSpliceInput(splice, TrackSplice::Input{0, nullptr, std::nullopt});
  settleEntry(ftn, forward);
}

void MoqxRelay::subscribeStandbys(const FullTrackName& ftn, std::optional<SessionId> except) {
  XDCHECK(onRelayExec());
  constexpr uint64_t kRouteGone = std::numeric_limits<uint64_t>::max();
  auto candidates = rowSources(ftn);
  // ftn's sources, costliest first. A PUBLISH costs nothing, and a pulled source whose route is
  // gone costs the most.
  std::vector<std::pair<uint64_t, SessionId>> current;
  registry_.forEachSource(ftn, [&](const SubscriptionRegistry::Source& source) {
    const auto session = source.participant.info->sessionId;
    uint64_t cost = source.isPublish ? 0 : kRouteGone;
    for (const auto& candidate : candidates) {
      if (candidate.participant.info->sessionId == session) {
        cost = candidate.cost;
      }
    }
    current.emplace_back(cost, session);
  });
  std::sort(current.begin(), current.end(), [](const auto& a, const auto& b) {
    return a.first > b.first;
  });
  size_t free =
      maxPublishersPerTrack_ > current.size() ? maxPublishersPerTrack_ - current.size() : 0;
  size_t costliest = 0;
  // Cheapest first, so free inputs go to the cheapest routes, and each one past them replaces
  // the costliest source that it beats.
  for (auto& candidate : candidates) {
    const auto& info = *candidate.participant.info;
    if (info.sessionId == except) {
      continue;
    }
    auto target = joinTarget(ftn, info);
    if (!target || target->sameSession) {
      continue;
    }
    // A source whose route is gone retires once any route has joined in its place.
    const bool gone = costliest < current.size() && current[costliest].first == kRouteGone;
    std::optional<SessionId> replaces;
    if (gone ||
        (free == 0 && costliest < current.size() && candidate.cost < current[costliest].first)) {
      XLOG(DBG1) << "A route at cost " << candidate.cost << " replaces a source of " << ftn
                 << " at cost " << current[costliest].first;
      replaces = current[costliest++].second;
    } else if (free > 0) {
      --free;
    } else {
      continue;
    }
    launchUpdate(
        relayExec(),
        folly::coro::co_invoke(
            [relay = shared_from_this(), ftn, route = std::move(candidate.participant), replaces](
            ) mutable -> folly::coro::Task<void> {
              co_await relay->subscribeStandby(std::move(ftn), std::move(route), replaces);
            }
        )
    );
  }
}

void MoqxRelay::retireSource(const FullTrackName& ftn, SessionId session) {
  XDCHECK(onRelayExec());
  auto view = registry_.getSpliceView(ftn);
  if (!view) {
    return;
  }
  std::optional<TrackSplice::InputId> input;
  registry_.forEachSource(ftn, [&](const SubscriptionRegistry::Source& source) {
    if (source.participant.info->sessionId == session) {
      input = source.input;
    }
  });
  if (!input) {
    return;
  }
  view->splice.exec->add([weak = view->splice.splice, id = *input] {
    if (auto splice = weak.lock()) {
      splice->retireInput(id);
    }
  });
  if (auto removed = removeSpliceSource(ftn, view->splice.id, *input)) {
    removed->handle.post([](const auto& h) { h->unsubscribe(); });
  }
}

folly::coro::Task<void> MoqxRelay::subscribeStandby(
    FullTrackName ftn,
    Participant route,
    std::optional<SessionId> replaces
) {
  auto view = registry_.getSpliceView(ftn);
  if (!view) {
    co_return;
  }
  // A standby takes only a free input, or one past the limit while it replaces a source.
  auto input = co_await addSpliceInput(
      view->splice,
      /*evict=*/false,
      /*overflow=*/replaces.has_value()
  );
  if (!input) {
    co_return;
  }
  const bool forward = view->forwarding;
  SubscribeRequest base;
  base.fullTrackName = ftn;
  auto subReq = makeUpstreamSubReq(std::move(base), forward, *route.info, upstreamPriority_);
  auto consumer = inputConsumerFor(input->consumer, view->splice.exec, route.info->executor);
  auto result = co_await route.runOnExecutor(
      [subReq = std::move(subReq), consumer = std::move(consumer)](Participant::OnExecutor upstream
      ) mutable -> folly::coro::Task<Publisher::SubscribeResult> {
        co_return co_await upstream.publisher().subscribe(std::move(subReq), std::move(consumer));
      }
  );
  if (result.hasError()) {
    XLOG(DBG1) << "Standby SUBSCRIBE for " << ftn << " failed: " << result.error().reasonPhrase;
    removeSpliceInput(view->splice, std::move(*input));
    co_return;
  }
  const auto& ok = result.value()->subscribeOk();
  const auto requestID = ok.requestID;
  const auto largest = ok.largest;
  const auto groupOrder = ok.groupOrder;
  ExecBound<std::shared_ptr<Publisher::SubscriptionHandle>> handle(
      std::move(result.value()),
      route.info->executor
  );
  // The route may have joined the track another way during the round trip.
  bool subscribed = false;
  registry_.forEachSource(ftn, [&](const SubscriptionRegistry::Source& source) {
    subscribed = subscribed || source.participant.info->sessionId == route.info->sessionId;
  });
  SubscriptionRegistry::Source
      source{route, requestID, std::move(handle), input->id, false, forward};
  if (subscribed || joinSplice(ftn, *view, std::move(source), groupOrder) !=
                        SubscriptionRegistry::AddSource::Added) {
    source.handle.post([](const auto& h) { h->unsubscribe(); });
    removeSpliceInput(view->splice, std::move(*input));
    co_return;
  }
  // The forward state can have changed during the round trip.
  syncForward(ftn);
  if (cache_ && largest) {
    cache_->updateLargest(ftn, *largest);
  }
  if (replaces) {
    // The replacement subscribed from the object after its upstream's Largest.
    const AbsoluteLocation start =
        largest ? AbsoluteLocation{largest->group, largest->object + 1} : AbsoluteLocation{0, 0};
    handOverSource(ftn, *replaces, input->id, start);
  }
}

void MoqxRelay::handOverSource(
    const FullTrackName& ftn,
    SessionId replaced,
    TrackSplice::InputId replacement,
    AbsoluteLocation replacementStart
) {
  XDCHECK(onRelayExec());
  auto view = registry_.getSpliceView(ftn);
  std::optional<TrackSplice::InputId> old;
  registry_.forEachSource(ftn, [&](const SubscriptionRegistry::Source& source) {
    if (source.participant.info->sessionId == replaced) {
      old = source.input;
    }
  });
  if (!view || !old) {
    return;
  }
  // Once the splice retires the old input, the relay drops its source and its subscription.
  auto retired = [relay = weak_from_this(), relayExec = relayExec_, ftn, replaced] {
    auto retire = [relay, ftn, replaced] {
      if (auto strong = relay.lock()) {
        strong->retireSource(ftn, replaced);
      }
    };
    if (!relayExec || isOnExecutor(relayExec)) {
      retire();
    } else {
      relayExec->add(std::move(retire));
    }
  };
  view->splice.exec->add([weak = view->splice.splice,
                          old = *old,
                          replacement,
                          replacementStart,
                          retired = std::move(retired)]() mutable {
    if (auto splice = weak.lock()) {
      splice->handOver(old, replacement, replacementStart, std::move(retired));
    }
  });
}

SubscriptionRegistry::FilterChainResult
MoqxRelay::buildFilterChain(const FullTrackName& ftn, std::shared_ptr<MoQForwarder> forwarder) {
  if (mode() == Mode::LocalForwarder) {
    // Multi-iothread with local forwarders: publisher writes directly to forwarder on
    // publisherExec. relayChainFilter (added by publish()) fans off to
    // topNFilter/termination/cache.
    // The merged row caches a track for all of its views.
    const bool cached = cache_ && !isViewNamespace(ftn.trackNamespace);
    std::shared_ptr<TrackConsumer> chainEnd =
        cached ? cache_->makePassiveConsumer(ftn) : std::make_shared<moxygen::NullTrackConsumer>();
    auto ingest = std::make_shared<IngestCounters>();
    auto ingestFilter =
        std::make_shared<RelayIngestFilter>(shared_from_this(), ftn, ingest, std::move(chainEnd));
    auto topNFilter =
        std::make_shared<TopNFilter>(ftn, std::static_pointer_cast<TrackConsumer>(ingestFilter));
    topNFilter->setActivityThreshold(activityThreshold_);
    return SubscriptionRegistry::FilterChainResult{
        .consumer = std::static_pointer_cast<TrackConsumer>(forwarder),
        .topNFilter = topNFilter,
        .chainHead = wrapWithTrackStats(
            trackStats_,
            ftn,
            std::static_pointer_cast<TrackConsumer>(topNFilter),
            stats::TrackDirection::Ingest
        ),
        .ingest = std::move(ingest)
    };
  }

  // Single-threaded: chain wraps forwarder directly (no cross-exec needed).
  // Cache attaches as a passive subscriber of the forwarder.
  if (cache_ && !isViewNamespace(ftn.trackNamespace)) {
    forwarder->addSubscriber(
        makeSessionId(),
        /*forward=*/true,
        cache_->makePassiveConsumer(ftn),
        /*passive=*/true
    );
  }
  auto ingest = std::make_shared<IngestCounters>();
  auto ingestFilter = std::make_shared<RelayIngestFilter>(
      shared_from_this(),
      ftn,
      ingest,
      std::static_pointer_cast<TrackConsumer>(forwarder)
  );
  auto topNFilter =
      std::make_shared<TopNFilter>(ftn, std::static_pointer_cast<TrackConsumer>(ingestFilter));
  topNFilter->setActivityThreshold(activityThreshold_);
  auto chainHead = wrapWithTrackStats(
      trackStats_,
      ftn,
      std::static_pointer_cast<TrackConsumer>(topNFilter),
      stats::TrackDirection::Ingest
  );
  return SubscriptionRegistry::FilterChainResult{
      .consumer = chainHead,
      .topNFilter = topNFilter,
      .chainHead = chainHead,
      .ingest = std::move(ingest)
  };
}

folly::coro::Task<Publisher::SubscribeNamespaceResult> MoqxRelay::subscribeNamespace(
    SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> namespacePublishHandle
) {
  return subscribeNamespaceImpl(std::move(subNs), std::move(namespacePublishHandle));
}

folly::coro::Task<Publisher::SubscribeNamespaceResult> MoqxRelay::subscribeNamespaceImpl(
    SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> namespacePublishHandle
) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " nsp=" << subNs.trackNamespacePrefix;

  const Participant requester = requestParticipant();
  const ParticipantInfo& subscriber = *requester.info;

  // Either subscription's end would remove the one entry the trees keep per prefix.
  const auto nsNode = namespaceTree_.findNode(subNs.trackNamespacePrefix);
  if ((nsNode && nsNode->hasSubscriber(subscriber.sessionId)) ||
      tracksTree_.hasSubscriber(
          subNs.trackNamespacePrefix,
          subscriber.sessionId,
          TrackSubscriptionSource::SubscribeNamespace
      )) {
    co_return folly::makeUnexpected(SubscribeNamespaceError{
        subNs.requestID,
        SubscribeNamespaceErrorCode::DUPLICATE_SUBSCRIPTION,
        "The session already has a SUBSCRIBE_NAMESPACE at this prefix"
    });
  }

  std::string incomingPeerID;
  // Peering takes the empty prefix, once per session at a time.
  if (reciprocal_ && subNs.trackNamespacePrefix.empty()) {
    if (auto peerID = reciprocal_->authorizePeer(subNs.params)) {
      XLOG(INFO) << __func__ << ": peer relay detected peer_id=" << *peerID
                 << ", reciprocating peer subNs";
      const bool accepted = co_await reciprocal_->onPeerConnected(requester, *peerID);
      if (!accepted) {
        co_return folly::makeUnexpected(SubscribeNamespaceError{
            subNs.requestID,
            SubscribeNamespaceErrorCode::DUPLICATE_SUBSCRIPTION,
            "The session already has a peering SUBSCRIBE_NAMESPACE"
        });
      }
      incomingPeerID = std::move(*peerID);
    }
  }
  // Register the peer as a normal subNs subscriber so it receives namespace
  // announcements as publishers connect.
  SubscribeNamespaceOptions effectiveOptions;
  effectiveOptions = subNs.options;

  // moxygen has already checked the filter against kMaxTopTracks.
  const auto trackFilter = TopTracksExtension::find(subNs.params, subscriber.version);

  // Collect-then-act: a single read-only subtree walk gathers every match this
  // subscription would forward
  NamespaceTree::NamespaceNode::NamespaceSubscriberInfo info{
      namespacePublishHandle,
      subNs.trackNamespacePrefix,
      incomingPeerID
  };
  struct NamespaceMatch {
    std::shared_ptr<NamespaceTree::NamespaceNode> node;
  };
  struct TrackMatch {
    FullTrackName ftn;
    ForwarderRef forwarder;
  };
  std::vector<NamespaceMatch> namespaceMatches;
  std::vector<TrackMatch> trackMatches;

  // A peer relay, or the in-process fabric participant, subscribes with an empty prefix by
  // design, so it is exempt from the limit; NAMESPACE_TOO_LARGE doesn't apply pre-18.
  const bool fabricParticipant = subscriber.routing.fromPeering && !subscriber.routing.relayHops;
  bool enforceLimit = incomingPeerID.empty() && !fabricParticipant &&
                      getDraftMajorVersion(subscriber.version) >= 18;
  // A small maxSelected only bounds track fan-out (via PropertyRanking); it doesn't
  // limit namespaceMatches, so namespace fan-out must always count toward the threshold.
  bool trackFilterExempt = trackFilter && trackFilter->maxSelected < kMaxNamespaceMatches;
  const bool wantNamespaces = shouldForwardNamespace(effectiveOptions);
  // Always false for draft 18+ (parser forces NAMESPACE); skips the per-node track scan.
  const bool wantPublishes = effectiveOptions == SubscribeNamespaceOptions::BOTH ||
                             effectiveOptions == SubscribeNamespaceOptions::PUBLISH;
  // TRACK_FILTER subscribers get tracks via PropertyRanking, so only their matches are counted.
  bool collectTracks = wantPublishes && !trackFilter;
  bool countTracks = wantPublishes && trackFilter && enforceLimit && !trackFilterExempt;
  size_t trackCount = 0;
  auto overLimit = [&] {
    return enforceLimit &&
           namespaceMatches.size() + trackMatches.size() + trackCount > kMaxNamespaceMatches;
  };

  auto anchorNode = namespaceTree_.findNode(
      subNs.trackNamespacePrefix,
      /*createMissingNodes=*/false
  );
  if (anchorNode) {
    namespaceTree_.forEachNodeInSubtree(
        subNs.trackNamespacePrefix,
        anchorNode,
        [&](const TrackNamespace& prefix, std::shared_ptr<NamespaceTree::NamespaceNode> node) {
          if (overLimit()) {
            return;
          }
          if (wantNamespaces && advertisableRoute(*node, subscriber, info)) {
            namespaceMatches.push_back(NamespaceMatch{node});
          }
          if (!collectTracks && !countTracks) {
            return;
          }
          node->forEachPublish([&](const std::string& trackName, const Participant& publisher) {
            if (overLimit()) {
              return;
            }
            const auto publisherId = publisher.info->sessionId;
            if (publisherId == subscriber.sessionId ||
                publishedByPeer(publisherId, incomingPeerID)) {
              return;
            }
            if (countTracks) {
              ++trackCount;
              return;
            }
            FullTrackName ftn{prefix, trackName};
            auto forwarder = registry_.getForwarderRef(ftn);
            if (!forwarder) {
              XLOG(ERR) << "Invalid state, no subscription for publish ftn=" << ftn;
              return;
            }
            trackMatches.push_back(TrackMatch{std::move(ftn), std::move(forwarder)});
          });
        }
    );
  }

  if (overLimit()) {
    co_return folly::makeUnexpected(SubscribeNamespaceError{
        subNs.requestID,
        SubscribeNamespaceErrorCode::NAMESPACE_TOO_LARGE,
        "Namespace prefix matches too many entries"
    });
  }

  if (wantNamespaces) {
    namespaceTree_.addNamespaceSubscriber(subNs.trackNamespacePrefix, requester, info);
  }
  if (wantPublishes) {
    addTrackSubscriber(
        subNs.trackNamespacePrefix,
        requester,
        TrackSubscriberInfo{
            TrackSubscriptionSource::SubscribeNamespace,
            subNs.forward,
            trackFilter,
            incomingPeerID
        }
    );
  }

  // Act phase: replay the collected matches (already filtered by options).
  for (auto& match : namespaceMatches) {
    reconcileAdvertisement(*match.node, subscriber, info);
  }
  // Empty for TRACK_FILTER subscribers: PropertyRanking drives selection via onTrackSelected.
  for (auto& match : trackMatches) {
    if (!addSubscriberAndPublish(requester, match.forwarder, subNs.forward, /*pinned=*/true)) {
      XLOG(ERR) << "addSubscriberAndPublish failed for " << match.ftn;
    }
  }
  co_return std::make_shared<NamespaceSubscription>(
      shared_from_this(),
      subscriber.sessionId,
      SubscribeNamespaceOk{.requestID = subNs.requestID, .requestSpecificParams = {}},
      subNs.trackNamespacePrefix,
      wantPublishes
  );
}

bool MoqxRelay::publishedByPeer(SessionId publisher, const std::string& peerID) const {
  return !peerID.empty() && reciprocal_ && reciprocal_->peerIdOf(publisher) == peerID;
}

void MoqxRelay::onSessionEnd(SessionId session) {
  XDCHECK(onRelayExec());
  if (reciprocal_ && reciprocal_->peerIdOf(session)) {
    reciprocal_->onPeerClosed(session);
  }
}

void MoqxRelay::unsubscribeNamespace(
    const TrackNamespace& trackNamespacePrefix,
    SessionId session,
    bool tracks
) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " nsp=" << trackNamespacePrefix;
  if (reciprocal_ && trackNamespacePrefix.empty() && reciprocal_->peerIdOf(session)) {
    reciprocal_->onPeerDisconnected(session);
  }
  if (tracks) {
    tracksTree_.removeSubscriber(
        trackNamespacePrefix,
        session,
        TrackSubscriptionSource::SubscribeNamespace
    );
  }
  auto result = namespaceTree_.removeNamespaceSubscriber(trackNamespacePrefix, session);
  if (result.hasError() && result.error() == NamespaceTree::Error::NotSubscribed && !tracks) {
    XLOG(DBG1) << "Namespace prefix was not subscribed by this session";
  }
}

// Draft 18+
folly::coro::Task<Publisher::SubscribeTracksResult> MoqxRelay::subscribeTracks(
    SubscribeTracks subTracks,
    std::shared_ptr<TracksPublishHandle> /*tracksPublishHandle*/
) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " nsp=" << subTracks.trackNamespacePrefix;

  const Participant requester = requestParticipant();
  const auto session = requester.info->sessionId;
  if (getDraftMajorVersion(requester.info->version) < 18) {
    co_return folly::makeUnexpected(SubscribeTracksError{
        subTracks.requestID,
        SubscribeTracksErrorCode::NOT_SUPPORTED,
        "SUBSCRIBE_TRACKS requires draft 18+"
    });
  }

  if (tracksTree_.hasOverlap(subTracks.trackNamespacePrefix, session)) {
    co_return folly::makeUnexpected(SubscribeTracksError{
        subTracks.requestID,
        SubscribeTracksErrorCode::PREFIX_OVERLAP,
        "Overlapping SUBSCRIBE_TRACKS exists in this session"
    });
  }

  struct TrackMatch {
    FullTrackName ftn;
    ForwarderRef forwarder;
  };
  std::vector<TrackMatch> trackMatches;
  // Peer relays and the fabric participant are exempt, as for SUBSCRIBE_NAMESPACE.
  const auto peerID = reciprocal_ ? reciprocal_->authorizePeer(subTracks.params) : std::nullopt;
  const auto& routing = requester.info->routing;
  const bool enforceLimit = !peerID && !(routing.fromPeering && !routing.relayHops);
  // moxygen has already checked the filter against kMaxTopTracks.
  const auto trackFilter = TopTracksExtension::find(subTracks.params, requester.info->version);
  // A top-N subscriber gets its tracks from the ranking. Like SUBSCRIBE_NAMESPACE, it
  // counts toward the limit only when maxSelected does not already bound it.
  const bool collectTracks = !trackFilter;
  const bool countTracks =
      trackFilter && enforceLimit && trackFilter->maxSelected >= kMaxNamespaceMatches;
  size_t trackCount = 0;
  auto overLimit = [&] {
    return enforceLimit && trackMatches.size() + trackCount > kMaxNamespaceMatches;
  };

  // Walk the existing publish tree and emit PUBLISH for each matching
  // already-published track (backfill for new subscriber).
  auto pubNode =
      namespaceTree_.findNode(subTracks.trackNamespacePrefix, /*createMissingNodes=*/false);
  if (pubNode && (collectTracks || countTracks)) {
    namespaceTree_.forEachNodeInSubtree(
        subTracks.trackNamespacePrefix,
        pubNode,
        [&](const TrackNamespace& prefix, std::shared_ptr<NamespaceTree::NamespaceNode> node) {
          if (overLimit()) {
            return;
          }
          node->forEachPublish([&](const std::string& trackName, const Participant& publisher) {
            if (overLimit()) {
              return;
            }
            const auto publisherId = publisher.info->sessionId;
            if (publisherId == session || publishedByPeer(publisherId, peerID.value_or(""))) {
              // Don't echo the subscriber's own published tracks.
              return;
            }
            if (countTracks) {
              ++trackCount;
              return;
            }
            FullTrackName ftn{prefix, trackName};
            auto forwarder = registry_.getForwarderRef(ftn);
            if (!forwarder) {
              XLOG(ERR) << "Invalid state, no subscription for publish ftn=" << ftn;
              return;
            }
            trackMatches.push_back(TrackMatch{std::move(ftn), std::move(forwarder)});
          });
        }
    );
  }

  if (overLimit()) {
    co_return folly::makeUnexpected(SubscribeTracksError{
        subTracks.requestID,
        SubscribeTracksErrorCode::NAMESPACE_TOO_LARGE,
        "Namespace prefix matches too many entries"
    });
  }

  addTrackSubscriber(
      subTracks.trackNamespacePrefix,
      requester,
      TrackSubscriberInfo{
          TrackSubscriptionSource::SubscribeTracks,
          subTracks.forward,
          trackFilter,
          peerID.value_or("")
      }
  );

  // emit PUBLISH for each matching already-published track (backfill for new subscriber).
  for (auto& match : trackMatches) {
    if (!addSubscriberAndPublish(requester, match.forwarder, subTracks.forward, /*pinned=*/true)) {
      XLOG(ERR) << "addSubscriberAndPublish failed for " << match.ftn;
    }
  }

  RequestOk subTracksOk{.requestID = subTracks.requestID};
  co_return std::make_shared<TracksSubscription>(
      shared_from_this(),
      session,
      std::move(subTracksOk),
      subTracks.trackNamespacePrefix
  );
}

void MoqxRelay::unsubscribeTracks(const TrackNamespace& trackNamespacePrefix, SessionId session) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " nsp=" << trackNamespacePrefix;
  if (!tracksTree_.removeSubscriber(
          trackNamespacePrefix,
          session,
          TrackSubscriptionSource::SubscribeTracks
      )) {
    XLOG(DBG1) << "Tracks prefix was not subscribed by this session";
  }
}

MoqxRelay::PublishState MoqxRelay::findPublishState(const FullTrackName& ftn) {
  PublishState state;
  auto nodePtr = namespaceTree_.findNode(ftn.trackNamespace, /*createMissingNodes=*/false);

  if (!nodePtr) {
    return state;
  }

  state.nodeExists = true;

  if (const auto* publisher = nodePtr->findPublish(ftn.trackName)) {
    state.publisher = publisher->info->sessionId;
  }

  return state;
}

// === Multi-iothread subscribe helpers ===

namespace {

// The error returned when addSubscriber yields null (forwarder draining). Shared
// by every subscribe path that attaches to a live forwarder; callers wrap it with
// folly::makeUnexpected for their SubscribeResult.
SubscribeError makeAddSubscriberError(RequestID requestID) {
  return SubscribeError{requestID, SubscribeErrorCode::INTERNAL_ERROR, "failed to add subscriber"};
}

// Adds a subscriber to fwd, fires any pending NEW_GROUP_REQUEST, and maps a null
// result (forwarder draining), or a subscriber removed during the wait, to
// INTERNAL_ERROR. Shared by the subscribe paths that attach to an already-live
// forwarder. While a resume is in flight, the SUBSCRIBE_OK waits for the source's
// Largest, as a resuming REQUEST_UPDATE_OK does.
folly::coro::Task<Publisher::SubscribeResult> attachSubscriber(
    std::shared_ptr<MoQForwarder> fwd,
    SessionId subscriberId,
    SubscribeRequest subReq,
    std::shared_ptr<TrackConsumer> consumer
) {
  auto subscriber = fwd->addSubscriber(subscriberId, subReq, std::move(consumer));
  if (!subscriber) {
    XLOG(ERR) << "addSubscriber returned null (draining?) for " << fwd->fullTrackName()
              << " reqID=" << subReq.requestID;
    co_return folly::makeUnexpected(makeAddSubscriberError(subReq.requestID));
  }
  XLOG(DBG4) << "added subscriber for ftn=" << fwd->fullTrackName();
  fwd->tryProcessNewGroupRequest(subReq.params);
  // The forwarder sets joiningLocation from the publisher's reply.
  while (subscriber->forwarder) {
    auto ready = fwd->joiningLocationReady(*subscriber);
    if (!ready) {
      break;
    }
    co_await std::move(*ready);
  }
  // A PUBLISH_DONE during the wait removes the subscriber.
  if (!subscriber->forwarder) {
    co_return folly::makeUnexpected(makeAddSubscriberError(subReq.requestID));
  }
  // The SUBSCRIBE_OK reports where its joining FETCH ends.
  if (subscriber->joiningLocation) {
    subscriber->updateLargest(*subscriber->joiningLocation);
  }
  // After the wait, so a fill resolves against the source's Largest.
  if (subReq.fill) {
    subscriber->requestFill(subReq.requestID, *subReq.fill, subscriber->subscribeOk().largest);
  }
  co_return subscriber;
}

} // namespace

// Issues the upstream SUBSCRIBE on `upstream` and, on success, applies the OK to
// publisherFwd (latest/extensions/NGR), returning the resolved OK. forward must
// already be set on upstreamSubReq.
folly::coro::Task<folly::Expected<MoqxRelay::UpstreamOk, SubscribeError>>
MoqxRelay::subscribeUpstreamAndApplyOk(
    Publisher& upstream,
    folly::Executor* upstreamExec,
    SubscribeRequest upstreamSubReq,
    std::shared_ptr<TrackConsumer> upstreamConsumer,
    std::shared_ptr<MoQForwarder> publisherFwd,
    RequestID clientRequestID
) {
  auto params = upstreamSubReq.params; // copy before upstreamSubReq is moved
  const bool nextGroupStart = isNextGroupStart(upstreamSubReq.filter);
  const bool forward = upstreamSubReq.forward;
  auto subRes = co_await upstream.subscribe(std::move(upstreamSubReq), std::move(upstreamConsumer));
  if (subRes.hasError()) {
    co_return folly::makeUnexpected(SubscribeError{
        clientRequestID,
        subRes.error().errorCode,
        folly::to<std::string>("upstream subscribe failed: ", subRes.error().reasonPhrase)
    });
  }
  // Apply the OK to the forwarder; the NGR rides the outgoing SUBSCRIBE (record, don't fire).
  const auto& ok = subRes.value()->subscribeOk();
  InitialTrackState{ok.largest, ok.extensions}.applyTo(*publisherFwd);
  publisherFwd->tryProcessNewGroupRequest(params, /*fire=*/false);
  // Without a Largest, Next Group Start already starts where Next Object would.
  std::optional<PendingWiden> widen;
  if (auto start = nextGroupStart && ok.largest ? ok.largest->next() : std::nullopt) {
    widen.emplace(PendingWiden{.handle = {subRes.value(), upstreamExec}});
    // Not Next Object: drafts below 22 cannot carry it in REQUEST_UPDATE.
    widen->update.filter = LocationFilter::absoluteStart(*start);
    widen->largest.push_back(publisherFwd->addPendingLargest());
  }
  // Moving the handle shared_ptr keeps the pointee (and `ok`) alive, so reading ok.*
  // in the same initializer is well-defined.
  co_return UpstreamOk{
      {std::move(subRes.value()), upstreamExec},
      ok.requestID,
      ok.extensions,
      ok.largest,
      forward,
      ok.groupOrder,
      std::move(widen)
  };
}

// Runs on relayExec_: fulfills `pending` and caches the OK's Largest and extensions, returning a
// SubscribeError on reconnect (pending replaced) or nullopt. Shared by subscribeImpl
// and the LF path; the caller applies upstreamOk.largest (target differs per path).
std::optional<SubscribeError> MoqxRelay::completeUpstreamSubscription(
    const FullTrackName& ftn,
    UpstreamOk& upstreamOk,
    SubscriptionRegistry::PendingEntry& pending,
    RequestID clientRequestID
) {
  const auto completion = pending.complete(upstreamOk.handle, upstreamOk.requestID);
  if (completion == SubscriptionRegistry::PendingEntry::Completion::Gone) {
    XLOG(ERR) << "Subscription replaced by reconnecting publisher: " << ftn;
    return SubscribeError{
        clientRequestID,
        SubscribeErrorCode::INTERNAL_ERROR,
        "publisher reconnected during subscribe"
    };
  }
  if (completion == SubscriptionRegistry::PendingEntry::Completion::Evicted) {
    // A source that joined meanwhile took this one's place, so its OK says nothing about the track.
    upstreamOk.handle.post([](const auto& handle) { handle->unsubscribe(); });
  } else {
    registry_.setGroupOrder(ftn, upstreamOk.groupOrder);
    // After complete(): the cache does not lower a replaced subscription's Largest.
    if (cache_) {
      cache_->setTrackState(ftn, upstreamOk.largest, upstreamOk.extensions);
    }
  }
  if (upstreamOk.widen) {
    upstreamOk.widen->onLargest =
        cacheUpstreamLargestCallback(ftn, registry_.getUpstreamView(ftn)->forwarder.id());
  }
  settleEntry(ftn, upstreamOk.requestedForward);
  return std::nullopt;
}

// Runs on relayExec_. Registers the subscribe and wires the local forwarder to the
// publisher; if it's a new subscription,also installs the passive relay chain, issues the
// upstream subscribe, and completes the setup. The subscriberExec tail reads the
// returned PublisherAttachment.
folly::coro::Task<MoqxRelay::PublisherAttachment> MoqxRelay::attachNewLocalForwarderOnRelayExec(
    const SubscribeRequest& subReq,
    LocalForwarderRegistry* subscriberReg,
    folly::Executor* subscriberExec,
    std::shared_ptr<CrossExecFilter> crossExecFilter,
    bool forward,
    SessionId subscriberId,
    std::optional<RouteExclusion> exclusion,
    std::shared_ptr<TrackConsumer> consumer
) {
  // Runs on relayExec_.
  const auto& ftn = subReq.fullTrackName;
  PublisherAttachment attach;

  auto sr = co_await joinOrPrepareUpstreamSubscription(subReq, std::move(exclusion));
  if (sr.error) {
    attach.error = std::move(*sr.error);
    co_return attach; // pending dtor fires when sr is destroyed, cleaning the registry
  }
  auto* publisherExec = sr.publisherExec;
  if (!publisherExec) {
    co_return attach;
  }
  std::shared_ptr<CrossExecFilter> relayChainFilter;
  if (sr.firstSetup) {
    // Built with its downstream: a CrossExecFilter that reaches the forwarder without one
    // fails the first object, and the forwarder then drops it for the life of the track.
    auto topNView = registry_.getTopNView(ftn);
    XCHECK(topNView && topNView->chainHead) << "relay chain missing for " << ftn;
    relayChainFilter = CrossExecFilter::create(relayExec_, topNView->chainHead);
  }
  std::optional<folly::Expected<UpstreamOk, SubscribeError>> upstreamResult;
  // A failed pull's claim, which the relay resolves on publisherExec once it knows whether a
  // source that joined carries the track.
  LocalForwarderRegistry::Claim failedClaim;

  // One publisherExec sortie to setup the publisher forwarder on its exec.
  // The first subscriber transfers ownership to the local registry, installs the
  // relay chain, and subscribes upstream.  All subscribers install their channel
  // subscriber, and capture the initialState.
  auto sortie = [&](std::optional<Participant::OnExecutor> upstream) -> folly::coro::Task<void> {
    std::shared_ptr<MoQForwarder> publisherFwd;
    const char* failure = nullptr;
    if (sr.firstSetup) {
      if (localRegistry().getIfReady(ftn)) {
        // A PUBLISH here raced a SUBSCRIBE from another thread.
        // TODO: join the publisher forwarder instead of failing the SUBSCRIBE.
        failure = kPublisherReplacedReason;
      } else {
        publisherFwd = std::move(sr.firstSetup->publisherForwarder);
      }
    } else {
      // Could be displaced by a reconnecting publisher, or the publisher could have gone away
      publisherFwd = localRegistry().getIfReady(ftn);
      if (!publisherFwd) {
        failure = "publisher forwarder gone";
      }
    }
    if (failure) {
      XLOG(ERR) << failure << " during subscribe setup: " << ftn;
      attach.error = folly::makeUnexpected(
          SubscribeError{subReq.requestID, SubscribeErrorCode::INTERNAL_ERROR, failure}
      );
      co_return;
    }
    attach.publisherRef =
        ForwarderRef::remote(publisherFwd, folly::getKeepAliveToken(publisherExec));

    LocalForwarderRegistry::Claim publisherClaim;
    if (sr.firstSetup) {
      auto parked = installPublisherForwarder(
          ftn,
          publisherFwd,
          InstallKind::FromSubscribe,
          sr.firstSetup->active
      );
      publisherClaim = std::move(parked.claim);
    }

    // The subscriber's own entry on publisherFwd: directPublisherSub or the channel.
    std::shared_ptr<MoQForwarder::Subscriber> newSub;
    if (&localRegistry() == subscriberReg) {
      // This thread's entry holds publisherFwd, and joining FETCHes resolve against it.
      attach.directPublisherSub = publisherFwd->addSubscriber(subscriberId, subReq, consumer);
      if (!attach.directPublisherSub) {
        attach.error = folly::makeUnexpected(makeAddSubscriberError(subReq.requestID));
        co_return;
      }
      newSub = attach.directPublisherSub;
    } else {
      auto cbs = buildLocalToPublisherCallbacks(
          subscriberReg,
          ftn,
          ChannelSubscriber(publisherFwd, publisherExec),
          subscriberExec,
          makeFillHandler()
      );
      attach.finalCallback = cbs.finalCallback;

      newSub = installChannelSubscriber(
          *cbs.channelCb,
          *publisherFwd,
          subscriberReg->channelId(),
          forward,
          crossExecFilter
      );
      if (!newSub) {
        attach.error = folly::makeUnexpected(makeAddSubscriberError(subReq.requestID));
        co_return;
      }
    }

    if (sr.firstSetup) {
      auto& setup = *sr.firstSetup;
      // Passive relay chain (top-N/termination/cache): forward=true so it observes every
      // object, passive=true so it doesn't count as a forwarding subscriber or in the
      // onEmpty quorum (the publisher's onEmpty still fires when the last real sub leaves).
      publisherFwd->addSubscriber(
          relayChannelId_,
          /*forward=*/true,
          relayChainFilter,
          /*passive=*/true
      );
      attach.ownsRelayChain = true;
      attach.active = setup.active;
      setup.upstreamSubReq.forward = forward || setup.active;
      upstreamResult = co_await subscribeUpstreamAndApplyOk(
          upstream->publisher(),
          publisherExec,
          std::move(setup.upstreamSubReq),
          std::move(setup.upstreamConsumer),
          publisherFwd,
          setup.clientRequestID
      );
      if (upstreamResult->hasValue()) {
        const auto& ok = upstreamResult->value();
        InitialTrackState initial{ok.largest, ok.extensions};
        if (attach.directPublisherSub) {
          // markReady() wakes a pipelined joining FETCH, which resolves against this subscriber.
          initial.applyTo(*attach.directPublisherSub);
        }
        publisherClaim.markReady(initial);
      } else {
        failedClaim = std::move(publisherClaim);
      }
    }
    // A later subscriber can resume the publisher. The forwarder raises newSub's
    // joiningLocation when it applies the publisher's reply. The first setup has nothing to
    // resume, and its Largest comes from upstream's SUBSCRIBE_OK.
    if (!sr.firstSetup) {
      while (newSub->forwarder) {
        auto ready = publisherFwd->joiningLocationReady(*newSub);
        if (!ready) {
          break;
        }
        co_await std::move(*ready);
      }
      // A PUBLISH_DONE during the wait removes the subscriber.
      if (!newSub->forwarder) {
        attach.error = folly::makeUnexpected(makeAddSubscriberError(subReq.requestID));
        co_return;
      }
    }
    // Capture largest/extensions on publisherExec to seed the local forwarder. Captured but
    // ignored when the firstSetup returned an error.
    attach.initial = InitialTrackState::capture(*publisherFwd);
    // The subscriber received the objects past this Largest live, so its SUBSCRIBE_OK and
    // fill end here.
    if (upstreamResult && upstreamResult->hasValue()) {
      attach.joiningLargest = upstreamResult->value().largest;
    } else {
      // A subscriber that does not forward does not have a joiningLocation.
      attach.joiningLargest =
          newSub->joiningLocation ? newSub->joiningLocation : newSub->subscribeOk().largest;
    }
  };
  if (sr.firstSetup) {
    XDCHECK_EQ(sr.firstSetup->upstream.info->executor, publisherExec);
    co_await sr.firstSetup->upstream.runOnExecutor([&](Participant::OnExecutor upstream) {
      return sortie(std::move(upstream));
    });
  } else {
    co_await folly::coro::co_withExecutor(
        folly::getKeepAliveToken(publisherExec),
        sortie(std::nullopt)
    );
  }
  // Back on relayExec_.

  if (attach.error) {
    co_return attach; // subsequent resolve failed in the sortie
  }
  if (!sr.firstSetup) {
    co_return attach; // subsequent subscriber: wired to the live publisher, done
  }

  auto& setup = *sr.firstSetup;
  if (upstreamResult->hasError()) {
    auto splice = registry_.getSpliceView(ftn);
    const bool kept = splice && setup.pending.fail();
    // Marked ready before settling, because keepRootWhenEmpty() looks the forwarder up there.
    co_await folly::coro::co_withExecutor(
        folly::getKeepAliveToken(publisherExec),
        folly::coro::co_invoke([&]() -> folly::coro::Task<void> {
          if (kept && failedClaim) {
            failedClaim.markReady(InitialTrackState::capture(*failedClaim.forwarder()));
          }
          failedClaim = LocalForwarderRegistry::Claim{};
          co_return;
        })
    );
    if (kept) {
      settleWithoutFirstSource(ftn, splice->splice, forward || setup.active);
    } else {
      attach.error = folly::makeUnexpected(std::move(upstreamResult->error()));
    }
    co_return attach;
  }
  auto upstreamOk = std::move(upstreamResult->value());

  if (auto err =
          completeUpstreamSubscription(ftn, upstreamOk, setup.pending, setup.clientRequestID)) {
    // Reconnect race: matches prior behavior — no channel-sub teardown here; the tail
    // drains localFwd, and the replaced registry entry already owns the publisher.
    attach.error = folly::makeUnexpected(std::move(*err));
    co_return attach;
  }
  attach.widen = std::move(upstreamOk.widen);
  if (setup.active) {
    logActiveTrack(ftn);
  }
  co_return attach;
}

// Runs on relayExec_: registry lookup + FirstSubscriber setup. Defers the upstream
// subscribe to attachNewLocalForwarderOnRelayExec (issued from its publisherExec sortie,
// after the channel subs are installed); returns firstSetup for it to complete.
folly::coro::Task<MoqxRelay::StatefulSubscribeResult> MoqxRelay::joinOrPrepareUpstreamSubscription(
    SubscribeRequest subReq,
    std::optional<RouteExclusion> exclusion
) {
  const auto& ftn = subReq.fullTrackName;

  if (!registry_.exists(ftn) && peering_ && peering_->peersPending() &&
      !findUpstreamPublisher(ftn.trackNamespace, exclusion)) {
    co_await peering_->waitForPeers([&] {
      return findUpstreamPublisher(ftn.trackNamespace, exclusion) != nullptr;
    });
  }

  // upstream is set by the factory for the first subscriber that needs to go upstream.
  std::optional<Participant> upstream;
  const bool active = isActiveTrack(ftn);
  auto firstOrSubsequent = registry_.getOrCreateFromSubscribe(
      ftn,
      // installPublisherForwarder puts the real chain on the forwarder's own exec instead;
      // a relay-direct callback would run there and touch registry_ off relayExec_.
      std::shared_ptr<MoQForwarder::Callback>(nullptr),
      [this, &ftn](std::shared_ptr<MoQForwarder> f) { return buildFilterChain(ftn, std::move(f)); },
      [this, &ftn, &upstream, &exclusion](const std::shared_ptr<MoQForwarder>& f
      ) -> std::optional<SubscriptionRegistry::FirstSource> {
        upstream = resolvePublisher(ftn.trackNamespace, exclusion.value_or(RouteExclusion{}));
        if (!upstream) {
          return std::nullopt;
        }
        return SubscriptionRegistry::FirstSource{
            makeForwarderRef(f, upstream->info->executor),
            *upstream
        };
      },
      /*largest=*/std::nullopt,
      active
  );

  if (std::get_if<SubscriptionRegistry::NoPublisher>(&firstOrSubsequent)) {
    co_return StatefulSubscribeResult{
        nullptr,
        folly::makeUnexpected(SubscribeError{
            subReq.requestID,
            SubscribeErrorCode::DOES_NOT_EXIST,
            "no such namespace or track"
        }),
        std::nullopt
    };
  }

  if (auto* first = std::get_if<SubscriptionRegistry::FirstSubscriber>(&firstOrSubsequent)) {
    const auto clientRequestID = subReq.requestID;
    // forward updated to its real value in attachNewLocalForwarderOnRelayExec.
    SubscribeRequest upstreamSubReq =
        makeUpstreamSubReq(subReq, /*forward=*/false, *upstream->info, upstreamPriority_);

    // first->consumer is the publisher forwarder (lives on publisherExec == upstream's
    // executor). No cross-exec wrapping — upstream delivers on that executor directly.
    auto upstreamConsumer = spliceRoot(ftn, first->consumer, upstream->info->executor);
    StatefulSubscribeResult result{upstream->info->executor, std::nullopt, std::nullopt};
    result.firstSetup.emplace(StatefulSubscribeResult::FirstSubscriberSetup{
        first->forwarder,
        *upstream,
        std::move(upstreamSubReq),
        std::move(upstreamConsumer),
        std::move(first->pending),
        clientRequestID,
        active
    });
    co_return result;

  } else {
    // Wait for the first subscriber to complete setup
    auto sub = co_await std::get<folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>>(
        std::move(firstOrSubsequent)
    );
    if (excludedFromSubscription(exclusion, ftn)) {
      co_return StatefulSubscribeResult{
          nullptr,
          folly::makeUnexpected(SubscribeError{
              subReq.requestID,
              SubscribeErrorCode::DOES_NOT_EXIST,
              "track is served through the requester"
          }),
          std::nullopt
      };
    }
    auto upstreamView = registry_.getUpstreamView(ftn);
    auto* publisherExec = upstreamView ? upstreamView->publisherExec : nullptr;
    // Return the publisherExec to the subscriber thread to complete setup.
    co_return StatefulSubscribeResult{publisherExec, std::nullopt, std::nullopt};
  }
}

// Multi-iothread subscribe: subscriber-thread orchestrator.
// Dispatches attachNewLocalForwarderOnRelayExec to relayExec_, then on the subscriber thread
// creates a local forwarder, wires a channel subscriber, and returns.
folly::coro::Task<Publisher::SubscribeResult> MoqxRelay::subscribeFromSubscriberExec(
    SubscribeRequest subReq,
    std::shared_ptr<TrackConsumer> consumer,
    ParticipantInfo subscriber
) {
  const auto& ftn = subReq.fullTrackName;
  auto* localReg = &localRegistry();
  auto* subscriberExec = subscriber.executor;
  const auto exclusion = subscriber.routing.exclusion;

  // Park before claiming this thread's forwarder, so a later SUBSCRIBE for the same
  // ftn is never bound to our timeout. The gate keeps the relayExec_ hop off the
  // common path: a ready local forwarder means a publisher already resolved.
  if (auto rendezvousTimeout = takeRendezvousTimeout(subReq, subscriber.version);
      rendezvousTimeout && !localReg->getIfReady(ftn)) {
    if (auto rendezvousErr = co_await folly::coro::co_withExecutor(
            folly::getKeepAliveToken(relayExec_),
            rendezvousWithPublisherOrTimeout(subReq, *rendezvousTimeout)
        )) {
      co_return folly::makeUnexpected(std::move(*rendezvousErr));
    }
  }

  // Check a cluster peer's exclusion on relayExec_ before it joins this thread's forwarder.
  // A peer that joins a ready forwarder does not visit relayExec_ and could receive its own
  // data. A peer that claims the forwarder and is then refused would fail its waiters.
  if (exclusion && co_await folly::coro::co_withExecutor(
                       folly::getKeepAliveToken(relayExec_),
                       refusedByExclusion(*exclusion, ftn)
                   )) {
    co_return folly::makeUnexpected(SubscribeError{
        subReq.requestID,
        SubscribeErrorCode::DOES_NOT_EXIST,
        "track is served through the requester"
    });
  }

  // Join before the relay hop: serializes same-iothread races.
  auto joined = localReg->join(ftn, [&] { return std::make_shared<MoQForwarder>(ftn); });

  consumer =
      wrapWithTrackStats(trackStats_, ftn, std::move(consumer), stats::TrackDirection::Egress);

  // Another setup is running on this thread, so wait for it to complete.  It's possible that
  // the first setup failed and another pending setup has been started, so loop until the entry
  // is ready, or fails.  This loop should terminate assuming the subscription gets established.
  while (auto* pending = std::get_if<LocalForwarderRegistry::Pending>(&joined)) {
    co_await folly::coro::co_awaitTry(std::move(pending->ready));
    auto state = localReg->lookup(ftn);
    if (auto* ready = std::get_if<LocalForwarderRegistry::Ready>(&state)) {
      joined = std::move(*ready);
    } else if (auto* reclaimed = std::get_if<LocalForwarderRegistry::Pending>(&state)) {
      joined = std::move(*reclaimed);
    } else {
      co_return folly::makeUnexpected(SubscribeError{
          subReq.requestID,
          SubscribeErrorCode::INTERNAL_ERROR,
          "local forwarder setup failed"
      });
    }
  }

  if (auto* ready = std::get_if<LocalForwarderRegistry::Ready>(&joined)) {
    auto& readyFwd = *ready->forwarder;
    if (auto err = checkRangeNotInPast(readyFwd, subReq, subscriber.version)) {
      co_return folly::makeUnexpected(std::move(*err));
    }
    co_return co_await attachSubscriber(
        std::move(ready->forwarder),
        subscriber.sessionId,
        std::move(subReq),
        std::move(consumer)
    );
  }

  // This thread owns setup. The claim stays open until the tail, so same-thread attachers
  // wait on it also. The Claim destructor will clear the entry and wake subscribers
  // waiting for it unless markReady() is called.
  auto claim = std::move(std::get<LocalForwarderRegistry::Claim>(joined));
  auto localFwd = claim.forwarder();

  // Install PendingForwarderCallback first so forwardChanged/newGroupRequested/onEmpty
  // events during setup are captured for replay.
  auto pendingCb = std::make_shared<PendingForwarderCallback>(localReg, ftn, makeFillHandler());
  localFwd->setCallback(pendingCb);

  // deepCopyPayload=true (default): each subscriber thread owns its IOBuf chain,
  // avoiding cross-thread contention on the shared atomic refcount.
  auto crossExecFilter = CrossExecFilter::create(subscriberExec, localFwd);

  // addSubscriber before the relay hop: numForwardingSubscribers() must be correct
  // when the channel subscriber is added on publisherExec, so forward flag is right from the start.
  auto sub = localFwd->addSubscriber(subscriber.sessionId, subReq, consumer);
  if (!sub) {
    co_return folly::makeUnexpected(makeAddSubscriberError(subReq.requestID));
  }
  bool forward = (localFwd->numForwardingSubscribers() > 0);

  // Relay phase: register + wire (+ maybe first-subscriber upstream subscribe) on relayExec_,
  // returning what the tail needs instead of mutating across the suspend.
  auto attach = co_await folly::coro::co_withExecutor(
      folly::getKeepAliveToken(relayExec_),
      attachNewLocalForwarderOnRelayExec(
          subReq,
          localReg,
          subscriberExec,
          crossExecFilter,
          forward,
          subscriber.sessionId,
          exclusion,
          std::move(consumer)
      )
  );

  // Back on subscriberExec.

  if (attach.directPublisherSub && (pendingCb->sawOnEmpty_ || attach.error)) {
    attach.directPublisherSub->unsubscribe();
  }

  if (pendingCb->sawOnEmpty_) {
    // All subscribers left during setup (localReg entry already removed by
    // PendingForwarderCallback::onEmpty). Drop the channel sub(s); the registry entry +
    // upstream sub remain, so a later subscribe takes the SubsequentSubscriber path.
    // An active track keeps its relay chain, so the cache keeps filling.
    const bool dropRelayChain = attach.ownsRelayChain && (!attach.active || attach.error);
    // The upstream subscription outlives this subscriber, so later ones need the widen.
    if (attach.widen) {
      std::move(*attach.widen).launch();
    }
    teardownLocalForwarderOnFailure(
        attach.publisherRef,
        localReg->channelId(),
        dropRelayChain ? std::optional(relayChannelId_) : std::nullopt
    );
    if (attach.active && attach.error) {
      endReplacedTrack(attach.publisherRef);
    }
    co_return folly::makeUnexpected(SubscribeError{
        subReq.requestID,
        SubscribeErrorCode::INTERNAL_ERROR,
        "all subscribers cancelled during setup"
    });
  }

  if (attach.error) {
    teardownLocalForwarderOnFailure(
        attach.publisherRef,
        localReg->channelId(),
        attach.ownsRelayChain ? std::optional(relayChannelId_) : std::nullopt,
        localFwd,
        attach.error->error().reasonPhrase
    );
    // An active track's forwarder outlives its subscribers, so a failed pull has to end it.
    if (attach.active) {
      endReplacedTrack(attach.publisherRef);
    }
    co_return std::move(*attach.error);
  }

  claim.setInitialState(attach.initial);
  if (attach.widen && !attach.directPublisherSub) {
    // Same-thread subscribers attach to localFwd, so they wait here.
    attach.widen->largest.push_back(localFwd->addPendingLargest());
  }
  if (attach.directPublisherSub) {
    // localFwd has no source, so this does not send PUBLISH_DONE, and markReady() is a no-op.
    sub->unsubscribe();
    sub = std::move(attach.directPublisherSub);
  } else {
    replayPendingFowarderEvents(localFwd.get(), attach.finalCallback, *pendingCb, forward);
  }
  // Also on the subscriber, so a post-SUBSCRIBE_OK joining fetch resolves.
  if (attach.joiningLargest) {
    sub->updateLargest(*attach.joiningLargest);
  }
  if (attach.widen) {
    std::move(*attach.widen).launch();
  }
  if (auto* fwd = sub->forwarder) {
    fwd->tryProcessNewGroupRequest(subReq.params);
  }
  claim.markReady();
  if (subReq.fill) {
    sub->requestFill(subReq.requestID, *subReq.fill, attach.joiningLargest);
  }
  co_return sub;
}

// === End multi-iothread subscribe helpers ===

folly::coro::Task<Publisher::SubscribeResult>
MoqxRelay::subscribe(SubscribeRequest subReq, std::shared_ptr<TrackConsumer> consumer) {
  return subscribeImpl(std::move(subReq), std::move(consumer));
}

folly::coro::Task<Publisher::SubscribeResult>
MoqxRelay::subscribeImpl(SubscribeRequest subReq, std::shared_ptr<TrackConsumer> consumer) {
  XDCHECK(onRelayExec());
  const auto requesterInfo = requestParticipant().info;
  const ParticipantInfo& requester = *requesterInfo;
  maybeSetSessionExec(requester);
  // A copy: subReq moves upstream before the cache and registry use the name.
  const auto ftn = subReq.fullTrackName;

  if (ftn.trackNamespace.empty() && !emptyNamespaceAllowed(requester)) {
    co_return folly::makeUnexpected(
        SubscribeError({subReq.requestID, SubscribeErrorCode::DOES_NOT_EXIST, "namespace required"})
    );
  }

  // Resolve (or wait out our own rendezvous) before ever committing a
  // FirstSubscriber/SubsequentSubscriber entry, so a concurrent SUBSCRIBE for the
  // same ftn is never bound to our RENDEZVOUS_TIMEOUT.
  if (auto rendezvousTimeout = takeRendezvousTimeout(subReq, requester.version)) {
    if (auto rendezvousErr =
            co_await rendezvousWithPublisherOrTimeout(subReq, *rendezvousTimeout)) {
      co_return folly::makeUnexpected(std::move(*rendezvousErr));
    }
  }

  // TOCTOU fix: if we might be the first subscriber, wait for the upstream
  // connection before branching. A concurrent coroutine may emplace the entry
  // while we are suspended, so we re-check inside getOrCreateFromSubscribe.
  const auto exclusion = requester.routing.exclusion;
  if (!registry_.exists(ftn) && peering_ && peering_->peersPending() &&
      !findUpstreamPublisher(ftn.trackNamespace, exclusion)) {
    co_await peering_->waitForPeers([&] {
      return findUpstreamPublisher(ftn.trackNamespace, exclusion) != nullptr;
    });
  }

  consumer =
      wrapWithTrackStats(trackStats_, ftn, std::move(consumer), stats::TrackDirection::Egress);

  // upstream is set by the factory for the first subscriber that needs to go upstream.
  std::optional<Participant> upstream;
  const bool active = isActiveTrack(ftn);
  auto firstOrSubsequent = registry_.getOrCreateFromSubscribe(
      ftn,
      shared_from_this(),
      [this, &ftn](std::shared_ptr<MoQForwarder> f) { return buildFilterChain(ftn, std::move(f)); },
      [this, &ftn, &upstream, &exclusion](const std::shared_ptr<MoQForwarder>& f
      ) -> std::optional<SubscriptionRegistry::FirstSource> {
        upstream = resolvePublisher(ftn.trackNamespace, exclusion.value_or(RouteExclusion{}));
        if (!upstream) {
          return std::nullopt;
        }
        return SubscriptionRegistry::FirstSource{
            makeForwarderRef(f, upstream->info->executor),
            *upstream
        };
      },
      /*largest=*/std::nullopt,
      active
  );

  if (std::get_if<SubscriptionRegistry::NoPublisher>(&firstOrSubsequent)) {
    co_return folly::makeUnexpected(SubscribeError(
        {subReq.requestID, SubscribeErrorCode::DOES_NOT_EXIST, "no such namespace or track"}
    ));
  }

  if (auto* first = std::get_if<SubscriptionRegistry::FirstSubscriber>(&firstOrSubsequent)) {
    auto upstreamPublisher = upstream->publisher;

    auto upstreamConsumer = spliceRoot(ftn, first->consumer, relayExec());
    // Add subscriber first (with the client's original request) in case objects
    // arrive before subscribe OK.
    auto subscriber =
        first->forwarder->addSubscriber(requester.sessionId, subReq, std::move(consumer));
    if (!subscriber) {
      XLOG(ERR) << "addSubscriber returned null (draining?) for " << ftn
                << " reqID=" << subReq.requestID;
      co_return folly::makeUnexpected(makeAddSubscriberError(subReq.requestID));
    }
    XLOG(DBG4) << "added subscriber for ftn=" << ftn;

    // Subscribe upstream with forward set only while we have forwarding
    // subscribers, so an idle relay doesn't pull data it won't deliver.
    const auto clientRequestID = subReq.requestID;
    const auto fill = subReq.fill;
    subReq = makeUpstreamSubReq(
        std::move(subReq),
        first->forwarder->numForwardingSubscribers() > 0 || active,
        *upstream->info,
        upstreamPriority_
    );

    // Upstream subscribe + apply OK to the forwarder (NGR recorded without firing).
    // pending destructor fires on the error path.
    auto okOrErr = co_await subscribeUpstreamAndApplyOk(
        *upstreamPublisher,
        upstream->info->executor,
        std::move(subReq),
        std::move(upstreamConsumer),
        first->forwarder,
        clientRequestID
    );
    if (okOrErr.hasError()) {
      auto splice = registry_.getSpliceView(ftn);
      if (!splice || !first->pending.fail()) {
        co_return folly::makeUnexpected(std::move(okOrErr.error()));
      }
      settleWithoutFirstSource(
          ftn,
          splice->splice,
          first->forwarder->numForwardingSubscribers() > 0 || active
      );
      if (fill) {
        subscriber->requestFill(clientRequestID, *fill, first->forwarder->largest());
      }
      co_return subscriber;
    }
    auto& ok = okOrErr.value();
    InitialTrackState{ok.largest, ok.extensions}.applyTo(*subscriber);
    if (auto err = completeUpstreamSubscription(ftn, ok, first->pending, clientRequestID)) {
      co_return folly::makeUnexpected(std::move(*err));
    }
    if (ok.widen) {
      std::move(*ok.widen).launch();
    }
    if (active) {
      logActiveTrack(ftn);
    }
    // Objects past upstream's Largest reached this subscriber live during the co_await,
    // so the fill uses upstream's Largest.
    if (fill) {
      subscriber->requestFill(clientRequestID, *fill, ok.largest);
    }
    co_return subscriber;

  } else {
    auto sub = co_await std::get<folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>>(
        std::move(firstOrSubsequent)
    );
    if (excludedFromSubscription(exclusion, ftn)) {
      co_return folly::makeUnexpected(SubscribeError(
          {subReq.requestID,
           SubscribeErrorCode::DOES_NOT_EXIST,
           "track is served through the requester"}
      ));
    }
    // LocalPublishFilter routes LF-mode subscribes to subscribeFromSubscriberExec, so
    // the entry's ref is owned here.
    auto forwarder = sub.forwarder.getIfOwned();
    XCHECK(forwarder) << "subscribeImpl reached with a remote forwarder ref";
    if (auto err = checkRangeNotInPast(*forwarder, subReq, requester.version)) {
      co_return folly::makeUnexpected(std::move(*err));
    }
    co_return co_await attachSubscriber(
        std::move(forwarder),
        requester.sessionId,
        std::move(subReq),
        std::move(consumer)
    );
  }
}

folly::coro::Task<Publisher::FetchResult>
MoqxRelay::fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) {
  return fetchImpl(std::move(fetch), std::move(consumer));
}

namespace {
TrackStatusOk buildTrackStatusOk(MoQForwarder& fwd, const TrackStatus& req) {
  TrackStatusOk ok;
  ok.requestID = req.requestID;
  ok.groupOrder = fwd.groupOrder();
  ok.trackProperties.insertMutableExtension(
      Extension{kPublisherGroupOrderExtensionType, folly::to_underlying(fwd.groupOrder())}
  );
  ok.largest = fwd.largest();
  return ok;
}
} // namespace

std::optional<Publisher::TrackStatusResult>
MoqxRelay::trackStatusOnSubscriberExec(const TrackStatus& req) {
  if (req.fullTrackName.trackNamespace.empty()) {
    return std::nullopt;
  }
  auto* localReg = tlForwarders_.get();
  auto localFwd = localReg ? localReg->getIfReady(req.fullTrackName) : nullptr;
  if (!localFwd || localFwd->numForwardingSubscribers() == 0) {
    return std::nullopt;
  }
  return Publisher::TrackStatusResult(buildTrackStatusOk(*localFwd, req));
}

folly::Expected<folly::SemiFuture<folly::Unit>, FetchError>
MoqxRelay::resolveJoiningFetchOnSubscriberExec(Fetch& fetch, const ParticipantInfo& subscriber) {
  auto [standalone, joining] = fetchType(fetch);
  if (!joining) {
    return folly::makeSemiFuture();
  }
  // A draft 22 FETCH carries no Fetch Type, so it always parses as standalone.
  XCHECK(!useFillFetch(subscriber.version)) << "joining FETCH under a draft 22 session";
  // All of a session's subscriptions are on its thread's forwarders.
  auto* localReg = tlForwarders_.get();
  auto state = localReg ? localReg->lookup(fetch.fullTrackName) : LocalForwarderRegistry::State{};
  if (auto* pending = std::get_if<LocalForwarderRegistry::Pending>(&state)) {
    return std::move(pending->ready);
  }
  auto* ready = std::get_if<LocalForwarderRegistry::Ready>(&state);
  if (!ready) {
    return folly::makeUnexpected(FetchError{
        fetch.requestID,
        FetchErrorCode::DOES_NOT_EXIST,
        "No subscription for joining fetch"
    });
  }
  // A pending resume can raise the subscriber's joiningLocation.
  if (auto largest = ready->forwarder->largestReady()) {
    return std::move(*largest);
  }
  auto res = ready->forwarder->resolveJoiningFetch(subscriber.sessionId, *joining);
  if (res.hasError()) {
    return folly::makeUnexpected(std::move(res.error()));
  }
  fetch.args = StandaloneFetch(res.value().start, res.value().end);
  return folly::makeSemiFuture();
}

folly::coro::Task<Publisher::FetchResult>
MoqxRelay::fetchImpl(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) {
  XDCHECK(onRelayExec());
  const auto subscriberInfo = requestParticipant().info;
  const ParticipantInfo& subscriber = *subscriberInfo;

  if (fetch.fullTrackName.trackNamespace.empty() && !emptyNamespaceAllowed(subscriber)) {
    co_return folly::makeUnexpected(
        FetchError({fetch.requestID, FetchErrorCode::DOES_NOT_EXIST, "namespace required"})
    );
  }

  auto [standalone, joining] = fetchType(fetch);
  // A draft 22 FETCH carries no Fetch Type, so it always parses as standalone.
  XCHECK(!joining || !useFillFetch(subscriber.version)) << "joining FETCH under a draft 22 session";
  // LF mode resolves joining fetches on the subscriber exec.
  if (joining && mode() != Mode::LocalForwarder) {
    auto fetchView = registry_.getFetchView(fetch.fullTrackName);
    if (!fetchView) {
      XLOG(ERR) << "No subscription for joining fetch";
      co_return folly::makeUnexpected(FetchError(
          {fetch.requestID, FetchErrorCode::DOES_NOT_EXIST, "No subscription for joining fetch"}
      ));
    } else if (fetchView->isReady) {
      // Non-LF only (guarded above): the entry's ref is owned here.
      auto forwarder = fetchView->forwarder.getIfOwned();
      XCHECK(forwarder) << "joining fetch against a remote-owned entry";
      // A pending resume can raise the subscriber's joiningLocation.
      while (auto largest = forwarder->largestReady()) {
        co_await std::move(*largest);
      }
      auto res = forwarder->resolveJoiningFetch(subscriber.sessionId, *joining);
      if (res.hasError()) {
        co_return folly::makeUnexpected(res.error());
      }
      fetch.args = StandaloneFetch(res.value().start, res.value().end);
      joining = nullptr;
    } else {
      // Upstream is resolving the subscribe; let MoQSession resolve the
      // request ID by track name to avoid a cross-executor data race.
      joining->joiningRequestID = std::nullopt;
    }
  }

  // Prefer an exact-track upstream (from publish/subscribe) over a broader
  // namespace-level publisher, matching subscribeImpl's resolution order.
  auto fetchView = registry_.getFetchView(fetch.fullTrackName);
  const auto exclusion = subscriber.routing.exclusion;
  std::shared_ptr<Publisher> upstreamPublisher;
  // A fetch does not join the subscription, so an excluded source falls back to routing.
  if (fetchView && !excludedFromSubscription(exclusion, fetch.fullTrackName)) {
    upstreamPublisher = fetchView->publisher;
  } else {
    upstreamPublisher = findUpstreamPublisher(fetch.fullTrackName.trackNamespace, exclusion);
    if (!upstreamPublisher && peering_ && peering_->peersPending()) {
      co_await peering_->waitForPeers([&] {
        upstreamPublisher = findUpstreamPublisher(fetch.fullTrackName.trackNamespace, exclusion);
        return upstreamPublisher != nullptr;
      });
    }
  }
  if (!upstreamPublisher) {
    co_return folly::makeUnexpected(
        FetchError({fetch.requestID, FetchErrorCode::DOES_NOT_EXIST, "no upstream for fetch"})
    );
  }
  // A live track's Largest Object is the forwarder's; the cache can lag behind it.
  if (standalone && fetchView && fetchView->isReady && fetchView->forwarder &&
      !excludedFromSubscription(exclusion, fetch.fullTrackName)) {
    auto largest = co_await fetchView->forwarder.co_with([](MoQForwarder& forwarder) {
      return forwarder.largest();
    });
    if (largest && *largest && **largest < standalone->start) {
      co_return folly::makeUnexpected(FetchError(
          {fetch.requestID, FetchErrorCode::INVALID_RANGE, "Fetch starts after the Largest Object"}
      ));
    }
  }
  fetch.priority = upstreamPriority_;
  // A view row keeps no cache of its own, so the cache and upstream see the track's own name.
  fetch.fullTrackName = wireName(fetch.fullTrackName);

  if (!cache_ || joining) {
    // We can't use the cache on an unresolved joining fetch - we don't know
    // which objects are being requested.  However, once we have that resolved,
    // we SHOULD be able to serve from cache.
    if (standalone) {
      XLOG(DBG1) << "Upstream fetch {" << standalone->start.group << "," << standalone->start.object
                 << "}.." << standalone->end.group << "," << standalone->end.object << "}";
    }
    co_return co_await upstreamPublisher->fetch(std::move(fetch), std::move(consumer));
  }
  co_return co_await cache_
      ->fetch(std::move(fetch), std::move(consumer), std::move(upstreamPublisher));
}

folly::coro::Task<std::optional<TrackStatusOk>>
MoqxRelay::readPublisherForwarderStatus(TrackStatus req) {
  auto* localReg = tlForwarders_.get();
  auto forwarder = localReg ? localReg->getIfReady(req.fullTrackName) : nullptr;
  if (!forwarder || forwarder->numForwardingSubscribers() == 0) {
    co_return std::nullopt;
  }
  co_return buildTrackStatusOk(*forwarder, req);
}

folly::coro::Task<Publisher::TrackStatusResult> MoqxRelay::trackStatus(TrackStatus trackStatus) {
  return trackStatusImpl(std::move(trackStatus));
}

folly::coro::Task<Publisher::TrackStatusResult> MoqxRelay::trackStatusImpl(TrackStatus trackStatus
) {
  XDCHECK(onRelayExec());
  XLOG(DBG1) << __func__ << " ftn=" << trackStatus.fullTrackName;

  const auto requesterInfo = requestParticipant().info;

  const ParticipantInfo& requester = *requesterInfo;

  if (trackStatus.fullTrackName.trackNamespace.empty() && !emptyNamespaceAllowed(requester)) {
    co_return folly::makeUnexpected(TrackStatusError(
        {trackStatus.requestID, TrackStatusErrorCode::DOES_NOT_EXIST, "namespace required"}
    ));
  }

  auto upstreamView = registry_.getUpstreamView(trackStatus.fullTrackName);
  // Active subscription: answer from the publisher forwarder's state instead of going upstream.
  std::optional<TrackStatusOk> trackStatusOk;
  if (mode() == Mode::LocalForwarder) {
    // LF mode never touches registry->forwarder; read it via tlForwarders_ on the publisher exec.
    if (upstreamView && upstreamView->publisherExec) {
      trackStatusOk = co_await folly::coro::co_withExecutor(
          folly::getKeepAliveToken(upstreamView->publisherExec),
          readPublisherForwarderStatus(trackStatus)
      );
    }
  } else if (upstreamView) {
    // Non-LF: relayExec_ (or the single thread) owns the sole forwarder; read it inline.
    auto forwarder = upstreamView->forwarder.getIfOwned();
    if (forwarder && forwarder->numForwardingSubscribers() > 0) {
      trackStatusOk = buildTrackStatusOk(*forwarder, trackStatus);
    }
  }
  if (trackStatusOk) {
    XLOG(DBG1) << "Returning local track status for " << trackStatus.fullTrackName;
    co_return std::move(*trackStatusOk);
  }
  // No active subscription — fall through to the upstream path.
  {
    // No active subscription — try registry publisher first, then namespace tree
    const auto exclusion = requester.routing.exclusion;
    std::shared_ptr<Publisher> upstreamPublisher;
    if (upstreamView && !excludedFromSubscription(exclusion, trackStatus.fullTrackName)) {
      upstreamPublisher = upstreamView->publisher;
    } else {
      const auto& ns = trackStatus.fullTrackName.trackNamespace;
      upstreamPublisher = findUpstreamPublisher(ns, exclusion);
      if (!upstreamPublisher && peering_ && peering_->peersPending()) {
        co_await peering_->waitForPeers([&] {
          upstreamPublisher = findUpstreamPublisher(ns, exclusion);
          return upstreamPublisher != nullptr;
        });
      }
    }
    if (!upstreamPublisher) {
      XLOG(DBG1) << "No upstream for track: " << trackStatus.fullTrackName;
      co_return folly::makeUnexpected(TrackStatusError{
          trackStatus.requestID,
          TrackStatusErrorCode::DOES_NOT_EXIST,
          "no such namespace or track"
      });
    }
    trackStatus.fullTrackName = wireName(trackStatus.fullTrackName);
    auto result = co_await upstreamPublisher->trackStatus(std::move(trackStatus));

    if (result.hasError()) {
      XLOG(DBG1) << "Upstream trackStatus failed: " << result.error().reasonPhrase;
    } else {
      XLOG(DBG1) << "Upstream trackStatus succeeded";
    }
    co_return result;
  }
}

void MoqxRelay::onEmpty(MoQForwarder* forwarder) {
  onEmptyImpl(forwarder->fullTrackName(), forwarder);
}

void MoqxRelay::onEmptyImpl(const FullTrackName& ftn, const MoQForwarder* source) {
  XDCHECK(onRelayExec());
  auto upstreamView = registry_.getUpstreamView(ftn);
  // A replaced publication can empty after another has taken its name.
  if (!upstreamView || !upstreamView->forwarder.refersTo(source)) {
    return;
  }

  if (!upstreamView->upstreamLive) {
    XLOG(DBG1) << "Publisher terminated for " << ftn;
    registry_.remove(ftn);
    return;
  }

  // Fires after every subgroup while an active track has no subscriber, so no log.
  if (upstreamView->active) {
    return;
  }

  // Upstream live - just last subscriber left. requestUpdate/unsubscribe mutate
  // the upstream session inline (no self-hop), so they must run on publisherExec.
  XLOG(DBG1) << "Last subscriber removed for " << ftn;
  if (upstreamView->isPublish) {
    // A published track outlives its subscribers: its sources pause.
    XLOG(DBG1) << "Updating upstream subscription forward=false";
    registry_.setForwarding(ftn, false);
    syncForward(ftn);
  } else {
    registry_.postToHandle(ftn, [](const auto& handle) { handle->unsubscribe(); });
    XLOG(DBG4) << "Erasing subscription to " << ftn;
    registry_.remove(ftn);
  }
}

void MoqxRelay::forwardChanged(
    MoQForwarder* forwarder,
    bool forward,
    MoQForwarder::LargestPromise largest
) {
  forwardChangedImpl(forwarder->fullTrackName(), forwarder, forward, std::move(largest));
}

void MoqxRelay::forwardChangedImpl(
    const FullTrackName& ftn,
    const MoQForwarder* source,
    bool forward,
    MoQForwarder::LargestPromise largest
) {
  XDCHECK(onRelayExec());
  auto upstreamView = registry_.getUpstreamView(ftn);
  if (!upstreamView || !upstreamView->forwarder.refersTo(source)) {
    return;
  }
  // An active track is never paused, but a FORWARD=0 publisher is still resumed.
  if (!forward && upstreamView->active) {
    return;
  }
  if (upstreamView->isReady && !upstreamView->upstreamLive) {
    XLOG(DBG4) << "Ignoring forward change for " << ftn << " - publisher terminated";
    return;
  }
  // An active track pulled by SUBSCRIBE is subscribed with Forward State 1 and is not
  // paused, so its waiters do not need the reply, and its objects already reach the
  // forwarder. The update still goes out, because a renewal after a refused subgroup
  // clears that subgroup upstream.
  if (forward && upstreamView->active && !upstreamView->isPublish) {
    largest = {};
  }
  XLOG(DBG1) << "Updating forward for " << ftn << " forward=" << forward;
  registry_.setForwarding(ftn, forward);
  syncForward(ftn, std::move(largest));
}

void MoqxRelay::newGroupRequested(MoQForwarder* forwarder, uint64_t group) {
  newGroupRequestedImpl(forwarder->fullTrackName(), forwarder, group);
}

// beginFill must run on the session's executor. Posting there keeps the fill stream
// ahead of a later publishDone, which CrossExecFilter posts to the same executor.
void MoqxRelay::fillRequested(
    MoQForwarder* /*forwarder*/,
    std::shared_ptr<TrackConsumer> consumer,
    Fetch fetch
) {
  if (!relayExec_) {
    serveFill(std::move(consumer), std::move(fetch));
    return;
  }
  requestParticipant().info->executor->add([self = shared_from_this(),
                                            ctx = folly::RequestContext::saveContext(),
                                            consumer = std::move(consumer),
                                            fetch = std::move(fetch)]() mutable {
    folly::RequestContextScopeGuard guard(std::move(ctx));
    self->serveFill(std::move(consumer), std::move(fetch));
  });
}

// Weak: the relay's registry owns the forwarder callback that holds this handler.
std::function<void(std::shared_ptr<TrackConsumer>, Fetch)> MoqxRelay::makeFillHandler() {
  return [weak = weak_from_this()](std::shared_ptr<TrackConsumer> consumer, Fetch fetch) {
    if (auto self = weak.lock()) {
      self->serveFill(std::move(consumer), std::move(fetch));
    }
  };
}

void MoqxRelay::serveFill(std::shared_ptr<TrackConsumer> consumer, Fetch fetch) {
  serveFillFromFetch(
      requestParticipant().info->executor,
      maybeCrossExec(relayExec_, std::shared_ptr<Publisher>(shared_from_this())),
      std::move(consumer),
      std::move(fetch)
  );
}

void MoqxRelay::newGroupRequestedImpl(
    const FullTrackName& ftn,
    const MoQForwarder* source,
    uint64_t group
) {
  XDCHECK(onRelayExec());
  auto upstreamView = registry_.getUpstreamView(ftn);
  // The publisher may have terminated, or another may have taken its name.
  if (!upstreamView || !upstreamView->upstreamLive || !upstreamView->forwarder.refersTo(source)) {
    XLOG(DBG4) << "Ignoring NEW_GROUP_REQUEST for " << ftn << " - publisher terminated";
    return;
  }
  XLOG(DBG1) << "New group request detected for " << ftn;

  registry_.launchOnHandle(ftn, [group](const auto& handle) {
    return doNewGroupRequestUpdate(handle, group);
  });
}

void MoqxRelay::PendingWiden::launch() && {
  handle.launch([update = std::move(update),
                 largest = std::move(largest),
                 onLargest = std::move(onLargest)](const auto& h) mutable {
    return doRequestUpdate(h, std::move(update), std::move(largest), std::move(onLargest));
  });
}

LargestCallback
MoqxRelay::cacheUpstreamLargestCallback(const FullTrackName& ftn, ForwarderId source) {
  // The resume's LargestPromise completes after the cache update, so anything that waits on
  // the resume, such as a joining FETCH, finds the cache up to date.
  return [relay = weak_from_this(), relayExec = relayExec_, ftn, source = std::move(source)](
             AbsoluteLocation value,
             std::vector<MoQForwarder::LargestPromise> largest
         ) mutable {
    runOnExec(relayExec, [relay, ftn, source, value, largest = std::move(largest)]() mutable {
      if (auto strong = relay.lock()) {
        strong->cacheUpstreamLargest(ftn, source, value);
      }
      for (auto& promise : largest) {
        promise.complete(value);
      }
    });
  };
}

void MoqxRelay::cacheUpstreamLargest(
    const FullTrackName& ftn,
    const ForwarderId& source,
    AbsoluteLocation value
) {
  auto upstreamView = registry_.getUpstreamView(ftn);
  // The track may have ended or moved to another upstream since the update went out.
  if (cache_ && upstreamView && upstreamView->forwarder.refersTo(source)) {
    cache_->updateLargest(ftn, value);
  }
}

// TRACK_FILTER support

std::shared_ptr<PropertyRanking> MoqxRelay::getOrCreateRanking(
    TracksTree::Node& node,
    uint64_t propertyType,
    const TrackNamespace& ns
) {
  auto& ranking = tracksTree_.ranking(node, propertyType);
  if (!ranking) {
    ranking = std::make_shared<PropertyRanking>(
        propertyType,
        maxDeselected_,
        idleTimeout_,
        std::chrono::milliseconds(0), // sweepThrottle wired in subsequent commit
        [this](const FullTrackName& ftn) -> std::chrono::steady_clock::time_point {
          auto view = registry_.getTopNView(ftn);
          return view ? view->lastObjectTime : std::chrono::steady_clock::time_point{};
        },
        // Batch callback: called once per track-selected event with all sessions
        [this](
            const FullTrackName& ftn,
            const std::vector<std::pair<Participant, bool>>& subscribers
        ) {
          for (const auto& [subscriber, forward] : subscribers) {
            onTrackSelected(ftn, subscriber, forward);
          }
        },
        // Individual callback: called by addSubscriberToTopNGroup to notify a newly
        // joined session of tracks already in top-N at the time it subscribes.
        [this](const FullTrackName& ftn, const Participant& subscriber, bool forward) {
          onTrackSelected(ftn, subscriber, forward);
        },
        // Eviction callback
        [this](const FullTrackName& ftn, const Participant& subscriber) {
          onTrackEvicted(ftn, subscriber);
        }
    );

    // Retroactively register tracks already published under ns and all
    // descendants. A subscriber at /conf should see tracks at /conf/room1/track1.
    auto publishNode = namespaceTree_.findNode(ns, /*createMissingNodes=*/false);
    if (!publishNode) {
      return ranking;
    }
    namespaceTree_.forEachNodeInSubtree(
        ns,
        publishNode,
        [&](const TrackNamespace& prefix, std::shared_ptr<NamespaceTree::NamespaceNode> current) {
          // Collect tracks at this level with their last-activity time and current
          // property value, then sort by lastObjectTime ascending so arrivalSeq
          // assignment matches what would have happened if the subscription arrived
          // before the publishers.
          struct RetroTrack {
            std::string trackName;
            SessionId publisher;
            std::optional<uint64_t> initialPropertyValue;
            std::chrono::steady_clock::time_point lastObjectTime;
          };
          std::vector<RetroTrack> retroTracks;
          retroTracks.reserve(current->publishCount());

          current->forEachPublish([&](const std::string& trackName, const Participant& publisher) {
            FullTrackName ftn{prefix, trackName};
            std::optional<uint64_t> initialPropertyValue;
            std::chrono::steady_clock::time_point lastObjectTime{};
            auto topNView = registry_.getTopNView(ftn);
            if (topNView) {
              lastObjectTime = topNView->lastObjectTime;
              if (auto forwarder = topNView->forwarder.getIfOwned()) {
                initialPropertyValue = forwarder->extensions().getIntExtension(propertyType);
              }
              // else: (LF) the forwarder's extensions are not readable here, the ranking is built
              // as new objects arrive.
              if (topNView->topNFilter) {
                // Wire value-change, track-ended, and activity observers to the existing
                // TopNFilter.
                auto rankingPtr = ranking;
                topNView->topNFilter->registerObserver(
                    propertyType,
                    PropertyObserver{
                        .onValueChanged = [rankingPtr, ftn](uint64_t value
                                          ) { rankingPtr->updateSortValue(ftn, value); },
                        .onTrackEnded = [rankingPtr, ftn]() { rankingPtr->removeTrack(ftn); },
                        .onActivity = [rankingPtr]() { rankingPtr->sweepIdle(); }
                    }
                );
              }
            }
            retroTracks.push_back(
                {trackName, publisher.info->sessionId, initialPropertyValue, lastObjectTime}
            );
          });

          std::sort(
              retroTracks.begin(),
              retroTracks.end(),
              [](const RetroTrack& a, const RetroTrack& b) {
                return a.lastObjectTime < b.lastObjectTime;
              }
          );

          for (const auto& t : retroTracks) {
            FullTrackName ftn{prefix, t.trackName};
            ranking->registerTrack(ftn, t.initialPropertyValue, t.publisher);
            XLOG(DBG4) << "[getOrCreateRanking] Retroactively registered track " << ftn;
          }
        }
    );
  }
  return ranking;
}

void MoqxRelay::addTrackSubscriber(
    const TrackNamespace& prefix,
    const Participant& subscriber,
    TrackSubscriberInfo info
) {
  const auto filter = info.trackFilter;
  const bool forward = info.forward;
  auto* node = tracksTree_.addSubscriber(prefix, subscriber, std::move(info));
  if (!node) {
    // The first subscription stays, filter included, so a repeat must not join a ranking.
    XLOG(DBG1) << "Repeated track subscription at " << prefix;
    return;
  }
  if (filter) {
    // Selects the tracks already in the top N before it returns.
    getOrCreateRanking(*node, filter->propertyType, prefix)
        ->addSubscriberToTopNGroup(filter->maxSelected, subscriber, forward);
  }
}

void MoqxRelay::onTrackSelected(
    const FullTrackName& ftn,
    const Participant& subscriber,
    bool forward
) {
  XLOG(DBG4) << "[MoqxRelay] Track selected: " << ftn
             << " session=" << subscriber.info->sessionId.value << " forward=" << forward;

  auto trackForwarder = registry_.getForwarderRef(ftn);
  if (!trackForwarder) {
    XLOG(DBG4) << "onTrackSelected: no subscription for " << ftn;
    return;
  }

  // TRACK_FILTER subscribers are unpinned so onTrackEvicted can remove them.
  addSubscriberAndPublish(subscriber, trackForwarder, forward, /*pinned=*/false);
}

void MoqxRelay::onTrackEvicted(const FullTrackName& ftn, const Participant& subscriber) {
  XLOG(DBG4) << "[MoqxRelay] Track evicted: " << ftn
             << " session=" << subscriber.info->sessionId.value;

  // PublishDone makes removeSubscriber notify the downstream via publishDone() rather
  // than silently dropping it.
  auto evict = [sessionId = subscriber.info->sessionId](const std::shared_ptr<MoQForwarder>& fwd) {
    if (!fwd) {
      return;
    }
    for (auto requestID : fwd->sessionRequestIDs(sessionId)) {
      auto sub = fwd->findSubscriber(sessionId, requestID);
      if (!sub || sub->isPinned()) {
        continue;
      }
      fwd->removeSubscriber(
          sessionId,
          requestID,
          PublishDone{requestID, PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, "evicted"},
          "onTrackEvicted"
      );
    }
  };

  if (mode() == Mode::LocalForwarder) {
    // The subscriber lives on the per-thread local forwarder, not the registry's
    // publisher forwarder; evict it on its owning exec.
    folly::via(subscriber.info->executor, [this, ftn, evict = std::move(evict)]() {
      auto* localReg = tlForwarders_.get();
      evict(localReg ? localReg->getForEviction(ftn) : nullptr);
    });
  } else {
    evict(registry_.getForwarderRef(ftn).getIfOwned());
  }
}

MoqxRelay::TrackMatch
MoqxRelay::matchTracks(const TrackNamespace& nsPrefix, const std::string* trackName, size_t limit)
    const {
  TrackMatch match;
  registry_.forEach([&](const SubscriptionRegistry::EntryView& e) {
    if (!e.ftn.trackNamespace.startsWith(nsPrefix)) {
      return;
    }
    if (trackName && e.ftn.trackName != *trackName) {
      return;
    }
    ++match.matched;
    if (match.tracks.size() < limit) {
      match.tracks.push_back({e.ftn, cache_ ? cache_->cachedBytes(e.ftn) : 0, e.active});
    }
  });
  return match;
}

void MoqxRelay::dumpState(RelayStateVisitor& visitor) const {
  visitor.onSubscriptionsBegin();
  registry_.forEach([&](const SubscriptionRegistry::EntryView& e) {
    std::string sourceAddr;
    if (!e.sources.empty()) {
      sourceAddr = e.sources.front().participant.info->address;
    }
    // Counted by RelayIngestFilter on this executor rather than read off the
    // forwarder, which in LocalForwarder mode is owned by another one. There
    // the counts are what the relay chain saw, downstream of the cross-exec
    // hop, so they can trail the forwarder's own by whatever is in flight.
    RelayStateVisitor::SubscriptionInfo info{
        .ftn = e.ftn,
        .isPublish = e.isPublish,
        .largest = e.ingest.largest,
        .totalGroupsReceived = e.ingest.groups,
        .totalObjectsReceived = e.ingest.objects,
        .sourceAddress = sourceAddr,
        .active = e.active,
    };
    visitor.onSubscription(info);
  });
  visitor.onSubscriptionsEnd();
  if (!visitor.alive()) {
    return;
  }

  visitor.onNamespaceTreeBegin();
  namespaceTree_.walkTree(
      [&](std::string_view childKey, const NamespaceTree::NamespaceNode& node) {
        const auto ranked = node.rankedRoutes();
        std::vector<RelayStateVisitor::NamespaceRouteInfo> routes;
        routes.reserve(ranked.size());
        for (const auto* route : ranked) {
          routes.push_back({
              .address = route->participant.info->address,
              .peerID = route->peerID,
              .path = route->path,
              .cost = route->cost,
              .fromPeering = route->fromPeering,
          });
        }
        visitor.beginNamespaceNode(childKey, node.trackNamespace, node.subscriberCount(), routes);
      },
      [&]() { visitor.endNamespaceNode(); }
  );
  visitor.onNamespaceTreeEnd();
  if (!visitor.alive()) {
    return;
  }

  if (cache_) {
    visitor.onCacheBegin(cache_->totalCachedBytes(), MoqxCache::SteadyClock::now());
    cache_->forEachTrackStats([&](const MoqxCache::TrackStatsView& track) {
      return visitor.onCacheTrack(track);
    });
    visitor.onCacheEnd();
  }
}

std::optional<Participant>
MoqxRelay::resolvePublisher(const TrackNamespace& ns, const RouteExclusion& exclusion) {
  if (auto publisher = routePublisher(ns, exclusion)) {
    return publisher;
  }
  if (!peeringFallback_ || isViewNamespace(ns)) {
    return std::nullopt;
  }
  if (exclusion.session && *exclusion.session == peeringFallback_->info->sessionId) {
    return std::nullopt;
  }
  return peeringFallback_;
}

std::optional<Participant>
MoqxRelay::routePublisher(const TrackNamespace& ns, const RouteExclusion& exclusion) {
  auto [routeNs, view] = splitViewNamespace(ns);
  if (!view.empty()) {
    auto publisher = namespaceTree_.findPublisher(routeNs, exclusion, &view);
    return publisher ? std::optional(keyedSource(*publisher, view)) : std::nullopt;
  }
  auto publisher = namespaceTree_.findPublisher(routeNs, exclusion);
  return publisher ? std::optional(viewSource(*publisher)) : std::nullopt;
}

// Asks route for the part of view that it reaches. The key reaches only a participant that
// reads it, and the relay strips it from every other upstream request.
class MoqxRelay::KeyedPublisher : public Publisher {
public:
  KeyedPublisher(std::shared_ptr<Publisher> inner, TrackView view)
      : inner_(std::move(inner)), view_(std::move(view)) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    sub.fullTrackName = viewKey(wireName(sub.fullTrackName), view_);
    auto inner = inner_;
    co_return co_await inner->subscribe(std::move(sub), std::move(consumer));
  }
  folly::coro::Task<FetchResult>
  fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) override {
    fetch.fullTrackName = viewKey(wireName(fetch.fullTrackName), view_);
    auto inner = inner_;
    co_return co_await inner->fetch(std::move(fetch), std::move(consumer));
  }
  folly::coro::Task<TrackStatusResult> trackStatus(TrackStatus trackStatus) override {
    trackStatus.fullTrackName = viewKey(wireName(trackStatus.fullTrackName), view_);
    auto inner = inner_;
    co_return co_await inner->trackStatus(std::move(trackStatus));
  }

private:
  std::shared_ptr<Publisher> inner_;
  TrackView view_;
};

Participant MoqxRelay::keyedSource(const Participant& route, const TrackView& view) {
  if (!route.info->routing.readsViewKeys) {
    return route;
  }
  return Participant(
      route.info,
      std::make_shared<KeyedPublisher>(route.publisher, intersect(route.info->routing.views, view)),
      route.subscriber
  );
}

std::vector<MoqxRelay::RowSource> MoqxRelay::rowSources(const FullTrackName& ftn) {
  std::vector<RowSource> sources;
  auto [routeNs, view] = splitViewNamespace(ftn.trackNamespace);
  const auto* node = namespaceTree_.findRouteNode(routeNs);
  if (!node) {
    return sources;
  }
  for (const auto& route : node->routes()) {
    if (!view.empty() && intersect(route.participant.info->routing.views, view).empty()) {
      continue;
    }
    auto source =
        view.empty() ? viewSource(route.participant) : keyedSource(route.participant, view);
    auto it = std::find_if(sources.begin(), sources.end(), [&](const RowSource& s) {
      return s.participant.info->sessionId == source.info->sessionId;
    });
    if (it == sources.end()) {
      sources.push_back({std::move(source), route.cost});
    } else {
      it->cost = std::min(it->cost, route.cost);
    }
  }
  std::stable_sort(sources.begin(), sources.end(), [](const RowSource& a, const RowSource& b) {
    return a.cost < b.cost;
  });
  return sources;
}

// A merged row's source for a view: the relay's own row for the view, read through its
// publisher filter like any subscriber's request.
class MoqxRelay::ViewPublisher : public Publisher {
public:
  ViewPublisher(
      std::weak_ptr<MoqxRelay> relay,
      std::shared_ptr<const ParticipantInfo> info,
      TrackView view
  )
      : relay_(std::move(relay)), info_(std::move(info)), view_(std::move(view)) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    auto relay = relay_.lock();
    if (!relay) {
      co_return folly::makeUnexpected(
          SubscribeError{sub.requestID, SubscribeErrorCode::INTERNAL_ERROR, "relay gone"}
      );
    }
    sub.fullTrackName = viewKey(sub.fullTrackName, view_);
    ParticipantScope scope(participant());
    co_return co_await relay->createPublisherFilter()->subscribe(
        std::move(sub),
        std::move(consumer)
    );
  }
  folly::coro::Task<FetchResult>
  fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) override {
    auto relay = relay_.lock();
    if (!relay) {
      co_return folly::makeUnexpected(
          FetchError{fetch.requestID, FetchErrorCode::INTERNAL_ERROR, "relay gone"}
      );
    }
    fetch.fullTrackName = viewKey(fetch.fullTrackName, view_);
    ParticipantScope scope(participant());
    co_return co_await relay->createPublisherFilter()->fetch(std::move(fetch), std::move(consumer));
  }
  folly::coro::Task<TrackStatusResult> trackStatus(TrackStatus trackStatus) override {
    auto relay = relay_.lock();
    if (!relay) {
      co_return folly::makeUnexpected(TrackStatusError{
          trackStatus.requestID,
          TrackStatusErrorCode::INTERNAL_ERROR,
          "relay gone"
      });
    }
    trackStatus.fullTrackName = viewKey(trackStatus.fullTrackName, view_);
    ParticipantScope scope(participant());
    co_return co_await relay->createPublisherFilter()->trackStatus(std::move(trackStatus));
  }

private:
  Participant participant() const {
    return Participant(info_, nullptr, std::make_shared<Subscriber>());
  }

  std::weak_ptr<MoqxRelay> relay_;
  std::shared_ptr<const ParticipantInfo> info_;
  TrackView view_;
};

Participant MoqxRelay::viewSource(const Participant& route) {
  XDCHECK(onRelayExec());
  const auto& view = route.info->routing.views;
  if (view.empty()) {
    return route;
  }
  auto [it, added] = viewSessions_.try_emplace(folly::join(',', view));
  if (added) {
    it->second = makeSessionId();
  }
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = it->second;
  info->version = route.info->version;
  info->executor = route.info->executor;
  info->address = "view";
  info->routing = plainRouting({});
  std::shared_ptr<const ParticipantInfo> shared = std::move(info);
  return Participant(
      shared,
      std::make_shared<ViewPublisher>(weak_from_this(), shared, view),
      std::make_shared<Subscriber>()
  );
}

// The merged row's handle on the view row that feeds it. It binds once the relay has subscribed
// to the view row. All calls run on the view's executor.
class MoqxRelay::ViewBridgeHandle : public Publisher::SubscriptionHandle {
public:
  ViewBridgeHandle() : SubscriptionHandle(SubscribeOk{}) {}

  // Returns the forward state that the merged row asked for before the bind, if any.
  std::optional<bool> bind(std::shared_ptr<Publisher::SubscriptionHandle> inner) {
    if (unsubscribed_) {
      inner->unsubscribe();
      return std::nullopt;
    }
    inner_ = std::move(inner);
    return std::exchange(forward_, std::nullopt);
  }
  void unsubscribe(ResetStreamErrorCode code) override {
    unsubscribed_ = true;
    if (auto inner = std::move(inner_)) {
      inner->unsubscribe(code);
    }
  }
  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate update) override {
    if (!inner_) {
      forward_ = update.forward ? update.forward : forward_;
      co_return RequestOk{update.requestID};
    }
    co_return co_await inner_->requestUpdate(std::move(update));
  }

private:
  std::shared_ptr<Publisher::SubscriptionHandle> inner_;
  std::optional<bool> forward_;
  bool unsubscribed_{false};
};

folly::coro::Task<void> MoqxRelay::publishFromView(
    std::shared_ptr<MoqxRelay> relay,
    PublishRequest pub,
    Participant source
) {
  const auto ftn = wireName(pub.fullTrackName);
  auto handle = std::make_shared<ViewBridgeHandle>();
  PublishRequest merged = pub;
  merged.fullTrackName = ftn;
  ParticipantScope scope(source);
  auto published = relay->createSubscriberFilter()->publish(std::move(merged), handle);
  if (published.hasError()) {
    XLOG(DBG1) << "Merged publication of " << ftn << " failed: " << published.error().reasonPhrase;
    co_return;
  }
  auto consumer = std::move(published->consumer);
  auto reply = co_await folly::coro::co_awaitTry(std::move(published->reply));
  if (reply.hasException() || reply->hasError()) {
    co_return;
  }
  auto sub = SubscribeRequest::make(ftn, kDefaultPriority, std::nullopt, reply->value().forward);
  auto viewSub = co_await source.publisher->subscribe(std::move(sub), consumer);
  if (viewSub.hasError()) {
    XLOG(DBG1) << "Merged row of " << ftn
               << " cannot read its view: " << viewSub.error().reasonPhrase;
    consumer->publishDone(
        {RequestID(0), PublishDoneStatusCode::INTERNAL_ERROR, 0, "view unavailable"}
    );
    co_return;
  }
  auto inner = viewSub.value();
  if (auto forward = handle->bind(std::move(viewSub.value()))) {
    RequestUpdate update;
    update.forward = *forward;
    co_await inner->requestUpdate(std::move(update));
  }
}

// Parks (at most once) until a publisher resolves for ftn or `timeout` elapses. A wake
// is only a hint: if the publisher is gone again by the time we resume, the caller's
// ordinary no-publisher path reports it.
folly::coro::Task<std::optional<SubscribeError>> MoqxRelay::rendezvousWithPublisherOrTimeout(
    const SubscribeRequest& subReq,
    std::chrono::milliseconds timeout
) {
  const auto& ftn = subReq.fullTrackName;

  // A peering fallback can accept the subscribe now and pull the track. Waiting
  // here would drop that interest if the publisher starts on another relay
  // only after this timeout.
  if (registry_.exists(ftn) || namespaceTree_.findPublisher(ftn.trackNamespace) ||
      peeringFallback_) {
    co_return std::nullopt;
  }

  auto waiter = std::make_shared<moxygen::TimedBaton>();
  pendingRendezvous_.addWaiter(ftn, waiter);
  auto cleanup =
      folly::makeGuard([this, ftn, waiter] { pendingRendezvous_.eraseWaiter(ftn, waiter); });

  auto waitRes = co_await folly::coro::co_awaitTry(waiter->wait(timeout, timekeeper_.get()));

  if (waitRes.hasException()) {
    if (waitRes.template hasException<folly::FutureTimeout>()) {
      co_return SubscribeError{
          subReq.requestID,
          SubscribeErrorCode::TIMEOUT,
          "rendezvous timeout expired"
      };
    }
    if (waitRes.template hasException<folly::OperationCancelled>()) {
      co_yield folly::coro::co_stopped_may_throw;
    }
    co_return SubscribeError{
        subReq.requestID,
        SubscribeErrorCode::INTERNAL_ERROR,
        folly::to<std::string>("rendezvous wait failed: ", waitRes.exception().what().toStdString())
    };
  }

  co_return std::nullopt;
}

} // namespace openmoq::moqx
