/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/TrackReader.h"

#include <folly/io/IOBufQueue.h>

#include <set>
#include <vector>

using namespace moxygen;

namespace openmoq::moqx::mosh {

namespace detail {

// The reader's state on worker. It holds live Objects while a fill is due.
class TrackInbox {
public:
  TrackInbox(
      folly::Function<void(ReceivedObject)> onObject,
      folly::Function<void()> onEnded,
      bool fillDue
  )
      : onObject_(std::move(onObject)), onEnded_(std::move(onEnded)), fillsDue_(fillDue ? 1 : 0) {}

  void live(ReceivedObject object) {
    if (fillsDue_ > 0) {
      held_.push_back(std::move(object));
    } else {
      onObject_(std::move(object));
    }
  }
  void filled(ReceivedObject object) { onObject_(std::move(object)); }
  void awaitFill() { ++fillsDue_; }
  bool awaitingFill() const { return fillsDue_ > 0; }
  // A due fill ended, or does not follow.
  void fillDone() {
    if (fillsDue_ == 0 || --fillsDue_ > 0) {
      return;
    }
    auto held = std::move(held_);
    for (auto& object : held) {
      onObject_(std::move(object));
    }
  }
  void end() {
    if (!std::exchange(ended_, true)) {
      onEnded_();
    }
  }

private:
  folly::Function<void(ReceivedObject)> onObject_;
  folly::Function<void()> onEnded_;
  uint32_t fillsDue_;
  bool ended_{false};
  std::vector<ReceivedObject> held_;
};

} // namespace detail

namespace {

using detail::TrackInbox;

MoQPublishError notSubgroups() {
  return MoQPublishError(MoQPublishError::API_ERROR, "a MOSH track uses subgroup streams");
}

// An Object that beginObject() and objectPayload() deliver in parts.
class PartialObject {
public:
  void begin(uint64_t id, uint64_t length) {
    id_ = id;
    length_ = length;
  }
  // Set once the Object is whole.
  std::optional<std::pair<uint64_t, Payload>> append(Payload payload) {
    payload_.append(std::move(payload));
    if (!id_ || payload_.chainLength() < length_) {
      return std::nullopt;
    }
    return std::pair(*std::exchange(id_, std::nullopt), payload_.move());
  }

private:
  std::optional<uint64_t> id_;
  uint64_t length_{0};
  folly::IOBufQueue payload_{folly::IOBufQueue::cacheChainLength()};
};

class StreamReader : public NullSubgroupConsumer {
public:
  StreamReader(
      std::shared_ptr<TrackInbox> inbox,
      folly::Executor* worker,
      uint64_t group,
      uint64_t subgroup,
      ReceivedObject::Kind first
  )
      : inbox_(std::move(inbox)), worker_(worker), group_(group), subgroup_(subgroup),
        next_(first) {}

  folly::Expected<folly::Unit, MoQPublishError>
  object(uint64_t id, Payload payload, Extensions, bool) override {
    deliver(id, std::move(payload));
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError>
  beginObject(uint64_t id, uint64_t length, Payload initial, Extensions) override {
    partial_.begin(id, length);
    objectPayload(std::move(initial), false);
    return folly::unit;
  }
  folly::Expected<ObjectPublishStatus, MoQPublishError>
  objectPayload(Payload payload, bool) override {
    auto whole = partial_.append(std::move(payload));
    if (!whole) {
      return ObjectPublishStatus::IN_PROGRESS;
    }
    deliver(whole->first, std::move(whole->second));
    return ObjectPublishStatus::DONE;
  }
  // One stream's reset loses Objects but not the subscription.
  void reset(ResetStreamErrorCode) override {
    post(ReceivedObject{
        .kind = ReceivedObject::Kind::Reset,
        .group = group_,
        .subgroup = subgroup_,
    });
  }

private:
  void deliver(uint64_t id, Payload payload) {
    post(ReceivedObject{
        .kind = std::exchange(next_, ReceivedObject::Kind::Change),
        .group = group_,
        .subgroup = subgroup_,
        .object = id,
        .payload = std::move(payload),
    });
  }
  void post(ReceivedObject object) {
    worker_->add([inbox = inbox_, object = std::move(object)]() mutable {
      inbox->live(std::move(object));
    });
  }

  std::shared_ptr<TrackInbox> inbox_;
  folly::Executor* worker_;
  uint64_t group_;
  uint64_t subgroup_;
  ReceivedObject::Kind next_;
  PartialObject partial_;
};

// Reads a fill. It starts at the start of a group, so the first Object of each Subgroup is that
// Subgroup's snapshot.
class FillReader : public FetchConsumer {
public:
  FillReader(std::shared_ptr<TrackInbox> inbox, folly::Executor* worker)
      : inbox_(std::move(inbox)), worker_(worker) {}
  ~FillReader() override { finish(/*complete=*/false); }

  folly::Expected<folly::Unit, MoQPublishError> object(
      uint64_t group,
      uint64_t subgroup,
      uint64_t id,
      Payload payload,
      Extensions,
      bool finFetch,
      bool
  ) override {
    deliver(group, subgroup, id, std::move(payload));
    if (finFetch) {
      finish(/*complete=*/true);
    }
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError> beginObject(
      uint64_t group,
      uint64_t subgroup,
      uint64_t id,
      uint64_t length,
      Payload initial,
      Extensions
  ) override {
    group_ = group;
    subgroup_ = subgroup;
    partial_.begin(id, length);
    objectPayload(std::move(initial), false);
    return folly::unit;
  }
  folly::Expected<ObjectPublishStatus, MoQPublishError>
  objectPayload(Payload payload, bool finFetch) override {
    auto whole = partial_.append(std::move(payload));
    if (!whole) {
      return ObjectPublishStatus::IN_PROGRESS;
    }
    deliver(group_, subgroup_, whole->first, std::move(whole->second));
    if (finFetch) {
      finish(/*complete=*/true);
    }
    return ObjectPublishStatus::DONE;
  }
  folly::Expected<folly::Unit, MoQPublishError>
  endOfGroup(uint64_t, uint64_t, uint64_t, bool finFetch) override {
    if (finFetch) {
      finish(/*complete=*/true);
    }
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError>
  endOfTrackAndGroup(uint64_t, uint64_t, uint64_t) override {
    finish(/*complete=*/true);
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError> endOfFetch() override {
    finish(/*complete=*/true);
    return folly::unit;
  }
  folly::Expected<folly::Unit, MoQPublishError>
  endOfUnknownRange(uint64_t, uint64_t, bool finFetch) override {
    if (finFetch) {
      finish(/*complete=*/true);
    }
    return folly::unit;
  }
  void reset(ResetStreamErrorCode) override { finish(/*complete=*/false); }
  folly::Expected<folly::SemiFuture<uint64_t>, MoQPublishError> awaitReadyToConsume() override {
    return folly::makeSemiFuture<uint64_t>(0);
  }

private:
  void deliver(uint64_t group, uint64_t subgroup, uint64_t id, Payload payload) {
    const bool first = seen_.insert({group, subgroup}).second;
    ReceivedObject object{
        .kind = first ? ReceivedObject::Kind::Snapshot : ReceivedObject::Kind::Change,
        .group = group,
        .subgroup = subgroup,
        .object = id,
        .payload = std::move(payload),
    };
    worker_->add([inbox = inbox_, object = std::move(object)]() mutable {
      inbox->filled(std::move(object));
    });
  }
  void finish(bool complete) {
    if (std::exchange(finished_, true)) {
      return;
    }
    // The held Objects go first, so that the Reset comes after everything this fill held back.
    worker_->add([inbox = inbox_, complete]() {
      inbox->fillDone();
      if (!complete) {
        inbox->filled(ReceivedObject{.kind = ReceivedObject::Kind::Reset});
      }
    });
  }

  std::shared_ptr<TrackInbox> inbox_;
  folly::Executor* worker_;
  std::set<std::pair<uint64_t, uint64_t>> seen_;
  uint64_t group_{0};
  uint64_t subgroup_{0};
  PartialObject partial_;
  bool finished_{false};
};

} // namespace

TrackReader::TrackReader(
    folly::Executor* worker,
    folly::Function<void(ReceivedObject)> onObject,
    folly::Function<void()> onEnded,
    bool awaitFill
)
    : worker_(worker),
      inbox_(std::make_shared<TrackInbox>(std::move(onObject), std::move(onEnded), awaitFill)) {}

void TrackReader::awaitFill() {
  inbox_->awaitFill();
}

bool TrackReader::awaitingFill() const {
  return inbox_->awaitingFill();
}

void TrackReader::release() {
  inbox_->fillDone();
}

folly::Expected<std::shared_ptr<SubgroupConsumer>, MoQPublishError> TrackReader::beginSubgroup(
    uint64_t groupID,
    uint64_t subgroupID,
    Priority /*priority*/,
    BeginSubgroupOptions options
) {
  auto first =
      options.beginsWithFirstObject ? ReceivedObject::Kind::Snapshot : ReceivedObject::Kind::Change;
  return std::make_shared<StreamReader>(inbox_, worker_, groupID, subgroupID, first);
}

folly::Expected<folly::Unit, MoQPublishError>
TrackReader::objectStream(const ObjectHeader&, Payload, bool) {
  return folly::makeUnexpected(notSubgroups());
}

folly::Expected<folly::Unit, MoQPublishError>
TrackReader::datagram(const ObjectHeader&, Payload, bool) {
  return folly::makeUnexpected(notSubgroups());
}

folly::Expected<std::shared_ptr<FetchConsumer>, MoQPublishError>
TrackReader::beginFill(RequestID /*requestID*/) {
  return std::make_shared<FillReader>(inbox_, worker_);
}

folly::Expected<folly::Unit, MoQPublishError> TrackReader::publishDone(PublishDone) {
  worker_->add([inbox = inbox_]() { inbox->end(); });
  return folly::unit;
}

} // namespace openmoq::moqx::mosh
