/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/MoshNode.h"

#include "MoqxRelay.h"
#include "UpstreamProvider.h"
#include "mosh/MoshExtension.h"
#include "mosh/MoshScope.h"
#include "mosh/SourcePlan.h"
#include "mosh/TrackReader.h"
#include "peering/MoqtRelayBackend.h"
#include "relay/PlainRouteCodec.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/SessionParticipant.h"
#include "relay/SubscriberCrossExecFilter.h"

#include <folly/MapUtil.h>
#include <folly/coro/Invoke.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQSession.h>
#include <moxygen/MoQVersions.h>

#include <algorithm>

using namespace moxygen;

namespace openmoq::moqx::mosh {

namespace {

constexpr std::chrono::milliseconds kUnreachableHold{800};
constexpr std::chrono::milliseconds kResubscribeDelay{1000};
// A fill reads the current group of each node's Announcements, and the one before it may still be
// open.
constexpr size_t kCachedGroups = 2;
constexpr size_t kCachedTracks = 4096;

bool carriesLargest(const RequestOk& ok) {
  return std::any_of(
      ok.requestSpecificParams.begin(),
      ok.requestSpecificParams.end(),
      [](const auto& param) {
        return param.key == folly::to_underlying(TrackRequestParamKey::LARGEST_OBJECT);
      }
  );
}

uint64_t bootIdNow() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch()
  )
      .count();
}

} // namespace

// The PeeringBackend of each link session. It serves the Routes track, because only the session
// handler can reach the MoQSession that the peer's NODE_ID comes from.
class MoshNode::RoutesTrackBackend : public PeeringBackend {
public:
  explicit RoutesTrackBackend(std::weak_ptr<MoshNode> node) : node_(std::move(node)) {}

  void start(folly::EventBase* /*evb*/) override {}
  void stop() override {}
  // The relay does not send a link's request back over that link, or to another node.
  ParticipantRouting routingFor(const ParticipantInfo& info) const override {
    auto routing = plainRouting(info.routing);
    routing.exclusion = RouteExclusion{.session = info.sessionId, .hop = kMoshHopId};
    return routing;
  }
  folly::coro::Task<void> visitPeers(PeerVisitor& /*visitor*/) const override { co_return; }

  bool servesSessionTrack(const FullTrackName& ftn) const override { return ftn == routesTrack(); }

  // The peer subscribes to this node's Routes track on every link, which is how the node learns of
  // an accepted one.
  folly::coro::Task<Publisher::SubscribeResult> subscribeSessionTrack(
      std::shared_ptr<MoQSession> session,
      Participant from,
      SubscribeRequest sub,
      std::shared_ptr<TrackConsumer> consumer
  ) const override {
    auto node = node_.lock();
    auto peer = node && session ? MoshExtension::peerNodeId(*session) : std::nullopt;
    if (!peer) {
      co_return folly::makeUnexpected(
          doesNotExist(sub.requestID, "the session did not negotiate MOSH")
      );
    }
    auto addLink = folly::coro::co_invoke(
        [node, from = std::move(from), peer = *peer]() mutable -> folly::coro::Task<void> {
          node->addLink(std::move(from), peer, /*dialed=*/false);
          co_return;
        }
    );
    co_await folly::coro::co_withExecutor(node->worker(), std::move(addLink));
    auto onWorker = std::make_shared<PublisherCrossExecFilter>(node->worker(), node);
    co_return co_await onWorker->subscribe(std::move(sub), std::move(consumer));
  }

private:
  std::weak_ptr<MoshNode> node_;
};

// This node's own Announcements track, as the publisher behind the node's relay. The relay calls it
// on the worker.
class MoshNode::OwnTrackPublisher : public Publisher {
public:
  OwnTrackPublisher(std::weak_ptr<MoshNode> node, SessionId sessionId, folly::Executor* worker)
      : node_(std::move(node)), sessionId_(sessionId), worker_(worker) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    auto* track = ownTrack(sub.fullTrackName);
    auto subscriber = track ? track->addSubscriber(sessionId_, sub, std::move(consumer)) : nullptr;
    if (!subscriber) {
      return folly::coro::makeTask<SubscribeResult>(
          folly::makeUnexpected(doesNotExist(sub.requestID, "no such Announcements track"))
      );
    }
    return folly::coro::makeTask<SubscribeResult>(std::move(subscriber));
  }

  // The relay's cache reads the current group from here when it lacks the group's start.
  folly::coro::Task<FetchResult>
  fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) override {
    auto* track = ownTrack(fetch.fullTrackName);
    if (!track) {
      return folly::coro::makeTask<FetchResult>(
          folly::makeUnexpected(doesNotExist(fetch.requestID, "no such Announcements track"))
      );
    }
    return folly::coro::makeTask<FetchResult>(
        track->fetch(std::move(fetch), std::move(consumer), worker_)
    );
  }

private:
  // Null after the node stops.
  TrackWriter* ownTrack(const FullTrackName& ftn) const {
    auto node = node_.lock();
    if (!node || !node->announcementsTrack_ || ftn != announcementsTrack(node->self_)) {
      return nullptr;
    }
    return &*node->announcementsTrack_;
  }

  std::weak_ptr<MoshNode> node_;
  SessionId sessionId_;
  folly::Executor* worker_;
};

// The leg toward a Source Node, as the publisher of the node's source namespace in this node's
// relay. A request leaves over the link under the track's own name, with MOSH_SOURCE.
class MoshNode::LegPublisher : public Publisher {
public:
  explicit LegPublisher(std::shared_ptr<Publisher> link) : link_(std::move(link)) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    if (!toWire(sub.fullTrackName, sub.params)) {
      co_return folly::makeUnexpected(doesNotExist(sub.requestID, "not a MOSH source track"));
    }
    // The link outlives this route's removal during the call.
    auto link = link_;
    co_return co_await link->subscribe(std::move(sub), std::move(consumer));
  }
  folly::coro::Task<FetchResult>
  fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) override {
    if (!toWire(fetch.fullTrackName, fetch.params)) {
      co_return folly::makeUnexpected(doesNotExist(fetch.requestID, "not a MOSH source track"));
    }
    auto link = link_;
    co_return co_await link->fetch(std::move(fetch), std::move(consumer));
  }
  folly::coro::Task<TrackStatusResult> trackStatus(TrackStatus trackStatus) override {
    if (!toWire(trackStatus.fullTrackName, trackStatus.params)) {
      co_return folly::makeUnexpected(doesNotExist(trackStatus.requestID, "not a MOSH source track")
      );
    }
    auto link = link_;
    co_return co_await link->trackStatus(std::move(trackStatus));
  }

private:
  static bool toWire(FullTrackName& ftn, TrackRequestParameters& params) {
    auto parsed = parseSourceTrack(ftn);
    if (!parsed) {
      return false;
    }
    ftn = std::move(parsed->ftn);
    params.eraseAllParamsOfType(kSourceParam);
    (void)params.insertParam(Parameter(kSourceParam, encodeSourceParam(parsed->source)));
    return true;
  }

  std::shared_ptr<Publisher> link_;
};

// This node's own source tracks, as the publisher of its source namespace in its relay. Each
// request goes to the Scope that it names, which serves it from the service's relay.
class MoshNode::OwnSourcePublisher : public Publisher {
public:
  explicit OwnSourcePublisher(std::weak_ptr<MoshNode> node) : node_(std::move(node)) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) override {
    auto scope = toScope(sub.fullTrackName);
    if (!scope) {
      co_return folly::makeUnexpected(doesNotExist(sub.requestID, "no such MOSH Scope"));
    }
    co_return co_await scope->serveOwn(std::move(sub), std::move(consumer));
  }
  folly::coro::Task<FetchResult>
  fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) override {
    auto scope = toScope(fetch.fullTrackName);
    auto relay = scope ? scope->relayPublisher() : nullptr;
    if (!relay) {
      co_return folly::makeUnexpected(doesNotExist(fetch.requestID, "no such MOSH Scope"));
    }
    ParticipantScope participant(scope->participant());
    co_return co_await relay->fetch(std::move(fetch), std::move(consumer));
  }
  folly::coro::Task<TrackStatusResult> trackStatus(TrackStatus trackStatus) override {
    auto scope = toScope(trackStatus.fullTrackName);
    auto relay = scope ? scope->relayPublisher() : nullptr;
    if (!relay) {
      co_return folly::makeUnexpected(doesNotExist(trackStatus.requestID, "no such MOSH Scope"));
    }
    ParticipantScope participant(scope->participant());
    co_return co_await relay->trackStatus(std::move(trackStatus));
  }

private:
  // Renames ftn back to the track's own name.
  std::shared_ptr<MoshScope> toScope(FullTrackName& ftn) const {
    auto node = node_.lock();
    auto parsed = parseSourceTrack(ftn);
    if (!node || !parsed || parsed->source.node != node->self_) {
      return nullptr;
    }
    ftn = std::move(parsed->ftn);
    auto* scope = folly::get_ptr(node->scopes_, parsed->source.scopeId);
    return scope ? *scope : nullptr;
  }

  std::weak_ptr<MoshNode> node_;
};

MoshNode::MoshNode(const config::MoshConfig& config)
    : self_{config.nodeId, bootIdNow()}, peers_(config.peers), routes_(self_) {}

MoshNode::~MoshNode() = default;

std::shared_ptr<MoQExtension> MoshNode::makeExtension(uint64_t linkCost) const {
  return std::make_shared<MoshExtension>(
      NodeIdOption{.nodeId = self_.nodeId, .bootId = self_.bootId, .linkCost = linkCost}
  );
}

void MoshNode::runLater(std::chrono::milliseconds delay, folly::Function<void(MoshNode&)> fn) {
  evb_->runAfterDelay(bindWeak(weak_from_this(), std::move(fn)), delay.count());
}

void MoshNode::start(folly::EventBase* evb) {
  evb_ = evb;
  worker_ = std::make_shared<moxygen::MoQFollyExecutorImpl>(evb);
  routesTrackBackend_ = std::make_unique<RoutesTrackBackend>(weak_from_this());
  XLOG(INFO) << "MOSH node " << self_.nodeId << " boot " << self_.bootId << " dials "
             << peers_.size() << " peer(s)";
  worker_->add([node = shared_from_this()] { node->startRelay(); });
  for (const auto& peer : peers_) {
    dial(peer);
  }
}

void MoshNode::startRelay() {
  config::CacheConfig cache{
      .maxCachedTracks = kCachedTracks,
      .maxCachedGroupsPerTrack = kCachedGroups
  };
  relay_ = std::make_shared<MoqxRelay>(MoqxRelay::Config{.cache = cache}, "mosh", worker_);
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = makeSessionId();
  info->version = kVersionDraft22;
  info->executor = worker();
  info->address = "mosh";
  info->routing = plainRouting({});
  auto publisher = std::make_shared<OwnTrackPublisher>(weak_from_this(), info->sessionId, worker());
  selfParticipant_ =
      Participant(std::move(info), std::move(publisher), std::make_shared<Subscriber>());
  announcementsTrack_.emplace(
      announcementsTrack(self_),
      TrackWriter::History::CurrentGroup,
      bindWeak(weak_from_this(), &MoshNode::startAnnouncementsGroup)
  );
  startAnnouncementsGroup();
  ownRoute_ = installRoute(announcementsTrack(self_).trackNamespace, selfParticipant_);
  auto sourceInfo = std::make_shared<ParticipantInfo>(*selfParticipant_.info);
  sourceInfo->sessionId = makeSessionId();
  ownSourceRoute_ = installRoute(
      sourceNamespace(self_),
      Participant(
          std::move(sourceInfo),
          std::make_shared<OwnSourcePublisher>(weak_from_this()),
          std::make_shared<Subscriber>()
      )
  );
}

std::shared_ptr<Subscriber::PublishNamespaceHandle>
MoshNode::installRoute(TrackNamespace ns, Participant publisher) {
  PublishNamespace pub;
  pub.requestID = RequestID(nextRequestId_++);
  pub.trackNamespace = std::move(ns);
  return relay_->doPublishNamespace(std::move(pub), std::move(publisher), nullptr);
}

Participant MoshNode::legParticipant(const Participant& link) const {
  // On the worker, which is this relay's executor, so the leg calls the link from there.
  auto info = std::make_shared<ParticipantInfo>(*link.info);
  info->executor = worker();
  return Participant(
      std::move(info),
      std::make_shared<LegPublisher>(link.publisher),
      link.subscriber
  );
}

void MoshNode::dial(const config::UpstreamConfig& peer) {
  auto node = shared_from_this();
  auto onConnect = [weak = weak_from_this()](
                       std::shared_ptr<MoQSession> session,
                       std::shared_ptr<logging::AccessLogSessionContext> accessLogContext
                   ) -> folly::coro::Task<void> {
    auto node = weak.lock();
    if (!node) {
      co_return;
    }
    auto peerId = MoshExtension::peerNodeId(*session);
    if (!peerId) {
      XLOG(ERR) << "MOSH peer did not negotiate MOSH; it carries no mesh traffic";
      co_return;
    }
    auto participant = SessionParticipant::makeParticipant(
        session,
        node->worker(),
        node->routesTrackBackend_.get(),
        std::move(accessLogContext)
    );
    node->worker()->add([node, participant, peerId = *peerId]() {
      node->addLink(participant, peerId, /*dialed=*/true);
    });
  };
  auto onDisconnect = [weak = weak_from_this()](std::shared_ptr<MoQSession> session) {
    if (auto node = weak.lock()) {
      node->worker()->add([node, id = session->sessionId()] { node->removeLink(id); });
    }
  };
  auto dialer = std::make_shared<UpstreamProvider>(
      worker_,
      proxygen::URL(peer.url),
      std::make_shared<PublisherCrossExecFilter>(worker_.get(), node),
      std::make_shared<SubscriberCrossExecFilter>(worker_.get(), node),
      worker_.get(),
      makeUpstreamVerifier(peer.tls),
      std::move(onConnect),
      std::move(onDisconnect),
      peer.connectTimeout,
      peer.idleTimeout,
      std::nullopt,
      peer.relayCost,
      routesTrackBackend_.get()
  );
  dialer->addExtension(makeExtension(peer.relayCost));
  dialer->setMoqtVersions("22");
  dialer->setAccessLog(accessLog_, "mosh");
  dialers_.push_back(dialer);
  co_withExecutor(worker_.get(), dialer->start()).start();
}

std::shared_ptr<SessionParticipant>
MoshNode::makeLinkSessionHandler(std::shared_ptr<logging::AccessLogSessionContext> accessLog) {
  auto node = shared_from_this();
  return std::make_shared<SessionParticipant>(
      std::make_shared<PublisherCrossExecFilter>(worker_.get(), node),
      std::make_shared<SubscriberCrossExecFilter>(worker_.get(), node),
      worker_.get(),
      routesTrackBackend_.get(),
      std::move(accessLog)
  );
}

void MoshNode::stop() {
  if (!worker_) {
    return;
  }
  for (const auto& dialer : dialers_) {
    dialer->stop();
  }
  worker_->add([node = shared_from_this()] {
    if (std::exchange(node->stopped_, true)) {
      return;
    }
    for (auto& [_, source] : node->sources_) {
      node->unsubscribeSource(source);
      node->uninstallRoutes(source);
    }
    node->sources_.clear();
    for (auto& [_, link] : node->links_) {
      node->endRoutes(link, "MOSH stopped");
    }
    node->links_.clear();
    node->linkByGeneration_.clear();
    for (auto* route : {&node->ownRoute_, &node->ownSourceRoute_}) {
      if (auto handle = std::move(*route)) {
        handle->publishNamespaceDone();
      }
    }
    endTrack(node->announcementsTrack_, "MOSH stopped");
    // On the worker, which is the relay's executor, so that it is destroyed there.
    node->relay_.reset();
    node->scopes_.clear();
  });
}

folly::coro::Task<void> MoshNode::visitPeers(PeerVisitor& visitor) {
  auto read = folly::coro::co_invoke(
      [node = shared_from_this()](
      ) -> folly::coro::Task<std::pair<std::vector<PeerLink>, std::vector<PeerLink>>> {
        std::vector<PeerLink> dialed;
        for (size_t i = 0; i < node->dialers_.size(); ++i) {
          dialed.push_back(PeerLink{
              .direction = PeerLink::Direction::Dialed,
              .state = toPeerLinkState(node->dialers_[i]->state()),
              .address = node->peers_[i].url,
          });
        }
        std::vector<PeerLink> accepted;
        for (const auto& [_, link] : node->links_) {
          if (link.dialed) {
            continue;
          }
          accepted.push_back(PeerLink{
              .direction = PeerLink::Direction::Accepted,
              .state = PeerLink::State::Connected,
              .address = link.participant.info->address,
              .authority = link.participant.info->authority,
              .relayID = std::to_string(link.peer.nodeId),
              .listener = link.participant.info->listener,
          });
        }
        co_return std::pair(std::move(dialed), std::move(accepted));
      }
  );
  auto [dialed, accepted] = co_await folly::coro::co_withExecutor(worker_.get(), std::move(read));
  for (const auto& link : dialed) {
    visitor.onPeer(link);
  }
  for (const auto& link : accepted) {
    visitor.onPeer(link);
  }
}

// ── Scopes ───────────────────────────────────────────────────────────────────

void MoshNode::addScope(std::shared_ptr<MoshScope> scope) {
  if (stopped_) {
    return;
  }
  const auto scopeId = scope->scopeId();
  scopes_[scopeId] = scope;
  // The Scope starts from the Announcements already mirrored.
  for (const auto& [_, source] : sources_) {
    auto state = source.announcements.state().find(scopeId);
    if (state == source.announcements.state().end()) {
      continue;
    }
    AnnouncementMirror::Changes known;
    for (const auto& [key, cost] : state->second) {
      known.added.emplace_back(scopeId, key, cost);
    }
    scope->applyRemoteAnnouncements(source.node, known);
  }
}

void MoshNode::removeScope(uint64_t scopeId) {
  scopes_.erase(scopeId);
}

void MoshNode::announce(uint64_t scopeId, const AnnouncementKey& key) {
  if (!stopped_) {
    publishAnnouncements(announcements_.announce(scopeId, key, 0));
  }
}

void MoshNode::withdraw(uint64_t scopeId, const AnnouncementKey& key) {
  if (!stopped_) {
    publishAnnouncements(announcements_.withdraw(scopeId, key));
  }
}

// ── Links and Routes ─────────────────────────────────────────────────────────

void MoshNode::addLink(Participant participant, NodeIdOption peer, bool dialed) {
  if (stopped_) {
    return;
  }
  const auto id = participant.info->sessionId;
  if (auto it = links_.find(id); it != links_.end()) {
    // A dialed session's peer can subscribe to the Routes track before the dial completes here.
    it->second.dialed |= dialed;
    return;
  }
  const uint64_t generation = ++nextGeneration_;
  XLOG(INFO) << "MOSH link up: node " << peer.nodeId << " boot " << peer.bootId << " via "
             << participant.info->address << " generation " << generation;
  links_.emplace(
      id,
      Link{.participant = participant, .peer = peer, .generation = generation, .dialed = dialed}
  );
  linkByGeneration_[generation] = id;
  routes_.addNeighbor(generation, {peer.nodeId, peer.bootId}, peer.linkCost);
  spawn(subscribeRoutes(id, generation));
  sendPendingRoutesChanges();
  followReachableSources();
}

MoshNode::Link* MoshNode::findLink(SessionId session, uint64_t generation) {
  auto it = links_.find(session);
  return it != links_.end() && it->second.generation == generation ? &it->second : nullptr;
}

void MoshNode::removeLink(SessionId session, std::optional<uint64_t> generation) {
  auto it = links_.find(session);
  if (it == links_.end() || (generation && it->second.generation != *generation)) {
    return;
  }
  auto link = std::move(it->second);
  links_.erase(it);
  linkByGeneration_.erase(link.generation);
  XLOG(INFO) << "MOSH link down: node " << link.peer.nodeId << " generation " << link.generation;
  endRoutes(link, "MOSH link closed");
  auto down = routes_.removeNeighbor(link.generation);
  floodTopology({down}, std::nullopt);
  sendPendingRoutesChanges();
  followReachableSources();
}

void MoshNode::endRoutes(Link& link, std::string reason) {
  if (auto sub = std::move(link.routesSubscription)) {
    sub->unsubscribe();
  }
  endTrack(link.routesTrack, std::move(reason));
}

Publisher::SubscribeResult MoshNode::addRoutesSubscriber(
    const SubscribeRequest& sub,
    std::shared_ptr<TrackConsumer> consumer
) {
  const auto session = requestParticipant().info->sessionId;
  auto it = links_.find(session);
  if (it == links_.end()) {
    return folly::makeUnexpected(doesNotExist(sub.requestID, "the session is not a MOSH link"));
  }
  auto& link = it->second;
  if (!link.routesTrack) {
    const auto generation = link.generation;
    link.routesTrack.emplace(
        routesTrack(),
        TrackWriter::History::None,
        bindWeak(
            weak_from_this(),
            [session, generation](MoshNode& owner) {
              if (auto* current = owner.findLink(session, generation)) {
                owner.sendRoutesSnapshot(*current);
              }
            }
        ),
        // The peer's unsubscribe ends the link. The forwarder runs this while it removes the
        // subscriber, so removeLink() runs as a separate task.
        [worker = worker_.get(), weak = weak_from_this(), session, generation] {
          worker->add(bindWeak(weak, [session, generation](MoshNode& owner) {
            owner.removeLink(session, generation);
          }));
        }
    );
  }
  auto subscriber = link.routesTrack->addSubscriber(session, sub, std::move(consumer));
  if (!subscriber) {
    return folly::makeUnexpected(doesNotExist(sub.requestID, "Routes subscription refused"));
  }
  sendRoutesSnapshot(link);
  return subscriber;
}

void MoshNode::sendRoutesSnapshot(Link& link) {
  if (!link.routesTrack) {
    return;
  }
  std::vector<Message> snapshot;
  for (auto& route : routes_.snapshotFor(link.generation)) {
    snapshot.emplace_back(std::move(route));
  }
  const auto group = link.routesTrack->group();
  link.nextRoutesObject = 0;
  link.routesTrack->write(
      group ? *group + 1 : 0,
      0,
      link.nextRoutesObject++,
      /*snapshot=*/true,
      encodeObject(snapshot)
  );
}

void MoshNode::sendRoutesChange(Link& link, std::vector<Message> messages) {
  auto group = link.routesTrack ? link.routesTrack->group() : std::nullopt;
  if (group) {
    link.routesTrack->write(*group, 0, link.nextRoutesObject++, false, encodeObject(messages));
  }
}

void MoshNode::sendPendingRoutesChanges() {
  for (auto& [_, link] : links_) {
    if (!link.routesTrack) {
      continue;
    }
    for (auto& message : routes_.takeUpdates(link.generation)) {
      sendRoutesChange(link, {std::move(message)});
    }
  }
}

void MoshNode::requestNewGroup(std::shared_ptr<moxygen::SubscriptionHandle> sub, uint64_t value) {
  RequestUpdate update;
  update.requestID = RequestID(0);
  (void)update.params.insertParam(
      Parameter(folly::to_underlying(TrackRequestParamKey::NEW_GROUP_REQUEST), value)
  );
  spawn(folly::coro::co_invoke(
      [sub = std::move(sub), update = std::move(update)]() mutable -> folly::coro::Task<void> {
        co_await sub->requestUpdate(std::move(update));
      }
  ));
}

folly::coro::Task<void> MoshNode::subscribeRoutes(SessionId session, uint64_t generation) {
  auto* link = findLink(session, generation);
  if (!link) {
    co_return;
  }
  auto participant = link->participant;
  auto consumer = makeTrackReader(
      worker_.get(),
      bindWeak(
          weak_from_this(),
          [session, generation](MoshNode& owner, ReceivedObject object) {
            owner.onRoutesObject(session, generation, std::move(object));
          }
      ),
      bindWeak(
          weak_from_this(),
          [session, generation](MoshNode& owner) { owner.removeLink(session, generation); }
      )
  );
  auto sub = SubscribeRequest::make(
      routesTrack(),
      kMoshPriority,
      std::nullopt,
      true,
      LocationFilter::none()
  );
  auto result = co_await participant.publisher->subscribe(std::move(sub), std::move(consumer));
  if (result.hasError()) {
    XLOG(ERR) << "MOSH routes subscribe failed: " << result.error().reasonPhrase;
    removeLink(session, generation);
    co_return;
  }
  link = findLink(session, generation);
  if (!link) {
    result.value()->unsubscribe();
    co_return;
  }
  link->routesSubscription = std::move(result.value());
}

void MoshNode::onRoutesObject(SessionId session, uint64_t generation, ReceivedObject object) {
  auto* link = findLink(session, generation);
  if (!link) {
    return;
  }
  auto result = routes_.applyObject(generation, object);
  for (const auto& error : result.errors) {
    XLOG(WARNING) << "MOSH Routes from node " << link->peer.nodeId << ": " << error;
  }
  if (result.newGroupRequest && link->routesSubscription) {
    requestNewGroup(link->routesSubscription, *result.newGroupRequest);
  }
  if (!result.flood.empty()) {
    floodTopology(result.flood, generation);
  }
  sendPendingRoutesChanges();
  followReachableSources();
}

void MoshNode::floodTopology(
    const std::vector<TopologyEntry>& entries,
    std::optional<uint64_t> except
) {
  for (auto& [_, link] : links_) {
    if (link.generation != except) {
      sendRoutesChange(link, {TopologyChange{entries}});
    }
  }
}

std::optional<Participant> MoshNode::nextHop(uint64_t nodeId) const {
  auto best = routes_.bestRoute(nodeId);
  if (!best || !best->nextHop) {
    return std::nullopt;
  }
  auto session = linkByGeneration_.find(*best->nextHop);
  if (session == linkByGeneration_.end()) {
    return std::nullopt;
  }
  auto link = links_.find(session->second);
  return link == links_.end() ? std::nullopt : std::optional(link->second.participant);
}

// ── This node's Announcements ────────────────────────────────────────────────

void MoshNode::startAnnouncementsGroup() {
  publishAnnouncements(announcements_.startGroup());
}

void MoshNode::publishAnnouncements(std::vector<AnnouncementObject> objects) {
  if (!announcementsTrack_) {
    return;
  }
  for (auto& object : objects) {
    announcementsTrack_->write(
        object.group,
        object.scopeId,
        object.object,
        object.snapshot,
        encodeObject(object.messages)
    );
  }
}

// ── Other nodes' Announcements ───────────────────────────────────────────────

void MoshNode::followReachableSources() {
  if (stopped_) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  std::vector<NodeRef> reachable;
  for (const auto& node : routes_.reachableNodes()) {
    if (node.nodeId != self_.nodeId) {
      reachable.push_back(node);
    }
  }
  std::vector<FollowedSource> followed;
  followed.reserve(sources_.size());
  for (const auto& [_, source] : sources_) {
    followed.push_back({source.node, source.unreachableSince});
  }
  auto plan = planSources(reachable, followed, now, kUnreachableHold);
  for (auto nodeId : plan.drop) {
    dropSource(nodeId);
  }
  for (auto nodeId : plan.lost) {
    if (auto* source = folly::get_ptr(sources_, nodeId)) {
      source->unreachableSince = now;
    }
  }
  for (auto nodeId : plan.recovered) {
    if (auto* source = folly::get_ptr(sources_, nodeId)) {
      source->unreachableSince.reset();
    }
  }
  for (const auto& node : plan.follow) {
    startSource(sources_[node.nodeId], node);
  }
  for (auto& [_, source] : sources_) {
    routeSource(source);
  }
  if (plan.holding && !std::exchange(holdTimerPending_, true)) {
    runLater(kUnreachableHold, [](MoshNode& owner) {
      owner.holdTimerPending_ = false;
      owner.followReachableSources();
    });
  }
}

void MoshNode::startSource(SourceNode& source, NodeRef node) {
  unsubscribeSource(source);
  source.node = node;
  source.attempt = nextAttempt_++;
  source.lastFill = std::chrono::steady_clock::now();
  routeSource(source);
  spawn(subscribeSource(node.nodeId, source.attempt));
}

void MoshNode::routeSource(SourceNode& source) {
  auto best = routes_.bestRoute(source.node.nodeId);
  auto hop = best && best->route.destination() == source.node ? best->nextHop : std::nullopt;
  if (hop == source.routeGeneration) {
    return;
  }
  // The relay drops the subscriptions of a route that another route displaces, so the old route
  // goes first.
  uninstallRoutes(source);
  source.routeGeneration = hop;
  auto* session = hop ? folly::get_ptr(linkByGeneration_, *hop) : nullptr;
  auto link = session ? links_.find(*session) : links_.end();
  if (link != links_.end()) {
    const auto& participant = link->second.participant;
    source.route = installRoute(announcementsTrack(source.node).trackNamespace, participant);
    source.legRoute = installRoute(sourceNamespace(source.node), legParticipant(participant));
  }
}

void MoshNode::uninstallRoutes(SourceNode& source) {
  for (auto* route : {&source.route, &source.legRoute}) {
    if (auto handle = std::move(*route)) {
      handle->publishNamespaceDone();
    }
  }
}

void MoshNode::unsubscribeSource(SourceNode& source) {
  if (auto sub = std::move(source.subscription)) {
    sub->unsubscribe();
  }
  source.reader.reset();
}

void MoshNode::dropSource(uint64_t nodeId) {
  auto it = sources_.find(nodeId);
  if (it == sources_.end()) {
    return;
  }
  unsubscribeSource(it->second);
  uninstallRoutes(it->second);
  auto changes = it->second.announcements.clear();
  const auto node = it->second.node;
  sources_.erase(it);
  applyRemoteAnnouncements(node, changes);
}

folly::coro::Task<void> MoshNode::subscribeSource(uint64_t nodeId, uint64_t attempt) {
  auto it = sources_.find(nodeId);
  if (stopped_ || it == sources_.end() || it->second.attempt != attempt) {
    co_return;
  }
  auto reader = makeTrackReader(
      worker_.get(),
      bindWeak(
          weak_from_this(),
          [nodeId, attempt](MoshNode& owner, ReceivedObject object) {
            owner.onSourceObject(nodeId, attempt, std::move(object));
          }
      ),
      bindWeak(
          weak_from_this(),
          [nodeId, attempt](MoshNode& owner) { owner.onSourceEnded(nodeId, attempt); }
      ),
      /*awaitFill=*/true
  );
  // Relative Start 1 is the current group, which the fill delivers from its first Object.
  auto sub = SubscribeRequest::make(
      announcementsTrack(it->second.node),
      kMoshPriority,
      std::nullopt,
      true,
      LocationFilter::relativeStart(1)
  );
  sub.requestID = RequestID(nextRequestId_++);
  sub.fill = FillParameters{};
  auto relay = relay_;
  if (!relay) {
    co_return;
  }
  ParticipantScope scope(selfParticipant_);
  auto result = co_await relay->subscribe(std::move(sub), reader);
  it = sources_.find(nodeId);
  const bool current = it != sources_.end() && it->second.attempt == attempt;
  if (result.hasError()) {
    XLOG(WARNING) << "MOSH could not subscribe to node " << nodeId
                  << "'s Announcements: " << result.error().reasonPhrase;
    if (current) {
      onSourceEnded(nodeId, attempt);
    }
    co_return;
  }
  if (!current || stopped_) {
    result.value()->unsubscribe();
    co_return;
  }
  // The relay fills only a track that has a Largest Object.
  if (!result.value()->subscribeOk().largest) {
    reader->release();
  }
  it->second.subscription = std::move(result.value());
  it->second.reader = std::move(reader);
}

void MoshNode::onSourceObject(uint64_t nodeId, uint64_t attempt, ReceivedObject object) {
  auto it = sources_.find(nodeId);
  if (it == sources_.end() || it->second.attempt != attempt) {
    return;
  }
  auto& source = it->second;
  const bool lost = object.kind == ReceivedObject::Kind::Reset;
  auto messages = lost ? folly::Expected<std::vector<Message>, std::string>{}
                       : decodeObject(object.payload.get());
  AnnouncementMirror::Changes changes;
  if (messages.hasError()) {
    changes.malformed = true;
  } else if (lost) {
    changes.resync = true;
  } else {
    changes = source.announcements.applyObject(AnnouncementObject{
        .group = object.group,
        .scopeId = object.subgroup,
        .object = object.object,
        .snapshot = object.kind == ReceivedObject::Kind::Snapshot,
        .messages = std::move(messages.value()),
    });
  }
  // A fill returns the same bytes, so the Scope keeps its state until a later snapshot.
  if (changes.malformed) {
    XLOG(ERR) << "MOSH malformed Announcements object " << object.group << ":" << object.object
              << " from node " << nodeId << ": "
              << (messages.hasError() ? messages.error() : "a message of the wrong type");
  }
  applyRemoteAnnouncements(source.node, changes);
  if (changes.resync) {
    refillSource(nodeId, source);
  }
}

void MoshNode::refillSource(uint64_t nodeId, SourceNode& source) {
  if (!source.reader || !source.subscription || source.reader->awaitingFill()) {
    return;
  }
  source.reader->awaitFill();
  const auto now = std::chrono::steady_clock::now();
  // A fill that keeps failing waits between attempts.
  const auto delay =
      now - source.lastFill < kResubscribeDelay ? kResubscribeDelay : std::chrono::milliseconds(0);
  source.lastFill = now + delay;
  runLater(delay, [nodeId, attempt = source.attempt](MoshNode& owner) {
    owner.spawn(owner.requestFill(nodeId, attempt));
  });
}

folly::coro::Task<void> MoshNode::requestFill(uint64_t nodeId, uint64_t attempt) {
  auto* source = folly::get_ptr(sources_, nodeId);
  if (stopped_ || !source || source->attempt != attempt || !source->subscription) {
    co_return;
  }
  auto subscription = source->subscription;
  auto reader = source->reader;
  RequestUpdate update;
  update.requestID = RequestID(nextRequestId_++);
  update.fill = FillParameters{};
  ParticipantScope scope(selfParticipant_);
  auto result = co_await subscription->requestUpdate(std::move(update));
  // The relay fills only a track that has a Largest Object, which REQUEST_UPDATE_OK carries.
  if (result.hasError() || !carriesLargest(result.value())) {
    reader->release();
  }
}

void MoshNode::onSourceEnded(uint64_t nodeId, uint64_t attempt) {
  auto it = sources_.find(nodeId);
  if (it == sources_.end() || it->second.attempt != attempt || stopped_) {
    return;
  }
  unsubscribeSource(it->second);
  it->second.attempt = nextAttempt_++;
  const auto next = it->second.attempt;
  // The path to the node may be changing. Try again once the Routes settle.
  runLater(kResubscribeDelay, [nodeId, next](MoshNode& owner) {
    auto* source = folly::get_ptr(owner.sources_, nodeId);
    if (source && source->attempt == next && !owner.stopped_) {
      owner.startSource(*source, source->node);
    }
  });
}

void MoshNode::applyRemoteAnnouncements(
    const NodeRef& source,
    const AnnouncementMirror::Changes& changes
) {
  if (changes.empty()) {
    return;
  }
  for (auto& [_, scope] : scopes_) {
    scope->applyRemoteAnnouncements(source, changes);
  }
}

// ── Request routing ──────────────────────────────────────────────────────────

std::vector<SourceView> MoshNode::sourceViews(uint64_t scopeId) const {
  std::vector<SourceView> views;
  views.reserve(sources_.size());
  for (const auto& [_, source] : sources_) {
    auto scope = source.announcements.state().find(scopeId);
    if (scope != source.announcements.state().end()) {
      views.push_back({source.node, source.unreachableSince.has_value(), &scope->second});
    }
  }
  return views;
}

folly::Expected<Participant, std::string>
MoshNode::routeRequest(uint64_t scopeId, const FullTrackName& ftn, TrackRequestParameters& params) {
  if (stopped_) {
    return folly::makeUnexpected(std::string("MOSH stopped"));
  }
  if (isReservedNamespace(ftn.trackNamespace)) {
    return folly::makeUnexpected(std::string("no remote source for a reserved name"));
  }
  RequestRouter router(self_, scopeId);
  auto source = router.choose(ftn, params, sourceViews(scopeId), routes_);
  if (source.hasError()) {
    return folly::makeUnexpected(std::move(source.error()));
  }
  auto hop = nextHop(source->nodeId);
  if (!hop) {
    return folly::makeUnexpected(std::string("no Route to the source"));
  }
  params.eraseAllParamsOfType(kSourceParam);
  (void)params.insertParam(Parameter(kSourceParam, encodeSourceParam({*source, scopeId})));
  return *hop;
}

folly::Expected<std::shared_ptr<Publisher>, std::string>
MoshNode::servingRelay(FullTrackName& ftn, TrackRequestParameters& params) const {
  if (isMoshNamespace(ftn.trackNamespace)) {
    if (!relay_) {
      return folly::makeUnexpected(std::string("MOSH stopped"));
    }
    return std::static_pointer_cast<Publisher>(relay_);
  }
  const auto* param = params.getFirstParam(kSourceParam);
  if (!param) {
    return folly::makeUnexpected(std::string("a request between nodes needs MOSH_SOURCE"));
  }
  auto source = decodeSourceParam(param->asString);
  if (!source) {
    return folly::makeUnexpected(std::string("malformed MOSH_SOURCE"));
  }
  if (source->node.nodeId == self_.nodeId && source->node.bootId != self_.bootId) {
    return folly::makeUnexpected(std::string("MOSH_SOURCE names an earlier boot of this node"));
  }
  return sourceRelay(ftn, params);
}

folly::Expected<std::shared_ptr<Publisher>, std::string>
MoshNode::sourceRelay(FullTrackName& ftn, TrackRequestParameters& params) const {
  const auto* param = params.getFirstParam(kSourceParam);
  auto source = param ? decodeSourceParam(param->asString) : std::nullopt;
  if (!source) {
    return folly::makeUnexpected(std::string("a request for another node needs MOSH_SOURCE"));
  }
  if (!relay_) {
    return folly::makeUnexpected(std::string("MOSH stopped"));
  }
  ftn = sourceTrack(*source, ftn);
  params.eraseAllParamsOfType(kSourceParam);
  return std::static_pointer_cast<Publisher>(relay_);
}

folly::coro::Task<Publisher::SubscribeResult>
MoshNode::subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> consumer) {
  if (sub.fullTrackName == routesTrack()) {
    co_return addRoutesSubscriber(sub, std::move(consumer));
  }
  auto relay = servingRelay(sub.fullTrackName, sub.params);
  if (relay.hasError()) {
    co_return folly::makeUnexpected(doesNotExist(sub.requestID, relay.error()));
  }
  co_return co_await relay.value()->subscribe(std::move(sub), std::move(consumer));
}

folly::coro::Task<Publisher::FetchResult>
MoshNode::fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer) {
  auto relay = servingRelay(fetch.fullTrackName, fetch.params);
  if (relay.hasError()) {
    co_return folly::makeUnexpected(doesNotExist(fetch.requestID, relay.error()));
  }
  co_return co_await relay.value()->fetch(std::move(fetch), std::move(consumer));
}

folly::coro::Task<Publisher::TrackStatusResult> MoshNode::trackStatus(TrackStatus trackStatus) {
  auto relay = servingRelay(trackStatus.fullTrackName, trackStatus.params);
  if (relay.hasError()) {
    co_return folly::makeUnexpected(doesNotExist(trackStatus.requestID, relay.error()));
  }
  co_return co_await relay.value()->trackStatus(std::move(trackStatus));
}

} // namespace openmoq::moqx::mosh
