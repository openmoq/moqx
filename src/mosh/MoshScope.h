/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/Announcements.h"
#include "mosh/Lifetime.h"
#include "mosh/MoshWire.h"
#include "relay/Participant.h"

#include <folly/Executor.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/hash/Hash.h>
#include <folly/io/async/EventBase.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace openmoq::moqx {
class MoqxRelay;
} // namespace openmoq::moqx

namespace openmoq::moqx::mosh {

class MoshNode;

// The hop of every route that MOSH installs in a service's relay. MOSH's own participants and its
// links exclude it, so their requests reach only this node's publishers.
constexpr uint64_t kMoshHopId = 0x4d4f5348;

// A participant whose routes carry kMoshHopId, and whose requests skip them.
ParticipantRouting moshRouting(uint64_t linkCost);

// The REQUEST_ERROR for a request that MOSH cannot route or serve.
inline moxygen::RequestError doesNotExist(moxygen::RequestID id, std::string reason) {
  return {id, moxygen::RequestErrorCode::DOES_NOT_EXIST, std::move(reason)};
}

// A local session's SUBSCRIBE_TRACKS, or SUBSCRIBE_NAMESPACE that asks for PUBLISH.
struct TracksInterestKey {
  moxygen::SessionId session;
  moxygen::TrackNamespace prefix;
  bool operator==(const TracksInterestKey&) const = default;
};

// One service's Scope on this relay's MOSH node. It announces what the service's publishers serve,
// installs other nodes' names in the service's relay, and sends the relay's requests for those
// names over the node's links. Every method runs on the node's worker.
class MoshScope : public moxygen::Publisher,
                  public moxygen::Subscriber,
                  public moxygen::Publisher::NamespacePublishHandle,
                  public std::enable_shared_from_this<MoshScope> {
public:
  MoshScope(std::shared_ptr<MoqxRelay> relay, std::shared_ptr<MoshNode> node, uint64_t scopeId);
  ~MoshScope() override;

  uint64_t scopeId() const { return scopeId_; }

  void start();
  void stop();

  // Requests that a Source Node's participant pinned to that node.
  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  ) override;
  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override;
  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus trackStatus) override;

  // A local PUBLISH, delivered because of the subscribeTracks() in start().
  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::SubscriptionHandle> handle
  ) override;

  using moxygen::Publisher::NamespacePublishHandle::namespaceMsg;
  void namespaceMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) override;
  void namespaceDoneMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) override;

  // Serves the requests that peers send over the links for names in this Scope, as the link's
  // participant. Null once the Scope stops.
  std::shared_ptr<moxygen::Publisher> relayPublisher() const;

  // source's Announcements in this Scope that were added, re-costed or withdrawn.
  void applyRemoteAnnouncements(const NodeRef& source, const AnnouncementMirror::Changes& changes);
  // A source's next hop may have moved.
  void onRoutesChanged() { reconcileNeighbors(); }
  // A request that a neighbour's participant sends over its link, for the sources of view that
  // announce the track. FETCH and TRACK_STATUS ask the best of them only.
  folly::coro::Task<SubscribeResult> subscribeVia(
      uint64_t generation,
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  );
  folly::coro::Task<FetchResult> fetchVia(
      uint64_t generation,
      moxygen::Fetch fetch,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  );
  folly::coro::Task<TrackStatusResult>
  trackStatusVia(uint64_t generation, moxygen::TrackStatus trackStatus);

  // A local session asks for PUBLISH of the remote tracks under key.prefix. exec runs handle.
  void addInterest(
      TracksInterestKey key,
      bool forward,
      std::shared_ptr<moxygen::Publisher::TracksPublishHandle> handle,
      folly::Executor* exec
  );
  void removeInterest(const TracksInterestKey& key);

  // Called by a local PUBLISH's consumer when the publisher ends the track.
  void onLocalPublishDone(const moxygen::FullTrackName& ftn, uint64_t id);
  // The relay asked an installed track's upstream to forward, or to stop.
  void onInstalledForward(const moxygen::FullTrackName& ftn, uint64_t attempt, bool forward);
  // An installed track's upstream subscription ended.
  void onInstalledEnded(const moxygen::FullTrackName& ftn, uint64_t attempt);
  // A SUBSCRIBE that this Scope forwarded ended.
  void onForwardedSubscribeEnded(const moxygen::FullTrackName& ftn);

private:
  // A namespace route of a neighbour's participant. The handle is unset while it installs.
  struct InstalledNamespace {
    std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle> handle;
  };

  // The relay's participant for one link: it reaches the Source Nodes whose next hop is that
  // link, and announces their namespaces. A request names the sources it wants by view key, and
  // the participant asks the link for them in one request.
  struct Neighbor {
    Participant participant;
    std::vector<NodeRef> sources;
    // The Route cost to the nearest of them, part of the participant's link cost.
    uint64_t cost{0};
    folly::F14NodeMap<moxygen::TrackNamespace, InstalledNamespace, moxygen::TrackNamespace::hash>
        namespaces;
  };

  // A track that a remote Kind 1 Announcement names. It is installed in the relay as a PUBLISH
  // while a local track subscription covers it, or while the relay still forwards it.
  struct RemoteTrack {
    // The Announcements that name it.
    uint32_t announcementCount{0};
    // Set while installing or installed.
    uint64_t attempt{0};
    bool forward{false};
    // PUBLISH_SKIPPED went out since the track was last installed or unwanted.
    bool skipped{false};
    // Set while the install lingers after its last interest ended.
    std::optional<std::chrono::steady_clock::time_point> unwantedSince;
    std::shared_ptr<moxygen::SubscriptionHandle> upstream;
    std::shared_ptr<moxygen::TrackConsumer> consumer;
  };

  struct TracksInterest {
    bool forward{false};
    std::shared_ptr<moxygen::Publisher::TracksPublishHandle> handle;
    folly::Executor* exec{nullptr};
  };

  struct TracksInterestKeyHash {
    size_t operator()(const TracksInterestKey& key) const {
      return folly::hash::hash_combine(
          moxygen::SessionId::hash()(key.session),
          moxygen::TrackNamespace::hash()(key.prefix)
      );
    }
  };

  struct Coverage {
    // A local track subscription covers the track.
    bool covered{false};
    // A covering subscription forwards.
    bool forward{false};
  };

  // The Scope as the relay sees it, for each request that it sends into the relay.
  Participant asParticipant();
  std::shared_ptr<moxygen::Subscriber> relaySubscriber() const;
  folly::Executor* worker() const;
  void spawn(folly::coro::Task<void> task) {
    spawnWith(worker(), shared_from_this(), std::move(task));
  }
  void runLater(std::chrono::milliseconds delay, folly::Function<void(MoshScope&)> fn);
  // The link toward ftn's Source Node, with MOSH_SOURCE set in params.
  folly::Expected<Participant, std::string>
  route(const moxygen::FullTrackName& ftn, moxygen::TrackRequestParameters& params);

  folly::coro::Task<void> attachToRelay();
  void announce(AnnounceKind kind, const moxygen::FullTrackName& ftn);
  void withdraw(AnnounceKind kind, const moxygen::FullTrackName& ftn);

  Participant
  neighborParticipant(uint64_t generation, const std::vector<NodeRef>& sources, uint64_t cost);
  // Matches the neighbours' participants and namespace routes to the sources' Announcements and
  // the Routes.
  void reconcileNeighbors();
  void withdrawNamespaces(Neighbor& neighbor);
  // The sources of view, among those behind generation's link, that announce ftn, best first. An
  // empty view names them all.
  std::vector<NodeRef> askedSources(
      uint64_t generation,
      const moxygen::FullTrackName& ftn,
      const std::vector<uint64_t>& view
  ) const;
  // Strips the view key from ftn and pins params to the sources asked: all of them, or the best.
  // The error answers the request.
  folly::Expected<Participant, std::string> pinAsked(
      uint64_t generation,
      moxygen::FullTrackName& ftn,
      moxygen::TrackRequestParameters& params,
      bool bestOnly
  );
  folly::coro::Task<void>
  installNamespace(uint64_t generation, moxygen::SessionId participant, moxygen::TrackNamespace ns);
  void addRemoteTrack(const moxygen::FullTrackName& ftn);
  void removeRemoteTrack(const moxygen::FullTrackName& ftn);
  // Installs or uninstalls ftn to match the interests and the relay's forward state.
  void reconcileTrack(const moxygen::FullTrackName& ftn);
  void reconcileTracksUnder(const moxygen::TrackNamespace& prefix);
  Coverage coverageOf(const moxygen::FullTrackName& ftn) const;
  folly::coro::Task<void> installTrack(moxygen::FullTrackName ftn, uint64_t attempt);
  void uninstallTrack(RemoteTrack& track, std::string reason);
  // Sends PUBLISH_SKIPPED for ftn to each local track subscription that covers it.
  void sendPublishSkipped(const moxygen::FullTrackName& ftn);

  std::weak_ptr<MoqxRelay> relay_;
  std::shared_ptr<MoshNode> node_;
  uint64_t scopeId_;
  bool crossExec_{false};
  bool stopped_{false};
  uint64_t nextRequestId_{1};
  // Tells an install attempt, or a local PUBLISH, from earlier ones of the same track.
  uint64_t nextAttempt_{1};
  std::shared_ptr<const ParticipantInfo> info_;

  // Local PUBLISHes, by the ID of the consumer that the relay feeds.
  folly::F14FastMap<moxygen::FullTrackName, uint64_t, moxygen::FullTrackName::hash> localPublishes_;
  // Namespaces that a local publisher announced, as the relay reported them.
  folly::F14FastSet<moxygen::TrackNamespace, moxygen::TrackNamespace::hash> localNamespaces_;
  // Each remote source's namespaces in this Scope, counted by the Announcements that name them.
  std::map<
      NodeRef,
      folly::F14FastMap<moxygen::TrackNamespace, uint32_t, moxygen::TrackNamespace::hash>>
      sourceNamespaces_;
  // By link generation.
  std::map<uint64_t, Neighbor> neighbors_;
  folly::F14NodeMap<moxygen::FullTrackName, RemoteTrack, moxygen::FullTrackName::hash>
      remoteTracks_;
  folly::F14NodeMap<TracksInterestKey, TracksInterest, TracksInterestKeyHash> interests_;
  // Live SUBSCRIBEs that this Scope forwarded, by track.
  folly::F14FastMap<moxygen::FullTrackName, uint32_t, moxygen::FullTrackName::hash>
      forwardedSubscribes_;

  std::shared_ptr<moxygen::Publisher::SubscribeNamespaceHandle> namespaceSub_;
  std::shared_ptr<moxygen::Publisher::SubscribeTracksHandle> tracksSub_;
};

} // namespace openmoq::moqx::mosh
