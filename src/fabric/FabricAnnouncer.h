/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "fabric/FabricObject.h"

#include <folly/coro/Task.h>
#include <moq/fabric/types.h>
#include <moxygen/MoQTypes.h>
#include <moxygen/Publisher.h>

#include <memory>

namespace openmoq::moqx {

// The MoQT draft this node announces and encodes objects in. Peer objects are
// decoded in the draft that the peer announced.
inline constexpr uint64_t kFabricVersion = moxygen::kVersionDraft18;
inline constexpr uint8_t kFabricEncoding = 18;

// Local PUBLISH and PUBLISH_NAMESPACE cross this into moq-fabric. The fabric
// participant calls it on its worker executor, with the scope of its service.
// Implementations must not re-enter the relay.
class FabricAnnouncer {
public:
  virtual ~FabricAnnouncer() = default;

  using Scope = moq::fabric::ScopeId;

  virtual void announceNamespace(Scope scope, const moxygen::TrackNamespace& ns) = 0;
  virtual void withdrawNamespace(Scope scope, const moxygen::TrackNamespace& ns) = 0;
  virtual void announceTrack(Scope scope, const moxygen::FullTrackName& ftn) = 0;
  virtual void withdrawTrack(Scope scope, const moxygen::FullTrackName& ftn) = 0;

  // A locally published object a peer has subscribed to. The implementation
  // encodes it as a MoQT subgroup object or datagram before SendData. The
  // payload is capped at 1MiB. Implementations must not re-enter the relay.
  virtual void
  sendObject(Scope /*scope*/, const moxygen::FullTrackName& /*ftn*/, FabricObject /*object*/) {}

  // The local subgroup has finished. reset closes the peering stream with a reset.
  virtual void endSubgroup(
      Scope /*scope*/,
      const moxygen::FullTrackName& /*ftn*/,
      uint64_t /*group*/,
      uint64_t /*subgroup*/,
      bool /*reset*/
  ) {}
  // Resets every open subgroup of the track, so the next object starts a new stream.
  virtual void resetSubgroups(Scope /*scope*/, const moxygen::FullTrackName& /*ftn*/) {}
  // The local publisher ended a track that peers subscribed to without an announce. Sent as
  // a stream in kFabricTrackEndGroup, after the track's objects.
  virtual void endTrack(Scope /*scope*/, const moxygen::FullTrackName& /*ftn*/) {}

  // Local subscribers want a track a peer announced.
  virtual void subscribeTrack(Scope /*scope*/, const moxygen::FullTrackName& /*ftn*/) {}
  virtual void unsubscribeTrack(Scope /*scope*/, const moxygen::FullTrackName& /*ftn*/) {}

  // A standalone FETCH for a track a peer announced, sent to the node that publishes it.
  virtual folly::coro::Task<moxygen::Publisher::FetchResult> fetch(
      Scope /*scope*/,
      moxygen::Fetch fetch,
      std::shared_ptr<moxygen::FetchConsumer> /*consumer*/
  ) {
    co_return folly::makeUnexpected(moxygen::FetchError{
        fetch.requestID,
        moxygen::FetchErrorCode::NOT_SUPPORTED,
        "moq-fabric FETCH is not supported"
    });
  }

  // A TRACK_STATUS for a track a peer announced, sent to the node that publishes it.
  virtual folly::coro::Task<moxygen::Publisher::TrackStatusResult>
  trackStatus(Scope /*scope*/, moxygen::TrackStatus trackStatus) {
    co_return folly::makeUnexpected(moxygen::TrackStatusError{
        trackStatus.requestID,
        moxygen::TrackStatusErrorCode::NOT_SUPPORTED,
        "moq-fabric TRACK_STATUS is not supported"
    });
  }

  // Session id of publishes injected from a peer, so the relay does not
  // announce those names back out.
  virtual moxygen::SessionId sessionId() const = 0;
};

} // namespace openmoq::moqx
