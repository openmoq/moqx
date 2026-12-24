/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/ClientReportCollection.h"

#include <chrono>
#include <string>

#include <fmt/format.h>
#include <folly/io/IOBufQueue.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQVersions.h>

#include "analytics/ReportRequest.h"
#include "analytics/SessionTrackFilter.h"

namespace openmoq::moqx::analytics {

namespace {

// Reassembles the objects of one stream. An object whose declared length is over the cap, or
// that would take the session over its budget for unfinished objects, is skipped unbuffered.
class ReportSubgroup : public moxygen::SubgroupConsumer {
public:
  explicit ReportSubgroup(std::shared_ptr<ClientReportCollection> collection)
      : collection_(std::move(collection)) {}
  ~ReportSubgroup() override { discard(); }

  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  object(uint64_t, moxygen::Payload payload, moxygen::Extensions, bool) override {
    collection_->report(std::move(payload));
    return folly::unit;
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  beginObject(uint64_t, uint64_t length, moxygen::Payload initial, moxygen::Extensions) override {
    discard();
    remaining_ = length;
    skipping_ = length > ClientReportCollection::kMaxReportBytes;
    if (skipping_) {
      collection_->oversized();
    }
    append(std::move(initial));
    return folly::unit;
  }

  folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError>
  objectPayload(moxygen::Payload payload, bool) override {
    append(std::move(payload));
    return remaining_ ? moxygen::ObjectPublishStatus::IN_PROGRESS
                      : moxygen::ObjectPublishStatus::DONE;
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfGroup(uint64_t) override {
    return folly::unit;
  }
  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfTrackAndGroup(uint64_t) override {
    return folly::unit;
  }
  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfSubgroup() override {
    return folly::unit;
  }
  void reset(moxygen::ResetStreamErrorCode) override { discard(); }

private:
  void append(moxygen::Payload payload) {
    const uint64_t size = payload ? payload->computeChainDataLength() : 0;
    remaining_ -= std::min(size, remaining_);
    if (skipping_) {
      return;
    }
    if (size && !collection_->holdPartial(size)) {
      discard();
      skipping_ = true;
      collection_->oversized();
      return;
    }
    held_ += size;
    if (payload) {
      partial_.append(std::move(payload));
    }
    if (remaining_ == 0) {
      collection_->releasePartial(std::exchange(held_, 0));
      collection_->report(partial_.move());
    }
  }

  void discard() {
    collection_->releasePartial(std::exchange(held_, 0));
    partial_.reset();
  }

  std::shared_ptr<ClientReportCollection> collection_;
  folly::IOBufQueue partial_{folly::IOBufQueue::cacheChainLength()};
  // Of partial_, counted against the session's budget.
  size_t held_{0};
  uint64_t remaining_{0};
  bool skipping_{false};
};

} // namespace

std::string publishRequestJson(const ClientReportSettings& settings) {
  std::string sets;
  for (const auto& set : settings.sets) {
    sets += fmt::format("{}\"{}\"", sets.empty() ? "" : ",", set);
  }
  return fmt::format(
      R"({{"metricSets":[{}],"reportInterval":{}}})",
      sets,
      settings.interval.count()
  );
}

void ClientReportCollection::start(moxygen::MoQSession& session) {
  session_ = &session;
  publishRequest_ = publishRequestJson(settings_);
  subscribeRequest_ = fmt::format(R"({{"reportInterval":{}}})", settings_.interval.count());
  lastRefill_ = std::chrono::steady_clock::now();
  switch (settings_.mode) {
  case ClientReportSettings::Mode::Subscribe:
    session.getExecutor()->scheduleTimeout(this, std::chrono::milliseconds(0));
    break;
  case ClientReportSettings::Mode::PublishThenSubscribe:
    session.getExecutor()->scheduleTimeout(this, 2 * settings_.interval);
    break;
  case ClientReportSettings::Mode::Publish:
    break;
  }
}

void ClientReportCollection::timeoutExpired() noexcept {
  if (stopped_ || !session_) {
    return;
  }
  if (draining_) {
    // The client did not end its PUBLISH in time.
    if (auto handle = std::move(publishHandle_)) {
      handle->unsubscribe();
    }
    return;
  }
  if (publishHandle_ || subscribing_ || handle_ || subscribeEnded_) {
    return;
  }
  subscribing_ = true;
  auto session = session_->shared_from_this();
  auto* exec = session->getExecutor();
  folly::coro::co_withExecutor(folly::getKeepAliveToken(exec), subscribe(std::move(session)))
      .start();
}

folly::coro::Task<void>
ClientReportCollection::subscribe(std::shared_ptr<moxygen::MoQSession> session) {
  auto self = shared_from_this();
  auto request = moxygen::SubscribeRequest::make(
      sessionAnalyticsTrack(),
      moxygen::kDefaultPriority,
      std::nullopt,
      /*forward=*/true,
      moxygen::LocationFilter::nextObject()
  );
  auto result = co_await session->subscribe(std::move(request), self);
  subscribing_ = false;
  if (result.hasError()) {
    XLOG(DBG1) << "session " << sessionId_ << " refused the analytics SUBSCRIBE: code="
               << folly::to_underlying(result.error().errorCode);
    subscribeEnded_ = true;
    co_return;
  }
  // A PUBLISH that arrived meanwhile takes over.
  if (stopped_ || draining_ || publishHandle_) {
    result.value()->unsubscribe();
    co_return;
  }
  handle_ = std::move(result.value());
}

moxygen::Subscriber::PublishResult ClientReportCollection::published(
    moxygen::PublishRequest pub,
    std::shared_ptr<moxygen::SubscriptionHandle> handle
) {
  auto refuse = [&](moxygen::PublishErrorCode code, const char* reason) {
    return folly::makeUnexpected(moxygen::PublishError{pub.requestID, code, reason});
  };
  if (!settings_.takesPublish() || stopped_ || draining_) {
    return refuse(moxygen::PublishErrorCode::UNINTERESTED, "the relay did not ask for reports");
  }
  if (publishHandle_) {
    return refuse(
        moxygen::PublishErrorCode::DUPLICATE_SUBSCRIPTION,
        "the session already publishes its reports"
    );
  }
  cancelTimerCallback();
  if (auto subscription = std::move(handle_)) {
    subscription->unsubscribe();
  }
  publishHandle_ = std::move(handle);
  publishRequestId_ = pub.requestID;
  // From draft 22 the Forward State in PUBLISH_OK does not start a PUBLISH sent with Forward 0.
  if (!pub.forward && session_ &&
      moxygen::getDraftMajorVersion(session_->getNegotiatedVersion()) >= 22) {
    auto* exec = session_->getExecutor();
    folly::coro::co_withExecutor(folly::getKeepAliveToken(exec), resume(publishHandle_)).start();
  }
  tokens_ = kRateBurst;
  lastRefill_ = std::chrono::steady_clock::now();
  moxygen::PublishOk ok;
  ok.requestID = pub.requestID;
  ok.forward = true;
  return moxygen::Subscriber::PublishConsumerAndReplyTask{
      .consumer = shared_from_this(),
      .reply = folly::coro::makeTask<folly::Expected<moxygen::PublishOk, moxygen::PublishError>>(
          std::move(ok)
      ),
      .consumerReady = true,
  };
}

folly::coro::Task<void>
ClientReportCollection::resume(std::shared_ptr<moxygen::SubscriptionHandle> handle) {
  auto self = shared_from_this();
  moxygen::RequestUpdate update;
  update.forward = true;
  // Waits for the PUBLISH_OK to go out first.
  co_await handle->requestUpdate(std::move(update));
}

void ClientReportCollection::drain() {
  if (stopped_ || draining_) {
    return;
  }
  draining_ = true;
  cancelTimerCallback();
  if (auto subscription = std::move(handle_)) {
    subscription->unsubscribe();
  }
  if (publishHandle_ && session_) {
    session_->getExecutor()->scheduleTimeout(this, std::min(settings_.interval, kMaxDrainGrace));
  }
}

void ClientReportCollection::stop() {
  stopped_ = true;
  session_ = nullptr;
  cancelTimerCallback();
  if (auto subscription = std::move(handle_)) {
    subscription->unsubscribe();
  }
  if (auto publish = std::move(publishHandle_)) {
    publish->unsubscribe();
  }
}

std::string_view ClientReportCollection::relayRequest() const {
  if (stopped_ || draining_) {
    return "{}";
  }
  if (settings_.takesPublish()) {
    return publishRequest_;
  }
  return handle_ ? std::string_view(subscribeRequest_) : std::string_view();
}

void ClientReportCollection::readRequest(std::string_view body) {
  const auto request = findReportRequest(body);
  switch (request.kind) {
  case ReportRequest::Kind::Absent:
    break;
  case ReportRequest::Kind::Invalid:
    if (!std::exchange(invalidRequestLogged_, true)) {
      XLOG(DBG1) << "session " << sessionId_ << " sent a reportRequest that is not a map";
    }
    break;
  case ReportRequest::Kind::Withdrawn:
    clientInterval_.reset();
    break;
  case ReportRequest::Kind::Present:
    clientInterval_ = request.interval;
    break;
  }
}

bool ClientReportCollection::takeToken() {
  // One report per half the interval the relay asked for, so that a client's final sets right
  // after a periodic report still pass.
  const auto now = std::chrono::steady_clock::now();
  const double perToken = std::chrono::duration<double>(settings_.interval).count() / 2;
  tokens_ = std::min(
      kRateBurst,
      tokens_ + std::chrono::duration<double>(now - lastRefill_).count() / perToken
  );
  lastRefill_ = now;
  if (tokens_ < 1) {
    return false;
  }
  tokens_ -= 1;
  return true;
}

void ClientReportCollection::report(moxygen::Payload payload) {
  // An end-of-group marker has no payload.
  if (!payload || payload->empty()) {
    return;
  }
  if (payload->computeChainDataLength() > kMaxReportBytes) {
    oversized();
    return;
  }
  auto body = payload->to<std::string>();
  // Before the rate cap, so that a dropped report's request still applies.
  readRequest(body);
  if (publishHandle_ && !takeToken()) {
    ++rateDropped_;
    return;
  }
  sink_.clientReport(ClientReport{
      .body = std::move(body),
      .sessionId = sessionId_,
      .sessionUid = sessionUid_,
      .arrival = std::chrono::system_clock::now(),
  });
}

bool ClientReportCollection::holdPartial(size_t bytes) {
  if (partialBytes_ + bytes > kMaxPartialBytes) {
    return false;
  }
  partialBytes_ += bytes;
  return true;
}

void ClientReportCollection::oversized() {
  if (dropped_++ == 0) {
    XLOG(WARN) << "session " << sessionId_ << " sent an analytics report over " << kMaxReportBytes
               << " bytes, or held too many unfinished ones; such reports are dropped";
  }
}

folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
ClientReportCollection::beginSubgroup(
    uint64_t,
    uint64_t,
    moxygen::Priority,
    moxygen::BeginSubgroupOptions
) {
  return std::make_shared<ReportSubgroup>(shared_from_this());
}

folly::Expected<folly::Unit, moxygen::MoQPublishError> ClientReportCollection::objectStream(
    const moxygen::ObjectHeader& header,
    moxygen::Payload payload,
    bool
) {
  if (header.status == moxygen::ObjectStatus::NORMAL) {
    report(std::move(payload));
  }
  return folly::unit;
}

folly::Expected<folly::Unit, moxygen::MoQPublishError> ClientReportCollection::datagram(
    const moxygen::ObjectHeader& header,
    moxygen::Payload payload,
    bool
) {
  if (header.status == moxygen::ObjectStatus::NORMAL) {
    report(std::move(payload));
  }
  return folly::unit;
}

folly::Expected<folly::Unit, moxygen::MoQPublishError>
ClientReportCollection::publishDone(moxygen::PublishDone done) {
  if (publishHandle_ && done.requestID == publishRequestId_) {
    // The client may PUBLISH again.
    publishHandle_.reset();
    cancelTimerCallback();
    return folly::unit;
  }
  subscribeEnded_ = true;
  handle_.reset();
  return folly::unit;
}

} // namespace openmoq::moqx::analytics
