/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "relay/GroupWindow.h"
#include "relay/SubgroupSplice.h"

#include <folly/Function.h>
#include <folly/container/F14Set.h>
#include <folly/small_vector.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/events/MoQExecutor.h>

#include <chrono>
#include <memory>
#include <optional>

namespace openmoq::moqx {

// Merges sources that send the same track, with the same object IDs, into one
// downstream consumer. Each subgroup is spliced by a SubgroupSplice, and
// datagrams and single-object streams are deduplicated by ID.
//
// Confined to one executor. Shared because each source's consumers keep the splice alive.
class TrackSplice : public std::enable_shared_from_this<TrackSplice>,
                    private SubgroupSplice::Owner {
public:
  using InputId = SubgroupSplice::InputId;

  struct Options {
    std::chrono::milliseconds holdTimeout{500};
    // Duplicates are dropped within the newest this many groups. A lagging source can repeat
    // older groups downstream.
    size_t dedupGroups{16};
    // The subgroup that holds the most bytes reopens once the total exceeds this.
    size_t maxHeldBytes{1 << 20};
    size_t maxInputs{4};
  };

  struct Input {
    InputId id;
    std::shared_ptr<moxygen::TrackConsumer> consumer;
    // The source addInput() removed to make room.
    std::optional<InputId> evicted;
  };

  static std::shared_ptr<TrackSplice> create(
      moxygen::FullTrackName track,
      std::shared_ptr<moxygen::TrackConsumer> downstream,
      moxygen::MoQExecutor& timerExec,
      Options options
  );

  // Fails after the track has ended. With maxInputs sources live, it removes the source that has
  // been idle longest, or fails if evict is false. overflow allows one input past maxInputs, for a
  // source that replaces another once it has joined.
  std::optional<Input> addInput(bool evict = true, bool overflow = false);

  // Resets the source's open subgroup streams and fails its later calls. After the last source
  // goes, the latest publishDone goes downstream. If no source sent one, the caller ends the track.
  void removeInput(InputId input);

  // removeInput(), but the source's open subgroups continue to their end.
  void retireInput(InputId input);

  // Retires old once it has delivered the objects before replacementStart, where the
  // replacement's objects begin, so none falls between them, or after a timeout. Then runs
  // onRetired. If the replacement leaves first, old stays and onRetired does not run.
  void handOver(
      InputId old,
      InputId replacement,
      moxygen::AbsoluteLocation replacementStart,
      folly::Function<void()> onRetired
  );

  // Sources that have not sent publishDone, been removed or been retired.
  size_t liveInputs() const { return liveInputs_.size(); }

  // Runs on each source's publishDone.
  void setInputDoneCallback(folly::Function<void(InputId, const moxygen::PublishDone&)> cb) {
    onInputDone_ = std::move(cb);
  }

  struct PrivateTag {};
  TrackSplice(
      PrivateTag,
      moxygen::FullTrackName track,
      std::shared_ptr<moxygen::TrackConsumer> downstream,
      moxygen::MoQExecutor& timerExec,
      Options options
  );

private:
  class InputConsumer;
  class InputSubgroup;

  folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
  beginSubgroup(
      InputId input,
      SubgroupSplice::Key key,
      moxygen::Priority priority,
      moxygen::TrackConsumer::BeginSubgroupOptions options
  );
  folly::Expected<folly::Unit, moxygen::MoQPublishError> forwardObject(
      InputId input,
      const moxygen::ObjectHeader& header,
      moxygen::Payload payload,
      bool lastInGroup,
      bool datagram
  );
  void onPublishDone(InputId input, moxygen::PublishDone pubDone);
  struct LiveInput;
  LiveInput* findLive(InputId input);
  bool isLiveInput(InputId input) { return findLive(input) != nullptr; }
  void noteObject(InputId input, moxygen::AbsoluteLocation location);
  struct Handover;
  void checkHandovers();
  // Retires the old input and runs onRetired, unless the handover is cancelled.
  void completeHandover(Handover* handover, bool cancelled = false);
  // False if the source was not live.
  bool dropLiveInput(InputId input);
  void sendPublishDoneIfLast();

  folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
  openDownstream(
      const SubgroupSplice& subgroup,
      moxygen::TrackConsumer::BeginSubgroupOptions options
  ) override;
  const moxygen::FullTrackName& trackName() const override { return track_; }
  void heldBytesChanged(SubgroupSplice& subgroup, int64_t delta, bool growing) override;
  void becameRemovable(SubgroupSplice& subgroup) override;
  void enforceHeldBudget();

  // Before groups_, which keeps a reference to it.
  moxygen::FullTrackName track_;
  std::shared_ptr<moxygen::TrackConsumer> downstream_;
  moxygen::MoQExecutor& timerExec_;
  Options options_;
  InputId nextInputId_{0};
  struct LiveInput {
    InputId id;
    // objectSeq_ at the source's last object. The lowest has been idle longest.
    uint64_t lastObjectSeq;
    std::optional<moxygen::AbsoluteLocation> firstObject;
    std::optional<moxygen::AbsoluteLocation> lastObject;
  };
  struct Handover : public quic::QuicTimerCallback {
    Handover(
        TrackSplice& splice,
        InputId old,
        InputId replacement,
        moxygen::AbsoluteLocation start,
        folly::Function<void()> onRetired
    )
        : splice(splice), old(old), replacement(replacement), start(start),
          onRetired(std::move(onRetired)) {}
    void timeoutExpired() noexcept override { splice.completeHandover(this); }
    void callbackCanceled() noexcept override {}

    TrackSplice& splice;
    InputId old;
    InputId replacement;
    moxygen::AbsoluteLocation start;
    folly::Function<void()> onRetired;
  };
  std::vector<std::unique_ptr<Handover>> handovers_;
  folly::small_vector<LiveInput, 4> liveInputs_;
  uint64_t objectSeq_{0};
  bool publishDoneSent_{false};
  // The latest source's publishDone, sent downstream once no source is left.
  std::optional<moxygen::PublishDone> latestPublishDone_;
  folly::Function<void(InputId, const moxygen::PublishDone&)> onInputDone_;
  GroupWindow groups_;
  size_t totalHeldBytes_{0};
  // Subgroups that hold events. enforceHeldBudget() scans only these.
  folly::F14FastSet<SubgroupSplice*> heldSubgroups_;
};

} // namespace openmoq::moqx
