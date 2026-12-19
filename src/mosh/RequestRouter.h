/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "mosh/Announcements.h"
#include "mosh/MoshWire.h"
#include "mosh/RouteTable.h"

#include <folly/Expected.h>
#include <moxygen/MoQTypes.h>

#include <string>
#include <vector>

namespace openmoq::moqx::mosh {

// One Source Node's Announcements in the request's Scope.
struct SourceView {
  NodeRef node;
  // The node is unreachable, and its hold has not ended.
  bool held{false};
  const AnnouncementMap* announcements{nullptr};
};

// 64-bit FNV-1a over each Track Namespace Field followed by a 0 byte, the Track Name, and the
// Node ID in network byte order.
uint64_t rendezvousHash(const moxygen::FullTrackName& ftn, uint64_t nodeId);

// The draft's Resolution and Forwarding decisions for one Scope. It does not do I/O.
class RequestRouter {
public:
  RequestRouter(NodeRef self, uint64_t scopeId) : self_(self), scopeId_(scopeId) {}

  // The Source Nodes that announced a name matching ftn, best first. Only the longest
  // matching name counts.
  std::vector<NodeRef> rank(
      const moxygen::FullTrackName& ftn,
      const std::vector<SourceView>& sources,
      const RouteTable& routes
  ) const;

  // The Source Node for a request that does not name an Announcements track. A request that
  // carries MOSH_SOURCE goes to the node that it names. The error answers the request.
  folly::Expected<NodeRef, std::string> choose(
      const moxygen::FullTrackName& ftn,
      const moxygen::TrackRequestParameters& params,
      const std::vector<SourceView>& sources,
      const RouteTable& routes
  ) const;

private:
  NodeRef self_;
  uint64_t scopeId_;
};

} // namespace openmoq::moqx::mosh
