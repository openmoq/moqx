/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/AdminServer.h"

#include <list>

#include <folly/CancellationToken.h>
#include <folly/io/IOBufQueue.h>
#include <folly/io/async/EventBaseManager.h>
#include <folly/logging/xlog.h>
#include <folly/synchronization/Baton.h>
#include <proxygen/httpserver/RequestHandler.h>
#include <proxygen/httpserver/RequestHandlerFactory.h>
#include <proxygen/httpserver/ResponseBuilder.h>
#include <proxygen/httpserver/ScopedHTTPServer.h>
#include <proxygen/lib/http/HTTPMessage.h>
#include <wangle/ssl/SSLContextConfig.h>

#include "admin/EgressGate.h"

namespace openmoq::moqx::admin {

struct EvbCapture {
  folly::Baton<> baton;
  folly::EventBase* evb{nullptr};
};

// ---------------------------------------------------------------------------
// AdminRequestHandler — generic request aggregator
//
// The only proxygen::RequestHandler subclass needed. Accumulates request
// headers and body, then dispatches to the RouteHandler on EOM.
// ---------------------------------------------------------------------------
class AdminRequestHandler : public proxygen::RequestHandler {
public:
  explicit AdminRequestHandler(RouteHandler handler)
      : handler_(std::move(handler)),
        egress_(std::make_shared<EgressGate>(folly::EventBaseManager::get()->getEventBase())) {}

  void onRequest(std::unique_ptr<proxygen::HTTPMessage> headers) noexcept override {
    req_ = std::move(headers);
  }

  void onBody(std::unique_ptr<folly::IOBuf> body) noexcept override {
    body_.append(std::move(body));
  }

  void onEOM() noexcept override {
    handler_(std::move(req_), body_.move(), downstream_, cancellationSource_.getToken(), egress_);
  }

  void onUpgrade(proxygen::UpgradeProtocol /*proto*/) noexcept override {}

  void onEgressPaused() noexcept override { egress_->onPaused(); }

  void onEgressResumed() noexcept override { egress_->onResumed(); }

  void requestComplete() noexcept override { finish(); }

  void onError(proxygen::ProxygenError /*err*/) noexcept override { finish(); }

private:
  // Cancel before waking anything parked on the gate, so a coroutine that
  // resumes sees the token already set and does not touch downstream_.
  void finish() {
    cancellationSource_.requestCancellation();
    egress_->shutdown();
    delete this;
  }

  RouteHandler handler_;
  std::shared_ptr<EgressGate> egress_;
  std::unique_ptr<proxygen::HTTPMessage> req_;
  folly::IOBufQueue body_{folly::IOBufQueue::cacheChainLength()};
  folly::CancellationSource cancellationSource_;
};

// ---------------------------------------------------------------------------
// AdminHandlerFactory — holds the route table and creates AdminRequestHandlers
// ---------------------------------------------------------------------------
class AdminHandlerFactory : public proxygen::RequestHandlerFactory {
public:
  explicit AdminHandlerFactory(std::vector<Route> routes, EvbCapture* evbCapture)
      : routes_(std::move(routes)), evbCapture_(evbCapture) {}

  void onServerStart(folly::EventBase* evb) noexcept override {
    evbCapture_->evb = evb;
    evbCapture_->baton.post();
  }
  void onServerStop() noexcept override {}

  proxygen::RequestHandler*
  onRequest(proxygen::RequestHandler* /*upstream*/, proxygen::HTTPMessage* msg) noexcept override {
    const auto& method = msg->getMethodString();
    const auto& path = msg->getPath();

    for (const auto& route : routes_) {
      if (route.method == method && route.path == path) {
        return new AdminRequestHandler(route.handler);
      }
    }

    // Unknown route → 404
    return new AdminRequestHandler([](auto /*req*/,
                                      auto /*body*/,
                                      auto* downstream,
                                      auto /*cancelToken*/,
                                      const auto& /*egress*/) {
      proxygen::ResponseBuilder(downstream)
          .status(404, proxygen::HTTPMessage::getDefaultReason(404))
          .body(folly::IOBuf::copyBuffer("Not Found\n"))
          .sendWithEOM();
    });
  }

private:
  std::vector<Route> routes_;
  EvbCapture* evbCapture_{nullptr};
};

// ---------------------------------------------------------------------------
// AdminServer
// ---------------------------------------------------------------------------

AdminServer::AdminServer(std::shared_ptr<AdminRequestLog> requestLog)
    : requestLog_(std::move(requestLog)) {}
AdminServer::~AdminServer() = default;

void AdminServer::addRoute(std::string method, std::string path, RouteHandler handler) {
  XCHECK(!httpServer_) << "addRoute() called after start()";
  routes_.push_back({std::move(method), std::move(path), std::move(handler)});
}

static constexpr int kAdminServerThreads = 1;
static constexpr auto kEvbCaptureTimeout = std::chrono::seconds(5);

bool AdminServer::start(const config::AdminConfig& adminConfig) {
  proxygen::HTTPServerOptions options;
  options.threads = kAdminServerThreads;
  evbCapture_ = std::make_unique<EvbCapture>();
  // proxygen wraps each factory's handler in the filters listed before it.
  options.handlerFactories.push_back(std::make_unique<AdminRequestLogFilterFactory>(requestLog_));
  options.handlerFactories.push_back(
      std::make_unique<AdminHandlerFactory>(routes_, evbCapture_.get())
  );

  proxygen::HTTPServer::IPConfig cfg{
      adminConfig.address,
      proxygen::HTTPServer::Protocol::HTTP,
  };

  if (adminConfig.tls.has_value()) {
    const auto& tls = *adminConfig.tls;
    wangle::SSLContextConfig sslCtx;
    sslCtx.isDefault = true;
    // PKCS#12 source: load cert chain + key from in-memory PEM buffers so the
    // decrypted key never touches disk; otherwise load from the configured paths.
    if (tls.material.has_value()) {
      sslCtx.setCertificateBuf(tls.material->certChainPem, tls.material->keyPem);
    } else {
      sslCtx.setCertificate(tls.certFile, tls.keyFile, "");
    }
    sslCtx.clientVerification = folly::SSLContext::VerifyClientCertificate::DO_NOT_REQUEST;
    sslCtx.setNextProtocols(std::list<std::string>(tls.alpn.begin(), tls.alpn.end()));
    cfg.sslConfigs.push_back(std::move(sslCtx));
  }

  try {
    httpServer_ = proxygen::ScopedHTTPServer::start(std::move(cfg), std::move(options));
  } catch (const std::exception& ex) {
    XLOG(ERR) << "AdminServer failed to start on " << adminConfig.address.describe() << ": "
              << ex.what();
    evbCapture_.reset();
    return false;
  }
  if (!evbCapture_->baton.try_wait_for(kEvbCaptureTimeout)) {
    XLOG(ERR) << "AdminServer: worker EventBase was not reported within "
              << kEvbCaptureTimeout.count() << "s";
    httpServer_.reset(); // joins workers first
    evbCapture_.reset(); // only then free what the hook points at
    return false;
  }
  return true;
}

void AdminServer::stop() {
  httpServer_.reset();
  evbCapture_.reset();
}

folly::EventBase* AdminServer::evb() const {
  return evbCapture_ ? evbCapture_->evb : nullptr;
}

} // namespace openmoq::moqx::admin
