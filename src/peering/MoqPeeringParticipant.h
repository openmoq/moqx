/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "peering/PeeringAnnouncer.h"
#include "relay/Participant.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

#include <folly/Function.h>
#include <folly/Try.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>

#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQTypes.h>

namespace openmoq::moqx {

class MoqxRelay;

// Runs queued local-forwarder ingress tasks. Tests call this from their executor pump.
void drainFabricDelivery();

// One participant for every peer. moq-fabric collapses peers into one subscribe
// per track, so the relay sees a single publisher and a single subscriber.
// Peer announces are published into the relay. Local publishes are announced
// back out. A PUBLISH_NAMESPACE stays here: a matching local or peered subscribe
// subscribes that track from the client that published the namespace. Objects
// use the track consumers the relay already gives a client.
//
// announcer is kept alive until in-flight relay callbacks finish. Callbacks that
// touch the relay run on the relay executor.
class MoqPeeringParticipant : public moxygen::Publisher,
                              public moxygen::Subscriber,
                              public moxygen::Publisher::NamespacePublishHandle,
                              public std::enable_shared_from_this<MoqPeeringParticipant> {
public:
  MoqPeeringParticipant(
      std::shared_ptr<PeeringAnnouncer> announcer,
      std::shared_ptr<MoqxRelay> relay
  );
  ~MoqPeeringParticipant();

  // Subscribes to the whole namespace and to every track, with forward=false.
  // A later peer subscribe turns forwarding on for that track only.
  void attach();
  void detach();
  bool ready() const { return ready_.load(std::memory_order_acquire); }

  std::shared_ptr<MoqxRelay> relay() const { return relay_.lock(); }

  void onNamespace(moxygen::TrackNamespace ns, bool withdrawn);
  void onTrack(moxygen::FullTrackName ftn, bool withdrawn);
  void onSubscribe(const moxygen::FullTrackName& ftn);
  void onUnsubscribe(const moxygen::FullTrackName& ftn);
  // Queues fn on the local-forwarder publisher executor. fn is taken by value.
  // False means it was not queued. The caller does not get fn back.
  bool postPublisher(folly::Function<void()> fn);

  void deliverObject(const moxygen::FullTrackName& ftn, const PeeringObject& object);
  // sessionId is the ingress peering session. streamId is unique only on that session.
  void acceptEvent(
      const moxygen::FullTrackName& ftn,
      uint64_t sessionId,
      uint64_t streamId,
      const PeeringStreamReader::Event& event,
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

  folly::coro::Task<SubscribeResult> subscribe(
      moxygen::SubscribeRequest sub,
      std::shared_ptr<moxygen::TrackConsumer> callback
  ) override;

  PublishResult publish(
      moxygen::PublishRequest pub,
      std::shared_ptr<moxygen::SubscriptionHandle> handle
  ) override;

private:
  friend class MoqxRelay;

  struct PeerNamespace {
    bool cancel{false};
    std::shared_ptr<PublishNamespaceHandle> handle;
  };

  void prepare();
  // Drops ingress consumers and subscriptions. The relay executor must still be
  // alive: those consumers post their destruction there. stopDelivery is false
  // when the caller still has to drain executors that the drop posts to.
  void releaseState(bool stopDelivery = true);
  folly::coro::Task<void> attachOnRelay();
  // Egress setup for a local publish. Runs on relayExec_. False rejects the publish.
  bool startEgress(
      const moxygen::FullTrackName& ftn,
      std::shared_ptr<moxygen::SubscriptionHandle> handle,
      uint64_t generation
  );
  // PUBLISH_OK for a local publish. Read on relayExec_. rejected is set by the
  // startEgress() call queued ahead of this read, or is null when there is none.
  static folly::coro::Task<folly::Expected<moxygen::PublishOk, moxygen::PublishError>> egressReply(
      std::weak_ptr<MoqPeeringParticipant> self,
      moxygen::FullTrackName ftn,
      moxygen::RequestID requestID,
      std::shared_ptr<const bool> rejected
  );
  folly::coro::Task<void> publishPeerNamespace(moxygen::TrackNamespace ns);
  folly::coro::Task<void> publishPeerTrack(moxygen::FullTrackName ftn);
  void withdrawPeerNamespace(const moxygen::TrackNamespace& ns);
  // Ends the injected track after the last peer source withdraws it.
  void dropPeerTrack(const moxygen::FullTrackName& ftn);
  // Closes subgroups for a track. The publish itself stays until dropPeerTrack.
  void closePeerIngressStreams(const moxygen::FullTrackName& ftn);

  void pull(const moxygen::FullTrackName& ftn);
  void unpull(const moxygen::FullTrackName& ftn);
  void setEgressForward(const moxygen::FullTrackName& ftn, bool forward);
  // Subscribes ftn from the client that published a covering namespace.
  void pullPublishedNamespace(const moxygen::TrackNamespace& ns);
  // retry is set when a subscribe was rejected before the track existed.
  void pullTrack(const moxygen::FullTrackName& ftn, bool retry = false);
  void cancelNamespacePull(const moxygen::FullTrackName& ftn);
  bool hasLocalSubscription(const moxygen::FullTrackName& ftn) const;
  folly::coro::Task<void> subscribeNamespacePublisher(
      moxygen::FullTrackName ftn,
      uint64_t generation,
      std::shared_ptr<moxygen::Publisher> publisher
  );
  void finishNamespacePull(
      const moxygen::FullTrackName& ftn,
      uint64_t generation,
      folly::Try<moxygen::Publisher::SubscribeResult> result
  );
  bool namespacePullCurrent(const moxygen::FullTrackName& ftn, uint64_t generation) const;
  void postPulledObject(moxygen::FullTrackName ftn, uint64_t generation, PeeringObject object);
  void postPulledEnd(
      moxygen::FullTrackName ftn,
      uint64_t generation,
      uint64_t group,
      uint64_t subgroup,
      bool reset
  );
  void postPullFinished(moxygen::FullTrackName ftn, uint64_t generation);
  void
  deliverPulledObject(const moxygen::FullTrackName& ftn, uint64_t generation, PeeringObject object);
  // generation is the publication that is ending. A newer one keeps the announcement.
  void onLocalTrackDone(const moxygen::FullTrackName& ftn, uint64_t generation);
  // Runs onLocalTrackDone on relayExec_.
  void postLocalTrackDone(const moxygen::FullTrackName& ftn, uint64_t generation);
  void sendLocalObject(const moxygen::FullTrackName& ftn, PeeringObject object);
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
  void withdrawAnnouncedNamespace(const moxygen::TrackNamespace& ns);

  template <typename T> void spawn(folly::coro::Task<T> task);

  std::vector<std::shared_ptr<moxygen::TrackConsumer>>
  ingressTargets(const moxygen::FullTrackName& ftn) const;
  void writeObject(const moxygen::FullTrackName& ftn, const PeeringObject& object);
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

  Participant asParticipant() const;

  std::shared_ptr<PeeringAnnouncer> announcer() const { return announcer_.lock(); }

  void runOnPublisher(folly::Function<void()> fn);
  void startDeliveryThread();
  void stopDeliveryThread();
  folly::EventBase* publisherEvb() const { return deliveryEvb_.load(std::memory_order_acquire); }
  bool onDeliveryThread() const {
    auto* evb = publisherEvb();
    return evb && evb->isInEventBaseThread();
  }

  // Weak so a core that owns this participant can also be its announcer.
  std::weak_ptr<PeeringAnnouncer> announcer_;
  std::weak_ptr<MoqxRelay> relay_;
  // Local-forwarder mode writes ingress here, not on relayExec_.
  // deliveryMu_ serializes starting and stopping the thread. postPublisher()
  // reads deliveryEvb_ in an RCU read section and takes no lock.
  std::mutex deliveryMu_;
  std::unique_ptr<folly::ScopedEventBaseThread> deliveryThread_;
  std::unique_ptr<moxygen::MoQFollyExecutorImpl> deliveryExec_;
  std::atomic<folly::EventBase*> deliveryEvb_{nullptr};
  std::shared_ptr<const ParticipantInfo> info_;
  folly::Executor* executor_{nullptr};
  std::atomic<bool> ready_{false};
  bool attached_{false};
  // Set by releaseState(). Egress setup queued after that is rejected.
  bool released_{false};
  uint64_t nextRequest_{1};

  std::shared_ptr<SubscribeNamespaceHandle> namespaceSub_;
  std::shared_ptr<SubscribeTracksHandle> tracksSub_;

  std::map<moxygen::TrackNamespace, PeerNamespace> peerNamespaces_;
  std::map<moxygen::FullTrackName, std::shared_ptr<moxygen::TrackConsumer>> ingress_;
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
  // Peered subscribes that still want a track. Used to pull a PUBLISH_NAMESPACE client.
  std::set<moxygen::FullTrackName> peerTracks_;
  struct NamespacePull {
    bool cancel{false};
    bool retried{false};
    uint64_t generation{0};
    moxygen::SessionId publisher{};
    std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle;
  };
  std::map<moxygen::FullTrackName, NamespacePull> namespacePulls_;
  uint64_t nextPull_{1};

  std::map<moxygen::FullTrackName, std::shared_ptr<moxygen::SubscriptionHandle>> egress_;
  // Last forward flag a peer subscribe asked for. PUBLISH_OK is filled from this
  // when the relay reads it, so a subscribe that arrived first is not cleared
  // by a later forward=false ok.
  std::map<moxygen::FullTrackName, bool> egressForward_;
  std::set<moxygen::FullTrackName> announcedTracks_;
  // Latest local publication of a track. An older publishDone must not withdraw it.
  std::map<moxygen::FullTrackName, uint64_t> localPublishGeneration_;
  // Used only by publish(), on info_->executor.
  uint64_t nextLocalPublish_{1};
  struct AnnouncedNamespace {
    bool announced{false};
    bool subscription{false};
    uint8_t encoding{0};
  };
  std::map<moxygen::TrackNamespace, AnnouncedNamespace> announcedNamespaces_;

  friend class PeeringIngressHandle;
  friend class PeeringPullHandle;
  friend class PeeringEgressTrack;
  friend class PeeringEgressSubgroup;
};

} // namespace openmoq::moqx
