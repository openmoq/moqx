/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "fabric/FabricChannelTransport.h"

#include <folly/Function.h>
#include <folly/container/F14Map.h>
#include <folly/coro/SharedPromise.h>
#include <folly/coro/Task.h>
#include <folly/hash/Hash.h>
#include <moxygen/MoQSession.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQExecutor.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace openmoq::moqx {

class MoqxRelay;

// The listener name of a session a peer node opened over channels. Peering routes its
// requests away from moq-fabric, so a FETCH it carries does not loop back to a peer.
inline constexpr std::string_view kFabricChannelListener = "moq-fabric";
// The newest MoQT draft moxygen implements. A node opens its sessions in it, and the serving
// node answers in the draft each session opened with when it supports that draft.
inline constexpr uint64_t kFabricChannelVersion = std::ranges::max(moxygen::kSupportedVersions);

// MoQT sessions with other fabric nodes, one per node, scope, and role. This node is the
// client of the sessions it opens to send requests, and the server of those peers open to
// it, which reach the scope's relay like any client session. Runs on the fabric worker.
class FabricChannelSessions : public std::enable_shared_from_this<FabricChannelSessions> {
public:
  using RelayLookup = folly::Function<std::shared_ptr<MoqxRelay>(uint64_t scope)>;

  // clientVersion is the MoQT version of the sessions this node opens.
  FabricChannelSessions(
      std::weak_ptr<FabricChannelIo> io,
      std::shared_ptr<moxygen::MoQExecutor> exec,
      RelayLookup relayFor,
      uint64_t clientVersion = kFabricChannelVersion
  );
  ~FabricChannelSessions();

  FabricChannelSessions(const FabricChannelSessions&) = delete;
  FabricChannelSessions& operator=(const FabricChannelSessions&) = delete;

  // The open client session to node for scope once its SETUP completes, opening one if
  // there is none. Throws when SETUP fails.
  folly::coro::Task<std::shared_ptr<moxygen::MoQSession>>
  clientSession(uint64_t node, uint64_t scope);

  void onChannelData(
      uint64_t node,
      uint64_t channelId,
      bool isNewChannel,
      std::shared_ptr<const std::vector<uint8_t>> data
  );
  void onInboundClosed(uint64_t channelId, bool reset);
  // An outbound channel to node failed to open, or was stopped or lost.
  void onOutboundClosed(uint64_t node, uint64_t handle);
  // The queued channel bytes drained below FabricChannelIo's budget.
  void onChannelsWritable();

  void closeScope(uint64_t scope);
  void closeAll();
  size_t sessionCount() const { return sessions_.size(); }

private:
  struct Key {
    uint64_t node{0};
    uint64_t scope{0};
    // This node is the session's MoQT client.
    bool client{false};
    bool operator==(const Key&) const = default;
    struct Hash {
      size_t operator()(const Key& k) const {
        return folly::hash::hash_combine(k.node, k.scope, k.client);
      }
    };
  };
  struct Entry {
    std::shared_ptr<FabricChannelTransport> transport;
    std::shared_ptr<moxygen::MoQSession> session;
    // A client session's SETUP. Shared by the requests that wait for it.
    std::shared_ptr<folly::coro::SharedPromise<folly::Unit>> ready;
  };
  struct PendingChannel {
    uint64_t node{0};
    std::vector<uint8_t> bytes;
  };
  using Sessions = folly::F14NodeMap<Key, Entry, Key::Hash>;

  Sessions::iterator openClient(const Key& key);
  // The transport that takes an inbound channel, opening a server session for a client's
  // control channel and failing the session it replaces. Null when nothing takes it.
  std::shared_ptr<FabricChannelTransport>
  route(uint64_t node, uint64_t channelId, const FabricChannelPreamble& preamble);
  std::shared_ptr<FabricChannelTransport> acceptServer(const Key& key, uint64_t moqtVersion);
  void watchClose(const Key& key, const std::shared_ptr<FabricChannelTransport>& transport);
  void forget(const Key& key, const FabricChannelTransport* transport);
  void stopInbound(uint64_t channelId);
  void closeWhere(folly::FunctionRef<bool(const Key&)> match);

  std::weak_ptr<FabricChannelIo> io_;
  std::shared_ptr<moxygen::MoQExecutor> exec_;
  RelayLookup relayFor_;
  const uint64_t clientVersion_;
  Sessions sessions_;
  // Inbound channels whose preamble has not fully arrived.
  folly::F14FastMap<uint64_t, PendingChannel> pending_;
  folly::F14FastMap<uint64_t, std::weak_ptr<FabricChannelTransport>> routes_;
};

} // namespace openmoq::moqx
