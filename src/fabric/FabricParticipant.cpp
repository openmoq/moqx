/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricParticipant.h"

#include "MoqxRelay.h"
#include "SafeTrackName.h"
#include "relay/PlainRouteCodec.h"
#include "relay/PublisherCrossExecFilter.h"
#include "relay/SubscriberCrossExecFilter.h"

#include <folly/coro/Invoke.h>
#include <folly/io/IOBuf.h>
#include <folly/logging/xlog.h>

#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQVersions.h>

namespace openmoq::moqx {
namespace {

// Appends payload to out unless out would exceed limit.
bool appendPayload(std::vector<uint8_t>& out, const moxygen::Payload& payload, size_t limit) {
  if (!payload) {
    return true;
  }
  if (out.size() + payload->computeChainDataLength() > limit) {
    return false;
  }
  for (const auto range : *payload) {
    out.insert(out.end(), range.begin(), range.end());
  }
  return true;
}

std::optional<std::vector<uint8_t>> copyPayload(const moxygen::Payload& payload) {
  std::vector<uint8_t> out;
  if (!appendPayload(out, payload, kMaxFabricPayload)) {
    return std::nullopt;
  }
  return out;
}

folly::coro::Task<void>
updateEgress(std::shared_ptr<moxygen::SubscriptionHandle> handle, moxygen::RequestUpdate update) {
  co_await handle->requestUpdate(std::move(update));
}

moxygen::ObjectHeader headerFrom(const FabricObject& object) {
  return moxygen::ObjectHeader(
      object.group,
      object.subgroup,
      object.objectId,
      object.priority,
      static_cast<moxygen::ObjectStatus>(object.status),
      object.extensions
  );
}

std::optional<uint8_t> encodingOf(uint64_t version) {
  switch (moxygen::getDraftMajorVersion(version)) {
  case 16:
  case 18:
  case 22:
    return static_cast<uint8_t>(moxygen::getDraftMajorVersion(version));
  default:
    return std::nullopt;
  }
}

} // namespace

// Returned when a local subscribe is already serving a track we are injecting.
constexpr std::string_view kTrackAlreadyServed = "moq-fabric track already served";

// The relay's handle on a track this participant serves: an injected publish,
// or a local subscribe routed here. pull() runs while forward is on.
class FabricPullHandle : public moxygen::SubscriptionHandle {
public:
  FabricPullHandle(
      std::weak_ptr<FabricParticipant> owner,
      moxygen::FullTrackName ftn,
      moxygen::RequestID requestID,
      bool forward,
      std::shared_ptr<moxygen::TrackConsumer> consumer = nullptr
  )
      : owner_(std::move(owner)), ftn_(std::move(ftn)), consumer_(std::move(consumer)),
        pulling_(forward) {
    moxygen::SubscribeOk ok;
    ok.requestID = requestID;
    setSubscribeOk(std::move(ok));
    if (pulling_) {
      if (auto owner = owner_.lock()) {
        owner->pull(ftn_);
      }
    }
  }

  void unsubscribe(moxygen::ResetStreamErrorCode /*code*/) override {
    auto owner = owner_.lock();
    if (!owner) {
      return;
    }
    setForward(*owner, false);
    if (!consumer_) {
      return;
    }
    auto consumers = owner->pullConsumers_.find(ftn_);
    if (consumers == owner->pullConsumers_.end()) {
      return;
    }
    std::erase(consumers->second, consumer_);
    if (consumers->second.empty()) {
      owner->pullConsumers_.erase(consumers);
    }
  }

  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    if (auto owner = owner_.lock(); owner && update.forward.has_value()) {
      setForward(*owner, *update.forward);
    }
    co_return moxygen::RequestOk{.requestID = update.requestID};
  }

private:
  void setForward(FabricParticipant& owner, bool forward) {
    if (forward == pulling_) {
      return;
    }
    pulling_ = forward;
    if (forward) {
      owner.pull(ftn_);
    } else {
      owner.unpull(ftn_);
    }
  }

  std::weak_ptr<FabricParticipant> owner_;
  moxygen::FullTrackName ftn_;
  std::shared_ptr<moxygen::TrackConsumer> consumer_;
  bool pulling_{false};
};

// Objects of a local track on their way to moq-fabric. generation names the
// relay subscribe that carries them, or is 0 for a local PUBLISH.
class FabricEgressSubgroup : public moxygen::SubgroupConsumer {
public:
  FabricEgressSubgroup(
      std::weak_ptr<FabricParticipant> owner,
      moxygen::FullTrackName ftn,
      uint64_t group,
      uint64_t subgroup,
      uint8_t priority,
      uint64_t generation
  )
      : owner_(std::move(owner)), ftn_(std::move(ftn)), group_(group), subgroup_(subgroup),
        priority_(priority), generation_(generation) {}

  folly::Expected<folly::Unit, moxygen::MoQPublishError> object(
      uint64_t objectID,
      moxygen::Payload payload,
      moxygen::Extensions extensions = moxygen::noExtensions(),
      bool finSubgroup = false
  ) override {
    auto bytes = copyPayload(payload);
    if (!bytes) {
      XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
    } else {
      send(
          objectID,
          static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL),
          finSubgroup,
          std::move(*bytes),
          extensions
      );
    }
    if (finSubgroup) {
      end(false);
    }
    return folly::unit;
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> beginObject(
      uint64_t objectID,
      uint64_t length,
      moxygen::Payload initialPayload,
      moxygen::Extensions extensions = moxygen::noExtensions()
  ) override {
    pending_ = {};
    if (length > kMaxFabricPayload) {
      XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
      return folly::unit;
    }
    pending_.bytes.reserve(length);
    if (!appendPayload(pending_.bytes, initialPayload, length)) {
      pending_ = {};
      return folly::unit;
    }
    pending_.active = true;
    pending_.objectId = objectID;
    pending_.expected = length;
    pending_.extensions = std::move(extensions);
    if (pending_.bytes.size() == length) {
      emit(false);
    }
    return folly::unit;
  }

  folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError>
  objectPayload(moxygen::Payload payload, bool finSubgroup = false) override {
    if (!pending_.active) {
      return moxygen::ObjectPublishStatus::DONE;
    }
    if (!appendPayload(pending_.bytes, payload, pending_.expected)) {
      pending_ = {};
      return moxygen::ObjectPublishStatus::DONE;
    }
    if (pending_.bytes.size() == pending_.expected || finSubgroup) {
      emit(finSubgroup);
      if (finSubgroup) {
        end(false);
      }
      return moxygen::ObjectPublishStatus::DONE;
    }
    return moxygen::ObjectPublishStatus::IN_PROGRESS;
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfGroup(uint64_t objectID) override {
    send(objectID, static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_GROUP), true, {}, {});
    end(false);
    return folly::unit;
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfTrackAndGroup(uint64_t objectID
  ) override {
    send(objectID, static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_TRACK), true, {}, {});
    end(false);
    return folly::unit;
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfSubgroup() override {
    end(false);
    return folly::unit;
  }

  void reset(moxygen::ResetStreamErrorCode) override { end(true); }

private:
  void send(
      uint64_t objectID,
      uint8_t status,
      bool lastInGroup,
      std::vector<uint8_t> bytes,
      const moxygen::Extensions& extensions
  ) {
    auto owner = owner_.lock();
    if (!owner || closed_) {
      return;
    }
    FabricObject object;
    object.datagram = false;
    object.lastInGroup = lastInGroup;
    object.status = status;
    object.priority = priority_;
    object.group = group_;
    object.subgroup = subgroup_;
    object.objectId = objectID;
    object.extensions = extensions;
    object.payload = std::move(bytes);
    if (generation_ != 0) {
      owner->deliverPulledObject(ftn_, generation_, std::move(object));
    } else {
      owner->sendLocalObject(ftn_, std::move(object));
    }
  }

  void emit(bool lastInGroup) {
    send(
        pending_.objectId,
        static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL),
        lastInGroup,
        std::move(pending_.bytes),
        pending_.extensions
    );
    pending_ = {};
  }

  void end(bool resetStream) {
    if (closed_) {
      return;
    }
    closed_ = true;
    if (auto owner = owner_.lock()) {
      if (generation_ != 0) {
        owner->endPulledSubgroup(ftn_, generation_, group_, subgroup_, resetStream);
      } else {
        owner->endLocalSubgroup(ftn_, group_, subgroup_, resetStream);
      }
    }
  }

  struct Pending {
    bool active{false};
    uint64_t objectId{0};
    uint64_t expected{0};
    std::vector<uint8_t> bytes;
    moxygen::Extensions extensions;
  };

  std::weak_ptr<FabricParticipant> owner_;
  moxygen::FullTrackName ftn_;
  uint64_t group_{0};
  uint64_t subgroup_{0};
  uint8_t priority_{0};
  uint64_t generation_{0};
  bool closed_{false};
  Pending pending_;
};

class FabricEgressTrack : public moxygen::TrackConsumer {
public:
  FabricEgressTrack(
      std::weak_ptr<FabricParticipant> owner,
      moxygen::FullTrackName ftn,
      uint64_t generation
  )
      : owner_(std::move(owner)), ftn_(std::move(ftn)), generation_(generation) {}

  folly::Expected<folly::Unit, moxygen::MoQPublishError> setTrackAlias(moxygen::TrackAlias
  ) override {
    return folly::unit;
  }

  folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
  beginSubgroup(
      uint64_t groupID,
      uint64_t subgroupID,
      moxygen::Priority priority,
      BeginSubgroupOptions = {}
  ) override {
    return std::make_shared<FabricEgressSubgroup>(
        owner_,
        ftn_,
        groupID,
        subgroupID,
        static_cast<uint8_t>(priority),
        generation_
    );
  }

  folly::Expected<folly::SemiFuture<folly::Unit>, moxygen::MoQPublishError>
  awaitStreamCredit() override {
    return folly::makeSemiFuture(folly::unit);
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> objectStream(
      const moxygen::ObjectHeader& header,
      moxygen::Payload payload,
      bool lastInGroup = false
  ) override {
    return send(header, std::move(payload), lastInGroup, false);
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  datagram(const moxygen::ObjectHeader& header, moxygen::Payload payload, bool lastInGroup = false)
      override {
    return send(header, std::move(payload), lastInGroup, true);
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> publishDone(moxygen::PublishDone
  ) override {
    if (auto owner = owner_.lock()) {
      if (generation_ != 0) {
        owner->finishRelaySubscribe(ftn_, generation_);
      } else {
        owner->onLocalTrackDone(ftn_, localGeneration_);
      }
    }
    return folly::unit;
  }

  // The local publication this consumer was returned for.
  void setLocalGeneration(uint64_t generation) { localGeneration_ = generation; }

private:
  folly::Expected<folly::Unit, moxygen::MoQPublishError> send(
      const moxygen::ObjectHeader& header,
      moxygen::Payload payload,
      bool lastInGroup,
      bool datagramObject
  ) {
    auto owner = owner_.lock();
    if (!owner) {
      return folly::unit;
    }
    auto bytes = copyPayload(payload);
    if (!bytes) {
      XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
      return folly::unit;
    }
    FabricObject object;
    object.datagram = datagramObject;
    object.lastInGroup = lastInGroup;
    object.status = static_cast<uint8_t>(header.status);
    object.priority = header.priority.value_or(moxygen::kDefaultPriority);
    object.group = header.group;
    object.subgroup = datagramObject ? 0 : header.subgroup;
    object.objectId = header.id;
    object.extensions = header.extensions;
    object.payload = std::move(*bytes);
    if (generation_ != 0) {
      owner->deliverPulledObject(ftn_, generation_, std::move(object));
    } else {
      owner->sendLocalObject(ftn_, std::move(object));
    }
    if (lastInGroup && !datagramObject) {
      if (generation_ != 0) {
        owner->endPulledSubgroup(ftn_, generation_, header.group, header.subgroup, false);
      } else {
        owner->endLocalSubgroup(ftn_, header.group, header.subgroup, false);
      }
    }
    return folly::unit;
  }

  std::weak_ptr<FabricParticipant> owner_;
  moxygen::FullTrackName ftn_;
  uint64_t generation_{0};
  uint64_t localGeneration_{0};
};

template <typename T> void FabricParticipant::spawn(folly::coro::Task<T> task) {
  folly::coro::co_withExecutor(folly::getKeepAliveToken(worker_.get()), std::move(task)).start();
}

namespace {
// The relay's calls into the participant hop to its executor, as they do for a
// session. The owner is kept so the relay can find the participant at teardown.
class FabricSubscriberHop : public SubscriberCrossExecFilter {
public:
  FabricSubscriberHop(folly::Executor* exec, const std::shared_ptr<FabricParticipant>& owner)
      : SubscriberCrossExecFilter(exec, owner), owner_(owner) {}

  std::shared_ptr<FabricParticipant> owner() const { return owner_.lock(); }

private:
  std::weak_ptr<FabricParticipant> owner_;
};
} // namespace

std::shared_ptr<FabricParticipant>
FabricParticipant::fromSubscriber(const std::shared_ptr<moxygen::Subscriber>& subscriber) {
  if (auto direct = std::dynamic_pointer_cast<FabricParticipant>(subscriber)) {
    return direct;
  }
  if (auto hop = std::dynamic_pointer_cast<FabricSubscriberHop>(subscriber)) {
    return hop->owner();
  }
  return nullptr;
}

FabricParticipant::FabricParticipant(
    std::shared_ptr<FabricAnnouncer> announcer,
    std::shared_ptr<MoqxRelay> relay,
    std::shared_ptr<folly::Executor> worker
)
    : announcer_(std::move(announcer)), relay_(relay), worker_(std::move(worker)) {}

FabricParticipant::~FabricParticipant() = default;

void FabricParticipant::post(folly::Function<void()> fn) {
  worker_->add(std::move(fn));
}

void FabricParticipant::attach() {
  if (attached_) {
    return;
  }
  attached_ = true;
  auto relay = relay_.lock();
  auto announcer = this->announcer();
  if (!relay || !announcer) {
    return;
  }
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = announcer->sessionId();
  info->version = moxygen::kVersionDraft18;
  info->executor = worker_.get();
  info->address = "moq-fabric";
  info->routing = plainRouting({});
  info->routing.fromPeering = true;
  // Requests from here skip routes this participant announced, the peering fallback included.
  info->routing.exclusion = RouteExclusion{.session = info->sessionId, .hop = 0};
  info_ = std::move(info);
  crossExec_ = relay->getRelayExec() != nullptr;
  spawn(attachToRelay());
}

Participant FabricParticipant::asParticipant() {
  auto self = shared_from_this();
  std::shared_ptr<moxygen::Publisher> publisher = self;
  std::shared_ptr<moxygen::Subscriber> subscriber = self;
  if (crossExec_) {
    publisher = std::make_shared<PublisherCrossExecFilter>(worker_.get(), publisher);
    subscriber = std::make_shared<FabricSubscriberHop>(worker_.get(), self);
  }
  return Participant(info_, std::move(publisher), std::move(subscriber), self, self);
}

std::shared_ptr<moxygen::Publisher> FabricParticipant::relayPublisher() const {
  auto relay = relay_.lock();
  return relay ? relay->createPublisherFilter() : nullptr;
}

std::shared_ptr<moxygen::Subscriber> FabricParticipant::relaySubscriber() const {
  auto relay = relay_.lock();
  return relay ? relay->createSubscriberFilter() : nullptr;
}

void FabricParticipant::detach() {
  releaseState();
}

folly::coro::Task<void> FabricParticipant::attachToRelay() {
  auto relayPub = relayPublisher();
  if (!relayPub || released_) {
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::SubscribeNamespace subNs;
  subNs.requestID = moxygen::RequestID(nextRequest_++);
  subNs.forward = false;
  subNs.options = moxygen::SubscribeNamespaceOptions::NAMESPACE;
  auto ns = co_await relayPub->subscribeNamespace(std::move(subNs), shared_from_this());
  if (ns.hasError()) {
    XLOG(WARNING) << "moq-fabric namespace subscribe failed: " << ns.error().reasonPhrase;
  } else {
    namespaceSub_ = std::move(ns.value());
  }

  moxygen::SubscribeTracks subTracks;
  subTracks.requestID = moxygen::RequestID(nextRequest_++);
  subTracks.forward = false;
  auto tracks = co_await relayPub->subscribeTracks(std::move(subTracks), nullptr);
  if (tracks.hasError()) {
    XLOG(WARNING) << "moq-fabric tracks subscribe failed: " << tracks.error().reasonPhrase;
  } else {
    tracksSub_ = std::move(tracks.value());
  }
  // A local subscribe for a track no publisher has announced yet is routed here,
  // so the fabric pulls it before its publisher starts.
  if (auto relay = relay_.lock()) {
    // Weak, so ~MoqxRelay cannot run here, on the executor it drains.
    relay->deferOnRelay([weak = relay_, participant = asParticipant()] {
      if (auto relay = weak.lock()) {
        relay->setPeeringFallback(participant);
      }
    });
  }
  ready_ = true;
}

void FabricParticipant::releaseState() {
  if (released_) {
    return;
  }
  released_ = true;
  ready_ = false;
  // An open subgroup consumer holds itself until it is closed, and through the
  // relay's forwarder it holds the relay. Dropping the reference leaks both.
  auto open = std::move(ingressStreams_);
  ingressStreams_.clear();
  for (auto& [_, stream] : open) {
    for (const auto& consumer : stream.consumers) {
      if (consumer) {
        consumer->reset(moxygen::ResetStreamErrorCode::CANCELLED);
      }
    }
  }
  ingress_.clear();
  pullConsumers_.clear();
  ingressGeneration_.clear();
  retiredPullGeneration_.clear();
  if (auto relay = relay_.lock()) {
    relay->deferOnRelay([weak = relay_] {
      if (auto relay = weak.lock()) {
        relay->clearPeeringFallback();
        relay->releaseFabricPublications();
      }
    });
  }
  if (auto peer = announcer()) {
    for (const auto& ftn : announcedTracks_) {
      peer->withdrawTrack(ftn);
    }
    for (auto& [ns, state] : announcedNamespaces_) {
      if (state.announced) {
        peer->withdrawNamespace(ns);
      }
    }
  }
  announcedTracks_.clear();
  announcedNamespaces_.clear();
  if (namespaceSub_) {
    namespaceSub_->unsubscribeNamespace(moxygen::ResetStreamErrorCode::CANCELLED);
    namespaceSub_.reset();
  }
  if (tracksSub_) {
    tracksSub_->unsubscribeTracks(moxygen::ResetStreamErrorCode::CANCELLED);
    tracksSub_.reset();
  }
  for (auto& [_, pull] : relaySubscribes_) {
    pull.cancel = true;
    if (pull.handle) {
      pull.handle->unsubscribe();
    }
  }
  relaySubscribes_.clear();
  peerTracks_.clear();
  egress_.clear();
  // These handles release on the relay executor, so drop them while it is alive.
  peerNamespaces_.clear();
}

void FabricParticipant::onNamespace(moxygen::TrackNamespace ns, bool withdrawn) {
  if (withdrawn) {
    auto it = namespaceSources_.find(ns);
    if (it == namespaceSources_.end() || it->second == 0) {
      return;
    }
    // An announce that arrived first still owns the namespace. Remove it only
    // when no peer source remains.
    if (--it->second > 0) {
      return;
    }
    namespaceSources_.erase(it);
    withdrawPeerNamespace(ns);
    return;
  }
  ++namespaceSources_[ns];
  if (auto pending = peerNamespaces_.find(ns);
      pending != peerNamespaces_.end() && pending->second.cancel && !pending->second.handle) {
    // The previous attempt was withdrawn before it published. Start a new one.
    peerNamespaces_.erase(pending);
  }
  spawn(publishPeerNamespace(std::move(ns)));
}

void FabricParticipant::onTrack(moxygen::FullTrackName ftn, bool withdrawn) {
  if (withdrawn) {
    auto it = trackSources_.find(ftn);
    if (it == trackSources_.end() || it->second == 0) {
      return;
    }
    if (--it->second > 0) {
      return;
    }
    trackSources_.erase(it);
    originated_.erase(ftn);
    // A local subscriber routed here keeps its fabric subscription. The injected
    // publication did not own that pull.
    if (!pullConsumers_.contains(ftn)) {
      unpull(ftn);
    }
    dropPeerTrack(ftn);
    return;
  }
  ++trackSources_[ftn];
  spawn(publishPeerTrack(std::move(ftn)));
}

folly::coro::Task<void> FabricParticipant::publishPeerNamespace(moxygen::TrackNamespace ns) {
  if (auto existing = peerNamespaces_.find(ns); existing != peerNamespaces_.end()) {
    if (existing->second.cancel && !existing->second.handle) {
      peerNamespaces_.erase(existing);
      co_return;
    }
    while (existing->second.handle == nullptr && !existing->second.cancel) {
      co_await folly::coro::co_reschedule_on_current_executor;
      existing = peerNamespaces_.find(ns);
      if (existing == peerNamespaces_.end()) {
        co_return;
      }
    }
    co_return;
  }
  peerNamespaces_.emplace(ns, PeerNamespace{});
  auto relaySub = relaySubscriber();
  if (!info_ || !relaySub || released_) {
    peerNamespaces_.erase(ns);
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::PublishNamespace pub;
  pub.requestID = moxygen::RequestID(nextRequest_++);
  pub.trackNamespace = ns;
  auto result = co_await relaySub->publishNamespace(std::move(pub), nullptr);
  auto it = peerNamespaces_.find(ns);
  if (it == peerNamespaces_.end()) {
    co_return;
  }
  if (result.hasError()) {
    XLOG(WARNING) << "moq-fabric namespace rejected ns=" << safeName(ns)
                  << " reason=" << result.error().reasonPhrase;
    peerNamespaces_.erase(it);
    co_return;
  }
  if (it->second.cancel) {
    result.value()->publishNamespaceDone();
    peerNamespaces_.erase(it);
    co_return;
  }
  it->second.handle = std::move(result.value());
}

folly::coro::Task<void> FabricParticipant::publishPeerTrack(moxygen::FullTrackName ftn) {
  // A withdraw queued ahead of this task has already dropped the source.
  if (!trackSources_.contains(ftn) || originated_.contains(ftn)) {
    co_return;
  }
  const uint64_t attempt = nextOriginated_++;
  originated_.emplace(ftn, attempt);
  auto ownsAttempt = [&] {
    auto it = originated_.find(ftn);
    return it != originated_.end() && it->second == attempt;
  };
  auto releaseAttempt = [&] {
    auto it = originated_.find(ftn);
    if (it != originated_.end() && it->second == attempt) {
      originated_.erase(it);
    }
  };
  co_await publishPeerNamespace(ftn.trackNamespace);
  auto relaySub = relaySubscriber();
  if (!info_ || !relaySub || released_ || !ownsAttempt() || !trackSources_.contains(ftn)) {
    releaseAttempt();
    // A newer attempt owns the name. Leave its consumer in place.
    if (!originated_.contains(ftn)) {
      dropPeerTrack(ftn);
    }
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::PublishRequest pub;
  pub.requestID = moxygen::RequestID(nextRequest_++);
  pub.fullTrackName = ftn;
  pub.trackAlias = moxygen::TrackAlias(pub.requestID.value);
  pub.forward = true;
  pub.groupOrder = moxygen::GroupOrder::OldestFirst;
  auto handle = std::make_shared<FabricPullHandle>(weak_from_this(), ftn, pub.requestID, false);
  auto published = relaySub->publish(std::move(pub), std::move(handle));
  if (published.hasError()) {
    if (published.error().reasonPhrase == kTrackAlreadyServed) {
      // A local subscribe already pulled this track. Keep that subscription.
      XLOG(INFO) << "moq-fabric injected track ftn=" << safeName(ftn);
    } else {
      XLOG(WARNING) << "moq-fabric track rejected ftn=" << safeName(ftn)
                    << " reason=" << published.error().reasonPhrase;
      releaseAttempt();
    }
    co_return;
  }
  ingress_[ftn] = published->consumer;
  XLOG(INFO) << "moq-fabric injected track ftn=" << safeName(ftn);
  auto reply = co_await std::move(published->reply);
  if (reply.hasError()) {
    if (reply.error().reasonPhrase == kTrackAlreadyServed) {
      ingress_.erase(ftn);
      co_return;
    }
    if (auto consumer = ingress_.find(ftn); consumer != ingress_.end() && consumer->second) {
      consumer->second->publishDone(moxygen::PublishDone{
          moxygen::RequestID(0),
          moxygen::PublishDoneStatusCode::SUBSCRIPTION_ENDED,
          0,
          "moq-fabric track registration failed"
      });
    }
    ingress_.erase(ftn);
    releaseAttempt();
    XLOG(WARNING) << "moq-fabric track registration failed ftn=" << safeName(ftn)
                  << " reason=" << reply.error().reasonPhrase;
    co_return;
  }
  if (!ownsAttempt()) {
    if (!originated_.contains(ftn)) {
      dropPeerTrack(ftn);
    }
    co_return;
  }
  // Subscribers already attached are reported on PUBLISH_OK, not a later update.
  if (reply.value().forward) {
    pull(ftn);
  }
}

void FabricParticipant::dropPeerTrack(const moxygen::FullTrackName& ftn) {
  closePeerIngressStreams(ftn);
  auto it = ingress_.find(ftn);
  if (it != ingress_.end() && it->second) {
    it->second->publishDone(moxygen::PublishDone{
        moxygen::RequestID(0),
        moxygen::PublishDoneStatusCode::SUBSCRIPTION_ENDED,
        0,
        "moq-fabric track withdrawn"
    });
  }
  ingress_.erase(ftn);
}

void FabricParticipant::withdrawPeerNamespace(const moxygen::TrackNamespace& ns) {
  auto it = peerNamespaces_.find(ns);
  if (it == peerNamespaces_.end()) {
    // publishPeerNamespace has not inserted the entry yet. Leave a cancel so
    // that attempt does not publish after the source is gone.
    peerNamespaces_[ns].cancel = true;
    return;
  }
  if (!it->second.handle) {
    it->second.cancel = true;
    return;
  }
  it->second.handle->publishNamespaceDone();
  peerNamespaces_.erase(it);
}

void FabricParticipant::closePeerIngressStreams(const moxygen::FullTrackName& ftn) {
  auto streams = ingressStreams_.begin();
  while (streams != ingressStreams_.end()) {
    if (streams->first.name == ftn) {
      for (const auto& consumer : streams->second.consumers) {
        if (consumer) {
          consumer->reset(moxygen::ResetStreamErrorCode::CANCELLED);
        }
      }
      streams = ingressStreams_.erase(streams);
    } else {
      ++streams;
    }
  }
  for (auto gen = ingressGeneration_.begin(); gen != ingressGeneration_.end();) {
    if (gen->first.ftn == ftn) {
      gen = ingressGeneration_.erase(gen);
    } else {
      ++gen;
    }
  }
}

void FabricParticipant::onSubscribe(const moxygen::FullTrackName& ftn) {
  XLOG(INFO) << "moq-fabric subscribe ftn=" << safeName(ftn);
  peerTracks_.insert(ftn);
  setEgressForward(ftn, true);
  subscribeThroughRelay(ftn);
}

void FabricParticipant::onUnsubscribe(const moxygen::FullTrackName& ftn) {
  XLOG(INFO) << "moq-fabric unsubscribe ftn=" << safeName(ftn);
  peerTracks_.erase(ftn);
  setEgressForward(ftn, false);
  cancelRelaySubscribe(ftn);
}

void FabricParticipant::pull(const moxygen::FullTrackName& ftn) {
  if (!pulled_.insert(ftn).second) {
    return;
  }
  XLOG(INFO) << "moq-fabric subscribe track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->subscribeTrack(ftn);
  }
}

void FabricParticipant::unpull(const moxygen::FullTrackName& ftn) {
  if (pulled_.erase(ftn) == 0) {
    return;
  }
  XLOG(INFO) << "moq-fabric unsubscribe track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->unsubscribeTrack(ftn);
  }
}

void FabricParticipant::setEgressForward(const moxygen::FullTrackName& ftn, bool forward) {
  if (released_) {
    return;
  }
  auto it = egress_.find(ftn);
  if (it == egress_.end() || !it->second) {
    return;
  }
  moxygen::RequestUpdate update;
  update.forward = forward;
  // The task owns the handle. publishDone can drop egress_ before it runs.
  spawn(updateEgress(it->second, std::move(update)));
}

void FabricParticipant::subscribeThroughRelay(const moxygen::FullTrackName& ftn) {
  // A local PUBLISH already carries the track: setEgressForward() turns it on.
  if (!info_ || released_ || egress_.contains(ftn) || ingress_.contains(ftn) ||
      trackSources_.contains(ftn)) {
    return;
  }
  if (!peerTracks_.contains(ftn)) {
    return;
  }
  if (auto it = relaySubscribes_.find(ftn); it != relaySubscribes_.end() && !it->second.cancel) {
    return;
  }
  const auto generation = nextRelaySubscribe_++;
  relaySubscribes_.insert_or_assign(ftn, RelaySubscribe{.generation = generation});
  XLOG(INFO) << "moq-fabric subscribe local publisher ftn=" << safeName(ftn);
  spawn(runRelaySubscribe(ftn, generation));
}

folly::coro::Task<void>
FabricParticipant::runRelaySubscribe(moxygen::FullTrackName ftn, uint64_t generation) {
  auto relayPub = relayPublisher();
  if (!relayPub) {
    relaySubscribes_.erase(ftn);
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::SubscribeRequest req;
  req.fullTrackName = ftn;
  req.requestID = moxygen::RequestID(nextRequest_++);
  req.forward = true;
  req.priority = moxygen::kDefaultPriority;
  req.filter = moxygen::LocationFilter::nextObject();
  auto consumer = std::make_shared<FabricEgressTrack>(weak_from_this(), ftn, generation);
  auto tried =
      co_await folly::coro::co_awaitTry(relayPub->subscribe(std::move(req), std::move(consumer)));
  std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle;
  if (!tried.hasException() && tried.value().hasValue()) {
    handle = tried.value().value();
  }
  auto it = relaySubscribes_.find(ftn);
  const bool current = it != relaySubscribes_.end() && it->second.generation == generation;
  const bool failed = !handle;
  if (!current || it->second.cancel || failed) {
    if (handle) {
      handle->unsubscribe();
    }
    if (current) {
      if (tried.hasException()) {
        XLOG(INFO) << "moq-fabric local subscribe failed ftn=" << safeName(ftn);
      } else if (tried.value().hasError()) {
        XLOG(INFO) << "moq-fabric local subscribe failed ftn=" << safeName(ftn)
                   << " reason=" << tried.value().error().reasonPhrase;
      }
      relaySubscribes_.erase(it);
    }
    co_return;
  }
  it->second.handle = std::move(handle);
}

void FabricParticipant::cancelRelaySubscribe(const moxygen::FullTrackName& ftn) {
  auto it = relaySubscribes_.find(ftn);
  if (it == relaySubscribes_.end()) {
    return;
  }
  it->second.cancel = true;
  if (it->second.handle) {
    it->second.handle->unsubscribe();
  }
  relaySubscribes_.erase(it);
}

bool FabricParticipant::relaySubscribeCurrent(
    const moxygen::FullTrackName& ftn,
    uint64_t generation
) const {
  auto it = relaySubscribes_.find(ftn);
  return it != relaySubscribes_.end() && !it->second.cancel && it->second.generation == generation;
}

void FabricParticipant::deliverPulledObject(
    const moxygen::FullTrackName& ftn,
    uint64_t generation,
    FabricObject object
) {
  if (relaySubscribeCurrent(ftn, generation) && peerTracks_.contains(ftn)) {
    sendLocalObject(ftn, std::move(object));
  }
}

void FabricParticipant::endPulledSubgroup(
    const moxygen::FullTrackName& ftn,
    uint64_t generation,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  if (relaySubscribeCurrent(ftn, generation) && peerTracks_.contains(ftn)) {
    endLocalSubgroup(ftn, group, subgroup, reset);
  }
}

void FabricParticipant::finishRelaySubscribe(
    const moxygen::FullTrackName& ftn,
    uint64_t generation
) {
  auto it = relaySubscribes_.find(ftn);
  if (it != relaySubscribes_.end() && it->second.generation == generation) {
    relaySubscribes_.erase(it);
  }
}

void FabricParticipant::sendLocalObject(const moxygen::FullTrackName& ftn, FabricObject object) {
  if (object.payload.size() > kMaxFabricPayload) {
    XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
    return;
  }
  if (auto announcer = this->announcer()) {
    announcer->sendObject(ftn, std::move(object));
  }
}

void FabricParticipant::endLocalSubgroup(
    const moxygen::FullTrackName& ftn,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  if (auto announcer = this->announcer()) {
    announcer->endSubgroup(ftn, group, subgroup, reset);
  }
}

std::optional<uint8_t> FabricParticipant::announcedEncoding(const moxygen::TrackNamespace& ns
) const {
  std::optional<uint8_t> found;
  size_t best = 0;
  for (const auto& [announced, state] : announcedNamespaces_) {
    if (!state.announced || !ns.startsWith(announced) || announced.trackNamespace.size() < best) {
      continue;
    }
    best = announced.trackNamespace.size();
    found = state.encoding;
  }
  return found;
}

std::optional<uint8_t> FabricParticipant::requesterEncoding() const {
  const auto* requester = findRequestParticipant();
  if (!requester || !requester->info || !info_ || requester->info->sessionId == info_->sessionId) {
    return std::nullopt;
  }
  return encodingOf(requester->info->version);
}

void FabricParticipant::announceNamespaceOnce(
    const moxygen::TrackNamespace& ns,
    bool fromSubscription,
    uint8_t encoding
) {
  auto& state = announcedNamespaces_[ns];
  if (fromSubscription) {
    state.subscription = true;
  }
  if (state.announced) {
    return;
  }
  state.announced = true;
  state.encoding = encoding;
  XLOG(INFO) << "moq-fabric announce namespace ns=" << safeName(ns)
             << " encoding=" << int(encoding);
  if (auto announcer = this->announcer()) {
    announcer->announceNamespace(ns, encoding);
  }
}

void FabricParticipant::withdrawAnnouncedNamespace(const moxygen::TrackNamespace& ns) {
  auto it = announcedNamespaces_.find(ns);
  if (it == announcedNamespaces_.end() || !it->second.announced) {
    return;
  }
  it->second.announced = false;
  it->second.subscription = false;
  XLOG(INFO) << "moq-fabric withdraw namespace ns=" << safeName(ns);
  if (auto announcer = this->announcer()) {
    announcer->withdrawNamespace(ns);
  }
}

void FabricParticipant::namespaceMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) {
  pendingNamespaceDone_.erase(trackNamespaceSuffix);
  auto encoding = requesterEncoding();
  if (!encoding) {
    encoding = announcedEncoding(trackNamespaceSuffix);
  }
  if (encoding) {
    announceNamespaceOnce(trackNamespaceSuffix, true, *encoding);
  } else {
    XLOG(WARNING) << "moq-fabric did not announce namespace ns=" << safeName(trackNamespaceSuffix)
                  << "; publisher draft is not 16, 18, or 22";
  }
  std::vector<moxygen::FullTrackName> wanted;
  for (const auto& ftn : peerTracks_) {
    if (ftn.trackNamespace.startsWith(trackNamespaceSuffix)) {
      wanted.push_back(ftn);
    }
  }
  for (const auto& ftn : wanted) {
    subscribeThroughRelay(ftn);
  }
}

void FabricParticipant::namespaceDoneMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) {
  // The relay ends one publisher's advertisement before it sends the next
  // publisher's. Withdraw only when no replacement arrives in the same turn.
  if (!pendingNamespaceDone_.insert(trackNamespaceSuffix).second) {
    return;
  }
  post([self = weak_from_this(), ns = trackNamespaceSuffix] {
    auto owner = self.lock();
    if (!owner || owner->pendingNamespaceDone_.erase(ns) == 0) {
      return;
    }
    owner->withdrawAnnouncedNamespace(ns);
    std::vector<moxygen::FullTrackName> drop;
    for (const auto& [ftn, _] : owner->relaySubscribes_) {
      if (ftn.trackNamespace.startsWith(ns)) {
        drop.push_back(ftn);
      }
    }
    for (const auto& ftn : drop) {
      owner->cancelRelaySubscribe(ftn);
    }
  });
}

void FabricParticipant::onLocalTrackDone(const moxygen::FullTrackName& ftn, uint64_t generation) {
  // The replacement publish is delivered before this publishDone. Its insert
  // does not announce again, so withdrawing here would remove the track it is using.
  auto current = localPublishGeneration_.find(ftn);
  if (current == localPublishGeneration_.end() || current->second != generation) {
    return;
  }
  localPublishGeneration_.erase(current);
  egress_.erase(ftn);
  if (!announcedTracks_.erase(ftn)) {
    return;
  }
  XLOG(INFO) << "moq-fabric withdraw track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->withdrawTrack(ftn);
  }
  for (const auto& announced : announcedTracks_) {
    if (announced.trackNamespace == ftn.trackNamespace) {
      return;
    }
  }
  auto ns = announcedNamespaces_.find(ftn.trackNamespace);
  if (ns != announcedNamespaces_.end() && ns->second.subscription) {
    return;
  }
  withdrawAnnouncedNamespace(ftn.trackNamespace);
}

folly::coro::Task<moxygen::Publisher::SubscribeResult> FabricParticipant::subscribe(
    moxygen::SubscribeRequest sub,
    std::shared_ptr<moxygen::TrackConsumer> callback
) {
  // A peered namespace is published before its track. A local subscribe in that
  // window is asking us for the track, including one we are about to inject.
  if (callback) {
    pullConsumers_[sub.fullTrackName].push_back(callback);
  }
  auto handle = std::make_shared<FabricPullHandle>(
      weak_from_this(),
      sub.fullTrackName,
      sub.requestID,
      sub.forward,
      std::move(callback)
  );
  co_return handle;
}

moxygen::Subscriber::PublishResult FabricParticipant::publish(
    moxygen::PublishRequest pub,
    std::shared_ptr<moxygen::SubscriptionHandle> handle
) {
  const auto ftn = pub.fullTrackName;
  const auto requestID = pub.requestID;
  if (released_ || originated_.contains(ftn)) {
    return folly::makeUnexpected(moxygen::PublishError{
        requestID,
        moxygen::PublishErrorCode::INTERNAL_ERROR,
        "moq-fabric does not subscribe to its own publish"
    });
  }
  const uint64_t generation = nextLocalPublish_++;
  auto encoding = requesterEncoding();
  if (!encoding) {
    encoding = announcedEncoding(ftn.trackNamespace);
  }
  localPublishGeneration_[ftn] = generation;
  if (encoding) {
    // Announce the track first. An empty track name hashes the same as its namespace, and a
    // peer that still keeps only the first announcement must keep the track so objects arrive.
    // A replacement is the same name, so the insert fails and the first announcement stays.
    if (announcedTracks_.insert(ftn).second) {
      XLOG(INFO) << "moq-fabric announce track ftn=" << safeName(ftn)
                 << " encoding=" << int(*encoding);
      if (auto announcer = this->announcer()) {
        announcer->announceTrack(ftn, *encoding);
      }
    }
    announceNamespaceOnce(ftn.trackNamespace, false, *encoding);
  } else {
    XLOG(WARNING) << "moq-fabric did not announce track ftn=" << safeName(ftn)
                  << "; publisher draft is not 16, 18, or 22";
  }
  egress_[ftn] = std::move(handle);
  cancelRelaySubscribe(ftn);
  auto consumer = std::make_shared<FabricEgressTrack>(weak_from_this(), ftn, 0);
  consumer->setLocalGeneration(generation);
  moxygen::PublishOk ok;
  ok.requestID = requestID;
  ok.forward = peerTracks_.contains(ftn);
  return moxygen::Subscriber::PublishConsumerAndReplyTask{
      std::move(consumer),
      folly::coro::makeTask<folly::Expected<moxygen::PublishOk, moxygen::PublishError>>(std::move(ok
      )),
      true
  };
}

std::vector<std::shared_ptr<moxygen::TrackConsumer>>
FabricParticipant::ingressTargets(const moxygen::FullTrackName& ftn) const {
  std::vector<std::shared_ptr<moxygen::TrackConsumer>> targets;
  if (auto it = ingress_.find(ftn); it != ingress_.end() && it->second) {
    targets.push_back(it->second);
  }
  if (auto it = pullConsumers_.find(ftn); it != pullConsumers_.end()) {
    for (const auto& consumer : it->second) {
      if (consumer) {
        targets.push_back(consumer);
      }
    }
  }
  return targets;
}

void FabricParticipant::writeObject(const moxygen::FullTrackName& ftn, const FabricObject& object) {
  if (object.payload.size() > kMaxFabricPayload) {
    XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
    return;
  }
  auto header = headerFrom(object);
  auto payload = folly::IOBuf::copyBuffer(object.payload.data(), object.payload.size());
  for (const auto& consumer : ingressTargets(ftn)) {
    folly::Expected<folly::Unit, moxygen::MoQPublishError> result = folly::unit;
    if (object.datagram) {
      result = consumer->datagram(header, payload ? payload->clone() : nullptr, object.lastInGroup);
    } else {
      result =
          consumer->objectStream(header, payload ? payload->clone() : nullptr, object.lastInGroup);
    }
    if (result.hasError()) {
      XLOG(DBG1) << "moq-fabric object not delivered ftn=" << safeName(ftn);
    }
  }
}

void FabricParticipant::deliverObject(
    const moxygen::FullTrackName& ftn,
    const FabricObject& object
) {
  writeObject(ftn, object);
}

bool FabricParticipant::openIngressSubgroup(
    const moxygen::FullTrackName& ftn,
    uint64_t sessionId,
    uint64_t streamId,
    uint64_t objectId,
    bool firstObject
) {
  const IngressStreamKey key{sessionId, ftn, streamId};
  auto it = ingressStreams_.find(key);
  if (it == ingressStreams_.end()) {
    return false;
  }
  const auto group = it->second.group;
  const auto subgroup = it->second.subgroup;
  const auto priority = it->second.priority;
  auto options = it->second.options;
  // A continuation must not claim it starts at the first object. Only the
  // first object read from the stream keeps the header.
  if (!firstObject) {
    options.beginsWithFirstObject = false;
    if (options.subgroupIDFormat == moxygen::SubgroupIDFormat::FirstObject &&
        objectId != subgroup) {
      options.subgroupIDFormat = moxygen::SubgroupIDFormat::Present;
    }
  }
  std::vector<std::shared_ptr<moxygen::SubgroupConsumer>> opened;
  for (const auto& track : ingressTargets(ftn)) {
    auto begun = track->beginSubgroup(group, subgroup, priority, options);
    if (!begun) {
      continue;
    }
    opened.push_back(std::move(begun.value()));
  }
  it = ingressStreams_.find(key);
  if (it == ingressStreams_.end()) {
    return false;
  }
  it->second.consumers = std::move(opened);
  return !it->second.consumers.empty();
}

void FabricParticipant::acceptEvent(
    const moxygen::FullTrackName& ftn,
    uint64_t sessionId,
    uint64_t streamId,
    const FabricStreamReader::Event& event,
    uint64_t pullGeneration
) {
  if (pullGenerationRetired(ftn, pullGeneration)) {
    return;
  }
  const IngressStreamKey key{sessionId, ftn, streamId};
  if (event.kind == FabricStreamReader::Event::Kind::End) {
    finishIngress(ftn, sessionId, streamId, false, pullGeneration);
    return;
  }
  if (event.kind == FabricStreamReader::Event::Kind::Subgroup) {
    moxygen::BeginSubgroupOptions options;
    options.includeExtensions = event.options.hasExtensions;
    options.subgroupIDFormat = event.options.subgroupIDFormat;
    options.containsLastInGroup = event.options.hasEndOfGroup;
    options.beginsWithFirstObject = event.options.beginsWithFirstObject;
    IngressSubgroup stream;
    stream.group = event.object.group;
    stream.subgroup = event.object.subgroup;
    stream.priority = event.object.priority;
    stream.options = options;
    const IngressGenKey genKey{ftn, event.object.group, event.object.subgroup};
    stream.generation = ++ingressGeneration_[genKey];
    stream.pullGeneration = pullGeneration;
    for (const auto& track : ingressTargets(ftn)) {
      auto subgroup = track->beginSubgroup(
          event.object.group,
          event.object.subgroup,
          event.object.priority,
          options
      );
      if (!subgroup) {
        XLOG(DBG1) << "moq-fabric subgroup not opened ftn=" << safeName(ftn);
        continue;
      }
      stream.consumers.push_back(std::move(subgroup.value()));
    }
    // Keep the header even when nobody is listening. The next subscriber joins
    // this subgroup, and the following object has to be able to open it.
    ingressStreams_[key] = std::move(stream);
    return;
  }

  auto streams = ingressStreams_.find(key);
  if (streams == ingressStreams_.end()) {
    return;
  }
  auto payload = folly::IOBuf::copyBuffer(event.object.payload.data(), event.object.payload.size());
  const auto status = static_cast<moxygen::ObjectStatus>(event.object.status);
  auto deliver = [&](const std::shared_ptr<moxygen::SubgroupConsumer>& consumer) {
    if (!consumer) {
      return false;
    }
    folly::Expected<folly::Unit, moxygen::MoQPublishError> result = folly::unit;
    if (status == moxygen::ObjectStatus::END_OF_GROUP) {
      result = consumer->endOfGroup(event.object.objectId);
    } else if (status == moxygen::ObjectStatus::END_OF_TRACK) {
      result = consumer->endOfTrackAndGroup(event.object.objectId);
    } else {
      // fin closes the subgroup. A second endOfSubgroup runs after a cross-executor
      // filter has already dropped itself.
      result = consumer->object(
          event.object.objectId,
          payload ? payload->clone() : nullptr,
          event.object.extensions,
          event.fin
      );
    }
    return result.hasValue();
  };
  const bool firstInput = !streams->second.sawObject;
  streams->second.sawObject = true;
  bool delivered = false;
  for (const auto& consumer : streams->second.consumers) {
    delivered = deliver(consumer) || delivered;
  }
  // Forwarding stopped while this subgroup was open, and the relay reset it.
  // The peer is still writing the same stream. Open it again for whoever is
  // listening now. A newer stream of this same subgroup means the publisher
  // moved on, and reopening this stream would reset that subscriber.
  const IngressGenKey genKey{ftn, streams->second.group, streams->second.subgroup};
  const auto generation = ingressGeneration_.find(genKey);
  const bool current =
      generation != ingressGeneration_.end() && streams->second.generation == generation->second;
  if (!delivered && current &&
      openIngressSubgroup(ftn, sessionId, streamId, event.object.objectId, firstInput)) {
    streams = ingressStreams_.find(key);
    if (streams != ingressStreams_.end()) {
      for (const auto& consumer : streams->second.consumers) {
        delivered = deliver(consumer) || delivered;
      }
    }
  }
  if (delivered) {
    streams = ingressStreams_.find(key);
    if (streams != ingressStreams_.end()) {
      streams->second.delivered = true;
    }
  }
  if (!delivered) {
    XLOG(DBG1) << "moq-fabric object not delivered ftn=" << safeName(ftn);
  }
  if (delivered && (event.fin || status == moxygen::ObjectStatus::END_OF_GROUP ||
                    status == moxygen::ObjectStatus::END_OF_TRACK)) {
    const auto group = streams->second.group;
    const auto subgroup = streams->second.subgroup;
    ingressStreams_.erase(key);
    retireIngressGeneration(ftn, group, subgroup);
  }
}

bool FabricParticipant::pullGenerationRetired(
    const moxygen::FullTrackName& ftn,
    uint64_t generation
) const {
  auto it = retiredPullGeneration_.find(ftn);
  return it != retiredPullGeneration_.end() && generation <= it->second;
}

void FabricParticipant::retireIngressGeneration(
    const moxygen::FullTrackName& ftn,
    uint64_t group,
    uint64_t subgroup
) {
  for (const auto& [key, stream] : ingressStreams_) {
    if (key.name == ftn && stream.group == group && stream.subgroup == subgroup) {
      return;
    }
  }
  ingressGeneration_.erase(IngressGenKey{ftn, group, subgroup});
}

void FabricParticipant::finishIngress(
    const moxygen::FullTrackName& ftn,
    uint64_t sessionId,
    uint64_t streamId,
    bool reset,
    uint64_t pullGeneration,
    bool endPull
) {
  if (endPull) {
    auto& retired = retiredPullGeneration_[ftn];
    if (pullGeneration > retired) {
      retired = pullGeneration;
    }
  }
  auto it = ingressStreams_.find(IngressStreamKey{sessionId, ftn, streamId});
  if (it == ingressStreams_.end() || it->second.pullGeneration != pullGeneration) {
    return;
  }
  const auto group = it->second.group;
  const auto subgroup = it->second.subgroup;
  auto consumers = std::move(it->second.consumers);
  ingressStreams_.erase(it);
  retireIngressGeneration(ftn, group, subgroup);
  for (const auto& consumer : consumers) {
    if (!consumer) {
      continue;
    }
    if (reset) {
      consumer->reset(moxygen::ResetStreamErrorCode::CANCELLED);
      continue;
    }
    auto result = consumer->endOfSubgroup();
    if (result.hasError()) {
      XLOG(DBG1) << "moq-fabric subgroup end failed ftn=" << safeName(ftn);
    }
  }
}

} // namespace openmoq::moqx
