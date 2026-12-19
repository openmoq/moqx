/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/MoshWire.h"
#include "relay/NullConsumers.h"

#include <folly/Executor.h>
#include <folly/Function.h>
#include <moxygen/MoQConsumers.h>

#include <memory>

namespace openmoq::moqx::mosh {

namespace detail {
class TrackInbox;
} // namespace detail

// A consumer for a MOSH track. It marks each Object as its Subgroup's snapshot or a change, reports
// a reset stream, and hands them to onObject on worker. onEnded runs once, on worker, when the
// subscription ends.
//
// A reader that awaits a fill holds live Objects until the fill ends, so that each Subgroup's
// earlier Objects arrive first. The first Object of each Subgroup in the fill is its snapshot. A
// fill that fails is reported as a reset.
class TrackReader : public moxygen::NullTrackConsumer {
public:
  TrackReader(
      folly::Executor* worker,
      folly::Function<void(ReceivedObject)> onObject,
      folly::Function<void()> onEnded,
      bool awaitFill = false
  );

  // Holds live Objects until a fill that a REQUEST_UPDATE asks for ends. On worker.
  void awaitFill();
  bool awaitingFill() const;
  // A fill that the reader awaits does not follow. On worker.
  void release();

  folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
  beginSubgroup(
      uint64_t groupID,
      uint64_t subgroupID,
      moxygen::Priority priority,
      BeginSubgroupOptions options = {}
  ) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  objectStream(const moxygen::ObjectHeader&, moxygen::Payload, bool) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  datagram(const moxygen::ObjectHeader&, moxygen::Payload, bool) override;
  folly::Expected<std::shared_ptr<moxygen::FetchConsumer>, moxygen::MoQPublishError>
  beginFill(moxygen::RequestID requestID) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError> publishDone(moxygen::PublishDone) override;

private:
  folly::Executor* worker_;
  std::shared_ptr<detail::TrackInbox> inbox_;
};

inline std::shared_ptr<TrackReader> makeTrackReader(
    folly::Executor* worker,
    folly::Function<void(ReceivedObject)> onObject,
    folly::Function<void()> onEnded,
    bool awaitFill = false
) {
  return std::make_shared<TrackReader>(worker, std::move(onObject), std::move(onEnded), awaitFill);
}

} // namespace openmoq::moqx::mosh
