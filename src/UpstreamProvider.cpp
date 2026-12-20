/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "UpstreamProvider.h"
#include "logging/access/MoQSessionAccessLog.h"
#include "relay/SessionParticipant.h"
#include <folly/CancellationToken.h>
#include <folly/coro/CurrentExecutor.h>
#include <folly/coro/Timeout.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQFilters.h>
#include <moxygen/MoQRelaySession.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>

using namespace moxygen;

namespace openmoq::moqx {

// Randomly chosen token type identifying a relay-to-relay peering subNs.
// Must fit in a QUIC variable-length integer (top 2 bits must be 00, i.e. < 2^62).
static constexpr uint64_t kRelayAuthTokenType = 0x1B2C'3D4E'5F6A'7B8CULL;

std::optional<std::string> getPeerRelayID(const TrackRequestParameters& params) {
  const uint64_t authKey = static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN);
  for (const auto& param : params) {
    if (param.key == authKey && param.asAuthToken.tokenType == kRelayAuthTokenType) {
      return param.asAuthToken.tokenValue;
    }
  }
  return std::nullopt;
}

std::optional<std::string> getPeerRelayID(const SubscribeNamespace& subNs) {
  return getPeerRelayID(subNs.params);
}

namespace {
void addRelayToken(TrackRequestParameters& params, const std::string& relayID) {
  params.insertParam(Parameter(
      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
      AuthToken{
          .tokenType = kRelayAuthTokenType,
          .tokenValue = relayID,
          .alias = AuthToken::DontRegister,
      }
  ));
}
} // namespace

SubscribeNamespace makePeerSubNs(std::optional<std::string> relayID) {
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = {};
  subNs.options = SubscribeNamespaceOptions::BOTH;
  subNs.forward = false;
  if (relayID) {
    addRelayToken(subNs.params, *relayID);
  }
  return subNs;
}

SubscribeTracks makePeerSubTracks(const std::string& relayID) {
  SubscribeTracks subTracks;
  subTracks.trackNamespacePrefix = {};
  subTracks.forward = false;
  addRelayToken(subTracks.params, relayID);
  return subTracks;
}

namespace {

// TrackConsumer proxy whose downstream is set after connecting to upstream.
// Per MoQ protocol, publishers must not send data before PublishOk, so
// setDownstream() is always called before any forwarding methods are used.
class PendingTrackConsumer : public TrackConsumerFilter {
public:
  PendingTrackConsumer() : TrackConsumerFilter(nullptr) {}
};

} // namespace

UpstreamProvider::UpstreamProvider(
    std::shared_ptr<MoQExecutor> exec,
    proxygen::URL url,
    std::shared_ptr<Publisher> publishHandler,
    std::shared_ptr<Subscriber> subscribeHandler,
    folly::Executor* relayExec,
    std::shared_ptr<fizz::CertificateVerifier> verifier,
    OnConnectHook onConnect,
    OnDisconnectHook onDisconnect,
    std::chrono::milliseconds connectTimeout,
    std::chrono::milliseconds idleTimeout,
    std::optional<uint64_t> hopID,
    uint64_t relayCost,
    const PeeringBackend* peering
)
    : publishHandler_(std::move(publishHandler)), subscribeHandler_(std::move(subscribeHandler)),
      relayExec_(relayExec), url_(std::move(url)), exec_(std::move(exec)),
      verifier_(std::move(verifier)), onConnect_(std::move(onConnect)),
      onDisconnect_(std::move(onDisconnect)), connectTimeout_(connectTimeout),
      idleTimeout_(idleTimeout), hopID_(hopID), relayCost_(relayCost), peering_(peering) {
  XCHECK_EQ(!publishHandler_, !subscribeHandler_) << "a SessionParticipant needs both handlers";
  XLOG(DBG1) << "UpstreamProvider created, url=" << url_.getUrl();
}

UpstreamProvider::~UpstreamProvider() {
  // stop() holds shared_from_this() until stopOnOwner() runs during the
  // MoQServer::stop() EVB drain, before member dtors fire. These must be null by now.
  XCHECK(!session_) << "UpstreamProvider dtor with live session; was stop() called?";
  XCHECK(!client_) << "UpstreamProvider dtor with live client; was stop() called?";
  XLOG(DBG1) << "UpstreamProvider destroyed";
}

folly::coro::Task<void> UpstreamProvider::start() {
  XLOG(DBG1) << "UpstreamProvider::start";
  return reconnectLoop();
}

static constexpr auto kInitialReconnectBackoff = std::chrono::seconds(1);
static constexpr auto kMaxReconnectBackoff = std::chrono::seconds(60);

folly::coro::Task<void> UpstreamProvider::reconnectLoop() {
  auto self = shared_from_this();
  while (!stopped_) {
    if (reconnectBackoff_.count() > 0) {
      XLOG(INFO) << "UpstreamProvider: reconnecting in " << reconnectBackoff_.count() << "ms";
      try {
        co_await folly::coro::co_withCancellation(
            stopSource_.getToken(),
            folly::coro::sleep(reconnectBackoff_)
        );
      } catch (const folly::OperationCancelled&) {
        co_return;
      }
    }
    if (stopped_) {
      co_return;
    }

    try {
      co_await folly::coro::co_withCancellation(stopSource_.getToken(), getOrConnectSession());
      XLOG(DBG1) << "UpstreamProvider::reconnectLoop connected, session=" << session_.get();
      co_return; // Connected — exit. onMoQSessionClosed()/goaway() will respawn.
    } catch (const std::exception&) {
      // A cancelled connect is not a stop signal: MoQSession cancels its own
      // token when the upstream dies mid-setup.
      if (stopped_) {
        co_return;
      }
      reconnectBackoff_ = nextReconnectBackoff();
    }
  }
}

std::chrono::milliseconds UpstreamProvider::nextReconnectBackoff() const {
  return reconnectBackoff_.count() == 0
             ? kInitialReconnectBackoff
             : std::min(reconnectBackoff_ * 2, std::chrono::milliseconds(kMaxReconnectBackoff));
}

// A session that ends before the initial backoff has passed counts as a failed connect, so an
// upstream that refuses every session at SETUP is redialed on the backoff schedule.
std::chrono::milliseconds UpstreamProvider::backoffAfterSessionEnd() const {
  if (std::chrono::steady_clock::now() - sessionStart_ >= kInitialReconnectBackoff) {
    return std::chrono::milliseconds(0);
  }
  return nextReconnectBackoff();
}

void UpstreamProvider::close() {
  XLOG(DBG1) << "UpstreamProvider::close";
  session_.reset();
  client_.reset(); // ~MoQClientBase() calls moqSession_->close() implicitly
  state_ = State::Disconnected;
}

void UpstreamProvider::stop() {
  XLOG(DBG1) << "UpstreamProvider::stop";
  exec_->add([self = shared_from_this()] { self->stopOnOwner(); });
}

void UpstreamProvider::stopOnOwner() {
  if (stopped_) {
    return;
  }
  stopped_ = true;

  // Cancel any in-progress backoff sleep or connect in reconnectLoop().
  stopSource_.requestCancellation();

  // The relay releases the session's peering handles while this executor still runs.
  resetSession();

  // Break the shared_ptr cycle: relay owns us via upstream_, and we hold
  // back-refs to relay through these members.
  publishHandler_.reset();
  subscribeHandler_.reset();
  onConnect_ = nullptr;
  onDisconnect_ = nullptr;

  close();
}

// --- Publisher interface ---

folly::coro::Task<Publisher::SubscribeResult>
UpstreamProvider::subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> callback) {
  XLOG(DBG1) << "UpstreamProvider::subscribe ftn=" << sub.fullTrackName;
  if (auto sess = getSession()) {
    return sess->subscribe(std::move(sub), std::move(callback));
  }
  return coSubscribe(std::move(sub), std::move(callback));
}

folly::coro::Task<Publisher::SubscribeResult>
UpstreamProvider::coSubscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> callback) {
  auto sess = co_await getOrConnectSession();
  co_return co_await sess->subscribe(std::move(sub), std::move(callback));
}

folly::coro::Task<Publisher::FetchResult>
UpstreamProvider::fetch(Fetch fetch, std::shared_ptr<FetchConsumer> fetchCallback) {
  XLOG(DBG1) << "UpstreamProvider::fetch ftn=" << fetch.fullTrackName;
  if (auto sess = getSession()) {
    return sess->fetch(std::move(fetch), std::move(fetchCallback));
  }
  return coFetch(std::move(fetch), std::move(fetchCallback));
}

folly::coro::Task<Publisher::FetchResult>
UpstreamProvider::coFetch(Fetch fetch, std::shared_ptr<FetchConsumer> fetchCallback) {
  auto sess = co_await getOrConnectSession();
  co_return co_await sess->fetch(std::move(fetch), std::move(fetchCallback));
}

folly::coro::Task<Publisher::TrackStatusResult> UpstreamProvider::trackStatus(TrackStatus req) {
  XLOG(DBG1) << "UpstreamProvider::trackStatus ftn=" << req.fullTrackName;
  if (auto sess = getSession()) {
    return sess->trackStatus(req);
  }
  return coTrackStatus(req);
}

folly::coro::Task<Publisher::TrackStatusResult> UpstreamProvider::coTrackStatus(TrackStatus req) {
  auto sess = co_await getOrConnectSession();
  co_return co_await sess->trackStatus(req);
}

folly::coro::Task<Publisher::SubscribeNamespaceResult> UpstreamProvider::subscribeNamespace(
    SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> handle
) {
  XLOG(DBG1) << "UpstreamProvider::subscribeNamespace nsp=" << subNs.trackNamespacePrefix;
  if (auto sess = getSession()) {
    return sess->subscribeNamespace(std::move(subNs), std::move(handle));
  }
  return coSubscribeNamespace(std::move(subNs), std::move(handle));
}

folly::coro::Task<Publisher::SubscribeNamespaceResult> UpstreamProvider::coSubscribeNamespace(
    SubscribeNamespace subNs,
    std::shared_ptr<NamespacePublishHandle> handle
) {
  auto sess = co_await getOrConnectSession();
  co_return co_await sess->subscribeNamespace(std::move(subNs), std::move(handle));
}

folly::coro::Task<Publisher::SubscribeTracksResult> UpstreamProvider::subscribeTracks(
    SubscribeTracks subTracks,
    std::shared_ptr<TracksPublishHandle> tracksPublishHandle
) {
  XLOG(DBG1) << "UpstreamProvider::subscribeTracks nsp=" << subTracks.trackNamespacePrefix;
  auto sess = co_await getOrConnectSession();
  co_return co_await sess->subscribeTracks(std::move(subTracks), std::move(tracksPublishHandle));
}

// --- Subscriber interface ---

folly::coro::Task<Subscriber::PublishNamespaceResult> UpstreamProvider::publishNamespace(
    PublishNamespace pubNs,
    std::shared_ptr<PublishNamespaceCallback> cb
) {
  XLOG(DBG1) << "UpstreamProvider::publishNamespace ns=" << pubNs.trackNamespace;
  if (auto sess = getSession()) {
    return sess->publishNamespace(std::move(pubNs), std::move(cb));
  }
  return coPublishNamespace(std::move(pubNs), std::move(cb));
}

folly::coro::Task<Subscriber::PublishNamespaceResult> UpstreamProvider::coPublishNamespace(
    PublishNamespace pubNs,
    std::shared_ptr<PublishNamespaceCallback> cb
) {
  auto sess = co_await getOrConnectSession();
  co_return co_await sess->publishNamespace(std::move(pubNs), std::move(cb));
}

Subscriber::PublishResult
UpstreamProvider::publish(PublishRequest pub, std::shared_ptr<moxygen::SubscriptionHandle> handle) {
  XLOG(DBG1) << "UpstreamProvider::publish ftn=" << pub.fullTrackName;
  if (stopped_) {
    return folly::makeUnexpected(
        PublishError{pub.requestID, PublishErrorCode::INTERNAL_ERROR, "UpstreamProvider stopped"}
    );
  }
  if (state_ == State::Connected && session_) {
    return session_->publish(std::move(pub), std::move(handle));
  }
  // Not connected — use a PendingTrackConsumer so the reply task can wire up
  // the real upstream consumer after connecting. Per MoQ protocol the
  // publisher must not send data before PublishOk, so setDownstream() is
  // guaranteed to be called before any forwarding methods.
  auto pending = std::make_shared<PendingTrackConsumer>();
  auto reqID = pub.requestID;
  auto reply = coPublish(std::move(pub), std::move(handle), pending, reqID);
  return Subscriber::PublishConsumerAndReplyTask{std::move(pending), std::move(reply)};
}

folly::coro::Task<folly::Expected<PublishOk, PublishError>> UpstreamProvider::coPublish(
    PublishRequest pub,
    std::shared_ptr<moxygen::SubscriptionHandle> handle,
    std::shared_ptr<TrackConsumer> pendingBase,
    RequestID reqID
) {
  try {
    auto session = co_await getOrConnectSession();
    auto result = session->publish(std::move(pub), std::move(handle));
    if (result.hasError()) {
      co_return folly::makeUnexpected(result.error());
    }
    std::static_pointer_cast<PendingTrackConsumer>(pendingBase)
        ->setDownstream(std::move(result.value().consumer));
    co_return co_await std::move(result.value().reply);
  } catch (const std::exception& ex) {
    co_return folly::makeUnexpected(PublishError{reqID, PublishErrorCode::INTERNAL_ERROR, ex.what()}
    );
  }
}

// --- Goaway ---

void UpstreamProvider::goaway(Goaway goaway) {
  XLOG(INFO) << "UpstreamProvider::goaway uri=" << goaway.newSessionUri;

  if (!goaway.newSessionUri.empty()) {
    XLOG(INFO) << "UpstreamProvider: updating URL from goaway: " << goaway.newSessionUri;
    url_ = proxygen::URL(goaway.newSessionUri);
  }

  resetSession();
  if (!stopped_) {
    reconnectBackoff_ = backoffAfterSessionEnd();
    co_withExecutor(exec_.get(), reconnectLoop()).start();
  }
}

// --- MoQSessionCloseCallback ---

void UpstreamProvider::onMoQSessionClosed(
    moxygen::SessionCloseErrorCode error,
    folly::Optional<uint32_t> wtError
) {
  XLOG(INFO) << "UpstreamProvider::onMoQSessionClosed error=" << (uint32_t)error
             << " wtError=" << (wtError ? *wtError : 0);
  resetSession();
  if (!stopped_) {
    reconnectBackoff_ = backoffAfterSessionEnd();
    co_withExecutor(exec_.get(), reconnectLoop()).start();
  }
}

// --- Private methods ---

folly::coro::Task<std::shared_ptr<MoQSession>> UpstreamProvider::getOrConnectSession() {
  // coSubscribe() and the other slow-path forwarders do not keep the provider alive.
  auto self = shared_from_this();
  if (stopped_) {
    XLOG(DBG1) << "UpstreamProvider::getOrConnectSession - stopped";
    co_yield folly::coro::co_error(std::runtime_error("UpstreamProvider stopped"));
  }

  if (state_ == State::Connected && session_) {
    co_return session_;
  }

  if (state_ == State::Connecting) {
    XLOG(DBG1) << "UpstreamProvider::getOrConnectSession - waiting for "
                  "in-progress connection";
    XCHECK(connectPromise_);
    co_await connectPromise_->getFuture();
    if (!session_) {
      co_yield folly::coro::co_error(std::runtime_error("Connection failed"));
    }
    co_return session_;
  }

  // State::Disconnected - initiate connection
  XLOG(DBG1) << "UpstreamProvider::getOrConnectSession - initiating connection";
  state_ = State::Connecting;
  connectPromise_.emplace();

  try {
    // The slow-path forwarders call in without stopSource_'s token.
    auto token = folly::cancellation_token_merge(
        co_await folly::coro::co_current_cancellation_token,
        stopSource_.getToken()
    );
    co_await folly::coro::co_withCancellation(std::move(token), doConnect());
    state_ = State::Connected;
    XLOG(DBG1) << "UpstreamProvider: connected to upstream, session=" << session_.get();
    connectPromise_->setValue(folly::unit);
    co_return session_;
  } catch (const std::exception& ex) {
    XLOG(ERR) << "UpstreamProvider: connection failed: " << ex.what();
    state_ = State::Disconnected;
    client_.reset();
    connectPromise_->setException(folly::exception_wrapper(std::current_exception()));
    connectPromise_.reset();
    throw;
  }
}

folly::coro::Task<void> UpstreamProvider::doConnect() {
  XLOG(DBG1) << "UpstreamProvider::doConnect url=" << url_.getUrl();

  auto sessionFactory = [makeRelaySession = MoQRelaySession::createRelaySessionFactory(),
                         bufferBytes =
                             subscriptionBufferBytes_](auto wt, uint64_t version, auto exec) {
    auto session = makeRelaySession(std::move(wt), version, std::move(exec));
    auto settings = session->getMoqSettings();
    settings.bufferingThresholds.perSubscription = bufferBytes;
    // Close the session if its control stream fails; otherwise it stays open on a closed transport.
    settings.closeOnControlStreamFailure = true;
    session->setMoqSettings(settings);
    return session;
  };
  // This coroutine owns the client until setup succeeds, so stop() cannot destroy it mid-setup.
  client_.reset();
  auto client = std::make_unique<MoQClient>(exec_, url_, std::move(sessionFactory), verifier_);
  // The extension stays inactive unless the peer also declares a Hop ID.
  if (hopID_) {
    client->addExtension(std::make_shared<MoQClusterExtension>(*hopID_, relayCost_));
  }

  quic::TransportSettings ts;
  ts.orderedReadCallbacks = true;
  // Pings keep a quiet upstream open, so the idle timeout closes only one whose peer stopped
  // answering.
  ts.idleTimeout = idleTimeout_;
  ts.enableKeepalive = true;
  // Deep datagram queue dropping oldest-first: a write stall sheds stale frames
  // rather than rejecting new ones.
  ts.datagramConfig.writeBufSize = 1000;
  ts.datagramConfig.sendDropOldDataFirst = true;

  std::shared_ptr<logging::AccessLogSessionContext> accessLogContext;
  if (accessLog_) {
    accessLogContext = std::make_shared<logging::AccessLogSessionContext>(
        accessLog_,
        logging::AccessLogOpenedBy::Relay
    );
  }
  // A SessionParticipant binds to one session, so each connection gets its own.
  std::shared_ptr<Publisher> pub = publishHandler_;
  std::shared_ptr<Subscriber> sub = subscribeHandler_;
  if (pub) {
    auto participant = std::make_shared<SessionParticipant>(
        std::move(pub),
        std::move(sub),
        relayExec_,
        peering_,
        accessLogContext
    );
    pub = participant;
    sub = std::move(participant);
  }
  // Relay links use draft 18 only.
  auto setup = co_await folly::coro::co_awaitTry(client->setupMoQSession(
      connectTimeout_,
      idleTimeout_,
      std::move(pub),
      std::move(sub),
      ts,
      getMoqtProtocols("18", /*useStandard=*/true)
  ));
  if (accessLogContext && client->moqSession_) {
    accessLogContext->setup(
        logging::accessLogSource(client->moqSession_, url_.getUrl()),
        logging::accessLogSetup(
            *client->moqSession_,
            accessLogService_,
            std::string(logging::kAccessLogRelayPeer)
        )
    );
    accessLogContext->writeSetup(
        setup.hasException() ? logging::AccessLogStatus::Rejected : logging::AccessLogStatus::Ok,
        std::nullopt,
        setup.hasException() ? std::string(setup.exception().what()) : std::string()
    );
    // The session closes when this coroutine releases the client after stop().
    if (setup.hasException() || stopped_) {
      accessLogContext->writeSessionEnd(logging::accessLogCloseCode(*client->moqSession_));
    }
  }
  if (setup.hasException()) {
    co_yield folly::coro::co_error(std::move(setup.exception()));
  }
  if (stopped_) {
    co_yield folly::coro::co_error(std::runtime_error("UpstreamProvider stopped"));
  }

  client_ = std::move(client);
  session_ = client_->moqSession_;
  XCHECK(session_) << "setupMoQSession succeeded but session is null";
  sessionStart_ = std::chrono::steady_clock::now();

  // Register for close notifications
  session_->setSessionCloseCallback(this);
  accessLogContext_ = accessLogContext;

  // stop() can clear onConnect_ while the hook's coroutine still runs in its closure.
  if (auto onConnect = onConnect_) {
    co_await onConnect(session_, std::move(accessLogContext));
  }
  if (stopped_) {
    co_yield folly::coro::co_error(std::runtime_error("UpstreamProvider stopped"));
  }

  XLOG(DBG1) << "UpstreamProvider::doConnect completed, session=" << session_.get();
}

folly::coro::TaskWithExecutor<void>
UpstreamProvider::waitForConnected(std::chrono::milliseconds timeout) {
  return folly::coro::co_withExecutor(
      folly::getKeepAliveToken(exec_.get()),
      waitForConnectedOnOwner(shared_from_this(), timeout)
  );
}

folly::coro::Task<void> UpstreamProvider::waitForConnectedOnOwner(
    std::shared_ptr<UpstreamProvider> self,
    std::chrono::milliseconds timeout
) {
  if (self->stopped_ || (self->state_ == State::Connected && self->session_)) {
    co_return;
  }
  if (!self->connectPromise_) {
    co_return;
  }
  co_await folly::coro::co_awaitTry(
      folly::coro::timeout(self->connectPromise_->getFuture(), timeout)
  );
}

void UpstreamProvider::resetSession() {
  XLOG(DBG1) << "UpstreamProvider::resetSession";
  if (session_) {
    session_->setSessionCloseCallback(nullptr);
    if (onDisconnect_) {
      onDisconnect_(session_);
    }
    // SESSION_END is posted so that it follows the end lines that close() writes after this
    // returns.
    if (auto accessLogContext = std::exchange(accessLogContext_, nullptr)) {
      exec_->add([accessLogContext = std::move(accessLogContext), session = session_] {
        accessLogContext->writeSessionEnd(logging::accessLogCloseCode(*session));
      });
    }
  }
  session_.reset();
  // Do NOT reset client_ here: ~MoQClientBase() calls moqSession_->close()
  // which would re-enter resetSession() while already inside a close() call
  // stack. client_ is replaced by doConnect() on the next connect, and torn
  // down cleanly by close() or the dtor safety net after EVBs die.
  state_ = State::Disconnected;
}

} // namespace openmoq::moqx
