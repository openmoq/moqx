/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/MoshBackend.h"

#include "MoqxRelay.h"

#include "relay/PlainRouteCodec.h"

#include <folly/logging/xlog.h>

using namespace moxygen;

namespace openmoq::moqx::mosh {

MoshBackend::MoshBackend(
    std::shared_ptr<MoqxRelay> relay,
    uint64_t scopeId,
    std::shared_ptr<MoshNode> node
)
    : node_(node), scope_(std::make_shared<MoshScope>(relay, std::move(node), scopeId)) {
  // Weak, because the relay can outlive the backend and the node.
  relay->setTrackSourcesCallback([scope = std::weak_ptr<MoshScope>(scope_),
                                  node = std::weak_ptr<MoshNode>(node_
                                  )](const FullTrackName& ftn, std::vector<SessionId> sources) {
    auto locked = node.lock();
    if (locked && locked->worker()) {
      locked->worker()->add(bindWeak(scope, [ftn, sources = std::move(sources)](MoshScope& s) {
        s.onTrackSources(ftn, sources);
      }));
    }
  });
}

void MoshBackend::start(folly::EventBase* /*evb*/) {
  XLOG(INFO) << "MOSH scope " << scope_->scopeId() << " joins node " << node_->self().nodeId;
  node_->worker()->add([node = node_, scope = scope_] {
    node->addScope(scope);
    scope->start();
  });
}

void MoshBackend::stop() {
  // Null when the context stops without starting the node.
  auto* worker = node_->worker();
  if (!worker) {
    return;
  }
  worker->add([node = node_, scope = scope_] {
    scope->stop();
    node->removeScope(scope->scopeId());
  });
}

ParticipantRouting MoshBackend::routingFor(const ParticipantInfo& info) const {
  return plainRouting(info.routing);
}

folly::Function<void()> MoshBackend::watchTracks(
    Participant from,
    TrackNamespace prefix,
    bool forward,
    std::shared_ptr<Publisher::TracksPublishHandle> handle
) const {
  // A session cannot hold two overlapping track subscriptions, so this names one.
  TracksInterestKey key{from.info->sessionId, std::move(prefix)};
  node_->worker()->add(
      [scope = scope_, key, forward, handle = std::move(handle), exec = from.info->executor](
      ) mutable { scope->addInterest(std::move(key), forward, std::move(handle), exec); }
  );
  return [weak = std::weak_ptr(scope_), worker = node_->worker(), key = std::move(key)]() mutable {
    worker->add(bindWeak(weak, [key = std::move(key)](MoshScope& scope) {
      scope.removeInterest(key);
    }));
  };
}

folly::coro::Task<void> MoshBackend::visitPeers(PeerVisitor& visitor) const {
  co_await node_->visitPeers(visitor);
}

} // namespace openmoq::moqx::mosh
