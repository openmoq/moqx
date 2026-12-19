/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/MoshNode.h"
#include "mosh/MoshScope.h"
#include "peering/PeeringBackend.h"

#include <memory>

namespace openmoq::moqx {

class MoqxRelay;

namespace mosh {

// Relay peering over MOSH (draft-frindell-moq-mosh) for one service. The service peers in its
// Scope over the links of the relay's MoshNode, which every service shares.
class MoshBackend : public PeeringBackend {
public:
  MoshBackend(std::shared_ptr<MoqxRelay> relay, uint64_t scopeId, std::shared_ptr<MoshNode> node);

  void start(folly::EventBase* evb) override;
  void stop() override;
  ParticipantRouting routingFor(const ParticipantInfo& info) const override;
  folly::Function<void()> watchTracks(
      Participant from,
      moxygen::TrackNamespace prefix,
      bool forward,
      std::shared_ptr<moxygen::Publisher::TracksPublishHandle> handle
  ) const override;
  folly::coro::Task<void> visitPeers(PeerVisitor& visitor) const override;

private:
  std::shared_ptr<MoshNode> node_;
  std::shared_ptr<MoshScope> scope_;
};

} // namespace mosh
} // namespace openmoq::moqx
