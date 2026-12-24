/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/ClientReportCollection.h"

#include <chrono>
#include <string>

#include <folly/io/IOBufQueue.h>
#include <folly/logging/xlog.h>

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

void ClientReportCollection::start(std::shared_ptr<moxygen::MoQSession> session) {
  auto* exec = session->getExecutor();
  folly::coro::co_withExecutor(folly::getKeepAliveToken(exec), subscribe(std::move(session)))
      .start();
}

folly::coro::Task<void>
ClientReportCollection::subscribe(std::shared_ptr<moxygen::MoQSession> session) {
  auto self = shared_from_this();
  if (stopped_) {
    co_return;
  }
  auto request = moxygen::SubscribeRequest::make(
      sessionAnalyticsTrack(),
      moxygen::kDefaultPriority,
      std::nullopt,
      /*forward=*/true,
      moxygen::LocationFilter::nextObject()
  );
  auto result = co_await session->subscribe(std::move(request), self);
  if (result.hasError()) {
    XLOG(DBG1) << "session " << sessionId_ << " refused the analytics SUBSCRIBE: code="
               << folly::to_underlying(result.error().errorCode);
    stopped_ = true;
    co_return;
  }
  if (stopped_) {
    result.value()->unsubscribe();
    co_return;
  }
  handle_ = std::move(result.value());
}

void ClientReportCollection::stop() {
  stopped_ = true;
  if (auto handle = std::move(handle_)) {
    handle->unsubscribe();
  }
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
  sink_.clientReport(ClientReport{
      .body = payload->to<std::string>(),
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
ClientReportCollection::publishDone(moxygen::PublishDone) {
  stopped_ = true;
  handle_.reset();
  return folly::unit;
}

} // namespace openmoq::moqx::analytics
