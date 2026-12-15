/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricChannelSessions.h"

#include "MoqxRelay.h"
#include "MoqxRelaySession.h"
#include "relay/RelayExecUtil.h"
#include "relay/SessionParticipant.h"

#include <folly/String.h>
#include <folly/coro/Invoke.h>
#include <folly/io/IOBuf.h>
#include <folly/logging/xlog.h>

#include <stdexcept>
#include <utility>

namespace openmoq::moqx {
namespace {

moxygen::Setup channelSetup(uint64_t moqtVersion) {
  moxygen::Setup setup;
  if (!moxygen::useBidiRequestStreams(moqtVersion)) {
    setup.params.insertParam(moxygen::Parameter(
        folly::to_underlying(moxygen::SetupKey::MAX_REQUEST_ID),
        moxygen::kDefaultMaxRequestID
    ));
  }
  return setup;
}

// Peer nodes are trusted, so a channel session is not authorized. It is served by the relay
// bound to it before it started.
class ChannelSetupCallback : public moxygen::MoQSession::ServerSetupCallback {
public:
  folly::Try<moxygen::Setup> onClientSetup(
      moxygen::Setup /*clientSetup*/,
      const std::shared_ptr<moxygen::MoQSession>& session
  ) override {
    return folly::Try<moxygen::Setup>(channelSetup(session->getNegotiatedVersion()));
  }

  folly::Expected<folly::Unit, moxygen::SessionCloseErrorCode> validateAuthority(
      const moxygen::Setup& /*clientSetup*/,
      uint64_t /*negotiatedVersion*/,
      std::shared_ptr<moxygen::MoQSession> session
  ) override {
    auto* relay = MoqxRelaySession::relayOf(*session);
    if (!relay) {
      return folly::makeUnexpected(moxygen::SessionCloseErrorCode::INTERNAL_ERROR);
    }
    auto participant = std::make_shared<SessionParticipant>(
        relay->createPublisherFilter(),
        relay->createSubscriberFilter(),
        relay->getRelayExec(),
        relay->peering()
    );
    session->setPublishHandler(participant);
    session->setSubscribeHandler(std::move(participant));
    return folly::unit;
  }
};

// Stateless, so it outlives every session that holds it.
ChannelSetupCallback& setupCallback() {
  static ChannelSetupCallback callback;
  return callback;
}

void closeOnControlStreamFailure(moxygen::MoQSession& session) {
  auto settings = session.getMoqSettings();
  settings.closeOnControlStreamFailure = true;
  session.setMoqSettings(settings);
}

folly::coro::Task<void> awaitSetup(
    std::shared_ptr<moxygen::MoQSession> session,
    std::shared_ptr<folly::coro::SharedPromise<folly::Unit>> ready
) {
  auto setup = co_await folly::coro::co_awaitTry(session->awaitPeerSetup());
  if (setup.hasException()) {
    XLOG(DBG1) << "moq-fabric channel session SETUP failed: " << setup.exception().what();
    session->close(moxygen::SessionCloseErrorCode::PROTOCOL_VIOLATION);
    ready->setException(std::move(setup.exception()));
    co_return;
  }
  ready->setValue(folly::unit);
}

} // namespace

FabricChannelSessions::FabricChannelSessions(
    std::weak_ptr<FabricChannelIo> io,
    std::shared_ptr<moxygen::MoQExecutor> exec,
    RelayLookup relayFor,
    uint64_t clientVersion
)
    : io_(std::move(io)), exec_(std::move(exec)), relayFor_(std::move(relayFor)),
      clientVersion_(clientVersion) {}

FabricChannelSessions::~FabricChannelSessions() = default;

folly::coro::Task<std::shared_ptr<moxygen::MoQSession>>
FabricChannelSessions::clientSession(uint64_t node, uint64_t scope) {
  // Callers hold this across the wait for SETUP.
  const Key key{node, scope, true};
  auto it = sessions_.find(key);
  if (it == sessions_.end() || it->second.transport->closed()) {
    it = openClient(key);
  }
  auto session = it->second.session;
  auto ready = it->second.ready;
  auto setup = co_await folly::coro::co_awaitTry(ready->getFuture());
  if (setup.hasException()) {
    co_yield folly::coro::co_error(std::move(setup.exception()));
  }
  if (session->isClosed()) {
    co_yield folly::coro::co_error(std::runtime_error("moq-fabric channel session closed"));
  }
  co_return session;
}

FabricChannelSessions::Sessions::iterator FabricChannelSessions::openClient(const Key& key) {
  auto transport = std::make_shared<FabricChannelTransport>(
      io_,
      exec_.get(),
      key.node,
      key.scope,
      true,
      clientVersion_
  );
  auto session = std::make_shared<moxygen::MoQSession>(
      folly::MaybeManagedPtr<proxygen::WebTransport>(transport),
      clientVersion_,
      exec_
  );
  transport->setHandler(session);
  closeOnControlStreamFailure(*session);
  auto ready = std::make_shared<folly::coro::SharedPromise<folly::Unit>>();
  auto [it, _] = sessions_.insert_or_assign(key, Entry{transport, session, ready});
  watchClose(key, transport);
  XLOG(DBG1) << "moq-fabric opening a channel session to node " << key.node << " scope "
             << key.scope;
  session->start();
  if (session->sendSetup(channelSetup(clientVersion_)).hasError()) {
    session->close(moxygen::SessionCloseErrorCode::INTERNAL_ERROR);
  }
  folly::coro::co_withExecutor(folly::getKeepAliveToken(exec_.get()), awaitSetup(session, ready))
      .start();
  return it;
}

std::shared_ptr<FabricChannelTransport>
FabricChannelSessions::acceptServer(const Key& key, uint64_t moqtVersion) {
  if (!moxygen::isSupportedVersion(moqtVersion)) {
    std::vector<uint64_t> drafts;
    for (const auto version : moxygen::kSupportedVersions) {
      drafts.push_back(moxygen::getDraftMajorVersion(version));
    }
    XLOG(WARNING) << "moq-fabric refused a channel session from node " << key.node
                  << " in unsupported MoQT draft " << moxygen::getDraftMajorVersion(moqtVersion)
                  << "; this node supports drafts " << folly::join(", ", drafts);
    return nullptr;
  }
  auto relay = relayFor_ ? relayFor_(key.scope) : nullptr;
  if (!relay) {
    XLOG(DBG1) << "moq-fabric refused a channel session for scope " << key.scope
               << " with no service";
    return nullptr;
  }
  auto transport = std::make_shared<FabricChannelTransport>(
      io_,
      exec_.get(),
      key.node,
      key.scope,
      false,
      moqtVersion
  );
  auto session = MoqxRelaySession::make(
      std::string(kFabricChannelListener),
      folly::MaybeManagedPtr<proxygen::WebTransport>(transport),
      moqtVersion,
      setupCallback(),
      exec_
  );
  session->bindRelay(relay);
  transport->setHandler(session);
  closeOnControlStreamFailure(*session);
  sessions_.insert_or_assign(key, Entry{transport, session, nullptr});
  // The relay drops the session's subscriptions and publishes when it ends.
  transport->setOnClose([weak = weak_from_this(),
                         key,
                         raw = transport.get(),
                         weakRelay = std::weak_ptr<MoqxRelay>(relay),
                         sessionId = session->sessionId()] {
    if (auto relay = weakRelay.lock()) {
      runOnExec(relay->getRelayExec(), [relay, sessionId] { relay->onSessionEnd(sessionId); });
    }
    if (auto self = weak.lock()) {
      self->forget(key, raw);
    }
  });
  XLOG(DBG1) << "moq-fabric accepted a channel session from node " << key.node << " scope "
             << key.scope << " in MoQT draft " << moxygen::getDraftMajorVersion(moqtVersion);
  session->start();
  // With unidirectional control streams the server sends its SETUP without waiting for the
  // client's.
  if (moxygen::useUniControlStreams(moqtVersion) &&
      session->sendSetup(channelSetup(moqtVersion)).hasError()) {
    session->close(moxygen::SessionCloseErrorCode::INTERNAL_ERROR);
    return nullptr;
  }
  return transport;
}

void FabricChannelSessions::watchClose(
    const Key& key,
    const std::shared_ptr<FabricChannelTransport>& transport
) {
  transport->setOnClose([weak = weak_from_this(), key, raw = transport.get()] {
    if (auto self = weak.lock()) {
      self->forget(key, raw);
    }
  });
}

void FabricChannelSessions::forget(const Key& key, const FabricChannelTransport* transport) {
  auto it = sessions_.find(key);
  if (it != sessions_.end() && it->second.transport.get() == transport) {
    sessions_.erase(it);
  }
  for (auto r = routes_.begin(); r != routes_.end();) {
    auto held = r->second.lock();
    if (!held || held.get() == transport) {
      r = routes_.erase(r);
    } else {
      ++r;
    }
  }
}

void FabricChannelSessions::stopInbound(uint64_t channelId) {
  if (auto io = io_.lock()) {
    io->stopInboundChannel(channelId);
  }
}

std::shared_ptr<FabricChannelTransport> FabricChannelSessions::route(
    uint64_t node,
    uint64_t channelId,
    const FabricChannelPreamble& preamble
) {
  const Key key{node, preamble.scope, !preamble.fromClient};
  auto it = sessions_.find(key);
  if (it != sessions_.end() && !it->second.transport->closed()) {
    auto transport = it->second.transport;
    if (preamble.moqtVersion != transport->moqtVersion()) {
      return nullptr;
    }
    return transport->onInboundChannel(channelId, preamble) ? transport : nullptr;
  }
  // Only a client's control channel opens a session.
  if (!preamble.fromClient || !preamble.control) {
    return nullptr;
  }
  auto transport = acceptServer(key, preamble.moqtVersion);
  if (!transport || !transport->onInboundChannel(channelId, preamble)) {
    return nullptr;
  }
  return transport;
}

void FabricChannelSessions::onChannelData(
    uint64_t node,
    uint64_t channelId,
    bool isNewChannel,
    std::shared_ptr<const std::vector<uint8_t>> data
) {
  if (auto r = routes_.find(channelId); r != routes_.end()) {
    auto transport = r->second.lock();
    if (!transport) {
      routes_.erase(r);
      return;
    }
    if (data && !data->empty()) {
      transport->onInboundData(channelId, folly::IOBuf::copyBuffer(data->data(), data->size()));
    }
    return;
  }
  auto p = pending_.find(channelId);
  if (p == pending_.end()) {
    // The rest of a channel that was stopped or refused.
    if (!isNewChannel) {
      return;
    }
    p = pending_.emplace(channelId, PendingChannel{node, {}}).first;
  }
  if (data) {
    p->second.bytes.insert(p->second.bytes.end(), data->begin(), data->end());
  }
  auto& bytes = p->second.bytes;
  const auto decoded = decodeChannelPreamble(bytes.data(), bytes.size());
  if (decoded.status == DecodedChannelPreamble::Status::NeedMore) {
    return;
  }
  auto buffered = std::move(bytes);
  pending_.erase(p);
  if (decoded.status == DecodedChannelPreamble::Status::Invalid) {
    XLOG(WARNING) << "moq-fabric stopped a channel from node " << node
                  << " with an unknown preamble";
    stopInbound(channelId);
    return;
  }
  auto transport = route(node, channelId, decoded.preamble);
  if (!transport) {
    XLOG(DBG1) << "moq-fabric stopped channel " << channelId << " from node " << node
               << ": no session takes it";
    stopInbound(channelId);
    return;
  }
  routes_.insert_or_assign(channelId, transport);
  if (buffered.size() > decoded.length) {
    transport->onInboundData(
        channelId,
        folly::IOBuf::copyBuffer(buffered.data() + decoded.length, buffered.size() - decoded.length)
    );
  }
}

void FabricChannelSessions::onInboundClosed(uint64_t channelId, bool reset) {
  pending_.erase(channelId);
  auto r = routes_.find(channelId);
  if (r == routes_.end()) {
    return;
  }
  auto transport = r->second.lock();
  routes_.erase(r);
  if (transport) {
    transport->onInboundClosed(channelId, reset);
  }
}

void FabricChannelSessions::onOutboundClosed(uint64_t node, uint64_t handle) {
  // Copied: a stopped stream can close its session.
  std::vector<std::shared_ptr<FabricChannelTransport>> transports;
  for (const auto& [key, entry] : sessions_) {
    if (key.node == node) {
      transports.push_back(entry.transport);
    }
  }
  for (const auto& transport : transports) {
    transport->onOutboundClosed(handle);
  }
}

void FabricChannelSessions::onChannelsWritable() {
  for (const auto& [_, entry] : sessions_) {
    entry.transport->onWritable();
  }
}

void FabricChannelSessions::closeScope(uint64_t scope) {
  std::vector<std::shared_ptr<moxygen::MoQSession>> sessions;
  for (const auto& [key, entry] : sessions_) {
    if (key.scope == scope) {
      sessions.push_back(entry.session);
    }
  }
  for (const auto& session : sessions) {
    session->close(moxygen::SessionCloseErrorCode::NO_ERROR);
  }
}

void FabricChannelSessions::closeAll() {
  std::vector<std::shared_ptr<moxygen::MoQSession>> sessions;
  sessions.reserve(sessions_.size());
  for (const auto& [_, entry] : sessions_) {
    sessions.push_back(entry.session);
  }
  for (const auto& session : sessions) {
    session->close(moxygen::SessionCloseErrorCode::NO_ERROR);
  }
}

} // namespace openmoq::moqx
