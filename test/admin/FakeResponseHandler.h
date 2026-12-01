/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <string>
#include <thread>

#include <proxygen/httpserver/RequestHandler.h>
#include <proxygen/httpserver/ResponseHandler.h>
#include <proxygen/lib/http/HTTPMessage.h>
#include <wangle/acceptor/TransportInfo.h>

namespace openmoq::moqx::admin::test_util {

class NoopRequestHandler : public proxygen::RequestHandler {
public:
  void onRequest(std::unique_ptr<proxygen::HTTPMessage>) noexcept override {}
  void onBody(std::unique_ptr<folly::IOBuf>) noexcept override {}
  void onUpgrade(proxygen::UpgradeProtocol) noexcept override {}
  void onEOM() noexcept override {}
  void requestComplete() noexcept override {}
  void onError(proxygen::ProxygenError) noexcept override {}
};

// Records what proxygen would have put on the wire. The counters are plain fields: a test reads
// them only after the coroutine that wrote them has finished.
class FakeResponseHandler : public proxygen::ResponseHandler {
public:
  FakeResponseHandler() : proxygen::ResponseHandler(&upstream_) {}

  void sendHeaders(proxygen::HTTPMessage& msg) noexcept override {
    status = msg.getStatusCode();
    chunked = msg.getIsChunked();
    contentLength = msg.getHeaders().getSingleOrEmpty(proxygen::HTTP_HEADER_CONTENT_LENGTH);
    contentType = msg.getHeaders().getSingleOrEmpty(proxygen::HTTP_HEADER_CONTENT_TYPE);
    ++headerSends;
  }
  void sendChunkHeader(size_t) noexcept override { ++chunkHeaders; }
  void sendBody(std::unique_ptr<folly::IOBuf> b) noexcept override {
    if (b) {
      body += b->moveToFbString().toStdString();
    }
    ++bodySends;
  }
  void sendChunkTerminator() noexcept override {}
  void sendEOM() noexcept override {
    ++eoms;
    eomThread = std::this_thread::get_id();
  }
  void sendAbort(folly::Optional<proxygen::ErrorCode>) noexcept override { ++aborts; }
  void refreshTimeout() noexcept override {}
  void pauseIngress() noexcept override {}
  void resumeIngress() noexcept override {}
  const wangle::TransportInfo& getSetupTransportInfo() const noexcept override { return info_; }
  void getCurrentTransportInfo(wangle::TransportInfo*) const override {}

  uint16_t status{0};
  bool chunked{false};
  std::string contentLength;
  std::string contentType;
  std::string body;
  int headerSends{0};
  int bodySends{0};
  int chunkHeaders{0};
  int eoms{0};
  int aborts{0};
  std::thread::id eomThread; // the thread that ended the response

private:
  NoopRequestHandler upstream_;
  wangle::TransportInfo info_;
};

} // namespace openmoq::moqx::admin::test_util
