/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "peering/MoqPeeringParticipant.h"

#include <moxygen/MoQVersions.h>

#include "MoqxRelay.h"
#include "SafeTrackName.h"
#include "relay/PlainRouteCodec.h"

#include <folly/Executor.h>
#include <folly/io/IOBuf.h>
#include <folly/logging/xlog.h>
#include <folly/synchronization/Rcu.h>
#include <mutex>

#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQVersions.h>

namespace openmoq::moqx {
namespace {

// Lets drainFabricDelivery() reach every delivery event base. Taken only when
// a delivery thread starts or stops, and by the test drain.
std::mutex deliveryMu;
std::vector<folly::EventBase*> deliveryEvbs;

void registerDelivery(folly::EventBase* evb) {
  std::lock_guard<std::mutex> lock(deliveryMu);
  deliveryEvbs.push_back(evb);
}

void unregisterDelivery(folly::EventBase* evb) {
  std::lock_guard<std::mutex> lock(deliveryMu);
  std::erase(deliveryEvbs, evb);
}

} // namespace

void drainFabricDelivery() {
  std::vector<folly::EventBase*> evbs;
  {
    std::lock_guard<std::mutex> lock(deliveryMu);
    evbs = deliveryEvbs;
  }
  for (auto* evb : evbs) {
    if (evb) {
      evb->runInEventBaseThreadAndWait([] {});
    }
  }
}

namespace {

// Runs a queued function on the calling thread. Single-thread relays have no
// event base; coro::Task refuses InlineExecutor, and this is not one.
class CallingThreadExecutor final : public folly::Executor {
public:
  void add(folly::Func func) override { func(); }
};

CallingThreadExecutor& callingThreadExecutor() {
  static CallingThreadExecutor executor;
  return executor;
}

std::optional<std::vector<uint8_t>> copyPayload(const moxygen::Payload& payload) {
  if (!payload) {
    return std::vector<uint8_t>{};
  }
  const size_t len = payload->computeChainDataLength();
  if (len > kMaxPeeringPayload) {
    return std::nullopt;
  }
  if (len == 0) {
    return std::vector<uint8_t>{};
  }
  auto copy = payload->clone();
  copy->coalesce();
  const auto* data = copy->data();
  return std::vector<uint8_t>(data, data + copy->length());
}

folly::coro::Task<void>
updateEgress(std::shared_ptr<moxygen::SubscriptionHandle> handle, moxygen::RequestUpdate update) {
  co_await handle->requestUpdate(std::move(update));
}

moxygen::ObjectHeader headerFrom(const PeeringObject& object) {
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

class PeeringIngressHandle : public moxygen::SubscriptionHandle {
public:
  PeeringIngressHandle(
      std::weak_ptr<MoqPeeringParticipant> owner,
      moxygen::FullTrackName ftn,
      moxygen::RequestID requestID
  )
      : owner_(std::move(owner)), ftn_(std::move(ftn)) {
    moxygen::SubscribeOk ok;
    ok.requestID = requestID;
    setSubscribeOk(std::move(ok));
  }

  void unsubscribe(moxygen::ResetStreamErrorCode /*code*/) override {
    if (auto owner = owner_.lock()) {
      owner->unpull(ftn_);
    }
  }

  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    if (auto owner = owner_.lock(); owner && update.forward.has_value()) {
      if (*update.forward) {
        owner->pull(ftn_);
      } else {
        owner->unpull(ftn_);
      }
    }
    co_return moxygen::RequestOk{.requestID = update.requestID};
  }

private:
  std::weak_ptr<MoqPeeringParticipant> owner_;
  moxygen::FullTrackName ftn_;
};

class PeeringPullHandle : public moxygen::SubscriptionHandle {
public:
  PeeringPullHandle(
      std::weak_ptr<MoqPeeringParticipant> owner,
      moxygen::FullTrackName ftn,
      moxygen::RequestID requestID,
      bool forward
  )
      : owner_(std::move(owner)), ftn_(std::move(ftn)), pulling_(forward) {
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
    if (pulling_) {
      pulling_ = false;
      owner->unpull(ftn_);
    }
    auto consumer = consumer_;
    owner->runOnPublisher([owner, ftn = ftn_, consumer] {
      auto consumers = owner->pullConsumers_.find(ftn);
      if (consumers == owner->pullConsumers_.end()) {
        return;
      }
      if (consumer) {
        std::erase(consumers->second, consumer);
      }
      if (consumers->second.empty()) {
        owner->pullConsumers_.erase(consumers);
      }
    });
  }

  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    if (update.forward.has_value()) {
      if (auto owner = owner_.lock()) {
        if (*update.forward && !pulling_) {
          pulling_ = true;
          owner->pull(ftn_);
        } else if (!*update.forward && pulling_) {
          pulling_ = false;
          owner->unpull(ftn_);
        }
      }
    }
    co_return moxygen::RequestOk{.requestID = update.requestID};
  }

  void setConsumer(std::shared_ptr<moxygen::TrackConsumer> consumer) {
    consumer_ = std::move(consumer);
  }

private:
  std::weak_ptr<MoqPeeringParticipant> owner_;
  moxygen::FullTrackName ftn_;
  std::shared_ptr<moxygen::TrackConsumer> consumer_;
  bool pulling_{false};
};

class PeeringEgressSubgroup : public moxygen::SubgroupConsumer {
public:
  PeeringEgressSubgroup(
      std::weak_ptr<MoqPeeringParticipant> owner,
      moxygen::FullTrackName ftn,
      uint64_t group,
      uint64_t subgroup,
      uint8_t priority,
      bool pulled,
      uint64_t generation
  )
      : owner_(std::move(owner)), ftn_(std::move(ftn)), group_(group), subgroup_(subgroup),
        priority_(priority), pulled_(pulled), generation_(generation) {}

  folly::Expected<folly::Unit, moxygen::MoQPublishError> object(
      uint64_t objectID,
      moxygen::Payload payload,
      moxygen::Extensions extensions = moxygen::noExtensions(),
      bool finSubgroup = false
  ) override {
    send(
        objectID,
        static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL),
        finSubgroup,
        payload,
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
    if (length > kMaxPeeringPayload) {
      XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
      return folly::unit;
    }
    auto copied = copyPayload(initialPayload);
    if (!copied || copied->size() > length) {
      return folly::unit;
    }
    pending_.active = true;
    pending_.objectId = objectID;
    pending_.expected = length;
    pending_.bytes = std::move(*copied);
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
    auto copied = copyPayload(payload);
    const size_t add = copied ? copied->size() : 0;
    if (!copied || pending_.bytes.size() + add > pending_.expected) {
      pending_ = {};
      return moxygen::ObjectPublishStatus::DONE;
    }
    pending_.bytes.insert(pending_.bytes.end(), copied->begin(), copied->end());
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
    moxygen::Payload empty;
    send(objectID, static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_GROUP), true, empty, {});
    end(false);
    return folly::unit;
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfTrackAndGroup(uint64_t objectID
  ) override {
    moxygen::Payload empty;
    send(objectID, static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_TRACK), true, empty, {});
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
      const moxygen::Payload& payload,
      const moxygen::Extensions& extensions
  ) {
    auto owner = owner_.lock();
    if (!owner || closed_) {
      return;
    }
    auto bytes = copyPayload(payload);
    if (!bytes) {
      XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
      return;
    }
    PeeringObject object;
    object.datagram = false;
    object.lastInGroup = lastInGroup;
    object.status = status;
    object.priority = priority_;
    object.group = group_;
    object.subgroup = subgroup_;
    object.objectId = objectID;
    object.extensions = extensions;
    object.payload = std::move(*bytes);
    if (pulled_) {
      owner->postPulledObject(ftn_, generation_, std::move(object));
    } else {
      owner->sendLocalObject(ftn_, std::move(object));
    }
  }

  void emit(bool lastInGroup) {
    auto payload = folly::IOBuf::copyBuffer(pending_.bytes.data(), pending_.bytes.size());
    send(
        pending_.objectId,
        static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL),
        lastInGroup,
        payload,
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
      if (pulled_) {
        owner->postPulledEnd(ftn_, generation_, group_, subgroup_, resetStream);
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

  std::weak_ptr<MoqPeeringParticipant> owner_;
  moxygen::FullTrackName ftn_;
  uint64_t group_{0};
  uint64_t subgroup_{0};
  uint8_t priority_{0};
  bool pulled_{false};
  uint64_t generation_{0};
  bool closed_{false};
  Pending pending_;
};

class PeeringEgressTrack : public moxygen::TrackConsumer {
public:
  PeeringEgressTrack(
      std::weak_ptr<MoqPeeringParticipant> owner,
      moxygen::FullTrackName ftn,
      bool pulled = false,
      uint64_t generation = 0
  )
      : owner_(std::move(owner)), ftn_(std::move(ftn)), pulled_(pulled), generation_(generation) {}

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
    auto subgroup = std::make_shared<PeeringEgressSubgroup>(
        owner_,
        ftn_,
        groupID,
        subgroupID,
        static_cast<uint8_t>(priority),
        pulled_,
        generation_
    );
    return subgroup;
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
      if (pulled_) {
        owner->postPullFinished(ftn_, generation_);
      } else {
        owner->postLocalTrackDone(ftn_, generation_);
      }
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
    auto owner = owner_.lock();
    if (!owner) {
      return folly::unit;
    }
    auto bytes = copyPayload(payload);
    if (!bytes) {
      XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
      return folly::unit;
    }
    PeeringObject object;
    object.datagram = datagramObject;
    object.lastInGroup = lastInGroup;
    object.status = static_cast<uint8_t>(header.status);
    object.priority = header.priority.value_or(moxygen::kDefaultPriority);
    object.group = header.group;
    object.subgroup = datagramObject ? 0 : header.subgroup;
    object.objectId = header.id;
    object.extensions = header.extensions;
    object.payload = std::move(*bytes);
    if (pulled_) {
      owner->postPulledObject(ftn_, generation_, std::move(object));
    } else {
      owner->sendLocalObject(ftn_, std::move(object));
    }
    if (lastInGroup && !datagramObject) {
      if (pulled_) {
        owner->postPulledEnd(ftn_, generation_, header.group, header.subgroup, false);
      } else {
        owner->endLocalSubgroup(ftn_, header.group, header.subgroup, false);
      }
    }
    return folly::unit;
  }

  std::weak_ptr<MoqPeeringParticipant> owner_;
  moxygen::FullTrackName ftn_;
  bool pulled_{false};
  uint64_t generation_{0};
};

template <typename T> void MoqPeeringParticipant::spawn(folly::coro::Task<T> task) {
  if (!executor_) {
    return;
  }
  folly::coro::co_withExecutor(folly::getKeepAliveToken(executor_), std::move(task)).start();
}

MoqPeeringParticipant::MoqPeeringParticipant(
    std::shared_ptr<PeeringAnnouncer> announcer,
    std::shared_ptr<MoqxRelay> relay
)
    : announcer_(std::move(announcer)), relay_(relay) {}

MoqPeeringParticipant::~MoqPeeringParticipant() {
  releaseState();
}

void MoqPeeringParticipant::releaseState(bool stopDelivery) {
  released_ = true;
  // Ingress consumers post their destruction to the relay executor. Drop them
  // before that executor, or this participant's delivery thread, stops.
  runOnPublisher([this] {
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
  });
  if (auto relay = relay_.lock()) {
    relay->releaseFabricPublications();
  }
  if (stopDelivery) {
    stopDeliveryThread();
  }
  if (auto relay = relay_.lock()) {
    relay->clearPeeringFallback();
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
  namespaceSub_.reset();
  tracksSub_.reset();
  ingress_.clear();
  pullConsumers_.clear();
  ingressStreams_.clear();
  for (auto& [_, pull] : namespacePulls_) {
    pull.cancel = true;
    if (pull.handle) {
      pull.handle->unsubscribe();
    }
  }
  namespacePulls_.clear();
  peerTracks_.clear();
  egress_.clear();
  egressForward_.clear();
  ready_.store(false, std::memory_order_release);
}

void MoqPeeringParticipant::startDeliveryThread() {
  std::lock_guard<std::mutex> lock(deliveryMu_);
  if (deliveryThread_) {
    return;
  }
  deliveryThread_ = std::make_unique<folly::ScopedEventBaseThread>("moqx-fabric");
  auto* evb = deliveryThread_->getEventBase();
  deliveryExec_ = std::make_unique<moxygen::MoQFollyExecutorImpl>(evb);
  registerDelivery(evb);
  deliveryEvb_.store(evb, std::memory_order_release);
}

void MoqPeeringParticipant::stopDeliveryThread() {
  folly::EventBase* evb = nullptr;
  std::unique_ptr<folly::ScopedEventBaseThread> thread;
  std::unique_ptr<moxygen::MoQFollyExecutorImpl> exec;
  {
    std::lock_guard<std::mutex> lock(deliveryMu_);
    evb = deliveryEvb_.exchange(nullptr, std::memory_order_acq_rel);
    thread = std::move(deliveryThread_);
    exec = std::move(deliveryExec_);
  }
  if (!thread) {
    return;
  }
  // A postPublisher() that loaded evb before the exchange has finished its post.
  folly::rcu_synchronize();
  if (evb) {
    unregisterDelivery(evb);
    if (!evb->isInEventBaseThread()) {
      evb->runInEventBaseThreadAndWait([] {});
    }
  }
  // Joining the thread runs its local-forwarder destructors. Those hop back
  // through deliveryExec_, so the executor has to outlive the join.
  thread.reset();
  exec.reset();
}

bool MoqPeeringParticipant::postPublisher(folly::Function<void()> fn) {
  // stopDeliveryThread() waits for this read section before the event base goes away.
  std::scoped_lock<folly::rcu_domain> reader(folly::rcu_default_domain());
  auto* evb = deliveryEvb_.load(std::memory_order_acquire);
  if (!evb) {
    return false;
  }
  evb->runInEventBaseThread(std::move(fn));
  return true;
}

void MoqPeeringParticipant::runOnPublisher(folly::Function<void()> fn) {
  auto* evb = publisherEvb();
  if (!evb || evb->isInEventBaseThread()) {
    fn();
    return;
  }
  evb->runInEventBaseThreadAndWait(std::move(fn));
}

void MoqPeeringParticipant::prepare() {
  if (info_) {
    return;
  }
  auto announcer = this->announcer();
  if (!announcer) {
    return;
  }
  auto info = std::make_shared<ParticipantInfo>();
  info->sessionId = announcer->sessionId();
  info->version = moxygen::kVersionDraft18;
  // The ingress forwarder is owned by this executor. In local-forwarder mode that
  // is not relayExec_, so object fan-out stays off the relay executor.
  info->executor = deliveryExec_ ? static_cast<folly::Executor*>(deliveryExec_.get()) : executor_;
  info->address = "moq-fabric";
  info->routing = plainRouting({});
  info->routing.fromPeering = true;
  info_ = std::move(info);
}

Participant MoqPeeringParticipant::asParticipant() const {
  auto self = std::const_pointer_cast<MoqPeeringParticipant>(shared_from_this());
  return Participant(info_, self, self);
}

void MoqPeeringParticipant::attach() {
  if (attached_) {
    return;
  }
  attached_ = true;
  auto relay = relay_.lock();
  if (!relay) {
    return;
  }
  relay->deferOnRelay([self = shared_from_this()] {
    if (auto relay = self->relay_.lock(); relay && relay->getRelayExec()) {
      self->executor_ = relay->getRelayExec();
      if (relay->usesLocalForwarders()) {
        self->startDeliveryThread();
      }
    } else {
      self->executor_ = &callingThreadExecutor();
    }
    self->prepare();
    self->spawn(self->attachOnRelay());
  });
}

void MoqPeeringParticipant::detach() {
  auto relay = relay_.lock();
  if (!relay) {
    return;
  }
  relay->deferOnRelay([self = shared_from_this()] { self->releaseState(); });
}

folly::coro::Task<void> MoqPeeringParticipant::attachOnRelay() {
  auto relay = relay_.lock();
  if (!relay) {
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::SubscribeNamespace subNs;
  subNs.requestID = moxygen::RequestID(nextRequest_++);
  subNs.forward = false;
  subNs.options = moxygen::SubscribeNamespaceOptions::NAMESPACE;
  auto ns = co_await relay->subscribeNamespace(std::move(subNs), shared_from_this());
  if (ns.hasError()) {
    XLOG(WARNING) << "moq-fabric namespace subscribe failed: " << ns.error().reasonPhrase;
  } else {
    namespaceSub_ = std::move(ns.value());
  }

  moxygen::SubscribeTracks subTracks;
  subTracks.requestID = moxygen::RequestID(nextRequest_++);
  subTracks.forward = false;
  auto tracks = co_await relay->subscribeTracks(std::move(subTracks));
  if (tracks.hasError()) {
    XLOG(WARNING) << "moq-fabric tracks subscribe failed: " << tracks.error().reasonPhrase;
  } else {
    tracksSub_ = std::move(tracks.value());
  }
  // A local subscribe can arrive before any peer has announced. Pull that track
  // now so the publisher's relay already has a subscriber when the publisher starts.
  relay->setPeeringFallback(asParticipant());
  ready_.store(true, std::memory_order_release);
}

void MoqPeeringParticipant::onNamespace(moxygen::TrackNamespace ns, bool withdrawn) {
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

void MoqPeeringParticipant::onTrack(moxygen::FullTrackName ftn, bool withdrawn) {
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
    // A local subscribe that already pulled this name keeps its fabric subscription.
    // The injected publication did not own that pull.
    if (!hasLocalSubscription(ftn)) {
      unpull(ftn);
    }
    dropPeerTrack(ftn);
    return;
  }
  ++trackSources_[ftn];
  spawn(publishPeerTrack(std::move(ftn)));
}

folly::coro::Task<void> MoqPeeringParticipant::publishPeerNamespace(moxygen::TrackNamespace ns) {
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
  auto relay = relay_.lock();
  if (!relay) {
    peerNamespaces_.erase(ns);
    co_return;
  }
  ParticipantScope scope(asParticipant());
  moxygen::PublishNamespace pub;
  pub.requestID = moxygen::RequestID(nextRequest_++);
  pub.trackNamespace = ns;
  auto result = co_await relay->publishNamespace(std::move(pub), nullptr);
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

folly::coro::Task<void> MoqPeeringParticipant::publishPeerTrack(moxygen::FullTrackName ftn) {
  // originated_ stays on the relay executor. ingress_ is owned by the publisher executor.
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
  auto relay = relay_.lock();
  if (!relay || !ownsAttempt() || !trackSources_.contains(ftn)) {
    releaseAttempt();
    // A newer attempt owns the name. Leave its consumer in place.
    if (!originated_.contains(ftn)) {
      dropPeerTrack(ftn);
    }
    co_return;
  }
  struct Install {
    bool rejected{false};
    bool alreadyServed{false};
    bool forward{false};
  };
  auto installed = std::make_shared<Install>();
  const auto requestID = nextRequest_++;
  auto install = folly::coro::co_invoke(
      [self = shared_from_this(), ftn, relay, requestID, installed]() -> folly::coro::Task<void> {
        ParticipantScope scope(self->asParticipant());
        moxygen::PublishRequest pub;
        pub.requestID = moxygen::RequestID(requestID);
        pub.fullTrackName = ftn;
        pub.trackAlias = moxygen::TrackAlias(requestID);
        pub.forward = true;
        pub.groupOrder = moxygen::GroupOrder::OldestFirst;
        auto handle = std::make_shared<PeeringIngressHandle>(self, ftn, pub.requestID);
        auto published =
            relay->createSubscriberFilter()->publish(std::move(pub), std::move(handle));
        if (published.hasError()) {
          installed->rejected = true;
          installed->alreadyServed = published.error().reasonPhrase == kTrackAlreadyServed;
          if (installed->alreadyServed) {
            // A local subscribe already pulled this track. Keep that subscription.
            XLOG(INFO) << "moq-fabric injected track ftn=" << safeName(ftn);
          } else {
            XLOG(WARNING) << "moq-fabric track rejected ftn=" << safeName(ftn)
                          << " reason=" << published.error().reasonPhrase;
          }
          co_return;
        }
        self->ingress_[ftn] = published->consumer;
        XLOG(INFO) << "moq-fabric injected track ftn=" << safeName(ftn);
        auto reply = co_await std::move(published->reply);
        if (reply.hasError()) {
          if (reply.error().reasonPhrase == kTrackAlreadyServed) {
            self->ingress_.erase(ftn);
            installed->alreadyServed = true;
            co_return;
          }
          auto consumer = self->ingress_.find(ftn);
          if (consumer != self->ingress_.end() && consumer->second) {
            consumer->second->publishDone(moxygen::PublishDone{
                moxygen::RequestID(0),
                moxygen::PublishDoneStatusCode::SUBSCRIPTION_ENDED,
                0,
                "moq-fabric track registration failed"
            });
          }
          self->ingress_.erase(ftn);
          installed->rejected = true;
          XLOG(WARNING) << "moq-fabric track registration failed ftn=" << safeName(ftn)
                        << " reason=" << reply.error().reasonPhrase;
          co_return;
        }
        // Subscribers already attached are reported on PUBLISH_OK, not a later update.
        installed->forward = reply.value().forward;
      }
  );
  if (deliveryExec_) {
    co_await folly::coro::co_withExecutor(
        folly::getKeepAliveToken(static_cast<folly::Executor*>(deliveryExec_.get())),
        std::move(install)
    );
  } else {
    co_await std::move(install);
  }
  if (installed->rejected && !installed->alreadyServed) {
    releaseAttempt();
    co_return;
  }
  if (!ownsAttempt()) {
    if (!originated_.contains(ftn)) {
      dropPeerTrack(ftn);
    }
    co_return;
  }
  if (installed->forward) {
    pull(ftn);
  }
}

void MoqPeeringParticipant::dropPeerTrack(const moxygen::FullTrackName& ftn) {
  auto drop = [this, ftn] {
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
  };
  if (auto* evb = publisherEvb(); evb && !evb->isInEventBaseThread()) {
    auto self = shared_from_this();
    evb->runInEventBaseThread([self, ftn] { self->dropPeerTrack(ftn); });
    return;
  }
  drop();
}

void MoqPeeringParticipant::withdrawPeerNamespace(const moxygen::TrackNamespace& ns) {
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

void MoqPeeringParticipant::closePeerIngressStreams(const moxygen::FullTrackName& ftn) {
  if (auto* evb = publisherEvb(); evb && !evb->isInEventBaseThread()) {
    runOnPublisher([this, ftn] { closePeerIngressStreams(ftn); });
    return;
  }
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

void MoqPeeringParticipant::onSubscribe(const moxygen::FullTrackName& ftn) {
  XLOG(INFO) << "moq-fabric subscribe ftn=" << safeName(ftn);
  setEgressForward(ftn, true);
  peerTracks_.insert(ftn);
  pullTrack(ftn);
}

void MoqPeeringParticipant::onUnsubscribe(const moxygen::FullTrackName& ftn) {
  XLOG(INFO) << "moq-fabric unsubscribe ftn=" << safeName(ftn);
  setEgressForward(ftn, false);
  peerTracks_.erase(ftn);
  if (!hasLocalSubscription(ftn)) {
    cancelNamespacePull(ftn);
  }
}

void MoqPeeringParticipant::pull(const moxygen::FullTrackName& ftn) {
  if (!pulled_.insert(ftn).second) {
    return;
  }
  XLOG(INFO) << "moq-fabric subscribe track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->subscribeTrack(ftn);
  }
}

void MoqPeeringParticipant::unpull(const moxygen::FullTrackName& ftn) {
  if (pulled_.erase(ftn) == 0) {
    return;
  }
  XLOG(INFO) << "moq-fabric unsubscribe track ftn=" << safeName(ftn);
  if (auto announcer = this->announcer()) {
    announcer->unsubscribeTrack(ftn);
  }
}

bool MoqPeeringParticipant::hasLocalSubscription(const moxygen::FullTrackName& ftn) const {
  auto relay = relay_.lock();
  if (!relay) {
    return false;
  }
  bool found = false;
  relay->forEachSubscribedTrack([&](const moxygen::FullTrackName& name) {
    if (name == ftn) {
      found = true;
    }
  });
  return found;
}

void MoqPeeringParticipant::pullPublishedNamespace(const moxygen::TrackNamespace& ns) {
  std::vector<moxygen::FullTrackName> tracks;
  for (const auto& ftn : peerTracks_) {
    if (ftn.trackNamespace.startsWith(ns)) {
      tracks.push_back(ftn);
    }
  }
  if (auto relay = relay_.lock()) {
    relay->forEachSubscribedTrack([&](const moxygen::FullTrackName& ftn) {
      if (ftn.trackNamespace.startsWith(ns)) {
        tracks.push_back(ftn);
      }
    });
  }
  for (const auto& ftn : tracks) {
    pullTrack(ftn);
  }
}

void MoqPeeringParticipant::pullTrack(const moxygen::FullTrackName& ftn, bool retry) {
  // A PUBLISH for the track does not replace this subscribe. The client that
  // sent PUBLISH_NAMESPACE accepts SUBSCRIBE only after that track exists, and
  // the subscribe has to stay open so the client can send objects on it.
  if (!executor_) {
    return;
  }
  auto relay = relay_.lock();
  if (!relay || !info_) {
    return;
  }
  const bool peer = peerTracks_.contains(ftn);
  const bool local = hasLocalSubscription(ftn);
  if (!peer && !local) {
    return;
  }
  auto publisher = relay->localNamespacePublisher(ftn.trackNamespace);
  if (!publisher || !publisher->publisher || !publisher->info) {
    XLOG(DBG1) << "moq-fabric namespace publisher not ready ftn=" << safeName(ftn);
    return;
  }
  const auto publisherId = publisher->info->sessionId;
  if (publisherId == info_->sessionId) {
    return;
  }
  if (!peer) {
    if (auto upstream = relay->subscribedUpstream(ftn); upstream && *upstream == publisherId) {
      return;
    }
  }
  if (auto it = namespacePulls_.find(ftn); it != namespacePulls_.end()) {
    if (it->second.publisher == publisherId && !it->second.cancel) {
      return;
    }
    cancelNamespacePull(ftn);
  }
  const auto generation = nextPull_++;
  NamespacePull pull;
  pull.retried = retry;
  pull.generation = generation;
  pull.publisher = publisherId;
  namespacePulls_.insert_or_assign(ftn, std::move(pull));
  XLOG(INFO) << "moq-fabric subscribe namespace publisher ftn=" << safeName(ftn);
  spawn(subscribeNamespacePublisher(ftn, generation, std::move(publisher->publisher)));
}

void MoqPeeringParticipant::cancelNamespacePull(const moxygen::FullTrackName& ftn) {
  auto it = namespacePulls_.find(ftn);
  if (it == namespacePulls_.end()) {
    return;
  }
  it->second.cancel = true;
  if (it->second.handle) {
    it->second.handle->unsubscribe();
  }
  namespacePulls_.erase(it);
}

folly::coro::Task<void> MoqPeeringParticipant::subscribeNamespacePublisher(
    moxygen::FullTrackName ftn,
    uint64_t generation,
    std::shared_ptr<moxygen::Publisher> publisher
) {
  moxygen::SubscribeRequest req;
  req.fullTrackName = ftn;
  req.requestID = moxygen::RequestID(nextRequest_++);
  req.forward = true;
  req.priority = moxygen::kDefaultPriority;
  req.filter = moxygen::LocationFilter::nextObject();
  auto consumer = std::make_shared<PeeringEgressTrack>(weak_from_this(), ftn, true, generation);
  auto tried =
      co_await folly::coro::co_awaitTry(publisher->subscribe(std::move(req), std::move(consumer)));
  if (auto relay = relay_.lock()) {
    relay->deferOnRelay([self = weak_from_this(),
                         ftn = std::move(ftn),
                         generation,
                         tried = std::move(tried)]() mutable {
      if (auto owner = self.lock()) {
        owner->finishNamespacePull(ftn, generation, std::move(tried));
      }
    });
  }
}

void MoqPeeringParticipant::finishNamespacePull(
    const moxygen::FullTrackName& ftn,
    uint64_t generation,
    folly::Try<moxygen::Publisher::SubscribeResult> result
) {
  std::shared_ptr<moxygen::Publisher::SubscriptionHandle> handle;
  if (!result.hasException() && result.value().hasValue()) {
    handle = result.value().value();
  }
  auto it = namespacePulls_.find(ftn);
  const bool current = it != namespacePulls_.end() && it->second.generation == generation;
  const bool failed = result.hasException() || result.value().hasError();
  if (!current || it->second.cancel || failed) {
    if (handle) {
      handle->unsubscribe();
    }
    // The client rejects SUBSCRIBE until it has published the track. Try once
    // more after that PUBLISH is in place.
    const bool retry =
        current && failed && !it->second.cancel && !it->second.retried && egress_.contains(ftn);
    if (current) {
      if (result.hasException()) {
        XLOG(INFO) << "moq-fabric namespace subscribe failed ftn=" << safeName(ftn);
      } else if (result.value().hasError()) {
        XLOG(INFO) << "moq-fabric namespace subscribe failed ftn=" << safeName(ftn)
                   << " reason=" << result.value().error().reasonPhrase;
      }
      namespacePulls_.erase(it);
    }
    if (retry) {
      pullTrack(ftn, true);
    }
    return;
  }
  it->second.handle = std::move(handle);
}

bool MoqPeeringParticipant::namespacePullCurrent(
    const moxygen::FullTrackName& ftn,
    uint64_t generation
) const {
  auto it = namespacePulls_.find(ftn);
  return it != namespacePulls_.end() && !it->second.cancel && it->second.generation == generation;
}

void MoqPeeringParticipant::postPulledObject(
    moxygen::FullTrackName ftn,
    uint64_t generation,
    PeeringObject object
) {
  auto relay = relay_.lock();
  if (!relay) {
    return;
  }
  relay->deferOnRelay([self = weak_from_this(),
                       ftn = std::move(ftn),
                       generation,
                       object = std::move(object)]() mutable {
    if (auto owner = self.lock()) {
      owner->deliverPulledObject(ftn, generation, std::move(object));
    }
  });
}

void MoqPeeringParticipant::postPulledEnd(
    moxygen::FullTrackName ftn,
    uint64_t generation,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  auto relay = relay_.lock();
  if (!relay) {
    return;
  }
  relay->deferOnRelay(
      [self = weak_from_this(), ftn = std::move(ftn), generation, group, subgroup, reset](
      ) mutable {
        auto owner = self.lock();
        if (!owner || !owner->namespacePullCurrent(ftn, generation)) {
          return;
        }
        if (owner->peerTracks_.contains(ftn)) {
          owner->endLocalSubgroup(ftn, group, subgroup, reset);
        }
      }
  );
}

void MoqPeeringParticipant::postPullFinished(moxygen::FullTrackName ftn, uint64_t generation) {
  auto relay = relay_.lock();
  if (!relay) {
    return;
  }
  relay->deferOnRelay([self = weak_from_this(), ftn = std::move(ftn), generation]() mutable {
    auto owner = self.lock();
    if (!owner) {
      return;
    }
    auto it = owner->namespacePulls_.find(ftn);
    if (it == owner->namespacePulls_.end() || it->second.generation != generation) {
      return;
    }
    owner->namespacePulls_.erase(it);
  });
}

void MoqPeeringParticipant::deliverPulledObject(
    const moxygen::FullTrackName& ftn,
    uint64_t generation,
    PeeringObject object
) {
  if (!namespacePullCurrent(ftn, generation)) {
    return;
  }
  const bool forwardToPeer = peerTracks_.contains(ftn);
  // ingress_ is owned by the publisher executor. The pull check above stays here.
  if (auto* evb = publisherEvb(); evb && !evb->isInEventBaseThread()) {
    auto self = shared_from_this();
    evb->runInEventBaseThread([self, ftn, object] { self->writeObject(ftn, object); });
  } else {
    writeObject(ftn, object);
  }
  if (forwardToPeer) {
    sendLocalObject(ftn, std::move(object));
  }
}

void MoqPeeringParticipant::setEgressForward(const moxygen::FullTrackName& ftn, bool forward) {
  if (released_) {
    return;
  }
  egressForward_[ftn] = forward;
  auto it = egress_.find(ftn);
  if (it == egress_.end() || !it->second) {
    return;
  }
  moxygen::RequestUpdate update;
  update.forward = forward;
  auto handle = it->second;
  // The task owns the handle. publishDone can drop egress_ before it runs.
  auto task = updateEgress(std::move(handle), std::move(update));
  if (deliveryExec_) {
    // In local-forwarder mode the handle is a subscriber of a forwarder on the delivery thread.
    folly::coro::co_withExecutor(
        folly::getKeepAliveToken(static_cast<folly::Executor*>(deliveryExec_.get())),
        std::move(task)
    )
        .start();
    return;
  }
  spawn(std::move(task));
}

void MoqPeeringParticipant::sendLocalObject(
    const moxygen::FullTrackName& ftn,
    PeeringObject object
) {
  if (object.payload.size() > kMaxPeeringPayload) {
    XLOG(WARNING) << "moq-fabric dropped an object larger than 1MiB";
    return;
  }
  if (auto announcer = this->announcer()) {
    announcer->sendObject(ftn, std::move(object));
  }
}

void MoqPeeringParticipant::endLocalSubgroup(
    const moxygen::FullTrackName& ftn,
    uint64_t group,
    uint64_t subgroup,
    bool reset
) {
  if (auto announcer = this->announcer()) {
    announcer->endSubgroup(ftn, group, subgroup, reset);
  }
}

std::optional<uint8_t> MoqPeeringParticipant::announcedEncoding(const moxygen::TrackNamespace& ns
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

void MoqPeeringParticipant::announceNamespaceOnce(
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

void MoqPeeringParticipant::withdrawAnnouncedNamespace(const moxygen::TrackNamespace& ns) {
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

void MoqPeeringParticipant::namespaceMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) {
  auto relay = relay_.lock();
  auto publisher = relay ? relay->localNamespacePublisher(trackNamespaceSuffix) : std::nullopt;
  auto encoding =
      publisher && publisher->info ? encodingOf(publisher->info->version) : std::nullopt;
  if (!encoding) {
    encoding = announcedEncoding(trackNamespaceSuffix);
  }
  if (encoding) {
    announceNamespaceOnce(trackNamespaceSuffix, true, *encoding);
  } else {
    XLOG(WARNING) << "moq-fabric did not announce namespace ns=" << safeName(trackNamespaceSuffix)
                  << "; publisher draft is not 16, 18, or 22";
  }
  pullPublishedNamespace(trackNamespaceSuffix);
}

void MoqPeeringParticipant::namespaceDoneMsg(const moxygen::TrackNamespace& trackNamespaceSuffix) {
  auto relay = relay_.lock();
  if (!relay) {
    return;
  }
  const auto session = info_ ? info_->sessionId : moxygen::SessionId{};
  bool otherPublisher = false;
  for (const auto id : relay->findNamespacePublishers(trackNamespaceSuffix)) {
    if (id != session) {
      otherPublisher = true;
      break;
    }
  }
  if (!otherPublisher) {
    withdrawAnnouncedNamespace(trackNamespaceSuffix);
  }
  std::vector<moxygen::FullTrackName> drop;
  for (const auto& [ftn, pull] : namespacePulls_) {
    if (!ftn.trackNamespace.startsWith(trackNamespaceSuffix)) {
      continue;
    }
    auto publisher = relay->localNamespacePublisher(ftn.trackNamespace);
    if (!publisher || !publisher->info || publisher->info->sessionId != pull.publisher) {
      drop.push_back(ftn);
    }
  }
  for (const auto& ftn : drop) {
    cancelNamespacePull(ftn);
  }
}

void MoqPeeringParticipant::postLocalTrackDone(
    const moxygen::FullTrackName& ftn,
    uint64_t generation
) {
  if (!onDeliveryThread()) {
    onLocalTrackDone(ftn, generation);
    return;
  }
  // Queued behind the startEgress() that publish() posted for this generation.
  if (auto relay = relay_.lock()) {
    relay->deferOnRelay([self = weak_from_this(), ftn, generation] {
      if (auto owner = self.lock()) {
        owner->onLocalTrackDone(ftn, generation);
      }
    });
  }
}

void MoqPeeringParticipant::onLocalTrackDone(
    const moxygen::FullTrackName& ftn,
    uint64_t generation
) {
  // The replacement publish is delivered before this publishDone. Its insert
  // does not announce again, so withdrawing here would remove the track it is using.
  auto current = localPublishGeneration_.find(ftn);
  if (current == localPublishGeneration_.end() || current->second != generation) {
    return;
  }
  localPublishGeneration_.erase(current);
  egress_.erase(ftn);
  egressForward_.erase(ftn);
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

folly::coro::Task<moxygen::Publisher::SubscribeResult> MoqPeeringParticipant::subscribe(
    moxygen::SubscribeRequest sub,
    std::shared_ptr<moxygen::TrackConsumer> callback
) {
  // A peered namespace is published before its track. A local subscribe in that
  // window is asking us for the track, including one we are about to inject.
  auto handle = std::make_shared<PeeringPullHandle>(
      weak_from_this(),
      sub.fullTrackName,
      sub.requestID,
      sub.forward
  );
  if (callback) {
    handle->setConsumer(callback);
    auto store = [this, ftn = sub.fullTrackName, callback] {
      pullConsumers_[ftn].push_back(callback);
    };
    if (auto* evb = publisherEvb(); evb && !evb->isInEventBaseThread()) {
      runOnPublisher(std::move(store));
    } else {
      store();
    }
  }
  co_return handle;
}

moxygen::Subscriber::PublishResult MoqPeeringParticipant::publish(
    moxygen::PublishRequest pub,
    std::shared_ptr<moxygen::SubscriptionHandle> handle
) {
  const uint64_t generation = nextLocalPublish_++;
  auto ftn = pub.fullTrackName;
  auto requestID = pub.requestID;
  auto consumer = std::make_shared<PeeringEgressTrack>(weak_from_this(), ftn, false, generation);
  if (!onDeliveryThread()) {
    if (!startEgress(ftn, std::move(handle), generation)) {
      return folly::makeUnexpected(moxygen::PublishError{
          requestID,
          moxygen::PublishErrorCode::INTERNAL_ERROR,
          "moq-fabric does not subscribe to its own publish"
      });
    }
    return moxygen::Subscriber::PublishConsumerAndReplyTask{
        std::move(consumer),
        egressReply(weak_from_this(), std::move(ftn), requestID, nullptr),
        true
    };
  }
  // Local-forwarder mode: this is the delivery thread, which owns the forwarder
  // behind handle. Egress state and the relay registry stay on relayExec_.
  auto relay = relay_.lock();
  if (!relay || !executor_) {
    return folly::makeUnexpected(moxygen::PublishError{
        requestID,
        moxygen::PublishErrorCode::INTERNAL_ERROR,
        "moq-fabric relay is gone"
    });
  }
  auto rejected = std::make_shared<bool>(false);
  relay->deferOnRelay([self = weak_from_this(),
                       ftn,
                       handle = std::move(handle),
                       generation,
                       rejected]() mutable {
    auto owner = self.lock();
    *rejected = !owner || !owner->startEgress(ftn, std::move(handle), generation);
  });
  // The read is queued on relayExec_ after the setup above.
  auto read = folly::coro::co_withExecutor(
      folly::getKeepAliveToken(executor_),
      egressReply(weak_from_this(), std::move(ftn), requestID, std::move(rejected))
  );
  return moxygen::Subscriber::PublishConsumerAndReplyTask{
      std::move(consumer),
      folly::coro::co_invoke(
          [read = std::move(read)]() mutable
              -> folly::coro::Task<folly::Expected<moxygen::PublishOk, moxygen::PublishError>> {
            co_return co_await std::move(read);
          }
      ),
      true
  };
}

bool MoqPeeringParticipant::startEgress(
    const moxygen::FullTrackName& ftn,
    std::shared_ptr<moxygen::SubscriptionHandle> handle,
    uint64_t generation
) {
  if (released_ || originated_.contains(ftn)) {
    return false;
  }
  auto encoding = announcedEncoding(ftn.trackNamespace);
  if (!encoding) {
    if (auto relay = relay_.lock()) {
      if (auto version = relay->publisherVersion(ftn)) {
        encoding = encodingOf(*version);
      }
    }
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
  if (!egressForward_.contains(ftn)) {
    egressForward_[ftn] = false;
  }
  egress_[ftn] = std::move(handle);
  // The track handler now exists on the client, so a matching subscribe can be
  // accepted. An earlier subscribe that missed the track is retried from here.
  pullTrack(ftn);
  return true;
}

folly::coro::Task<folly::Expected<moxygen::PublishOk, moxygen::PublishError>>
MoqPeeringParticipant::egressReply(
    std::weak_ptr<MoqPeeringParticipant> self,
    moxygen::FullTrackName ftn,
    moxygen::RequestID requestID,
    std::shared_ptr<const bool> rejected
) {
  if (rejected && *rejected) {
    co_return folly::makeUnexpected(moxygen::PublishError{
        requestID,
        moxygen::PublishErrorCode::INTERNAL_ERROR,
        "moq-fabric does not subscribe to its own publish"
    });
  }
  moxygen::PublishOk ok;
  ok.requestID = requestID;
  ok.forward = false;
  if (auto owner = self.lock()) {
    if (auto it = owner->egressForward_.find(ftn); it != owner->egressForward_.end()) {
      ok.forward = it->second;
    }
  }
  co_return folly::Expected<moxygen::PublishOk, moxygen::PublishError>(std::move(ok));
}

std::vector<std::shared_ptr<moxygen::TrackConsumer>>
MoqPeeringParticipant::ingressTargets(const moxygen::FullTrackName& ftn) const {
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

void MoqPeeringParticipant::writeObject(
    const moxygen::FullTrackName& ftn,
    const PeeringObject& object
) {
  if (object.payload.size() > kMaxPeeringPayload) {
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

void MoqPeeringParticipant::deliverObject(
    const moxygen::FullTrackName& ftn,
    const PeeringObject& object
) {
  if (auto* evb = publisherEvb(); evb && !evb->isInEventBaseThread()) {
    auto self = shared_from_this();
    evb->runInEventBaseThread([self, ftn, object] { self->deliverObject(ftn, object); });
    return;
  }
  writeObject(ftn, object);
}

bool MoqPeeringParticipant::openIngressSubgroup(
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

void MoqPeeringParticipant::acceptEvent(
    const moxygen::FullTrackName& ftn,
    uint64_t sessionId,
    uint64_t streamId,
    const PeeringStreamReader::Event& event,
    uint64_t pullGeneration
) {
  if (auto* evb = publisherEvb(); evb && !evb->isInEventBaseThread()) {
    auto self = shared_from_this();
    evb->runInEventBaseThread([self, ftn, sessionId, streamId, event, pullGeneration] {
      self->acceptEvent(ftn, sessionId, streamId, event, pullGeneration);
    });
    return;
  }
  if (pullGenerationRetired(ftn, pullGeneration)) {
    return;
  }
  const IngressStreamKey key{sessionId, ftn, streamId};
  if (event.kind == PeeringStreamReader::Event::Kind::End) {
    finishIngress(ftn, sessionId, streamId, false, pullGeneration);
    return;
  }
  if (event.kind == PeeringStreamReader::Event::Kind::Subgroup) {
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

bool MoqPeeringParticipant::pullGenerationRetired(
    const moxygen::FullTrackName& ftn,
    uint64_t generation
) const {
  auto it = retiredPullGeneration_.find(ftn);
  return it != retiredPullGeneration_.end() && generation <= it->second;
}

void MoqPeeringParticipant::retireIngressGeneration(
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

void MoqPeeringParticipant::finishIngress(
    const moxygen::FullTrackName& ftn,
    uint64_t sessionId,
    uint64_t streamId,
    bool reset,
    uint64_t pullGeneration,
    bool endPull
) {
  if (auto* evb = publisherEvb(); evb && !evb->isInEventBaseThread()) {
    auto self = shared_from_this();
    evb->runInEventBaseThread([self, ftn, sessionId, streamId, reset, pullGeneration, endPull] {
      self->finishIngress(ftn, sessionId, streamId, reset, pullGeneration, endPull);
    });
    return;
  }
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
