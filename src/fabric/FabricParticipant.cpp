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

} // namespace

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

  // The injected publish's consumer, once the relay has returned it.
  void setConsumer(const std::shared_ptr<moxygen::TrackConsumer>& consumer) {
    consumer_ = consumer;
  }

  void setForward(bool forward) {
    if (auto owner = owner_.lock()) {
      setForward(*owner, forward);
    }
  }

  void unsubscribe(moxygen::ResetStreamErrorCode /*code*/) override {
    auto owner = owner_.lock();
    if (!owner || !current(*owner)) {
      return;
    }
    setForward(*owner, false);
    if (auto* track = owner->findTrack(ftn_)) {
      track->clearIngress();
      owner->eraseIfIdle(ftn_);
    }
  }

  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    if (update.forward.has_value()) {
      setForward(*update.forward);
    }
    co_return moxygen::RequestOk{.requestID = update.requestID};
  }

private:
  // A replaced handle's late updates and unsubscribe must not touch its replacement.
  bool current(FabricParticipant& owner) const {
    const auto* track = owner.findTrack(ftn_);
    return track && track->ingress && track->ingress == consumer_.lock();
  }

  void setForward(FabricParticipant& owner, bool forward) {
    if (forward == pulling_ || !current(owner)) {
      return;
    }
    pulling_ = forward;
    if (forward) {
      owner.pull(ftn_);
      owner.reopenIngress(ftn_);
    } else {
      owner.pauseIngress(ftn_);
      owner.unpull(ftn_);
    }
  }

  std::weak_ptr<FabricParticipant> owner_;
  moxygen::FullTrackName ftn_;
  // Identity only. The track owns its consumer, and the relay keeps this handle past the
  // executor that releasing a consumer posts to.
  std::weak_ptr<moxygen::TrackConsumer> consumer_;
  bool pulling_{false};
};

class FabricEgressTrack;

// One subgroup of a local track on its way to moq-fabric. It keeps its track, so its
// callbacks name the egress that opened it after that egress is replaced.
class FabricEgressSubgroup : public moxygen::SubgroupConsumer {
public:
  FabricEgressSubgroup(
      std::shared_ptr<FabricEgressTrack> track,
      uint64_t group,
      uint64_t subgroup,
      uint8_t priority,
      const moxygen::TrackConsumer::BeginSubgroupOptions& options
  )
      : track_(std::move(track)), group_(group), subgroup_(subgroup), priority_(priority),
        endsGroup_(options.containsLastInGroup), firstObject_(options.beginsWithFirstObject) {}

  folly::Expected<folly::Unit, moxygen::MoQPublishError> object(
      uint64_t objectID,
      moxygen::Payload payload,
      moxygen::Extensions extensions = moxygen::noExtensions(),
      bool finSubgroup = false
  ) override {
    auto bytes = copyPayload(payload);
    if (!bytes) {
      dropOversized();
      return folly::unit;
    }
    send(
        objectID,
        static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL),
        finSubgroup,
        std::move(*bytes),
        extensions
    );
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
      dropOversized();
      return folly::unit;
    }
    pending_.bytes.reserve(length);
    if (!appendPayload(pending_.bytes, initialPayload, length)) {
      dropOversized();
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
      dropOversized();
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
  );
  void end(bool resetStream);

  // A peer cannot get the object whole, so the subgroup ends with a reset rather than a gap.
  void dropOversized() {
    XLOG(WARNING) << "moq-fabric reset a subgroup with an object larger than 1MiB";
    pending_ = {};
    end(true);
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

  struct Pending {
    bool active{false};
    uint64_t objectId{0};
    uint64_t expected{0};
    std::vector<uint8_t> bytes;
    moxygen::Extensions extensions;
  };

  std::shared_ptr<FabricEgressTrack> track_;
  uint64_t group_{0};
  uint64_t subgroup_{0};
  uint8_t priority_{0};
  bool endsGroup_{false};
  // Until the first object is sent. A stream that starts at a later object begins mid-subgroup.
  bool firstObject_{false};
  bool closed_{false};
  Pending pending_;
};

// The relay's consumer for a local track on its way to moq-fabric: a local PUBLISH, or this
// participant's SUBSCRIBE through the relay. The participant acts on its callbacks only while
// it is the track's current egress.
class FabricEgressTrack : public moxygen::TrackConsumer,
                          public std::enable_shared_from_this<FabricEgressTrack> {
public:
  FabricEgressTrack(std::weak_ptr<FabricParticipant> owner, moxygen::FullTrackName ftn)
      : owner_(std::move(owner)), ftn_(std::move(ftn)) {}

  void sendObject(FabricObject object) {
    if (auto owner = owner_.lock()) {
      owner->egressObject(ftn_, this, std::move(object));
    }
  }

  void endSubgroup(uint64_t group, uint64_t subgroup, bool reset) {
    if (auto owner = owner_.lock()) {
      owner->egressEnd(ftn_, this, group, subgroup, reset);
    }
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> setTrackAlias(moxygen::TrackAlias
  ) override {
    return folly::unit;
  }

  folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
  beginSubgroup(
      uint64_t groupID,
      uint64_t subgroupID,
      moxygen::Priority priority,
      BeginSubgroupOptions options = {}
  ) override {
    return std::make_shared<FabricEgressSubgroup>(
        shared_from_this(),
        groupID,
        subgroupID,
        static_cast<uint8_t>(priority),
        options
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

  folly::Expected<folly::Unit, moxygen::MoQPublishError> publishDone(moxygen::PublishDone done
  ) override {
    if (auto owner = owner_.lock()) {
      owner->egressDone(
          ftn_,
          this,
          done.reasonPhrase == kPublisherReplacedReason,
          // The cache can still hold what made a track malformed, so subscribing again fails.
          done.statusCode == moxygen::PublishDoneStatusCode::TRACK_ENDED ||
              done.statusCode == moxygen::PublishDoneStatusCode::MALFORMED_TRACK
      );
    }
    return folly::unit;
  }

private:
  folly::Expected<folly::Unit, moxygen::MoQPublishError> send(
      const moxygen::ObjectHeader& header,
      moxygen::Payload payload,
      bool lastInGroup,
      bool datagramObject
  ) {
    auto bytes = copyPayload(payload);
    if (!bytes) {
      XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
      // A peer cannot get the object whole, so its subgroup ends with a reset rather than a gap.
      if (!datagramObject) {
        endSubgroup(header.group, header.subgroup, true);
      }
      return folly::unit;
    }
    FabricObject object;
    object.datagram = datagramObject;
    object.lastInGroup = lastInGroup;
    // A subgroup of one object, with the flags MoQSession writes for it.
    object.subgroupEndsGroup = !datagramObject && lastInGroup;
    object.beginsWithFirstObject = !datagramObject;
    object.status = static_cast<uint8_t>(header.status);
    object.priority = header.priority.value_or(moxygen::kDefaultPriority);
    object.group = header.group;
    object.subgroup = datagramObject ? 0 : header.subgroup;
    object.objectId = header.id;
    object.extensions = header.extensions;
    object.payload = std::move(*bytes);
    sendObject(std::move(object));
    if (lastInGroup && !datagramObject) {
      endSubgroup(header.group, header.subgroup, false);
    }
    return folly::unit;
  }

  std::weak_ptr<FabricParticipant> owner_;
  moxygen::FullTrackName ftn_;
};

void FabricEgressSubgroup::send(
    uint64_t objectID,
    uint8_t status,
    bool lastInGroup,
    std::vector<uint8_t> bytes,
    const moxygen::Extensions& extensions
) {
  if (closed_) {
    return;
  }
  FabricObject object;
  object.datagram = false;
  object.lastInGroup = lastInGroup;
  object.subgroupEndsGroup = endsGroup_;
  object.beginsWithFirstObject = std::exchange(firstObject_, false);
  object.status = status;
  object.priority = priority_;
  object.group = group_;
  object.subgroup = subgroup_;
  object.objectId = objectID;
  object.extensions = extensions;
  object.payload = std::move(bytes);
  track_->sendObject(std::move(object));
}

void FabricEgressSubgroup::end(bool resetStream) {
  if (!std::exchange(closed_, true)) {
    track_->endSubgroup(group_, subgroup_, resetStream);
  }
}

template <typename T> void FabricParticipant::spawn(folly::coro::Task<T> task) {
  // The task is a member coroutine, so it keeps the participant until it finishes.
  folly::coro::co_withExecutor(
      folly::getKeepAliveToken(worker_.get()),
      folly::coro::co_invoke(
          [self = shared_from_this(), task = std::move(task)]() mutable -> folly::coro::Task<T> {
            co_return co_await std::move(task);
          }
      )
  ).start();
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
    std::shared_ptr<folly::Executor> worker,
    FabricAnnouncer::Scope scope
)
    : announcer_(std::move(announcer)), relay_(relay), worker_(std::move(worker)), scope_(scope) {}

FabricParticipant::~FabricParticipant() = default;

void FabricParticipant::post(folly::Function<void()> fn) {
  worker_->add(std::move(fn));
}

void FabricParticipant::attach() {
  if (info_) {
    return;
  }
  auto relay = relay_.lock();
  auto announcer = this->announcer();
  if (!relay || !announcer) {
    return;
  }
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = announcer->sessionId();
  info->version = kFabricVersion;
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
  subNs.requestID = moxygen::RequestID(nextId_++);
  subNs.forward = false;
  subNs.options = moxygen::SubscribeNamespaceOptions::NAMESPACE;
  auto ns = co_await relayPub->subscribeNamespace(std::move(subNs), shared_from_this());
  // detach() can run while a subscribe waits on the relay executor.
  if (released_) {
    if (ns.hasValue()) {
      ns.value()->unsubscribeNamespace(moxygen::ResetStreamErrorCode::CANCELLED);
    }
    co_return;
  }
  if (ns.hasError()) {
    XLOG(WARNING) << "moq-fabric namespace subscribe failed: " << ns.error().reasonPhrase;
  } else {
    namespaceSub_ = std::move(ns.value());
  }

  moxygen::SubscribeTracks subTracks;
  subTracks.requestID = moxygen::RequestID(nextId_++);
  subTracks.forward = false;
  auto tracks = co_await relayPub->subscribeTracks(std::move(subTracks), nullptr);
  if (released_) {
    if (tracks.hasValue()) {
      tracks.value()->unsubscribeTracks(moxygen::ResetStreamErrorCode::CANCELLED);
    }
    co_return;
  }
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
  auto tracks = std::move(tracks_);
  tracks_.clear();
  auto streams = std::move(ingressStreams_);
  ingressStreams_.clear();
  ingressCounts_.clear();
  subgroupStreams_.clear();
  // An open subgroup consumer holds itself until it is closed, and through the
  // relay's forwarder it holds the relay. Dropping the reference leaks both.
  for (auto& [_, stream] : streams) {
    if (stream.consumer) {
      stream.consumer->reset(moxygen::ResetStreamErrorCode::CANCELLED);
    }
  }
  if (auto relay = relay_.lock()) {
    // A detach from a running relay ends each injected track, as a peer withdraw does, and each
    // subscribe routed here. During ~MoqxRelay the lock fails, and the relay's teardown drops them.
    for (auto& [_, track] : tracks) {
      if (track.ingress) {
        track.ingress->publishDone(moxygen::PublishDone{
            moxygen::RequestID(0),
            moxygen::PublishDoneStatusCode::SUBSCRIPTION_ENDED,
            0,
            "moq-fabric participant detached"
        });
      }
    }
    // It also ends each namespace route that the participant published.
    for (auto& [_, state] : namespaces_) {
      if (state.publishHandle) {
        state.publishHandle->publishNamespaceDone();
      }
    }
    relay->deferOnRelay([weak = relay_] {
      if (auto relay = weak.lock()) {
        relay->clearPeeringFallback();
        relay->releaseFabricPublications();
      }
    });
  }
  if (auto peer = announcer()) {
    for (const auto& [ftn, track] : tracks) {
      if (track.announced) {
        peer->withdrawTrack(scope_, ftn);
      }
      if (track.pulled) {
        peer->unsubscribeTrack(scope_, ftn);
      }
    }
    for (const auto& [ns, state] : namespaces_) {
      if (state.announce != NamespaceState::AnnounceState::None) {
        peer->withdrawNamespace(scope_, ns);
      }
    }
  }
  if (namespaceSub_) {
    namespaceSub_->unsubscribeNamespace(moxygen::ResetStreamErrorCode::CANCELLED);
    namespaceSub_.reset();
  }
  if (tracksSub_) {
    tracksSub_->unsubscribeTracks(moxygen::ResetStreamErrorCode::CANCELLED);
    tracksSub_.reset();
  }
  for (auto& [_, track] : tracks) {
    if (track.egress) {
      track.egress->unsubscribe();
    }
  }
  // These handles release on the relay executor, so drop them while it is alive.
  namespaces_.clear();
}

void FabricParticipant::onTrack(moxygen::FullTrackName ftn, bool withdrawn) {
  if (withdrawn) {
    auto* track = findTrack(ftn);
    if (!track || track->peerSources == 0) {
      return;
    }
    if (--track->peerSources > 0) {
      return;
    }
    track->injectAttempt = 0;
    // A local subscriber routed here keeps its fabric subscription. The injected
    // publication did not own that pull.
    if (!track->ingress || track->injectedPublish) {
      unpull(ftn);
    }
    dropPeerTrack(ftn);
    return;
  }
  ++tracks_[ftn].peerSources;
  spawn(publishPeerTrack(std::move(ftn)));
}

void FabricParticipant::onNamespace(moxygen::TrackNamespace ns, bool withdrawn) {
  using PublishState = NamespaceState::PublishState;
  if (withdrawn) {
    auto* state = findNamespace(ns);
    if (!state || state->peerSources == 0 || --state->peerSources > 0) {
      return;
    }
    if (state->publish == PublishState::Pending) {
      state->publish = PublishState::Canceled;
      return;
    }
    auto handle = std::move(state->publishHandle);
    state->publish = PublishState::None;
    eraseIfIdle(ns);
    if (handle) {
      handle->publishNamespaceDone();
    }
    return;
  }
  auto& state = namespaces_[ns];
  if (state.peerSources++ > 0) {
    return;
  }
  if (state.publish == PublishState::Canceled) {
    // The attempt still in flight keeps the namespace now.
    state.publish = PublishState::Pending;
  } else if (state.publish == PublishState::None) {
    state.publish = PublishState::Pending;
    spawn(publishPeerNamespace(ns));
  }
}

folly::coro::Task<void> FabricParticipant::publishPeerNamespace(moxygen::TrackNamespace ns) {
  using PublishState = NamespaceState::PublishState;
  auto relaySub = relaySubscriber();
  if (relaySub && info_ && !released_) {
    ParticipantScope scope(asParticipant());
    moxygen::PublishNamespace pub;
    pub.requestID = moxygen::RequestID(nextId_++);
    pub.trackNamespace = ns;
    auto result = co_await relaySub->publishNamespace(std::move(pub), nullptr);
    auto* state = findNamespace(ns);
    if (!state) {
      if (result.hasValue()) {
        result.value()->publishNamespaceDone();
      }
      co_return;
    }
    if (result.hasError()) {
      XLOG(WARNING) << "moq-fabric namespace rejected ns=" << safeName(ns)
                    << " reason=" << result.error().reasonPhrase;
    } else if (state->publish == PublishState::Pending) {
      state->publish = PublishState::Published;
      state->publishHandle = std::move(result.value());
      co_return;
    } else {
      result.value()->publishNamespaceDone();
    }
  }
  if (auto* state = findNamespace(ns)) {
    state->publish = PublishState::None;
    eraseIfIdle(ns);
  }
}

folly::coro::Task<void> FabricParticipant::publishPeerTrack(moxygen::FullTrackName ftn) {
  // A withdraw queued ahead of this task has already dropped the source.
  // A local PUBLISH holds the track. The relay would let this injection replace it.
  if (auto* track = findTrack(ftn);
      !track || track->peerSources == 0 || track->injectAttempt || track->egressFromPublish) {
    co_return;
  }
  const uint64_t attempt = nextId_++;
  tracks_[ftn].injectAttempt = attempt;
  // The entry can be erased while this task waits.
  auto currentAttempt = [&]() -> uint64_t {
    const auto* track = findTrack(ftn);
    return track ? track->injectAttempt : 0;
  };
  auto releaseAttempt = [&] {
    if (currentAttempt() == attempt) {
      findTrack(ftn)->injectAttempt = 0;
      eraseIfIdle(ftn);
    }
  };
  auto relaySub = relaySubscriber();
  if (!info_ || !relaySub || released_ || currentAttempt() != attempt ||
      findTrack(ftn)->peerSources == 0) {
    releaseAttempt();
    // A newer attempt owns the name. Leave its consumer in place.
    if (currentAttempt() == 0) {
      dropPeerTrack(ftn);
    }
    co_return;
  }
  // A local subscribe routed here already pulls the track. In LocalForwarder mode the relay
  // refuses an injection only after the publish has replaced that subscribe's forwarder.
  if (auto* track = findTrack(ftn); track->ingress && !track->injectedPublish) {
    releaseAttempt();
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::PublishRequest pub;
  pub.requestID = moxygen::RequestID(nextId_++);
  pub.fullTrackName = ftn;
  pub.trackAlias = moxygen::TrackAlias(pub.requestID.value);
  pub.forward = true;
  pub.groupOrder = moxygen::GroupOrder::OldestFirst;
  auto handle = std::make_shared<FabricPullHandle>(weak_from_this(), ftn, pub.requestID, false);
  auto published = relaySub->publish(std::move(pub), handle);
  if (published.hasError()) {
    XLOG(DBG1) << "moq-fabric track not injected ftn=" << safeName(ftn)
               << " reason=" << published.error().reasonPhrase;
    releaseAttempt();
    co_return;
  }
  XLOG(DBG1) << "moq-fabric injected track ftn=" << safeName(ftn);
  // As with a session, the relay's consumer is not used before its reply succeeds, and after
  // that it gets exactly one publishDone.
  auto consumer = std::move(published->consumer);
  auto reply = co_await std::move(published->reply);
  if (reply.hasError()) {
    if (!released_) {
      releaseAttempt();
      XLOG(WARNING) << "moq-fabric track registration failed ftn=" << safeName(ftn)
                    << " reason=" << reply.error().reasonPhrase;
    }
    co_return;
  }
  auto endUnused = [&](const char* reason) {
    consumer->publishDone(moxygen::PublishDone{
        moxygen::RequestID(0),
        moxygen::PublishDoneStatusCode::SUBSCRIPTION_ENDED,
        0,
        reason
    });
  };
  if (released_) {
    endUnused("moq-fabric participant detached");
    co_return;
  }
  if (currentAttempt() != attempt) {
    endUnused("moq-fabric track withdrawn");
    if (currentAttempt() == 0) {
      dropPeerTrack(ftn);
    }
    co_return;
  }
  // A subscribe that the relay routed here during the publish keeps its consumer.
  auto& injected = *findTrack(ftn);
  if (injected.ingress) {
    endUnused("moq-fabric track already subscribed");
    co_return;
  }
  injected.ingress = consumer;
  injected.injectedPublish = true;
  handle->setConsumer(consumer);
  // Subscribers already attached are reported on PUBLISH_OK, not a later update.
  if (reply.value().forward) {
    handle->setForward(true);
  }
}

void FabricParticipant::dropPeerTrack(const moxygen::FullTrackName& ftn) {
  closePeerIngressStreams(ftn);
  endInjectedPublish(ftn, "moq-fabric track withdrawn");
}

void FabricParticipant::endInjectedPublish(const moxygen::FullTrackName& ftn, std::string reason) {
  auto* track = findTrack(ftn);
  if (!track || !track->injectedPublish) {
    return;
  }
  auto consumer = std::move(track->ingress);
  track->clearIngress();
  eraseIfIdle(ftn);
  if (consumer) {
    consumer->publishDone(moxygen::PublishDone{
        moxygen::RequestID(0),
        moxygen::PublishDoneStatusCode::SUBSCRIPTION_ENDED,
        0,
        std::move(reason)
    });
  }
}

FabricParticipant::IngressMap::iterator FabricParticipant::eraseIngress(IngressMap::iterator it) {
  const auto& stream = it->second;
  auto newest = subgroupStreams_.find(SubgroupKey{stream.ftn, stream.group, stream.subgroup});
  if (newest != subgroupStreams_.end() && newest->second == it->first) {
    subgroupStreams_.erase(newest);
  }
  if (auto count = ingressCounts_.find(stream.ftn);
      count != ingressCounts_.end() && --count->second == 0) {
    ingressCounts_.erase(count);
  }
  return ingressStreams_.erase(it);
}

void FabricParticipant::addIngress(StreamKey key, IngressStream stream) {
  if (auto old = ingressStreams_.find(key); old != ingressStreams_.end()) {
    eraseIngress(old);
  }
  ++ingressCounts_[stream.ftn];
  ingressStreams_.emplace(key, std::move(stream));
}

void FabricParticipant::closePeerIngressStreams(const moxygen::FullTrackName& ftn) {
  std::vector<std::shared_ptr<moxygen::SubgroupConsumer>> open;
  for (auto it = ingressStreams_.begin(); it != ingressStreams_.end();) {
    if (it->second.ftn != ftn) {
      ++it;
      continue;
    }
    if (it->second.consumer) {
      open.push_back(std::move(it->second.consumer));
    }
    it = eraseIngress(it);
  }
  for (const auto& subgroup : open) {
    subgroup->reset(moxygen::ResetStreamErrorCode::CANCELLED);
  }
}

void FabricParticipant::onSubscribe(const moxygen::FullTrackName& ftn) {
  XLOG(DBG1) << "moq-fabric subscribe ftn=" << safeName(ftn);
  tracks_[ftn].peerSubscribed = true;
  setEgressForward(ftn, true);
  subscribeThroughRelay(ftn);
}

void FabricParticipant::onUnsubscribe(const moxygen::FullTrackName& ftn) {
  XLOG(DBG1) << "moq-fabric unsubscribe ftn=" << safeName(ftn);
  if (auto* track = findTrack(ftn)) {
    track->peerSubscribed = false;
  }
  setEgressForward(ftn, false);
  cancelRelaySubscribe(ftn);
  eraseIfIdle(ftn);
}

void FabricParticipant::pull(const moxygen::FullTrackName& ftn) {
  auto& track = tracks_[ftn];
  if (track.pulled) {
    return;
  }
  track.pulled = true;
  XLOG(DBG1) << "moq-fabric subscribe track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->subscribeTrack(scope_, ftn);
  }
}

void FabricParticipant::unpull(const moxygen::FullTrackName& ftn) {
  auto* track = findTrack(ftn);
  if (!track || !track->pulled) {
    return;
  }
  track->pulled = false;
  eraseIfIdle(ftn);
  XLOG(DBG1) << "moq-fabric unsubscribe track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->unsubscribeTrack(scope_, ftn);
  }
}

void FabricParticipant::setEgressForward(const moxygen::FullTrackName& ftn, bool forward) {
  auto* track = findTrack(ftn);
  if (released_ || !track || !track->egressFromPublish || !track->egress) {
    return;
  }
  moxygen::RequestUpdate update;
  update.forward = forward;
  // The task owns the handle. publishDone can clear the egress before it runs.
  spawn(updateEgress(track->egress, std::move(update)));
}

void FabricParticipant::subscribeThroughRelay(const moxygen::FullTrackName& ftn) {
  auto* track = findTrack(ftn);
  // A track that arrives from moq-fabric is not subscribed back from the relay.
  if (!info_ || released_ || !track || !track->peerSubscribed || track->injectedPublish ||
      track->peerSources > 0) {
    return;
  }
  // A local PUBLISH or a subscribe through the relay already carries the track.
  if (track->egressConsumer) {
    return;
  }
  auto consumer = std::make_shared<FabricEgressTrack>(weak_from_this(), ftn);
  installEgress(ftn, *track);
  track->egressFromPublish = false;
  track->egressConsumer = consumer.get();
  XLOG(DBG1) << "moq-fabric subscribe local publisher ftn=" << safeName(ftn);
  spawn(runRelaySubscribe(ftn, std::move(consumer)));
}

folly::coro::Task<void> FabricParticipant::runRelaySubscribe(
    moxygen::FullTrackName ftn,
    std::shared_ptr<FabricEgressTrack> consumer
) {
  auto relayPub = relayPublisher();
  if (!relayPub) {
    cancelRelaySubscribe(ftn);
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::SubscribeRequest req;
  req.fullTrackName = ftn;
  req.requestID = moxygen::RequestID(nextId_++);
  req.forward = true;
  req.priority = moxygen::kDefaultPriority;
  req.filter = moxygen::LocationFilter::nextObject();
  // Held across the call, so no newer egress can reuse this address as its identity.
  const auto identity = consumer;
  auto tried =
      co_await folly::coro::co_awaitTry(relayPub->subscribe(std::move(req), std::move(consumer)));
  std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle;
  if (!tried.hasException() && tried.value().hasValue()) {
    handle = tried.value().value();
  }
  if (!currentEgress(ftn, identity.get())) {
    // Canceled while it was in flight. A PUBLISH that took over holds the same forwarder
    // subscriber.
    const auto* track = findTrack(ftn);
    if (handle && !(track && track->egressFromPublish)) {
      handle->unsubscribe();
    }
    co_return;
  }
  if (!handle) {
    if (tried.hasException()) {
      XLOG(INFO) << "moq-fabric local subscribe failed ftn=" << safeName(ftn);
    } else if (tried.value().hasError()) {
      XLOG(INFO) << "moq-fabric local subscribe failed ftn=" << safeName(ftn)
                 << " reason=" << tried.value().error().reasonPhrase;
    }
    cancelRelaySubscribe(ftn);
    co_return;
  }
  findTrack(ftn)->egress = std::move(handle);
}

void FabricParticipant::cancelRelaySubscribe(const moxygen::FullTrackName& ftn, bool unsubscribe) {
  auto* track = findTrack(ftn);
  if (!track || track->egressFromPublish || !track->egressConsumer) {
    return;
  }
  auto handle = std::move(track->egress);
  track->clearEgress();
  eraseIfIdle(ftn);
  if (handle && unsubscribe) {
    handle->unsubscribe();
  }
}

FabricParticipant::TrackState* FabricParticipant::currentEgress(
    const moxygen::FullTrackName& ftn,
    const FabricEgressTrack* consumer
) {
  auto* track = findTrack(ftn);
  return track && track->egressConsumer == consumer ? track : nullptr;
}

bool FabricParticipant::forwardsEgress(
    const moxygen::FullTrackName& ftn,
    const FabricEgressTrack* consumer
) {
  const auto* track = findTrack(ftn);
  if (!track) {
    return false;
  }
  if (track->egressConsumer == consumer) {
    // A subscribe through the relay carries objects only while a peer wants them.
    return track->egressFromPublish || track->peerSubscribed;
  }
  // The subgroups still open when PUBLISH_DONE ended the last egress finish. An older egress's
  // could close a newer one's subgroup of the same group and subgroup id.
  return !track->egressConsumer && consumer == track->drainingConsumer && track->peerSubscribed;
}

void FabricParticipant::installEgress(const moxygen::FullTrackName& ftn, TrackState& track) {
  track.drainingConsumer = nullptr;
  // Not only after a known predecessor: eraseIfIdle can drop the record while a stream it
  // left open remains.
  if (auto announcer = this->announcer()) {
    announcer->resetSubgroups(scope_, ftn);
  }
}

bool FabricParticipant::routesBy(
    const moxygen::TrackNamespace& ns,
    const moxygen::FullTrackName& ftn
) {
  const auto& parts = ftn.trackNamespace.trackNamespace;
  for (auto size = ns.size() + 1; size <= parts.size(); ++size) {
    const auto* state = findNamespace(
        moxygen::TrackNamespace({parts.begin(), parts.begin() + static_cast<ptrdiff_t>(size)})
    );
    // A namespace whose done is pending is being replaced or withdrawn.
    if (state && state->announce == NamespaceState::AnnounceState::ForSubscription &&
        !state->donePending) {
      return false;
    }
  }
  return true;
}

bool FabricParticipant::announcedBelow(const moxygen::TrackNamespace& ns, size_t size) {
  const auto& parts = ns.trackNamespace;
  // Down to the empty namespace, which draft 18 and later allow.
  while (size-- > 0) {
    const auto* state = findNamespace(moxygen::TrackNamespace(
        std::vector<std::string>(parts.begin(), parts.begin() + static_cast<ptrdiff_t>(size))
    ));
    if (state && state->announce == NamespaceState::AnnounceState::ForSubscription &&
        !state->donePending) {
      return true;
    }
  }
  return false;
}

void FabricParticipant::routeByLessSpecific(const moxygen::TrackNamespace& withdrawn) {
  for (auto& [ftn, track] : tracks_) {
    if (!track.peerSubscribed || !track.egressConsumer || track.egressFromPublish ||
        !ftn.trackNamespace.startsWith(withdrawn) || !routesBy(withdrawn, ftn)) {
      continue;
    }
    // With no namespace left to route the track, its end goes to the peers.
    track.newPublisher = announcedBelow(withdrawn, withdrawn.size());
  }
}

void FabricParticipant::egressObject(
    const moxygen::FullTrackName& ftn,
    const FabricEgressTrack* consumer,
    FabricObject object
) {
  if (!forwardsEgress(ftn, consumer)) {
    return;
  }
  if (object.payload.size() > kMaxFabricPayload) {
    XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
    return;
  }
  if (auto announcer = this->announcer()) {
    announcer->sendObject(scope_, ftn, std::move(object));
  }
}

void FabricParticipant::egressEnd(
    const moxygen::FullTrackName& ftn,
    const FabricEgressTrack* consumer,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  if (!forwardsEgress(ftn, consumer)) {
    return;
  }
  if (auto announcer = this->announcer()) {
    announcer->endSubgroup(scope_, ftn, group, subgroup, reset);
  }
}

void FabricParticipant::egressDone(
    const moxygen::FullTrackName& ftn,
    const FabricEgressTrack* consumer,
    bool replaced,
    bool trackEnded
) {
  auto* track = currentEgress(ftn, consumer);
  if (!track) {
    return;
  }
  track->drainingConsumer = consumer;
  // Gap in SingleThread mode: a replaced local PUBLISH can end here before its replacement
  // arrives, so peers see the track withdrawn and announced again.
  if (track->egressFromPublish) {
    onLocalTrackDone(ftn);
    return;
  }
  const bool republished = track->newPublisher;
  const bool peerSubscribed = track->peerSubscribed;
  // The local publisher ended the subscription, so there is nothing to unsubscribe.
  track->clearEgress();
  eraseIfIdle(ftn);
  // The replacing PUBLISH travels the fabric instead.
  if (replaced) {
    return;
  }
  // The relay routes a new subscribe to the publisher announced since this one.
  if (republished) {
    subscribeThroughRelay(ftn);
    return;
  }
  // A publisher that went away without ending the track may come back here or on another
  // node. Without a namespace to route by, the next announcement or PUBLISH brings it back:
  // subscribing now only fails again at once.
  if (!trackEnded) {
    const auto& ns = ftn.trackNamespace;
    if (announcedBelow(ns, ns.size() + 1)) {
      subscribeThroughRelay(ftn);
    }
    return;
  }
  // The track ended. Subscribing again would ask the publisher to start it over.
  if (peerSubscribed) {
    if (auto announcer = this->announcer()) {
      announcer->endTrack(scope_, ftn);
    }
  }
}

void FabricParticipant::announceNamespace(
    const moxygen::TrackNamespace& ns,
    NamespaceState::AnnounceState reason
) {
  auto& state = namespaces_[ns];
  const auto previous = std::exchange(state.announce, std::max(state.announce, reason));
  if (previous != NamespaceState::AnnounceState::None) {
    return;
  }
  XLOG(DBG1) << "moq-fabric announce namespace ns=" << safeName(ns);
  if (auto announcer = this->announcer()) {
    announcer->announceNamespace(scope_, ns);
  }
}

void FabricParticipant::withdrawAnnouncedNamespace(const moxygen::TrackNamespace& ns) {
  auto* state = findNamespace(ns);
  if (!state) {
    return;
  }
  const auto previous = std::exchange(state->announce, NamespaceState::AnnounceState::None);
  eraseIfIdle(ns);
  if (previous == NamespaceState::AnnounceState::None) {
    return;
  }
  XLOG(DBG1) << "moq-fabric withdraw namespace ns=" << safeName(ns);
  if (auto announcer = this->announcer()) {
    announcer->withdrawNamespace(scope_, ns);
  }
}

void FabricParticipant::namespaceMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) {
  // Unsubscribing does not cancel a callback already queued for this executor.
  if (released_) {
    return;
  }
  if (auto* state = findNamespace(trackNamespaceSuffix)) {
    state->donePending = false;
    eraseIfIdle(trackNamespaceSuffix);
  }
  announceNamespace(trackNamespaceSuffix, NamespaceState::AnnounceState::ForSubscription);
  std::vector<moxygen::FullTrackName> wanted;
  for (auto& [ftn, track] : tracks_) {
    if (track.peerSubscribed && ftn.trackNamespace.startsWith(trackNamespaceSuffix)) {
      if (track.egressConsumer && !track.egressFromPublish && routesBy(trackNamespaceSuffix, ftn)) {
        track.newPublisher = true;
      }
      wanted.push_back(ftn);
    }
  }
  for (const auto& ftn : wanted) {
    subscribeThroughRelay(ftn);
  }
}

void FabricParticipant::namespaceDoneMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) {
  if (released_) {
    return;
  }
  // The relay ends one publisher's advertisement before it sends the next
  // publisher's. Withdraw only when no replacement arrives in the same turn.
  if (std::exchange(namespaces_[trackNamespaceSuffix].donePending, true)) {
    return;
  }
  post([self = weak_from_this(), ns = trackNamespaceSuffix] {
    auto owner = self.lock();
    auto* state = owner ? owner->findNamespace(ns) : nullptr;
    if (!state || !std::exchange(state->donePending, false)) {
      return;
    }
    // Relay subscribes stay until PUBLISH_DONE, as a session's do.
    owner->withdrawAnnouncedNamespace(ns);
    owner->routeByLessSpecific(ns);
  });
}

void FabricParticipant::onLocalTrackDone(const moxygen::FullTrackName& ftn) {
  auto* track = findTrack(ftn);
  track->clearEgress();
  const bool announced = std::exchange(track->announced, false);
  eraseIfIdle(ftn);
  if (!announced) {
    return;
  }
  XLOG(DBG1) << "moq-fabric withdraw track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->withdrawTrack(scope_, ftn);
  }
  auto* ns = findNamespace(ftn.trackNamespace);
  if (ns && ns->announcedTracks > 0) {
    --ns->announcedTracks;
  }
  if (ns &&
      (ns->announcedTracks > 0 || ns->announce == NamespaceState::AnnounceState::ForSubscription)) {
    return;
  }
  withdrawAnnouncedNamespace(ftn.trackNamespace);
}

folly::coro::Task<moxygen::Publisher::SubscribeResult> FabricParticipant::subscribe(
    moxygen::SubscribeRequest sub,
    std::shared_ptr<moxygen::TrackConsumer> callback
) {
  if (released_) {
    co_return folly::makeUnexpected(moxygen::SubscribeError{
        sub.requestID,
        moxygen::SubscribeErrorCode::INTERNAL_ERROR,
        "moq-fabric participant detached"
    });
  }
  // A peered namespace is published before its track. A local subscribe in that
  // window is asking us for the track, including one we are about to inject.
  if (callback) {
    auto& track = tracks_[sub.fullTrackName];
    if (track.ingress && track.ingress != callback) {
      // The relay replaced its subscription. Subgroups still arriving move to the new one.
      pauseIngress(sub.fullTrackName);
      track.ingress->publishDone(moxygen::PublishDone{
          moxygen::RequestID(0),
          moxygen::PublishDoneStatusCode::SUBSCRIPTION_ENDED,
          0,
          "moq-fabric subscription replaced"
      });
    }
    track.ingress = callback;
    track.injectedPublish = false;
    track.ended = false;
    if (sub.forward) {
      // reopenIngress opens remembered subgroups only on a pulled track.
      pull(sub.fullTrackName);
      reopenIngress(sub.fullTrackName);
    } else {
      unpull(sub.fullTrackName);
    }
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

folly::coro::Task<moxygen::Publisher::FetchResult>
FabricParticipant::fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) {
  auto self = shared_from_this();
  auto announcer = this->announcer();
  if (released_ || !announcer) {
    co_return folly::makeUnexpected(moxygen::FetchError{
        fetch.requestID,
        moxygen::FetchErrorCode::INTERNAL_ERROR,
        "moq-fabric participant detached"
    });
  }
  // A joining FETCH names a subscription on this hop, which the origin node does not have.
  if (std::holds_alternative<moxygen::JoiningFetch>(fetch.args)) {
    co_return folly::makeUnexpected(moxygen::FetchError{
        fetch.requestID,
        moxygen::FetchErrorCode::NOT_SUPPORTED,
        "moq-fabric serves standalone FETCH only"
    });
  }
  co_return co_await announcer->fetch(scope_, std::move(fetch), std::move(consumer));
}

folly::coro::Task<moxygen::Publisher::TrackStatusResult>
FabricParticipant::trackStatus(moxygen::TrackStatus trackStatus) {
  auto self = shared_from_this();
  auto announcer = this->announcer();
  if (released_ || !announcer) {
    co_return folly::makeUnexpected(moxygen::TrackStatusError{
        trackStatus.requestID,
        moxygen::TrackStatusErrorCode::INTERNAL_ERROR,
        "moq-fabric participant detached"
    });
  }
  co_return co_await announcer->trackStatus(scope_, std::move(trackStatus));
}

moxygen::Subscriber::PublishResult FabricParticipant::publish(
    moxygen::PublishRequest pub,
    std::shared_ptr<moxygen::SubscriptionHandle> handle
) {
  const auto ftn = pub.fullTrackName;
  const auto requestID = pub.requestID;
  auto* existing = findTrack(ftn);
  if (released_) {
    return folly::makeUnexpected(moxygen::PublishError{
        requestID,
        moxygen::PublishErrorCode::INTERNAL_ERROR,
        "moq-fabric participant detached"
    });
  }
  // The relay does not send the participant its own injection, so this PUBLISH replaced it.
  // A stale injection result is still told apart by its attempt id.
  if (existing && existing->injectAttempt) {
    existing->injectAttempt = 0;
  }
  cancelRelaySubscribe(ftn, /*unsubscribe=*/false);
  // A replacement publish takes over before the old one's publishDone, so that done finds
  // another consumer here and leaves the announcement in place.
  auto consumer = std::make_shared<FabricEgressTrack>(weak_from_this(), ftn);
  auto& track = tracks_[ftn];
  // The new egress must not continue a stream that the old egress left open.
  installEgress(ftn, track);
  track.egress = std::move(handle);
  track.egressFromPublish = true;
  track.egressConsumer = consumer.get();
  // Announce the track first. An empty track name hashes the same as its namespace, and a
  // peer that still keeps only the first announcement must keep the track so objects arrive.
  // A replacement is the same name, so the first announcement stays.
  if (!std::exchange(track.announced, true)) {
    ++namespaces_[ftn.trackNamespace].announcedTracks;
    XLOG(DBG1) << "moq-fabric announce track ftn=" << safeName(ftn);
    if (auto announcer = this->announcer()) {
      announcer->announceTrack(scope_, ftn);
    }
  }
  announceNamespace(ftn.trackNamespace, NamespaceState::AnnounceState::ForTrack);
  moxygen::PublishOk ok;
  ok.requestID = requestID;
  ok.forward = track.peerSubscribed;
  return moxygen::Subscriber::PublishConsumerAndReplyTask{
      std::move(consumer),
      folly::coro::makeTask<folly::Expected<moxygen::PublishOk, moxygen::PublishError>>(std::move(ok
      )),
      true
  };
}

FabricParticipant::TrackState* FabricParticipant::findTrack(const moxygen::FullTrackName& ftn) {
  auto it = tracks_.find(ftn);
  return it == tracks_.end() ? nullptr : &it->second;
}

void FabricParticipant::eraseIfIdle(const moxygen::FullTrackName& ftn) {
  if (auto it = tracks_.find(ftn); it != tracks_.end() && it->second.idle()) {
    tracks_.erase(it);
  }
}

FabricParticipant::NamespaceState*
FabricParticipant::findNamespace(const moxygen::TrackNamespace& ns) {
  auto it = namespaces_.find(ns);
  return it == namespaces_.end() ? nullptr : &it->second;
}

void FabricParticipant::eraseIfIdle(const moxygen::TrackNamespace& ns) {
  if (auto it = namespaces_.find(ns); it != namespaces_.end() && it->second.idle()) {
    namespaces_.erase(it);
  }
}

std::shared_ptr<moxygen::TrackConsumer>
FabricParticipant::ingressConsumer(const moxygen::FullTrackName& ftn) const {
  auto it = tracks_.find(ftn);
  return it == tracks_.end() ? nullptr : it->second.ingress;
}

void FabricParticipant::deliverObject(
    const moxygen::FullTrackName& ftn,
    const FabricObject& object
) {
  auto consumer = ingressConsumer(ftn);
  if (!consumer || object.payload.size() > kMaxFabricPayload) {
    return;
  }
  auto header = headerFrom(object);
  auto payload = folly::IOBuf::copyBuffer(object.payload.data(), object.payload.size());
  auto result = object.datagram
                    ? consumer->datagram(header, std::move(payload), object.lastInGroup)
                    : consumer->objectStream(header, std::move(payload), object.lastInGroup);
  if (result.hasError()) {
    XLOG(DBG1) << "moq-fabric object not delivered ftn=" << safeName(ftn);
  }
}

void FabricParticipant::acceptEvent(
    const moxygen::FullTrackName& ftn,
    uint64_t streamId,
    const FabricStreamReader::Event& event
) {
  const StreamKey key = streamId;
  if (event.kind == FabricStreamReader::Event::Kind::End) {
    finishIngress(ftn, streamId, false);
    return;
  }
  if (event.kind == FabricStreamReader::Event::Kind::Subgroup) {
    // A new header on a stream id still open replaces that subgroup.
    finishIngress(ftn, streamId, true);
    // Not a subgroup of the track. The rest of the stream finds no record and is dropped.
    if (event.object.group == kFabricTrackEndGroup) {
      onPeerTrackEnd(ftn);
      return;
    }
    // This header supersedes an older stream for the same subgroup. That stream's subgroup is
    // reset before the new one begins, and its later data is ignored.
    SubgroupKey subgroupKey{ftn, event.object.group, event.object.subgroup};
    if (auto newest = subgroupStreams_.find(subgroupKey); newest != subgroupStreams_.end()) {
      if (auto old = ingressStreams_.find(newest->second); old != ingressStreams_.end()) {
        auto consumer = std::move(old->second.consumer);
        eraseIngress(old);
        if (consumer) {
          consumer->reset(moxygen::ResetStreamErrorCode::CANCELLED);
        }
      }
    }
    IngressStream stream;
    stream.ftn = ftn;
    stream.group = event.object.group;
    stream.subgroup = event.object.subgroup;
    stream.priority = event.object.priority;
    stream.options.includeExtensions = event.options.hasExtensions;
    stream.options.subgroupIDFormat = event.options.subgroupIDFormat;
    stream.options.containsLastInGroup = event.options.hasEndOfGroup;
    stream.options.beginsWithFirstObject = event.options.beginsWithFirstObject;
    openIngressSubgroup(stream);
    addIngress(key, std::move(stream));
    subgroupStreams_.insert_or_assign(std::move(subgroupKey), key);
    return;
  }

  auto stream = ingressStreams_.find(key);
  if (stream == ingressStreams_.end()) {
    return;
  }
  const auto status = static_cast<moxygen::ObjectStatus>(event.object.status);
  const bool last = event.fin || status == moxygen::ObjectStatus::END_OF_GROUP ||
                    status == moxygen::ObjectStatus::END_OF_TRACK;
  auto& ingress = stream->second;
  ingress.sawObject = true;
  if (auto subgroup = ingress.consumer) {
    folly::Expected<folly::Unit, moxygen::MoQPublishError> result = folly::unit;
    if (status == moxygen::ObjectStatus::END_OF_GROUP) {
      result = subgroup->endOfGroup(event.object.objectId);
    } else if (status == moxygen::ObjectStatus::END_OF_TRACK) {
      result = subgroup->endOfTrackAndGroup(event.object.objectId);
    } else {
      result = subgroup->object(
          event.object.objectId,
          folly::IOBuf::copyBuffer(event.object.payload.data(), event.object.payload.size()),
          event.object.extensions,
          event.fin
      );
    }
    if (result.hasError()) {
      // The relay stopped taking this subgroup, as STOP_SENDING stops a session's
      // stream. The rest of it is dropped.
      XLOG(DBG1) << "moq-fabric subgroup dropped ftn=" << safeName(ftn);
      ingress.consumer = nullptr;
    }
  }
  if (last) {
    if (auto it = ingressStreams_.find(key); it != ingressStreams_.end()) {
      eraseIngress(it);
    }
    finishEndedTrack(ftn);
  }
}

void FabricParticipant::onPeerTrackEnd(const moxygen::FullTrackName& ftn) {
  auto* track = findTrack(ftn);
  // An injected publish ends when its peers withdraw the track.
  if (!track || !track->ingress || track->injectedPublish) {
    return;
  }
  XLOG(DBG1) << "moq-fabric track ended ftn=" << safeName(ftn);
  track->ended = true;
  finishEndedTrack(ftn);
}

void FabricParticipant::finishEndedTrack(const moxygen::FullTrackName& ftn) {
  auto* track = findTrack(ftn);
  if (!track || !track->ended) {
    return;
  }
  if (ingressCounts_.contains(ftn)) {
    return;
  }
  auto consumer = std::move(track->ingress);
  track->clearIngress();
  // The subscriber's subscription ends here, so the relay does not unsubscribe it.
  unpull(ftn);
  eraseIfIdle(ftn);
  if (consumer) {
    consumer->publishDone(moxygen::PublishDone{
        moxygen::RequestID(0),
        moxygen::PublishDoneStatusCode::TRACK_ENDED,
        0,
        "moq-fabric track ended"
    });
  }
}

void FabricParticipant::openIngressSubgroup(IngressStream& stream) {
  // A paused track keeps the header, and reopenIngress opens it on resume.
  const auto* track = findTrack(stream.ftn);
  if (!track || !track->ingress || !track->pulled) {
    return;
  }
  auto consumer = track->ingress;
  auto options = stream.options;
  if (stream.sawObject) {
    // The reopened stream starts mid-subgroup, so it names the subgroup itself.
    options.beginsWithFirstObject = false;
    options.subgroupIDFormat = moxygen::SubgroupIDFormat::Present;
  }
  auto begun = consumer->beginSubgroup(stream.group, stream.subgroup, stream.priority, options);
  if (begun) {
    stream.consumer = std::move(begun.value());
  }
}

void FabricParticipant::pauseIngress(const moxygen::FullTrackName& ftn) {
  for (auto& [_, stream] : ingressStreams_) {
    if (stream.ftn == ftn && stream.consumer) {
      std::exchange(stream.consumer, nullptr)->reset(moxygen::ResetStreamErrorCode::CANCELLED);
    }
  }
}

void FabricParticipant::reopenIngress(const moxygen::FullTrackName& ftn) {
  for (auto& [_, stream] : ingressStreams_) {
    if (stream.ftn == ftn && !stream.consumer) {
      openIngressSubgroup(stream);
    }
  }
}

void FabricParticipant::finishIngress(
    const moxygen::FullTrackName& ftn,
    uint64_t streamId,
    bool reset
) {
  auto it = ingressStreams_.find(streamId);
  if (it == ingressStreams_.end()) {
    return;
  }
  auto subgroup = std::move(it->second.consumer);
  eraseIngress(it);
  if (subgroup) {
    if (reset) {
      subgroup->reset(moxygen::ResetStreamErrorCode::CANCELLED);
    } else if (subgroup->endOfSubgroup().hasError()) {
      XLOG(DBG1) << "moq-fabric subgroup end failed ftn=" << safeName(ftn);
    }
  }
  finishEndedTrack(ftn);
}

} // namespace openmoq::moqx
