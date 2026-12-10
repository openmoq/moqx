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

#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQTypes.h>

namespace openmoq::moqx {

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
      std::shared_ptr<folly::Executor> worker
  );
  ~FabricParticipant();

  // Queues fn on worker. Every other method here must run there.
  void post(folly::Function<void()> fn);

  // Subscribes to the whole namespace and to every track, with forward=false.
  void attach();
  void detach();
  bool ready() const { return ready_; }

  std::shared_ptr<MoqxRelay> relay() const { return relay_.lock(); }

  // The participant behind a Participant::subscriber, or null for anyone else.
  static std::shared_ptr<FabricParticipant>
  fromSubscriber(const std::shared_ptr<moxygen::Subscriber>& subscriber);

  void onNamespace(moxygen::TrackNamespace ns, bool withdrawn);
  void onTrack(moxygen::FullTrackName ftn, bool withdrawn);
  void onSubscribe(const moxygen::FullTrackName& ftn);
  void onUnsubscribe(const moxygen::FullTrackName& ftn);

  void deliverObject(const moxygen::FullTrackName& ftn, const FabricObject& object);
  // sessionId is the ingress peering session. streamId is unique only on that session.
  void acceptEvent(
      const moxygen::FullTrackName& ftn,
      uint64_t sessionId,
      uint64_t streamId,
      const FabricStreamReader::Event& event
  );
  void finishIngress(
      const moxygen::FullTrackName& ftn,
      uint64_t sessionId,
      uint64_t streamId,
      bool reset
  );

  using moxygen::Publisher::NamespacePublishHandle::namespaceMsg;
  void namespaceMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) override;
  void namespaceDoneMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) override;

  // The relay asks for a track it routed here.
  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> callback
  ) override;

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
    uint8_t encoding{0};
    // namespaceDoneMsg withdraws one worker turn later, unless a replacement
    // publisher's namespaceMsg arrives first.
    bool donePending{false};

    bool idle() const {
      return peerSources == 0 && publish == PublishState::None && announce == AnnounceState::None &&
             !donePending;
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
    // Names the egress. An older PUBLISH's done or subscribe's reply does not touch a newer one.
    uint64_t egressGeneration{0};

    void clearIngress() {
      ingress = nullptr;
      injectedPublish = false;
    }
    void clearEgress() {
      egress = nullptr;
      egressFromPublish = false;
      egressGeneration = 0;
    }
    bool idle() const {
      return peerSources == 0 && injectAttempt == 0 && !ingress && !pulled && !peerSubscribed &&
             !announced && egressGeneration == 0;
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
  void openIngressSubgroup(IngressStream& stream);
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

  void announceNamespace(
      const moxygen::TrackNamespace& ns,
      NamespaceState::AnnounceState reason,
      uint8_t encoding
  );
  void withdrawAnnouncedNamespace(const moxygen::TrackNamespace& ns);
  // Draft of an announced namespace that covers ns. The longest match wins.
  std::optional<uint8_t> announcedEncoding(const moxygen::TrackNamespace& ns) const;
  // Draft of the publisher whose request is running, when it is not this participant.
  std::optional<uint8_t> requesterEncoding() const;
  // generation is the publication that is ending. A newer one keeps the announcement.
  void onLocalTrackDone(const moxygen::FullTrackName& ftn, uint64_t generation);
  void sendLocalObject(const moxygen::FullTrackName& ftn, FabricObject object);
  void endLocalSubgroup(
      const moxygen::FullTrackName& ftn,
      uint64_t group,
      uint64_t subgroup,
      bool reset
  );
  void setEgressForward(const moxygen::FullTrackName& ftn, bool forward);
  // Subscribes ftn through the relay when a peer wants it and no local PUBLISH carries it.
  void subscribeThroughRelay(const moxygen::FullTrackName& ftn);
  void cancelRelaySubscribe(const moxygen::FullTrackName& ftn);
  folly::coro::Task<void> runRelaySubscribe(moxygen::FullTrackName ftn, uint64_t generation);
  bool relaySubscribeCurrent(const moxygen::FullTrackName& ftn, uint64_t generation);
  void
  deliverPulledObject(const moxygen::FullTrackName& ftn, uint64_t generation, FabricObject object);
  void endPulledSubgroup(
      const moxygen::FullTrackName& ftn,
      uint64_t generation,
      uint64_t group,
      uint64_t subgroup,
      bool reset
  );
  void finishRelaySubscribe(const moxygen::FullTrackName& ftn, uint64_t generation);

  // Weak so a core that owns this participant can also be its announcer.
  std::weak_ptr<FabricAnnouncer> announcer_;
  std::weak_ptr<MoqxRelay> relay_;
  std::shared_ptr<folly::Executor> worker_;
  std::shared_ptr<const ParticipantInfo> info_;
  bool crossExec_{false};
  bool ready_{false};
  bool released_{false};
  // Request ids, injection attempts, and egress generations.
  uint64_t nextId_{1};

  std::shared_ptr<SubscribeNamespaceHandle> namespaceSub_;
  std::shared_ptr<SubscribeTracksHandle> tracksSub_;

  // Node maps: pointers into them are held across relay calls that can re-enter and insert.
  folly::F14NodeMap<moxygen::TrackNamespace, NamespaceState, moxygen::TrackNamespace::hash>
      namespaces_;
  folly::F14NodeMap<moxygen::FullTrackName, TrackState, moxygen::FullTrackName::hash> tracks_;
  // By (peering session, QUIC stream id) alone: looked up per object, and a stream carries one
  // track.
  folly::F14NodeMap<std::pair<uint64_t, uint64_t>, IngressStream> ingressStreams_;
};

} // namespace openmoq::moqx
