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
      const FabricStreamReader::Event& event,
      uint64_t pullGeneration = 0
  );
  void finishIngress(
      const moxygen::FullTrackName& ftn,
      uint64_t sessionId,
      uint64_t streamId,
      bool reset,
      uint64_t pullGeneration = 0,
      bool endPull = false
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

  struct PeerNamespace {
    bool cancel{false};
    std::shared_ptr<PublishNamespaceHandle> handle;
  };

  void releaseState();
  Participant asParticipant();
  // The relay's session filters. Null once the relay is gone.
  std::shared_ptr<moxygen::Publisher> relayPublisher() const;
  std::shared_ptr<moxygen::Subscriber> relaySubscriber() const;
  folly::coro::Task<void> attachToRelay();
  folly::coro::Task<void> publishPeerNamespace(moxygen::TrackNamespace ns);
  folly::coro::Task<void> publishPeerTrack(moxygen::FullTrackName ftn);
  void withdrawPeerNamespace(const moxygen::TrackNamespace& ns);
  // Ends the injected track after the last peer source withdraws it.
  void dropPeerTrack(const moxygen::FullTrackName& ftn);
  // Closes subgroups for a track. The publish itself stays until dropPeerTrack.
  void closePeerIngressStreams(const moxygen::FullTrackName& ftn);

  // Fabric subscribe for a track that a local subscriber or the injected publish wants.
  void pull(const moxygen::FullTrackName& ftn);
  void unpull(const moxygen::FullTrackName& ftn);
  void setEgressForward(const moxygen::FullTrackName& ftn, bool forward);
  // Subscribes ftn through the relay when a peer wants it and no local PUBLISH carries it.
  void subscribeThroughRelay(const moxygen::FullTrackName& ftn);
  void cancelRelaySubscribe(const moxygen::FullTrackName& ftn);
  folly::coro::Task<void> runRelaySubscribe(moxygen::FullTrackName ftn, uint64_t generation);
  bool relaySubscribeCurrent(const moxygen::FullTrackName& ftn, uint64_t generation) const;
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
  // generation is the publication that is ending. A newer one keeps the announcement.
  void onLocalTrackDone(const moxygen::FullTrackName& ftn, uint64_t generation);
  void sendLocalObject(const moxygen::FullTrackName& ftn, FabricObject object);
  void endLocalSubgroup(
      const moxygen::FullTrackName& ftn,
      uint64_t group,
      uint64_t subgroup,
      bool reset
  );
  void
  announceNamespaceOnce(const moxygen::TrackNamespace& ns, bool fromSubscription, uint8_t encoding);
  // Draft of an announced namespace that covers ns. The longest match wins.
  std::optional<uint8_t> announcedEncoding(const moxygen::TrackNamespace& ns) const;
  // Draft of the publisher whose request is running, when it is not this participant.
  std::optional<uint8_t> requesterEncoding() const;
  void withdrawAnnouncedNamespace(const moxygen::TrackNamespace& ns);

  template <typename T> void spawn(folly::coro::Task<T> task);

  std::vector<std::shared_ptr<moxygen::TrackConsumer>>
  ingressTargets(const moxygen::FullTrackName& ftn) const;
  void writeObject(const moxygen::FullTrackName& ftn, const FabricObject& object);
  // Opens the subgroup on every ingress consumer. beginsWithFirstObject is cleared
  // when the object is not the first, so a reopened stream does not claim object 0.
  bool openIngressSubgroup(
      const moxygen::FullTrackName& ftn,
      uint64_t sessionId,
      uint64_t streamId,
      uint64_t objectId,
      bool firstObject
  );
  bool pullGenerationRetired(const moxygen::FullTrackName& ftn, uint64_t generation) const;
  // Drops the generation once no stream of this subgroup is left.
  void
  retireIngressGeneration(const moxygen::FullTrackName& ftn, uint64_t group, uint64_t subgroup);

  std::shared_ptr<FabricAnnouncer> announcer() const { return announcer_.lock(); }

  // Weak so a core that owns this participant can also be its announcer.
  std::weak_ptr<FabricAnnouncer> announcer_;
  std::weak_ptr<MoqxRelay> relay_;
  std::shared_ptr<folly::Executor> worker_;
  std::shared_ptr<const ParticipantInfo> info_;
  bool crossExec_{false};
  bool ready_{false};
  bool attached_{false};
  bool released_{false};
  uint64_t nextRequest_{1};

  std::shared_ptr<SubscribeNamespaceHandle> namespaceSub_;
  std::shared_ptr<SubscribeTracksHandle> tracksSub_;

  std::map<moxygen::TrackNamespace, PeerNamespace> peerNamespaces_;
  std::map<moxygen::FullTrackName, std::shared_ptr<moxygen::TrackConsumer>> ingress_;
  // Local subscribers the relay routed here.
  std::map<moxygen::FullTrackName, std::vector<std::shared_ptr<moxygen::TrackConsumer>>>
      pullConsumers_;
  // group, subgroup, and header options stay after the consumers are reset.
  // A subscriber that returns mid-subgroup needs them to open the stream again.
  struct IngressSubgroup {
    uint64_t group{0};
    uint64_t subgroup{0};
    uint8_t priority{0};
    // Header order for this group and subgroup. A newer stream of a different
    // subgroup does not retire this one.
    uint64_t generation{0};
    // An object arrived on this stream, whether or not a consumer accepted it.
    bool sawObject{false};
    bool delivered{false};
    moxygen::BeginSubgroupOptions options{};
    std::vector<std::shared_ptr<moxygen::SubgroupConsumer>> consumers;
    // Pull acquire that opened this stream. An older reset does not close a later one.
    uint64_t pullGeneration{0};
  };
  // QUIC stream ids are reused across peering sessions, so the session is part of the key.
  struct IngressStreamKey {
    uint64_t sessionId{0};
    moxygen::FullTrackName name;
    uint64_t streamId{0};
    bool operator<(const IngressStreamKey& other) const {
      return std::tie(sessionId, name, streamId) <
             std::tie(other.sessionId, other.name, other.streamId);
    }
  };
  std::map<IngressStreamKey, IngressSubgroup> ingressStreams_;
  // A new stream for one subgroup must not retire a different subgroup.
  struct IngressGenKey {
    moxygen::FullTrackName ftn;
    uint64_t group{0};
    uint64_t subgroup{0};
    bool operator<(const IngressGenKey& other) const {
      return std::tie(ftn, group, subgroup) < std::tie(other.ftn, other.group, other.subgroup);
    }
  };
  std::map<IngressGenKey, uint64_t> ingressGeneration_;
  // Highest pull generation whose streams were reset, per track.
  std::map<moxygen::FullTrackName, uint64_t> retiredPullGeneration_;
  // Peer announces still in force. A withdraw removes the inject only at zero,
  // so an announce-before-withdraw replacement stays up.
  std::map<moxygen::TrackNamespace, uint32_t> namespaceSources_;
  std::map<moxygen::FullTrackName, uint32_t> trackSources_;
  // Attempt that currently owns the injected name. A rejected install clears only its own.
  std::map<moxygen::FullTrackName, uint64_t> originated_;
  uint64_t nextOriginated_{1};
  std::set<moxygen::FullTrackName> pulled_;
  // Peered subscribes that still want a track.
  std::set<moxygen::FullTrackName> peerTracks_;
  struct RelaySubscribe {
    bool cancel{false};
    uint64_t generation{0};
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle;
  };
  std::map<moxygen::FullTrackName, RelaySubscribe> relaySubscribes_;
  uint64_t nextRelaySubscribe_{1};

  std::map<moxygen::FullTrackName, std::shared_ptr<moxygen::SubscriptionHandle>> egress_;
  std::set<moxygen::FullTrackName> announcedTracks_;
  // Latest local publication of a track. An older publishDone must not withdraw it.
  std::map<moxygen::FullTrackName, uint64_t> localPublishGeneration_;
  uint64_t nextLocalPublish_{1};
  struct AnnouncedNamespace {
    bool announced{false};
    bool subscription{false};
    uint8_t encoding{0};
  };
  std::map<moxygen::TrackNamespace, AnnouncedNamespace> announcedNamespaces_;
  // namespaceDoneMsg withdraws one worker turn later, unless a replacement
  // publisher's namespaceMsg arrives first.
  std::set<moxygen::TrackNamespace> pendingNamespaceDone_;
};

} // namespace openmoq::moqx
