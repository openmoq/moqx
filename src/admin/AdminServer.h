/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <folly/CancellationToken.h>
#include <folly/io/IOBuf.h>

#include "admin/AdminRequestLog.h"
#include "config/Config.h"

// Forward declarations
namespace proxygen {
class ScopedHTTPServer;
class HTTPMessage;
class ResponseHandler;
} // namespace proxygen

namespace folly {
class EventBase;
} // namespace folly

namespace openmoq::moqx::admin {

class EgressGate;

// Route handler: receives the complete request (headers + body) and owns the
// response. May respond asynchronously — launch a coroutine and send via
// downstream later. cancelToken is signalled once the request is over, whether
// the client disconnected or the response completed, so a coroutine that
// resumes with it set must not touch downstream.
// egress is only of interest to handlers that stream a response in chunks.
using RouteHandler = std::function<void(
    std::unique_ptr<proxygen::HTTPMessage> req,
    std::unique_ptr<folly::IOBuf> body,
    proxygen::ResponseHandler* downstream,
    folly::CancellationToken cancelToken,
    const std::shared_ptr<EgressGate>& egress
)>;

struct Route {
  std::string method;
  std::string path;
  RouteHandler handler;
};

struct EvbCapture;

// Wraps proxygen::HTTPServer with a simple method+path route table.
//
// Call addRoute() before start(); call stop() on shutdown.
//
// Async handlers (e.g. Prometheus scrape) launch a coroutine from within
// the RouteHandler and send the response asynchronously via downstream.
//
// Note: Uses proxygen/httpserver/HTTPServer.h (classic RequestHandler API).
// Future: migrate to proxygen/lib/http/coro/server/HTTPServer.h.
// Future: TLS/mTLS via wangle::SSLContextConfig (PR #29 config).
// Future routes: GET /sessions for live session inspection.
class AdminServer {
public:
  explicit AdminServer(
      std::shared_ptr<AdminRequestLog> requestLog = std::make_shared<XlogAdminRequestLog>()
  );
  ~AdminServer();

  // Register a route. Must be called before start(); CHECKs if called after.
  void addRoute(std::string method, std::string path, RouteHandler handler);

  // Start the admin server. Blocks until the server is ready to accept
  // connections (or fails). Returns true on success.
  bool start(const config::AdminConfig& config);

  // Stop the admin server.
  void stop();

  // Valid after start() returns true, until stop(). It is the admin server's single
  // worker thread (kAdminServerThreads = 1); post work to it to run on the admin thread.
  folly::EventBase* evb() const;

private:
  std::vector<Route> routes_;
  std::shared_ptr<AdminRequestLog> requestLog_;
  std::unique_ptr<EvbCapture> evbCapture_;
  std::unique_ptr<proxygen::ScopedHTTPServer> httpServer_;
};

} // namespace openmoq::moqx::admin
