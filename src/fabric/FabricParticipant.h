/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "fabric/FabricAnnouncer.h"
#include "relay/Participant.h"

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

#include <folly/Executor.h>
#include <folly/Function.h>
#include <folly/Try.h>
#include <folly/container/F14Map.h>
#include <folly/hash/Hash.h>

#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQTypes.h>

namespace openmoq::moqx {

class FabricEgressTrack;
class MoqxRelay;

// One participant for every peer. moq-fabric collapses peers into one subscribe
// per track, so the relay sees a single publisher and a single subscriber.
//
// It reaches the relay the way a session does: every method runs on worker, an
// I/O executor, and requests go through the relay's session filters. Peer
// announces are published into the relay. Local publishes are announced back
// out. A peer subscribe to a track without a PUBLISH subscribes through the relay.
class FabricParticipant : public moxygen::Publisher,
                          public moxygen::Subscriber,
                          public moxygen::Publisher::NamespacePublishHandle,
                          public std::enable_shared_from_this<FabricParticipant> {
public:
  FabricParticipant(
      std::shared_ptr<FabricAnnouncer> announcer,
      std::shared_ptr<MoqxRelay> relay,
      std::shared_ptr<folly::Executor> worker,
      FabricAnnouncer::Scope scope
  );
  ~FabricParticipant();

  // Queues fn on worker. Every other method here must run there.
  void post(folly::Function<void()> fn);

  // Subscribes to the whole namespace and to every track, with forward=false.
  void attach();
  void detach();
  bool ready() const { return ready_; }
  bool released() const { return released_; }

  std::shared_ptr<MoqxRelay> relay() const { return relay_.lock(); }
  FabricAnnouncer::Scope scope() const { return scope_; }

  // The participant behind a Participant::subscriber, or null for anyone else.
  static std::shared_ptr<FabricParticipant>
  fromSubscriber(const std::shared_ptr<moxygen::Subscriber>& subscriber);

  void onNamespace(moxygen::TrackNamespace ns, bool withdrawn);
  void onTrack(moxygen::FullTrackName ftn, bool withdrawn);
  void onSubscribe(const moxygen::FullTrackName& ftn);
  void onUnsubscribe(const moxygen::FullTrackName& ftn);

  void deliverObject(const moxygen::FullTrackName& ftn, const FabricObject& object);
  // streamId is assigned by moq-fabric and unique on this node across peering sessions.
  void acceptEvent(
      const moxygen::FullTrackName& ftn,
      uint64_t streamId,
      const FabricStreamReader::Event& event
  );
  void finishIngress(const moxygen::FullTrackName& ftn, uint64_t streamId, bool reset);

  using moxygen::Publisher::NamespacePublishHandle::namespaceMsg;
  void namespaceMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) override;
  void namespaceDoneMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) override;

  // The relay asks for a track it routed here.
  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> callback
  ) override;

  // The relay asks for past objects of a track routed here. Standalone FETCH only.
  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override;
  // The relay asks about a track routed here that it has no subscription for.
  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus trackStatus) override;

  // A local PUBLISH, delivered because of the subscribeTracks() in attach().
  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::SubscriptionHandle> handle
  ) override;

private:
  friend class MoqxRelay;
  friend class FabricPullHandle;
  friend class FabricEgressTrack;
  friend class FabricEgressSubgroup;

  struct NamespaceState {
    // Peer announces still in force. Our publish ends at zero.
    uint32_t peerSources{0};
    // Our PUBLISH_NAMESPACE into the relay. Canceled: withdrawn before the relay accepted it.
    enum class PublishState { None, Pending, Canceled, Published } publish{PublishState::None};
    std::shared_ptr<PublishNamespaceHandle> publishHandle;
    // To moq-fabric. A namespace subscription's announce outlives the local tracks under it.
    enum class AnnounceState { None, ForTrack, ForSubscription } announce{AnnounceState::None};
    // Local tracks under this namespace that are announced to moq-fabric.
    uint32_t announcedTracks{0};
    // namespaceDoneMsg withdraws one worker turn later, unless a replacement
    // publisher's namespaceMsg arrives first.
    bool donePending{false};

    bool idle() const {
      return peerSources == 0 && publish == PublishState::None && announce == AnnounceState::None &&
             announcedTracks == 0 && !donePending;
    }
  };

  struct IngressStream {
    moxygen::FullTrackName ftn;
    uint64_t group{0};
    uint64_t subgroup{0};
    uint8_t priority{0};
    moxygen::BeginSubgroupOptions options{};
    bool sawObject{false};
    // Null while the relay is not taking the subgroup.
    std::shared_ptr<moxygen::SubgroupConsumer> consumer;
  };
  struct TrackState {
    // Peer announces still in force. The injected publish ends only at zero.
    uint32_t peerSources{0};
    // The injection attempt that owns the name. A rejected install clears only its own.
    uint64_t injectAttempt{0};
    // The relay's consumer for the track. The relay allows one.
    std::shared_ptr<moxygen::TrackConsumer> ingress;
    // ingress is our PUBLISH of a peer's track, rather than a SUBSCRIBE the relay routed here.
    bool injectedPublish{false};
    bool pulled{false};
    bool peerSubscribed{false};
    bool announced{false};
    // A local PUBLISH, or our SUBSCRIBE through the relay. Null while that SUBSCRIBE is in flight.
    std::shared_ptr<moxygen::SubscriptionHandle> egress;
    bool egressFromPublish{false};
    // The consumer of the current egress. A replaced egress's callbacks name another one.
    // Compared, never dereferenced.
    const FabricEgressTrack* egressConsumer{nullptr};
    // The egress that PUBLISH_DONE ended last, while no newer one is installed. Only its open
    // subgroups still finish. Compared, never dereferenced.
    const FabricEgressTrack* drainingConsumer{nullptr};
    // The relay now routes the track to a publisher announced while our SUBSCRIBE through the
    // relay was open. When that SUBSCRIBE ends, a new one reaches the new publisher.
    bool newPublisher{false};
    // A peer ended the routed subscribe's track. Its PUBLISH_DONE waits for the open subgroups.
    bool ended{false};

    void clearIngress() {
      ingress = nullptr;
      injectedPublish = false;
      ended = false;
    }
    void clearEgress() {
      egress = nullptr;
      egressFromPublish = false;
      egressConsumer = nullptr;
      newPublisher = false;
    }
    bool idle() const {
      return peerSources == 0 && injectAttempt == 0 && !ingress && !pulled && !peerSubscribed &&
             !announced && !egressConsumer;
    }
  };

  void releaseState();
  Participant asParticipant();
  // The relay's session filters. Null once the relay is gone.
  std::shared_ptr<moxygen::Publisher> relayPublisher() const;
  std::shared_ptr<moxygen::Subscriber> relaySubscriber() const;
  folly::coro::Task<void> attachToRelay();
  template <typename T> void spawn(folly::coro::Task<T> task);
  std::shared_ptr<FabricAnnouncer> announcer() const { return announcer_.lock(); }

  TrackState* findTrack(const moxygen::FullTrackName& ftn);
  void eraseIfIdle(const moxygen::FullTrackName& ftn);
  NamespaceState* findNamespace(const moxygen::TrackNamespace& ns);
  void eraseIfIdle(const moxygen::TrackNamespace& ns);

  folly::coro::Task<void> publishPeerNamespace(moxygen::TrackNamespace ns);
  folly::coro::Task<void> publishPeerTrack(moxygen::FullTrackName ftn);
  // Ends the injected track after the last peer source withdraws it.
  void dropPeerTrack(const moxygen::FullTrackName& ftn);
  // Sends PUBLISH_DONE on the injected publish of ftn. A routed subscribe is left alone.
  void endInjectedPublish(const moxygen::FullTrackName& ftn, std::string reason);
  // Closes subgroups for a track. The publish itself stays until dropPeerTrack.
  void closePeerIngressStreams(const moxygen::FullTrackName& ftn);
  // The moq-fabric stream id.
  using StreamKey = uint64_t;
  using IngressMap = folly::F14NodeMap<StreamKey, IngressStream>;
  // Erases the record and, if it is the newest stream for its subgroup, that index entry.
  IngressMap::iterator eraseIngress(IngressMap::iterator it);
  void addIngress(StreamKey key, IngressStream stream);
  void openIngressSubgroup(IngressStream& stream);
  // A peer sent the track end for ftn. A routed subscribe gets PUBLISH_DONE once its open
  // subgroups have finished.
  void onPeerTrackEnd(const moxygen::FullTrackName& ftn);
  void finishEndedTrack(const moxygen::FullTrackName& ftn);
  std::shared_ptr<moxygen::TrackConsumer> ingressConsumer(const moxygen::FullTrackName& ftn) const;
  // forward=0 for ftn: resets its open subgroups and keeps their headers, since
  // moq-fabric keeps sending them.
  void pauseIngress(const moxygen::FullTrackName& ftn);
  // forward=1 for ftn: opens again each subgroup that is still arriving. The relay's
  // forwarder skips subscribers that cancelled it.
  void reopenIngress(const moxygen::FullTrackName& ftn);
  // Fabric subscribe for a track that a local subscriber or the injected publish wants.
  void pull(const moxygen::FullTrackName& ftn);
  void unpull(const moxygen::FullTrackName& ftn);

  void announceNamespace(const moxygen::TrackNamespace& ns, NamespaceState::AnnounceState reason);
  void withdrawAnnouncedNamespace(const moxygen::TrackNamespace& ns);
  // Callbacks from an egress consumer. Each acts only while consumer is the track's current one.
  TrackState* currentEgress(const moxygen::FullTrackName& ftn, const FabricEgressTrack* consumer);
  // Whether consumer's objects and subgroup ends go to the peers.
  bool forwardsEgress(const moxygen::FullTrackName& ftn, const FabricEgressTrack* consumer);
  // A new egress for ftn: resets the subgroups an earlier one left open, so it starts new
  // streams, and ends any draining.
  void installEgress(const moxygen::FullTrackName& ftn, TrackState& track);
  // Whether the relay routes ftn by ns: no longer namespace covering ftn is advertised.
  bool routesBy(const moxygen::TrackNamespace& ns, const moxygen::FullTrackName& ftn);
  // Whether a local publisher still advertises a prefix of ns with fewer than size parts.
  bool announcedBelow(const moxygen::TrackNamespace& ns, size_t size);
  // After withdrawn ends, the relay routes the tracks it routed by a less specific namespace
  // still advertised, or by none. Their egress has a new publisher to subscribe to when it
  // ends only in the first case.
  void routeByLessSpecific(const moxygen::TrackNamespace& withdrawn);
  void egressObject(
      const moxygen::FullTrackName& ftn,
      const FabricEgressTrack* consumer,
      FabricObject object
  );
  void egressEnd(
      const moxygen::FullTrackName& ftn,
      const FabricEgressTrack* consumer,
      uint64_t group,
      uint64_t subgroup,
      bool reset
  );
  // trackEnded: PUBLISH_DONE said TRACK_ENDED or MALFORMED_TRACK. Any other end, such as a lost
  // publisher, is not sent to peers as a track end.
  void egressDone(
      const moxygen::FullTrackName& ftn,
      const FabricEgressTrack* consumer,
      bool replaced,
      bool trackEnded
  );
  // The local PUBLISH of ftn ended. A replacement publish keeps the announcement.
  void onLocalTrackDone(const moxygen::FullTrackName& ftn);
  void setEgressForward(const moxygen::FullTrackName& ftn, bool forward);
  // Subscribes ftn through the relay when a peer wants it and no local PUBLISH carries it.
  void subscribeThroughRelay(const moxygen::FullTrackName& ftn);
  // The relay serves a PUBLISH to the participant through the participant's existing
  // forwarder subscriber for the track, so a PUBLISH that takes over drops the handle
  // without unsubscribing.
  void cancelRelaySubscribe(const moxygen::FullTrackName& ftn, bool unsubscribe = true);
  folly::coro::Task<void>
  runRelaySubscribe(moxygen::FullTrackName ftn, std::shared_ptr<FabricEgressTrack> consumer);

  // Weak so a core that owns this participant can also be its announcer.
  std::weak_ptr<FabricAnnouncer> announcer_;
  std::weak_ptr<MoqxRelay> relay_;
  std::shared_ptr<folly::Executor> worker_;
  FabricAnnouncer::Scope scope_;
  std::shared_ptr<const ParticipantInfo> info_;
  bool crossExec_{false};
  bool ready_{false};
  bool released_{false};
  // Request ids and injection attempts.
  uint64_t nextId_{1};

  std::shared_ptr<SubscribeNamespaceHandle> namespaceSub_;
  std::shared_ptr<SubscribeTracksHandle> tracksSub_;

  // Node maps: pointers into them are held across relay calls that can re-enter and insert.
  folly::F14NodeMap<moxygen::TrackNamespace, NamespaceState, moxygen::TrackNamespace::hash>
      namespaces_;
  folly::F14NodeMap<moxygen::FullTrackName, TrackState, moxygen::FullTrackName::hash> tracks_;
  // By moq-fabric stream id alone: looked up per object, and a stream carries one track.
  IngressMap ingressStreams_;
  // The records in ingressStreams_ per track. Not in TrackState, which can be erased while
  // its streams are open.
  folly::F14FastMap<moxygen::FullTrackName, size_t, moxygen::FullTrackName::hash> ingressCounts_;
  struct SubgroupKey {
    moxygen::FullTrackName ftn;
    uint64_t group{0};
    uint64_t subgroup{0};
    bool operator==(const SubgroupKey&) const = default;
    struct Hash {
      size_t operator()(const SubgroupKey& k) const {
        return folly::hash::hash_combine(
            moxygen::FullTrackName::hash()(k.ftn),
            k.group,
            k.subgroup
        );
      }
    };
  };
  // The newest stream for each subgroup. A later header for the subgroup supersedes it.
  folly::F14FastMap<SubgroupKey, StreamKey, SubgroupKey::Hash> subgroupStreams_;
};

} // namespace openmoq::moqx
