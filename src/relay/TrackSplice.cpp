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

} // namespace

class TrackSplice::InputSubgroup : public SubgroupConsumer {
public:
  using Ref = SubgroupSplice::InputStreamRef;

  InputSubgroup(std::shared_ptr<TrackSplice> splice, SubgroupSplice& subgroup, Ref stream)
      : splice_(std::move(splice)), subgroup_(subgroup), stream_(stream) {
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
  SubgroupSplice& subgroup_;
  Ref stream_;
  ObjectPayloadByteTracker tracker_;
};

class TrackSplice::InputConsumer : public TrackConsumerFilter {
public:
  InputConsumer(std::shared_ptr<TrackSplice> splice, InputId input)
      : TrackConsumerFilter(splice->downstream_), splice_(std::move(splice)), input_(input) {}

  folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError> beginSubgroup(
      uint64_t groupID,
      uint64_t subgroupID,
      Priority priority,
      BeginSubgroupOptions options
  ) override {
    if (!splice_->isLiveInput(input_)) {
      return folly::makeUnexpected(cancelled("source ended"));
    }
    return splice_->beginSubgroup(input_, {groupID, subgroupID}, priority, options);
  }

  folly::Expected<folly::Unit, MoQPublishError>
  objectStream(const ObjectHeader& header, Payload payload, bool lastInGroup) override {
    if (!splice_->isLiveInput(input_)) {
      return folly::makeUnexpected(cancelled("source ended"));
    }
    return splice_->forwardObject(header, std::move(payload), lastInGroup, /*datagram=*/false);
  }

  folly::Expected<folly::Unit, MoQPublishError>
  datagram(const ObjectHeader& header, Payload payload, bool lastInGroup) override {
    if (!splice_->isLiveInput(input_)) {
      return folly::makeUnexpected(cancelled("source ended"));
    }
    return splice_->forwardObject(header, std::move(payload), lastInGroup, /*datagram=*/true);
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
      options_(options), groups_(track_, options.dedupGroups) {}

std::optional<TrackSplice::Input> TrackSplice::addInput() {
  if (publishDoneSent_ || liveInputs_.size() >= options_.maxInputs) {
    return std::nullopt;
  }
  auto input = nextInputId_++;
  liveInputs_.push_back(input);
  XLOG(DBG1) << "TrackSplice " << track_ << ": input " << input << " added, " << liveInputs_.size()
             << " live";
  return Input{input, std::make_shared<InputConsumer>(shared_from_this(), input)};
}

bool TrackSplice::isLiveInput(InputId input) const {
  return std::find(liveInputs_.begin(), liveInputs_.end(), input) != liveInputs_.end();
}

void TrackSplice::removeInput(InputId input) {
  liveInputs_.erase(std::remove(liveInputs_.begin(), liveInputs_.end(), input), liveInputs_.end());
  XLOG(DBG1) << "TrackSplice " << track_ << ": input " << input << " removed, "
             << liveInputs_.size() << " live";
  // Collected first, because closing a stream calls downstream, which may add groups.
  // An open stream has a live consumer, which keeps its subgroup from being removed meanwhile.
  std::vector<SubgroupSplice*> open;
  groups_.forEachSubgroup([&](SubgroupSplice& subgroup) {
    if (subgroup.hasOpenInputStream(input)) {
      open.push_back(&subgroup);
    }
  });
  for (auto* subgroup : open) {
    subgroup->resetInputStream(input);
  }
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
    return std::make_shared<InputSubgroup>(shared_from_this(), it->second, ref.value());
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
  return std::make_shared<InputSubgroup>(shared_from_this(), subgroup, ref.value());
}

folly::Expected<folly::Unit, MoQPublishError> TrackSplice::forwardObject(
    const ObjectHeader& header,
    Payload payload,
    bool lastInGroup,
    bool datagram
) {
  if (!groups_.recordObject(header.group, header.id)) {
    return folly::unit;
  }
  if (datagram) {
    return downstream_->datagram(header, std::move(payload), lastInGroup);
  }
  return downstream_->objectStream(header, std::move(payload), lastInGroup);
}

void TrackSplice::onPublishDone(InputId input, PublishDone pubDone) {
  if (!isLiveInput(input)) {
    return;
  }
  liveInputs_.erase(std::remove(liveInputs_.begin(), liveInputs_.end(), input), liveInputs_.end());
  XLOG(DBG1) << "TrackSplice " << track_ << ": input " << input << " sent publishDone, "
             << liveInputs_.size() << " live";
  if (onInputDone_) {
    onInputDone_(input, pubDone);
  }
  if (liveInputs_.empty() && !publishDoneSent_) {
    publishDoneSent_ = true;
    (void)downstream_->publishDone(std::move(pubDone));
  }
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
