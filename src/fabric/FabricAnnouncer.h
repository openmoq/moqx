/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "fabric/FabricObject.h"

#include <moq/fabric/types.h>
#include <moxygen/MoQTypes.h>

#include <memory>
#include <optional>
#include <vector>

namespace openmoq::moqx {

// The MoQT draft this node announces and encodes objects in. Peer objects are
// decoded in the draft that the peer announced.
inline constexpr uint64_t kFabricVersion = moxygen::kVersionDraft18;
inline constexpr uint8_t kFabricEncoding = 18;

// The answer to one request this node sent. Its calls come in order, on the thread that makes
// moq-fabric's calls. onError is the last.
class FabricRequest {
public:
  virtual ~FabricRequest() = default;
  virtual void onTrackStatusOk(const moq::fabric::TrackStatusOk& /*ok*/) {}
  virtual void onFetchOk(const moq::fabric::FetchOk& /*ok*/) {}
  virtual void onFetchData(std::shared_ptr<const std::vector<uint8_t>> /*data*/) {}
  virtual void onFetchEnd(bool /*reset*/) {}
  virtual void onError(const moq::fabric::RequestError& error) = 0;
};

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

  // Local subscribers want a track a peer announced.
  virtual void subscribeTrack(Scope /*scope*/, const moxygen::FullTrackName& /*ftn*/) {}
  virtual void unsubscribeTrack(Scope /*scope*/, const moxygen::FullTrackName& /*ftn*/) {}

  // Ask the peer that announced ftn. False when the request was not sent. Then request is not
  // called.
  virtual bool requestTrackStatus(
      Scope /*scope*/,
      const moxygen::FullTrackName& /*ftn*/,
      std::shared_ptr<FabricRequest> /*request*/
  ) {
    return false;
  }
  // The draft the fetch stream is read in, or nullopt when the fetch was not sent.
  virtual std::optional<uint64_t> fetch(
      Scope /*scope*/,
      const moxygen::FullTrackName& /*ftn*/,
      const moq::fabric::FetchParams& /*params*/,
      std::shared_ptr<FabricRequest> /*request*/
  ) {
    return std::nullopt;
  }
  virtual void cancelFetch(const std::shared_ptr<FabricRequest>& /*request*/) {}

  // Answers to requests from a peer.
  virtual void answerTrackStatus(
      const moq::fabric::PeerRequest& /*request*/,
      const moq::fabric::TrackStatusOk& /*ok*/
  ) {}
  virtual void rejectRequest(
      const moq::fabric::PeerRequest& /*request*/,
      const moq::fabric::RequestError& /*error*/
  ) {}
  virtual void
  acceptFetch(const moq::fabric::PeerRequest& /*request*/, const moq::fabric::FetchOk& /*ok*/) {}
  virtual void sendFetchData(
      const moq::fabric::PeerRequest& /*request*/,
      std::shared_ptr<const std::vector<uint8_t>> /*data*/
  ) {}
  virtual void endFetch(const moq::fabric::PeerRequest& /*request*/, bool /*reset*/) {}

  // Session id of publishes injected from a peer, so the relay does not
  // announce those names back out.
  virtual moxygen::SessionId sessionId() const = 0;
};

} // namespace openmoq::moqx
