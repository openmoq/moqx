/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/TrackWriter.h"

#include <moxygen/MoQTrackProperties.h>

using namespace moxygen;

namespace openmoq::moqx::mosh {

namespace {

// The writer sends the whole response at once, so a FETCH does not take a cancel or an update.
class WrittenFetch : public Publisher::FetchHandle {
public:
  explicit WrittenFetch(FetchOk ok) : FetchHandle(std::move(ok)) {}

  void fetchCancel(ResetStreamErrorCode /*code*/) override {}
  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate update) override {
    return folly::coro::makeTask<RequestUpdateResult>(folly::makeUnexpected(RequestError{
        update.requestID,
        RequestErrorCode::NOT_SUPPORTED,
        "a MOSH FETCH does not take an update"
    }));
  }
};

bool inRange(AbsoluteLocation location, const StandaloneFetch& range) {
  // A wire End Location with object 0 asks for all of its group.
  const bool beforeEnd =
      range.end.object == 0 ? location.group <= range.end.group : location < range.end;
  return range.start <= location && beforeEnd;
}

} // namespace

class TrackWriter::Callback : public MoQForwarder::Callback {
public:
  Callback(folly::Function<void()> onNewGroup, folly::Function<void()> onEmpty)
      : onNewGroup_(std::move(onNewGroup)), onEmpty_(std::move(onEmpty)) {}
  void onEmpty(MoQForwarder*) override {
    if (onEmpty_) {
      onEmpty_();
    }
  }
  void newGroupRequested(MoQForwarder*, uint64_t) override { onNewGroup_(); }

private:
  folly::Function<void()> onNewGroup_;
  folly::Function<void()> onEmpty_;
};

TrackWriter::TrackWriter(
    FullTrackName ftn,
    History history,
    folly::Function<void()> onNewGroup,
    folly::Function<void()> onEmpty
)
    : history_(history),
      callback_(std::make_shared<Callback>(std::move(onNewGroup), std::move(onEmpty))),
      forwarder_(std::make_shared<MoQForwarder>(std::move(ftn))) {
  SubscribeOk properties;
  setPublisherDynamicGroups(properties, true);
  forwarder_->setExtensions(properties.extensions);
  forwarder_->setCallback(callback_);
}

std::shared_ptr<MoQForwarder::Subscriber> TrackWriter::addSubscriber(
    SessionId session,
    const SubscribeRequest& sub,
    std::shared_ptr<TrackConsumer> consumer
) {
  return forwarder_->addSubscriber(session, sub, std::move(consumer));
}

void TrackWriter::write(
    uint64_t group,
    uint64_t subgroup,
    uint64_t object,
    bool snapshot,
    std::unique_ptr<folly::IOBuf> payload
) {
  if (group != group_) {
    for (auto& [_, open] : subgroups_) {
      open->endOfSubgroup();
    }
    subgroups_.clear();
    written_.clear();
    group_ = group;
  }
  if (history_ == History::CurrentGroup) {
    written_.push_back({subgroup, object, payload ? payload->clone() : nullptr});
  }
  // The forwarder does not record an Object that no subscriber takes.
  forwarder_->setLargest({group, object});
  auto& consumer = subgroups_[subgroup];
  if (!consumer) {
    auto begun = forwarder_->beginSubgroup(
        group,
        subgroup,
        kMoshPriority,
        BeginSubgroupOptions{.beginsWithFirstObject = snapshot}
    );
    if (begun.hasError()) {
      subgroups_.erase(subgroup);
      return;
    }
    consumer = std::move(begun.value());
  }
  // The forwarder detaches a subgroup that has lost its subscribers, so the next write begins it
  // again for a later subscriber.
  if (consumer->object(object, std::move(payload)).hasError()) {
    subgroups_.erase(subgroup);
  }
}

void TrackWriter::end(std::string reason) {
  for (auto& [_, open] : subgroups_) {
    open->endOfSubgroup();
  }
  subgroups_.clear();
  forwarder_->publishDone(
      PublishDone{RequestID(0), PublishDoneStatusCode::SUBSCRIPTION_ENDED, 0, std::move(reason)}
  );
}

Publisher::FetchResult
TrackWriter::fetch(Fetch fetch, std::shared_ptr<FetchConsumer> consumer, folly::Executor* exec) {
  if (history_ == History::None) {
    return folly::makeUnexpected(FetchError{
        fetch.requestID,
        FetchErrorCode::NOT_SUPPORTED,
        "this MOSH track does not answer FETCH"
    });
  }
  auto [standalone, joining] = fetchType(fetch);
  if (!standalone) {
    return folly::makeUnexpected(FetchError{
        fetch.requestID,
        FetchErrorCode::NOT_SUPPORTED,
        "a MOSH track takes a standalone FETCH"
    });
  }
  if (!group_ || standalone->start.group != *group_) {
    return folly::makeUnexpected(FetchError{
        fetch.requestID,
        FetchErrorCode::INVALID_RANGE,
        "a MOSH track keeps only its current group"
    });
  }
  std::vector<WrittenObject> objects;
  for (const auto& written : written_) {
    if (inRange({*group_, written.id}, *standalone)) {
      objects.push_back(
          {written.subgroup, written.id, written.payload ? written.payload->clone() : nullptr}
      );
    }
  }
  FetchOk ok{
      fetch.requestID,
      GroupOrder::OldestFirst,
      0,
      forwarder_->largest().value_or(AbsoluteLocation{*group_, 0})
  };
  exec->add([consumer = std::move(consumer), group = *group_, objects = std::move(objects)](
            ) mutable {
    for (auto& object : objects) {
      if (consumer->object(group, object.subgroup, object.id, std::move(object.payload))
              .hasError()) {
        return;
      }
    }
    consumer->endOfFetch();
  });
  return std::make_shared<WrittenFetch>(std::move(ok));
}

void endTrack(std::optional<TrackWriter>& track, std::string reason) {
  if (track) {
    track->end(std::move(reason));
    track.reset();
  }
}

} // namespace openmoq::moqx::mosh
