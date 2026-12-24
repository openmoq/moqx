/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include <folly/coro/Task.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQSession.h>
#include <moxygen/Publisher.h>

#include "analytics/AnalyticsSink.h"

namespace openmoq::moqx::analytics {

// Collects one client session's reports: SUBSCRIBEs to the client's `.session/analytics` and
// hands each object to the sink unread. A client that refuses or ends the subscription is not
// asked again. Every call runs on the session's executor.
//
// Shared because the session holds it as the subscription's consumer.
class ClientReportCollection : public moxygen::TrackConsumer,
                               public std::enable_shared_from_this<ClientReportCollection> {
public:
  // A larger object is dropped and counted.
  static constexpr size_t kMaxReportBytes = 256 * 1024;

  // The sink must outlive the session.
  ClientReportCollection(AnalyticsSink& sink, uint64_t sessionId, uint64_t sessionUid)
      : sink_(sink), sessionId_(sessionId), sessionUid_(sessionUid) {}

  // Sends the SUBSCRIBE from the session's executor, after the caller returns.
  void start(std::shared_ptr<moxygen::MoQSession> session);
  // Ends the subscription, so that it does not hold a draining session open.
  void stop();

  // The client accepted the SUBSCRIBE and has not ended it.
  bool active() const { return handle_ != nullptr; }

  uint64_t dropped() const { return dropped_; }

  // One whole object.
  void report(moxygen::Payload payload);
  void oversized();

  // The most bytes of unfinished objects that the session's streams hold together.
  static constexpr size_t kMaxPartialBytes = 4 * kMaxReportBytes;
  // Counts bytes of an unfinished object. False when the session is over kMaxPartialBytes.
  bool holdPartial(size_t bytes);
  void releasePartial(size_t bytes) { partialBytes_ -= bytes; }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> setTrackAlias(moxygen::TrackAlias
  ) override {
    return folly::unit;
  }
  folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
  beginSubgroup(uint64_t, uint64_t, moxygen::Priority, moxygen::BeginSubgroupOptions) override;
  folly::Expected<folly::SemiFuture<folly::Unit>, moxygen::MoQPublishError>
  awaitStreamCredit() override {
    return folly::makeSemiFuture();
  }
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  objectStream(const moxygen::ObjectHeader& header, moxygen::Payload payload, bool) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  datagram(const moxygen::ObjectHeader& header, moxygen::Payload payload, bool) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError> publishDone(moxygen::PublishDone) override;

private:
  folly::coro::Task<void> subscribe(std::shared_ptr<moxygen::MoQSession> session);

  AnalyticsSink& sink_;
  const uint64_t sessionId_;
  const uint64_t sessionUid_;
  // Holds the session, so stop() and publishDone() release it.
  std::shared_ptr<moxygen::SubscriptionHandle> handle_;
  bool stopped_{false};
  uint64_t dropped_{0};
  size_t partialBytes_{0};
};

} // namespace openmoq::moqx::analytics
