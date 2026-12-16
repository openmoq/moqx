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
// Confined to one executor.
class TrackSplice : public std::enable_shared_from_this<TrackSplice>,
                    private SubgroupSplice::Owner {
public:
  using InputId = SubgroupSplice::InputId;

  struct Options {
    std::chrono::milliseconds holdTimeout{500};
    // Duplicates are caught within the newest this many groups. Older ones
    // from a lagging source can go downstream again.
    size_t dedupGroups{16};
    // Past this many held bytes, the subgroup holding the most reopens.
    size_t maxHeldBytes{1 << 20};
    size_t maxInputs{4};
  };

  struct Input {
    InputId id;
    std::shared_ptr<moxygen::TrackConsumer> consumer;
  };

  static std::shared_ptr<TrackSplice> create(
      moxygen::FullTrackName track,
      std::shared_ptr<moxygen::TrackConsumer> downstream,
      moxygen::MoQExecutor& timerExec,
      Options options
  );

  // Fails once maxInputs sources are live, or after the track has ended.
  std::optional<Input> addInput();

  // Resets the source's open subgroup streams and refuses its later calls. The
  // caller ends the track if no source is left.
  void removeInput(InputId input);

  // Sources that have neither sent publishDone nor been removed.
  size_t liveInputs() const { return liveInputs_.size(); }

  // Runs on each source's publishDone. The last live source's publishDone also
  // goes downstream.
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
      const moxygen::ObjectHeader& header,
      moxygen::Payload payload,
      bool lastInGroup,
      bool datagram
  );
  void onPublishDone(InputId input, moxygen::PublishDone pubDone);
  bool isLiveInput(InputId input) const;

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
  folly::small_vector<InputId, 4> liveInputs_;
  bool publishDoneSent_{false};
  folly::Function<void(InputId, const moxygen::PublishDone&)> onInputDone_;
  GroupWindow groups_;
  size_t totalHeldBytes_{0};
  // Subgroups with held events, so the budget looks only at these.
  folly::F14FastSet<SubgroupSplice*> heldSubgroups_;
};

} // namespace openmoq::moqx
