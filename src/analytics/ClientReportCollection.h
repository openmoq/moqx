/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <folly/coro/Task.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQSession.h>
#include <moxygen/Publisher.h>
#include <moxygen/Subscriber.h>
#include <moxygen/events/MoQExecutor.h>
#include <quic/common/events/QuicTimer.h>

#include "analytics/AnalyticsSink.h"

namespace openmoq::moqx::analytics {

struct ClientReportSettings {
  enum class Mode {
    // The relay SUBSCRIBEs to the client's track.
    Subscribe,
    // The client PUBLISHes the track, asked by the request in the relay's reports.
    Publish,
    // As Publish, with a SUBSCRIBE to a client that has not PUBLISHed after two intervals.
    PublishThenSubscribe,
  };
  Mode mode{Mode::Subscribe};
  // The interval the relay asks clients to report at.
  std::chrono::milliseconds interval{2000};
  // The sets the relay asks for in the Publish modes.
  std::vector<std::string> sets;

  bool takesPublish() const { return mode != Mode::Subscribe; }
};

// The `reportRequest` that the relay's reports carry in the Publish modes.
std::string publishRequestJson(const ClientReportSettings& settings);

// Collects one client session's reports from its `.session/analytics`, by the relay's SUBSCRIBE or
// by the client's PUBLISH, never both, and hands each object to the sink. Of a report it reads
// only the `reportRequest`. Every call runs on the session's executor.
//
// Shared because the session holds it as the track's consumer.
class ClientReportCollection : public moxygen::TrackConsumer,
                               public std::enable_shared_from_this<ClientReportCollection>,
                               private quic::QuicTimerCallback {
public:
  // A larger object is dropped and counted.
  static constexpr size_t kMaxReportBytes = 256 * 1024;
  // On a PUBLISH, the reports taken back to back before the rate cap applies.
  static constexpr double kRateBurst = 4;
  // After GOAWAY, how long at most the client has to end its PUBLISH.
  static constexpr std::chrono::milliseconds kMaxDrainGrace{2000};

  // The sink and the settings must outlive the session.
  ClientReportCollection(
      AnalyticsSink& sink,
      const ClientReportSettings& settings,
      uint64_t sessionId,
      uint64_t sessionUid
  )
      : sink_(sink), settings_(settings), sessionId_(sessionId), sessionUid_(sessionUid),
        tokens_(kRateBurst) {}
  ~ClientReportCollection() override { cancelTimerCallback(); }

  // Begins the mode's collection from the session's executor, after the caller returns. The
  // session must call stop() before it is destroyed.
  void start(moxygen::MoQSession& session);
  // The client's PUBLISH of the track. One at a time.
  moxygen::Subscriber::PublishResult
  published(moxygen::PublishRequest pub, std::shared_ptr<moxygen::SubscriptionHandle> handle);
  // The relay sent GOAWAY: ends its SUBSCRIBE, and gives the client one interval, at most
  // kMaxDrainGrace, to end its PUBLISH before the relay does.
  void drain();
  void stop();

  // The `reportRequest` for the relay's next report to this client; empty for none.
  std::string_view relayRequest() const;
  // The interval the client asked the relay to report at, when it asked.
  std::optional<std::chrono::milliseconds> clientInterval() const { return clientInterval_; }

  // Reports dropped over the size cap, and over the rate cap.
  uint64_t dropped() const { return dropped_; }
  uint64_t rateDropped() const { return rateDropped_; }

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
  folly::coro::Task<void> resume(std::shared_ptr<moxygen::SubscriptionHandle> handle);
  void timeoutExpired() noexcept override;
  void callbackCanceled() noexcept override {}
  void readRequest(std::string_view body);
  // False when the rate cap drops the report.
  bool takeToken();

  AnalyticsSink& sink_;
  const ClientReportSettings& settings_;
  const uint64_t sessionId_;
  const uint64_t sessionUid_;
  // Set by start(), cleared by stop().
  moxygen::MoQSession* session_{nullptr};
  // The relay's SUBSCRIBE, once accepted. Holds the session, so stop() and publishDone() release
  // it.
  std::shared_ptr<moxygen::SubscriptionHandle> handle_;
  // The client's PUBLISH. Holds the session too.
  std::shared_ptr<moxygen::SubscriptionHandle> publishHandle_;
  moxygen::RequestID publishRequestId_;
  std::string publishRequest_;
  std::string subscribeRequest_;
  std::optional<std::chrono::milliseconds> clientInterval_;
  bool subscribing_{false};
  // The client refused or ended the relay's SUBSCRIBE: it is not asked again.
  bool subscribeEnded_{false};
  bool draining_{false};
  bool stopped_{false};
  bool invalidRequestLogged_{false};
  double tokens_;
  std::chrono::steady_clock::time_point lastRefill_;
  uint64_t dropped_{0};
  uint64_t rateDropped_{0};
  size_t partialBytes_{0};
};

} // namespace openmoq::moqx::analytics
