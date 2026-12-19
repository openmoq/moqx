/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/MoshWire.h"

#include <moxygen/MoQExtension.h>

#include <optional>

namespace moxygen {
class MoQSession;
}

namespace openmoq::moqx::mosh {

// MOSH negotiation (draft-frindell-moq-mosh) on draft 22 and later. Each endpoint sends
// NODE_ID, and MOSH is on when both SETUPs carry one. Then SUBSCRIBE, FETCH and TRACK_STATUS
// may carry MOSH_SOURCE.
class MoshExtension : public moxygen::MoQExtension {
public:
  explicit MoshExtension(NodeIdOption self) : self_(self) {}

  std::vector<moxygen::SetupParameter> getSetupOptions(uint64_t version) const override;

  // Closes the session when the peer repeats NODE_ID, sends a malformed one, or uses this node's
  // Node ID.
  folly::Expected<moxygen::MessageParameterExtensions, moxygen::SessionCloseErrorCode> negotiate(
      uint64_t version,
      const moxygen::SetupParameters& localParams,
      const moxygen::SetupParameters& peerParams
  ) const override;

  // The peer's NODE_ID, when the session negotiated MOSH.
  static std::optional<NodeIdOption> peerNodeId(const moxygen::MoQSession& session);

private:
  NodeIdOption self_;
};

} // namespace openmoq::moqx::mosh
