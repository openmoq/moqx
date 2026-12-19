/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/TrackSplice.h"

#include "relay/SubgroupConsumerUtil.h"

#include <folly/logging/xlog.h>
#include <moxygen/MoQFilters.h>

#include <algorithm>
#include <vector>

using namespace moxygen;

namespace openmoq::moqx {

namespace {

uint64_t payloadLength(const Payload& payload) {
  return payload ? payload->computeChainDataLength() : 0;
}

MoQPublishError cancelled(const char* msg) {
  return MoQPublishError(MoQPublishError::CANCELLED, msg);
}

// A stream that the splice refuses. Its first call returns the refusal, which stops only this
// stream: a session stops reading it, and a forwarder skips the subgroup but keeps the source.
class RefusedSubgroup : public SubgroupConsumer {
public:
  explicit RefusedSubgroup(MoQPublishError error) : error_(std::move(error)) {}

  folly::Expected<folly::Unit, MoQPublishError>
  object(uint64_t, Payload, Extensions, bool) override {
    return refused();
  }
  folly::Expected<folly::Unit, MoQPublishError>
  beginObject(uint64_t, uint64_t, Payload, Extensions) override {
    return refused();
  }
  folly::Expected<ObjectPublishStatus, MoQPublishError> objectPayload(Payload, bool) override {
    return folly::makeUnexpected(error_);
  }
  folly::Expected<folly::Unit, MoQPublishError> endOfGroup(uint64_t) override { return refused(); }
  folly::Expected<folly::Unit, MoQPublishError> endOfTrackAndGroup(uint64_t) override {
    return refused();
  }
  folly::Expected<folly::Unit, MoQPublishError> endOfSubgroup() override { return refused(); }
  void reset(ResetStreamErrorCode) override {}

private:
  folly::Expected<folly::Unit, MoQPublishError> refused() const {
    return folly::makeUnexpected(error_);
  }

  MoQPublishError error_;
};

} // namespace

class TrackSplice::InputSubgroup : public SubgroupConsumer {
public:
  using Ref = SubgroupSplice::InputStreamRef;

  InputSubgroup(
      std::shared_ptr<TrackSplice> splice,
      InputId input,
      SubgroupSplice& subgroup,
      Ref stream
  )
      : splice_(std::move(splice)), input_(input), subgroup_(subgroup), stream_(stream) {
    subgroup_.attach();
  }

  // A source that drops its stream without ending it must not keep the subgroup open.
  ~InputSubgroup() override {
    if (!subgroup_.ended()) {
      (void)subgroup_.onEvent(stream_, SubgroupSplice::ResetEvent{ResetStreamErrorCode::CANCELLED});
    }
    subgroup_.detach();
  }

  folly::Expected<folly::Unit, MoQPublishError>
  object(uint64_t objectID, Payload payload, Extensions extensions, bool finSubgroup) override {
    splice_->noteObject(input_, {subgroup_.key().first, objectID});
    return subgroup_.onEvent(
        stream_,
        SubgroupSplice::ObjectEvent{
            objectID,
            std::move(payload),
            std::move(extensions),
            finSubgroup
        }
    );
  }

  folly::Expected<folly::Unit, MoQPublishError>
  beginObject(uint64_t objectID, uint64_t length, Payload initialPayload, Extensions extensions)
      override {
    splice_->noteObject(input_, {subgroup_.key().first, objectID});
    auto initialLength = payloadLength(initialPayload);
    tracker_.beginObjectBytes(length, initialLength);
    return subgroup_.onEvent(
        stream_,
        SubgroupSplice::BeginObjectEvent{
            objectID,
            length,
            std::move(initialPayload),
            initialLength,
            std::move(extensions)
        }
    );
  }

  folly::Expected<ObjectPublishStatus, MoQPublishError>
  objectPayload(Payload payload, bool finSubgroup) override {
    auto length = payloadLength(payload);
    auto status = tracker_.consumeBytes(length);
    auto result = subgroup_.onEvent(
        stream_,
        SubgroupSplice::PayloadEvent{std::move(payload), length, finSubgroup}
    );
    if (result.hasError()) {
      return folly::makeUnexpected(result.error());
    }
    return status;
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfGroup(uint64_t endOfGroupObjectID) override {
    return subgroup_.onEvent(stream_, SubgroupSplice::StatusEvent{endOfGroupObjectID, false});
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfTrackAndGroup(uint64_t endOfTrackObjectID
  ) override {
    return subgroup_.onEvent(stream_, SubgroupSplice::StatusEvent{endOfTrackObjectID, true});
  }

  folly::Expected<folly::Unit, MoQPublishError> endOfSubgroup() override {
    return subgroup_.onEvent(stream_, SubgroupSplice::EndEvent{});
  }

  void reset(ResetStreamErrorCode error) override {
    (void)subgroup_.onEvent(stream_, SubgroupSplice::ResetEvent{error});
  }

  void checkpoint() override { subgroup_.checkpoint(stream_); }

  folly::Expected<folly::SemiFuture<uint64_t>, MoQPublishError> awaitReadyToConsume() override {
    return subgroup_.awaitReadyToConsume();
  }

private:
  // Keeps the splice, and so the subgroup, alive while the source holds this consumer.
  std::shared_ptr<TrackSplice> splice_;
  InputId input_;
  SubgroupSplice& subgroup_;
  Ref stream_;
  ObjectPayloadByteTracker tracker_;
};

// Each method is decided here, so that a removed source does not reach the shared downstream.
class TrackSplice::InputConsumer : public TrackConsumer {
public:
  InputConsumer(std::shared_ptr<TrackSplice> splice, InputId input)
      : splice_(std::move(splice)), input_(input) {}

  // The root forwarder gives each subscriber its own alias.
  folly::Expected<folly::Unit, MoQPublishError> setTrackAlias(TrackAlias) override {
    return folly::unit;
  }

  folly::Expected<folly::SemiFuture<folly::Unit>, MoQPublishError> awaitStreamCredit() override {
    return splice_->downstream_->awaitStreamCredit();
  }

  folly::Expected<std::shared_ptr<FetchConsumer>, MoQPublishError> beginFill(RequestID requestID
  ) override {
    if (!splice_->isLiveInput(input_)) {
      return folly::makeUnexpected(cancelled("source ended"));
    }
    return splice_->downstream_->beginFill(requestID);
  }

  // A source's GOAWAY concerns its own session.
  void goaway(Goaway) override {}

  void setDeliveryCallback(std::shared_ptr<DeliveryCallback> callback) override {
    if (splice_->isLiveInput(input_)) {
      splice_->downstream_->setDeliveryCallback(std::move(callback));
    }
  }

  folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError> beginSubgroup(
      uint64_t groupID,
      uint64_t subgroupID,
      Priority priority,
      BeginSubgroupOptions options
  ) override {
    if (!splice_->isLiveInput(input_)) {
      return folly::makeUnexpected(cancelled("source ended"));
    }
    auto stream = splice_->beginSubgroup(input_, {groupID, subgroupID}, priority, options);
    // A forwarder upstream drops a source whose beginSubgroup fails with CANCELLED.
    if (stream.hasError() && stream.error().code == MoQPublishError::CANCELLED) {
      return std::make_shared<RefusedSubgroup>(std::move(stream.error()));
    }
    return stream;
  }

  folly::Expected<folly::Unit, MoQPublishError>
  objectStream(const ObjectHeader& header, Payload payload, bool lastInGroup) override {
    if (!splice_->isLiveInput(input_)) {
      return folly::makeUnexpected(cancelled("source ended"));
    }
    return splice_->forwardObject(
        input_,
        header,
        std::move(payload),
        lastInGroup,
        /*datagram=*/false
    );
  }

  folly::Expected<folly::Unit, MoQPublishError>
  datagram(const ObjectHeader& header, Payload payload, bool lastInGroup) override {
    if (!splice_->isLiveInput(input_)) {
      return folly::makeUnexpected(cancelled("source ended"));
    }
    return splice_->forwardObject(
        input_,
        header,
        std::move(payload),
        lastInGroup,
        /*datagram=*/true
    );
  }

  folly::Expected<folly::Unit, MoQPublishError> publishDone(PublishDone pubDone) override {
    splice_->onPublishDone(input_, std::move(pubDone));
    return folly::unit;
  }

private:
  std::shared_ptr<TrackSplice> splice_;
  InputId input_;
};

std::shared_ptr<TrackSplice> TrackSplice::create(
    FullTrackName track,
    std::shared_ptr<TrackConsumer> downstream,
    MoQExecutor& timerExec,
    Options options
) {
  return std::make_shared<TrackSplice>(
      PrivateTag{},
      std::move(track),
      std::move(downstream),
      timerExec,
      options
  );
}

TrackSplice::TrackSplice(
    PrivateTag,
    FullTrackName track,
    std::shared_ptr<TrackConsumer> downstream,
    MoQExecutor& timerExec,
    Options options
)
    : track_(std::move(track)), downstream_(std::move(downstream)), timerExec_(timerExec),
      options_(options), groups_(track_, options.dedupGroups) {
  XCHECK_GE(options_.maxInputs, 1u) << "TrackSplice " << track_ << ": maxInputs must be at least 1";
}

std::optional<TrackSplice::Input> TrackSplice::addInput(bool evict, bool overflow) {
  if (publishDoneSent_) {
    return std::nullopt;
  }
  std::optional<InputId> evicted;
  if (liveInputs_.size() >= options_.maxInputs + (overflow ? 1 : 0)) {
    if (!evict) {
      return std::nullopt;
    }
    // On a tie, evict the newer input.
    evicted =
        std::min_element(liveInputs_.begin(), liveInputs_.end(), [](const auto& a, const auto& b) {
          return a.lastObjectSeq < b.lastObjectSeq ||
                 (a.lastObjectSeq == b.lastObjectSeq && a.id > b.id);
        })->id;
    removeInput(*evicted);
  }
  auto input = nextInputId_++;
  liveInputs_.push_back({input, objectSeq_});
  XLOG(DBG1) << "TrackSplice " << track_ << ": input " << input << " added, " << liveInputs_.size()
             << " live";
  return Input{input, std::make_shared<InputConsumer>(shared_from_this(), input), evicted};
}

TrackSplice::LiveInput* TrackSplice::findLive(InputId input) {
  auto it = std::find_if(liveInputs_.begin(), liveInputs_.end(), [&](const auto& live) {
    return live.id == input;
  });
  return it != liveInputs_.end() ? &*it : nullptr;
}

bool TrackSplice::dropLiveInput(InputId input) {
  auto* live = findLive(input);
  if (!live) {
    return false;
  }
  liveInputs_.erase(liveInputs_.begin() + (live - liveInputs_.data()));
  return true;
}

void TrackSplice::noteObject(InputId input, AbsoluteLocation location) {
  ++objectSeq_;
  auto* live = findLive(input);
  if (!live) {
    return;
  }
  live->lastObjectSeq = objectSeq_;
  if (!live->firstObject) {
    live->firstObject = location;
  }
  if (!live->lastObject || *live->lastObject < location) {
    live->lastObject = location;
  }
  if (!handovers_.empty()) {
    checkHandovers();
  }
}

void TrackSplice::handOver(
    InputId old,
    InputId replacement,
    AbsoluteLocation replacementStart,
    folly::Function<void()> onRetired
) {
  handovers_.push_back(
      std::make_unique<Handover>(*this, old, replacement, replacementStart, std::move(onRetired))
  );
  timerExec_.scheduleTimeout(handovers_.back().get(), options_.holdTimeout * 4);
  checkHandovers();
}

void TrackSplice::checkHandovers() {
  std::vector<std::pair<Handover*, bool>> done;
  for (const auto& handover : handovers_) {
    const auto* old = findLive(handover->old);
    const auto* replacement = findLive(handover->replacement);
    if (!replacement) {
      done.emplace_back(handover.get(), /*cancelled=*/true);
      continue;
    }
    // The replacement starts at the later of its first object and where its subscription began.
    auto start = handover->start;
    if (replacement->firstObject && start < *replacement->firstObject) {
      start = *replacement->firstObject;
    }
    // old has nothing left to deliver before start: it is gone, or it reached the object just
    // before start, or the track had no objects when the replacement began.
    const bool caughtUp = !old || (old->lastObject ? (old->lastObject->group > start.group ||
                                                      (old->lastObject->group == start.group &&
                                                       old->lastObject->object + 1 >= start.object))
                                                   : start == AbsoluteLocation{0, 0});
    if (caughtUp) {
      done.emplace_back(handover.get(), /*cancelled=*/false);
    }
  }
  for (auto [handover, cancelled] : done) {
    completeHandover(handover, cancelled);
  }
}

void TrackSplice::completeHandover(Handover* handover, bool cancelled) {
  auto it = std::find_if(handovers_.begin(), handovers_.end(), [&](const auto& h) {
    return h.get() == handover;
  });
  if (it == handovers_.end()) {
    return;
  }
  auto owned = std::move(*it);
  handovers_.erase(it);
  owned->cancelTimerCallback();
  if (cancelled) {
    return;
  }
  if (isLiveInput(owned->old)) {
    retireInput(owned->old);
  }
  owned->onRetired();
}

void TrackSplice::retireInput(InputId input) {
  dropLiveInput(input);
  XLOG(DBG1) << "TrackSplice " << track_ << ": input " << input << " retired, "
             << liveInputs_.size() << " live";
  sendPublishDoneIfLast();
}

void TrackSplice::sendPublishDoneIfLast() {
  if (liveInputs_.empty() && latestPublishDone_ && !publishDoneSent_) {
    publishDoneSent_ = true;
    (void)downstream_->publishDone(std::move(*latestPublishDone_));
  }
}

void TrackSplice::removeInput(InputId input) {
  dropLiveInput(input);
  XLOG(DBG1) << "TrackSplice " << track_ << ": input " << input << " removed, "
             << liveInputs_.size() << " live";
  // Collected first, because resetting a stream calls downstream, which may add groups. An open
  // stream has a live consumer, which keeps its subgroup from being removed meanwhile.
  std::vector<SubgroupSplice*> open;
  groups_.forEachSubgroup([&](SubgroupSplice& subgroup) {
    if (subgroup.hasOpenInputStream(input)) {
      open.push_back(&subgroup);
    }
  });
  for (auto* subgroup : open) {
    subgroup->resetInputStream(input);
  }
  sendPublishDoneIfLast();
}

folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError> TrackSplice::beginSubgroup(
    InputId input,
    SubgroupSplice::Key key,
    Priority priority,
    TrackConsumer::BeginSubgroupOptions options
) {
  auto& group = groups_.findOrAdd(key.first);
  auto it = group.subgroups.find(key.second);
  if (it != group.subgroups.end()) {
    auto ref = it->second.addInputStream(input);
    if (ref.hasError()) {
      return folly::makeUnexpected(ref.error());
    }
    return std::make_shared<InputSubgroup>(shared_from_this(), input, it->second, ref.value());
  }
  if (!groups_.makeRoomForSubgroup(group)) {
    return folly::makeUnexpected(cancelled("too many subgroups in the group"));
  }
  auto& subgroup = group.subgroups
                       .try_emplace(
                           key.second,
                           static_cast<SubgroupSplice::Owner&>(*this),
                           timerExec_,
                           options_.holdTimeout,
                           key,
                           priority,
                           options
                       )
                       .first->second;
  if (group.outsideWindow) {
    subgroup.setOutsideWindow();
  }
  auto ref = subgroup.open(input);
  if (ref.hasError()) {
    return folly::makeUnexpected(ref.error());
  }
  return std::make_shared<InputSubgroup>(shared_from_this(), input, subgroup, ref.value());
}

folly::Expected<folly::Unit, MoQPublishError> TrackSplice::forwardObject(
    InputId input,
    const ObjectHeader& header,
    Payload payload,
    bool lastInGroup,
    bool datagram
) {
  noteObject(input, {header.group, header.id});
  if (!groups_.recordObject(header.group, header.id)) {
    return folly::unit;
  }
  if (datagram) {
    return downstream_->datagram(header, std::move(payload), lastInGroup);
  }
  return downstream_->objectStream(header, std::move(payload), lastInGroup);
}

void TrackSplice::onPublishDone(InputId input, PublishDone pubDone) {
  if (!dropLiveInput(input)) {
    return;
  }
  XLOG(DBG1) << "TrackSplice " << track_ << ": input " << input << " sent publishDone, "
             << liveInputs_.size() << " live";
  if (onInputDone_) {
    onInputDone_(input, pubDone);
  }
  latestPublishDone_ = std::move(pubDone);
  sendPublishDoneIfLast();
}

folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError> TrackSplice::openDownstream(
    const SubgroupSplice& subgroup,
    TrackConsumer::BeginSubgroupOptions options
) {
  const auto& key = subgroup.key();
  return downstream_->beginSubgroup(key.first, key.second, subgroup.priority(), options);
}

void TrackSplice::heldBytesChanged(SubgroupSplice& subgroup, int64_t delta, bool growing) {
  totalHeldBytes_ += delta;
  if (subgroup.heldBytes() > 0) {
    heldSubgroups_.insert(&subgroup);
  } else {
    heldSubgroups_.erase(&subgroup);
  }
  if (growing && totalHeldBytes_ > options_.maxHeldBytes) {
    enforceHeldBudget();
  }
}

void TrackSplice::becameRemovable(SubgroupSplice& subgroup) {
  groups_.noteRemovable(subgroup.key());
}

// Each pass frees bytes from the largest holder, so the loop ends under the budget.
void TrackSplice::enforceHeldBudget() {
  while (totalHeldBytes_ > options_.maxHeldBytes && !heldSubgroups_.empty()) {
    auto* largest = *std::max_element(
        heldSubgroups_.begin(),
        heldSubgroups_.end(),
        [](const auto* a, const auto* b) { return a->heldBytes() < b->heldBytes(); }
    );
    largest->freeHeldBytes();
  }
}

} // namespace openmoq::moqx
