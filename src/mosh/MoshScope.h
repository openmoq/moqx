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
  // The Scope as the service's relay sees it.
  Participant participant() { return asParticipant(); }
  // A peer's request that names this node, while the node has a publisher of the track.
  folly::coro::Task<SubscribeResult>
  serveOwn(moxygen::SubscribeRequest sub, std::shared_ptr<moxygen::TrackConsumer> consumer);
  void forgetOwnServe(const moxygen::FullTrackName& ftn, uint64_t id);
  // The relay's report of the sessions that still feed ftn.
  void
  onTrackSources(const moxygen::FullTrackName& ftn, const std::vector<moxygen::SessionId>& sources);

  // source's Announcements in this Scope that were added, re-costed or withdrawn.
  void applyRemoteAnnouncements(const NodeRef& source, const AnnouncementMirror::Changes& changes);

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
  struct RemoteNamespace {
    uint32_t announcementCount{0};
    bool pending{false};
    std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle> handle;
  };

  // A Source Node as the relay sees it: a namespace publisher of its own, whose requests go to
  // that node. The relay merges the tracks that several Source Nodes serve.
  struct RemoteSource {
    Participant participant;
    folly::F14NodeMap<moxygen::TrackNamespace, RemoteNamespace, moxygen::TrackNamespace::hash>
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

  class OwnTrackConsumer;
  struct OwnServe {
    std::shared_ptr<OwnTrackConsumer> consumer;
    std::shared_ptr<moxygen::SubscriptionHandle> handle;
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
  // The node's relay, for a request that a Source Node's participant pinned to that node.
  folly::Expected<std::shared_ptr<moxygen::Publisher>, std::string>
  sourceRelay(moxygen::FullTrackName& ftn, moxygen::TrackRequestParameters& params);
  // The link toward ftn's Source Node, with MOSH_SOURCE set in params.
  folly::Expected<Participant, std::string>
  route(const moxygen::FullTrackName& ftn, moxygen::TrackRequestParameters& params);

  folly::coro::Task<void> attachToRelay();
  void announce(AnnounceKind kind, const moxygen::FullTrackName& ftn);
  void withdraw(AnnounceKind kind, const moxygen::FullTrackName& ftn);

  Participant sourceParticipant(const NodeRef& source);
  void addRemoteNamespace(const NodeRef& source, const moxygen::TrackNamespace& ns);
  void removeRemoteNamespace(const NodeRef& source, const moxygen::TrackNamespace& ns);
  folly::coro::Task<void> installNamespace(NodeRef source, moxygen::TrackNamespace ns);
  // Erases source once it has no namespaces left.
  void eraseNamespace(const NodeRef& source, const moxygen::TrackNamespace& ns);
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
  std::map<NodeRef, RemoteSource> remoteSources_;
  folly::F14NodeMap<moxygen::FullTrackName, RemoteTrack, moxygen::FullTrackName::hash>
      remoteTracks_;
  folly::F14NodeMap<TracksInterestKey, TracksInterest, TracksInterestKeyHash> interests_;
  // Peers' requests that name this node, by track.
  folly::
      F14NodeMap<moxygen::FullTrackName, std::map<uint64_t, OwnServe>, moxygen::FullTrackName::hash>
          ownServes_;
  // Live SUBSCRIBEs that this Scope forwarded, by track.
  folly::F14FastMap<moxygen::FullTrackName, uint32_t, moxygen::FullTrackName::hash>
      forwardedSubscribes_;

  std::shared_ptr<moxygen::Publisher::SubscribeNamespaceHandle> namespaceSub_;
  std::shared_ptr<moxygen::Publisher::SubscribeTracksHandle> tracksSub_;
};

} // namespace openmoq::moqx::mosh
