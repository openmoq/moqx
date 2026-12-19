/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Executor.h>
#include <folly/Function.h>
#include <folly/container/F14Map.h>
#include <folly/io/IOBuf.h>
#include <moxygen/Publisher.h>
#include <moxygen/relay/MoQForwarder.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace openmoq::moqx::mosh {

constexpr uint8_t kMoshPriority = 0;

// A MOSH track that this node serves to its subscribers. onNewGroup runs when a subscriber asks for
// a new group, which starts with a snapshot. onEmpty runs when the last subscriber leaves.
class TrackWriter {
public:
  // CurrentGroup keeps the current group's Objects so that the writer can answer a FETCH.
  enum class History { None, CurrentGroup };

  TrackWriter(
      moxygen::FullTrackName ftn,
      History history,
      folly::Function<void()> onNewGroup,
      folly::Function<void()> onEmpty = nullptr
  );

  // A followed node's track reaches the subscribers by writing into the forwarder directly.
  const std::shared_ptr<moxygen::MoQForwarder>& forwarder() const { return forwarder_; }
  // Unset before the first write().
  std::optional<uint64_t> group() const { return group_; }

  // Null when the forwarder refuses the subscriber.
  std::shared_ptr<moxygen::MoQForwarder::Subscriber> addSubscriber(
      moxygen::SessionId session,
      const moxygen::SubscribeRequest& sub,
      std::shared_ptr<moxygen::TrackConsumer> consumer
  );

  // A new group ends the previous group's subgroups. snapshot marks the first Object of its
  // subgroup.
  void write(
      uint64_t group,
      uint64_t subgroup,
      uint64_t object,
      bool snapshot,
      std::unique_ptr<folly::IOBuf> payload
  );
  void end(std::string reason);

  // Writes the Objects on exec, after the FETCH_OK.
  moxygen::Publisher::FetchResult fetch(
      moxygen::Fetch fetch,
      std::shared_ptr<moxygen::FetchConsumer> consumer,
      folly::Executor* exec
  );

private:
  class Callback;

  struct WrittenObject {
    uint64_t subgroup;
    uint64_t id;
    std::unique_ptr<folly::IOBuf> payload;
  };

  History history_;
  std::shared_ptr<Callback> callback_;
  std::shared_ptr<moxygen::MoQForwarder> forwarder_;
  std::optional<uint64_t> group_;
  folly::F14FastMap<uint64_t, std::shared_ptr<moxygen::SubgroupConsumer>> subgroups_;
  std::vector<WrittenObject> written_;
};

// Ends track, if set, and clears it.
void endTrack(std::optional<TrackWriter>& track, std::string reason);

} // namespace openmoq::moqx::mosh
