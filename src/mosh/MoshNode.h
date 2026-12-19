/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/Config.h"
#include "mosh/Announcements.h"
#include "mosh/Lifetime.h"
#include "mosh/MoshWire.h"
#include "mosh/RequestRouter.h"
#include "mosh/RouteTable.h"
#include "mosh/TrackReader.h"
#include "mosh/TrackWriter.h"
#include "peering/PeeringBackend.h"
#include "relay/Participant.h"

#include <folly/Executor.h>
#include <folly/Function.h>
#include <folly/container/F14Map.h>
#include <folly/io/async/EventBase.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQExtension.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <chrono>
#include <memory>
#include <optional>
#include <vector>

namespace moxygen {
class MoQSession;
} // namespace moxygen

namespace openmoq::moqx {
class MoqxRelay;
class UpstreamProvider;
namespace logging {
class AccessLog;
class AccessLogSessionContext;
} // namespace logging
} // namespace openmoq::moqx

namespace openmoq::moqx::mosh {

class MoshScope;

// This relay's MOSH node. It holds one link to each peer relay, the Routes, the Announcements of
// every node that it follows, and its own Announcements track. Every service's MoshScope shares
// it, so one link carries every Scope. It is the handler for each link's session. Every method
// runs on the worker unless it says otherwise.
//
// A relay of the node's own serves the Announcements tracks, with a route for each followed node
// through the next hop toward it. Its cache fills the current group for a new subscriber.
class MoshNode : public moxygen::Publisher,
                 public moxygen::Subscriber,
                 public std::enable_shared_from_this<MoshNode> {
public:
  // The Boot ID is the time of construction.
  explicit MoshNode(const config::MoshConfig& config);
  ~MoshNode() override;

  folly::Executor* worker() const { return worker_.get(); }
  folly::EventBase* evb() const { return evb_; }
  const NodeRef& self() const { return self_; }
  size_t peerCount() const { return peers_.size(); }
  // NODE_ID for a session whose link costs linkCost. Any thread.
  std::shared_ptr<moxygen::MoQExtension> makeExtension(uint64_t linkCost) const;
  // The relay that serves the Announcements tracks, on worker.
  static std::shared_ptr<MoqxRelay>
  makeAnnouncementsRelay(std::shared_ptr<moxygen::MoQFollyExecutorImpl> worker);

  // Runs the node on evb and dials the peers. Before any link session starts.
  void start(folly::EventBase* evb);
  // Ends the links and stops dialing. Any thread.
  void stop();
  // Before start().
  void setAccessLog(std::shared_ptr<logging::AccessLog> log) { accessLog_ = std::move(log); }

  // Serves an accepted session that sends NODE_ID. On the session's executor, after start().
  void acceptLinkSession(
      const std::shared_ptr<moxygen::MoQSession>& session,
      std::shared_ptr<logging::AccessLogSessionContext> accessLog
  );

  void addScope(std::shared_ptr<MoshScope> scope);
  void removeScope(uint64_t scopeId);
  // A local name of scopeId, for this node's Announcements track.
  void announce(uint64_t scopeId, const AnnouncementKey& key);
  void withdraw(uint64_t scopeId, const AnnouncementKey& key);
  // The link toward the request's Source Node, with MOSH_SOURCE set in params. The error answers
  // the request.
  folly::Expected<Participant, std::string> routeRequest(
      uint64_t scopeId,
      const moxygen::FullTrackName& ftn,
      moxygen::TrackRequestParameters& params
  );

  // The link generation and cost of the best route to nodeId, if any.
  std::optional<uint64_t> nextHopGeneration(uint64_t nodeId) const;
  std::optional<uint64_t> routeCost(uint64_t nodeId) const;
  std::optional<Participant> linkParticipant(uint64_t generation) const;
  // The Source Nodes that announced a name matching ftn in scopeId, best first.
  std::vector<NodeRef> rankSources(uint64_t scopeId, const moxygen::FullTrackName& ftn) const;

  // Requests that peers send over the links.
  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  ) override;
  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override;
  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus trackStatus) override;

  // A session to a peer that negotiated MOSH. Idempotent.
  void addLink(
      Participant participant,
      std::weak_ptr<moxygen::MoQSession> session,
      NodeIdOption peer,
      bool dialed
  );

  // Every link, dialed and accepted. Any thread.
  folly::coro::Task<void> visitPeers(PeerVisitor& visitor);

private:
  class LinkBackend;
  class RoutesPublisher;
  class OwnTrackPublisher;

  // Lets the peer subscribe to this node's Routes track on session. On the session's executor,
  // before the peer can learn of the link.
  void serveRoutes(
      const std::shared_ptr<moxygen::MoQSession>& session,
      std::shared_ptr<logging::AccessLogSessionContext> accessLog
  );

  struct Link {
    Participant participant;
    // Closed when the link goes down, so that a dialer redials at once.
    std::weak_ptr<moxygen::MoQSession> session;
    NodeIdOption peer;
    uint64_t generation{0};
    bool dialed{false};
    // This node's Routes track on the link, once the peer subscribes to it.
    std::optional<TrackWriter> routesTrack;
    uint64_t nextRoutesObject{0};
    std::shared_ptr<moxygen::SubscriptionHandle> routesSubscription;
  };

  struct SourceNode {
    NodeRef node;
    AnnouncementMirror announcements;
    std::shared_ptr<moxygen::SubscriptionHandle> subscription;
    std::shared_ptr<TrackReader> reader;
    uint64_t attempt{0};
    // When the node last asked for a fill, or will.
    std::chrono::steady_clock::time_point lastFill;
    // The relay's route to the node's Announcements track, through the link of this generation.
    std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle> route;
    std::optional<uint64_t> routeGeneration;
    // Set while the node is unreachable. The Announcements stay until the hold ends.
    std::optional<std::chrono::steady_clock::time_point> unreachableSince;
  };

  void spawn(folly::coro::Task<void> task) {
    spawnWith(worker(), shared_from_this(), std::move(task));
  }
  void runLater(std::chrono::milliseconds delay, folly::Function<void(MoshNode&)> fn);
  void dial(const config::UpstreamConfig& peer);

  // A link whose generation is not current is gone.
  Link* findLink(moxygen::SessionId session, uint64_t generation);
  void removeLink(moxygen::SessionId session, std::optional<uint64_t> generation = std::nullopt);
  // Ends the link's Routes tracks in both directions.
  void endRoutes(Link& link, std::string reason);
  SubscribeResult addRoutesSubscriber(
      const moxygen::SubscribeRequest& sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  );
  folly::coro::Task<void> subscribeRoutes(moxygen::SessionId session, uint64_t generation);
  void onRoutesObject(moxygen::SessionId session, uint64_t generation, ReceivedObject object);
  void floodTopology(const std::vector<TopologyEntry>& entries, std::optional<uint64_t> except);
  void sendRoutesSnapshot(Link& link);
  void sendRoutesChange(Link& link, std::vector<Message> messages);
  void sendPendingRoutesChanges();
  // Asks sub's publisher for a new group, which starts with a snapshot.
  void requestNewGroup(std::shared_ptr<moxygen::SubscriptionHandle> sub, uint64_t value);
  // The session toward node, or unset when node is unreachable.
  std::optional<Participant> nextHop(uint64_t nodeId) const;

  void startRelay();
  std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle>
  installRoute(moxygen::TrackNamespace ns, Participant publisher);
  void startAnnouncementsGroup();
  void publishAnnouncements(std::vector<AnnouncementObject> objects);

  // Follows the Routes: subscribes to the Announcements of each node newly reachable, and
  // drops those of a node unreachable past the hold.
  void followReachableSources();
  void startSource(SourceNode& source, NodeRef node);
  // Points the relay's route to the node at the next hop toward it. A live subscription keeps its
  // link until it ends.
  void routeSource(SourceNode& source);
  folly::coro::Task<void> subscribeSource(uint64_t nodeId, uint64_t attempt);
  void onSourceObject(uint64_t nodeId, uint64_t attempt, ReceivedObject object);
  // After a reset stream or fill, or a change in a group whose snapshot this node lacks, asks the
  // relay to fill the current group again through the same subscription.
  void refillSource(uint64_t nodeId, SourceNode& source);
  folly::coro::Task<void> requestFill(uint64_t nodeId, uint64_t attempt);
  // Subscribes again once the Routes settle. The Announcements stay.
  void onSourceEnded(uint64_t nodeId, uint64_t attempt);
  void dropSource(uint64_t nodeId);
  void unsubscribeSource(SourceNode& source);
  void uninstallRoutes(SourceNode& source);
  // Hands each Scope its part of source's changes.
  void applyRemoteAnnouncements(const NodeRef& source, const AnnouncementMirror::Changes& changes);

  // The relay that serves a peer's request: the node's own for a MOSH track, otherwise the
  // service's relay, renamed to the view of the Source Node that MOSH_SOURCE names.
  folly::Expected<std::shared_ptr<moxygen::Publisher>, std::string>
  servingRelay(moxygen::FullTrackName& ftn, moxygen::TrackRequestParameters& params) const;
  // Each followed Source Node's Announcements in scopeId.
  std::vector<SourceView> sourceViews(uint64_t scopeId) const;

  std::shared_ptr<moxygen::MoQFollyExecutorImpl> worker_;
  folly::EventBase* evb_{nullptr};
  NodeRef self_;
  std::vector<config::UpstreamConfig> peers_;
  std::shared_ptr<logging::AccessLog> accessLog_;
  std::unique_ptr<LinkBackend> linkBackend_;
  std::vector<std::shared_ptr<UpstreamProvider>> dialers_;
  bool stopped_{false};
  bool holdTimerPending_{false};
  uint64_t nextAttempt_{1};
  uint64_t nextRequestId_{1};

  std::shared_ptr<MoqxRelay> relay_;
  // The node as its relay sees it: the publisher of its own Announcements track, and the
  // subscriber that reads the followed nodes' tracks.
  Participant selfParticipant_;
  std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle> ownRoute_;

  RouteTable routes_;
  uint64_t nextGeneration_{0};
  folly::F14FastMap<moxygen::SessionId, Link, moxygen::SessionId::hash> links_;
  folly::F14FastMap<uint64_t, moxygen::SessionId> linkByGeneration_;

  AnnouncementWriter announcements_;
  std::optional<TrackWriter> announcementsTrack_;

  folly::F14NodeMap<uint64_t, SourceNode> sources_;
  folly::F14FastMap<uint64_t, std::shared_ptr<MoshScope>> scopes_;
};

} // namespace openmoq::moqx::mosh
