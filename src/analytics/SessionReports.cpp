/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/SessionReports.h"

#include <algorithm>
#include <cctype>

#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/io/IOBuf.h>
#include <moxygen/MoQTrackStats.h>
#include <quic/common/events/QuicTimer.h>

#include "SessionUidExtension.h"
#include "analytics/ClientReportCollection.h"

namespace openmoq::moqx::analytics {

namespace {

// The lowest, so that reports go after media.
constexpr moxygen::Priority kReportPriority = 255;

uint64_t nowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch()
  )
                      .count());
}

} // namespace

std::string makeReporterId(std::string_view relayId) {
  std::string id(relayId);
  for (auto& c : id) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '-') {
      c = '_';
    }
  }
  return fmt::format("{}.{:08x}", id, folly::Random::rand32());
}

// One SUBSCRIBE to the track: the client's handle, and the timer that sends its reports.
class ReportSubscription : public moxygen::SubscriptionHandle, private quic::QuicTimerCallback {
public:
  ReportSubscription(
      moxygen::SubscribeOk ok,
      bool forward,
      std::shared_ptr<moxygen::TrackConsumer> consumer,
      const SessionReportSettings& settings,
      moxygen::MoQExecutor* exec,
      uint64_t sessionId,
      uint64_t sessionUid,
      std::shared_ptr<ClientReportCollection> collection
  )
      : moxygen::SubscriptionHandle(std::move(ok)), consumer_(std::move(consumer)),
        settings_(settings), exec_(exec), sessionId_(sessionId), sessionUid_(sessionUid),
        collection_(std::move(collection)), paused_(!forward) {}

  ~ReportSubscription() override { cancelTimerCallback(); }

  // The first report goes once the SUBSCRIBE is answered.
  void start() { exec_->scheduleTimeout(this, std::chrono::milliseconds(0)); }

  bool ended() const { return ended_; }

  void unsubscribe(moxygen::ResetStreamErrorCode) override { end(); }

  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    if (update.forward) {
      const bool paused = !*update.forward;
      // A resumed subscription starts a new group.
      if (paused && !paused_) {
        closeGroup();
      }
      paused_ = paused;
    }
    moxygen::RequestOk ok;
    ok.requestID = update.requestID;
    return folly::coro::makeTask<RequestUpdateResult>(std::move(ok));
  }

  void finish() {
    if (ended_) {
      return;
    }
    sendReport("draining");
    closeGroup();
    consumer_->publishDone(moxygen::PublishDone{
        subscribeOk().requestID,
        moxygen::PublishDoneStatusCode::GOING_AWAY,
        streams_,
        "the relay is going away"
    });
    end();
  }

private:
  void timeoutExpired() noexcept override {
    if (ended_) {
      return;
    }
    sendReport("established");
    // The second report comes within one interval, which spreads the sessions that subscribed
    // together; the rest are one interval apart.
    // A client may ask for a longer interval, never a shorter one.
    auto asked = settings_.interval;
    if (collection_) {
      asked = std::max(asked, collection_->clientInterval().value_or(asked));
    }
    const auto interval = uint32_t(asked.count());
    const auto delay = std::exchange(spread_, false) ? folly::Random::rand32(interval) : interval;
    exec_->scheduleTimeout(this, std::chrono::milliseconds(delay));
  }

  void callbackCanceled() noexcept override {}

  void sendReport(std::string_view state) {
    if (paused_ || !consumer_) {
      return;
    }
    // One unsent report at a time: a client that is not reading gets no backlog.
    if (auto stats = moxygen::trackStatsOf(*consumer_);
        stats && stats->bytesWaitingForCredit() > 0) {
      return;
    }
    const uint64_t now = nowMs();
    std::string request;
    if (collection_) {
      if (const auto asked = collection_->relayRequest(); !asked.empty()) {
        request = fmt::format(R"(,"reportRequest":{})", asked);
      }
    }
    auto body = fmt::format(
        R"({{"version":"draft-00","reporter":{{"id":"{}","relay":true}},"generatedAt":{},)"
        R"("sequence":{},"sets":[{{"type":"session","id":"session:{}","timestamp":{},)"
        R"("state":"{}","sessionUid":"{}"}}]{}}})",
        settings_.reporterId,
        now,
        sequence_++,
        sessionId_,
        now,
        state,
        sessionUidText(sessionUid_),
        request
    );
    if (!stream_) {
      // The group ID is the time of its first report.
      const uint64_t group = std::max(now, lastGroup_ + 1);
      auto stream = consumer_->beginSubgroup(group, 0, kReportPriority);
      if (stream.hasError()) {
        return;
      }
      stream_ = std::move(*stream);
      lastGroup_ = group;
      nextObject_ = 0;
      ++streams_;
    }
    // A failed write resets the stream, so the next report starts a new group.
    if (stream_->object(nextObject_++, folly::IOBuf::copyBuffer(body)).hasError()) {
      stream_.reset();
    }
  }

  void closeGroup() {
    if (auto stream = std::move(stream_)) {
      stream->endOfGroup(nextObject_);
    }
  }

  void end() {
    ended_ = true;
    cancelTimerCallback();
    if (auto stream = std::move(stream_)) {
      stream->reset(moxygen::ResetStreamErrorCode::CANCELLED);
    }
    consumer_.reset();
  }

  std::shared_ptr<moxygen::TrackConsumer> consumer_;
  const SessionReportSettings& settings_;
  moxygen::MoQExecutor* exec_;
  const uint64_t sessionId_;
  const uint64_t sessionUid_;
  std::shared_ptr<ClientReportCollection> collection_;
  std::shared_ptr<moxygen::SubgroupConsumer> stream_;
  uint64_t lastGroup_{0};
  uint64_t nextObject_{0};
  uint64_t streams_{0};
  uint64_t sequence_{0};
  bool paused_;
  bool spread_{true};
  bool ended_{false};
};

SessionReports::SessionReports(
    const SessionReportSettings& settings,
    moxygen::MoQExecutor* exec,
    uint64_t sessionId,
    uint64_t sessionUid,
    std::shared_ptr<ClientReportCollection> collection
)
    : settings_(settings), exec_(exec), sessionId_(sessionId), sessionUid_(sessionUid),
      collection_(std::move(collection)) {}

SessionReports::~SessionReports() = default;

moxygen::Publisher::SubscribeResult SessionReports::subscribe(
    moxygen::SubscribeRequest sub,
    std::shared_ptr<moxygen::TrackConsumer> consumer
) {
  auto refuse = [&](moxygen::SubscribeErrorCode code, const char* reason) {
    return folly::makeUnexpected(moxygen::SubscribeError{sub.requestID, code, reason});
  };
  if (draining_) {
    return refuse(moxygen::SubscribeErrorCode::GOING_AWAY, "the relay is going away");
  }
  if (subscription_ && !subscription_->ended()) {
    return refuse(
        moxygen::SubscribeErrorCode::DUPLICATE_SUBSCRIPTION,
        "the session is already subscribed"
    );
  }
  const moxygen::TrackAlias alias(sub.requestID.value);
  if (consumer->setTrackAlias(alias).hasError()) {
    return refuse(moxygen::SubscribeErrorCode::INTERNAL_ERROR, "track alias in use");
  }
  moxygen::SubscribeOk ok;
  ok.requestID = sub.requestID;
  ok.trackAlias = alias;
  ok.groupOrder = moxygen::GroupOrder::OldestFirst;
  subscription_ = std::make_shared<ReportSubscription>(
      std::move(ok),
      sub.forward,
      std::move(consumer),
      settings_,
      exec_,
      sessionId_,
      sessionUid_,
      collection_
  );
  subscription_->start();
  return std::static_pointer_cast<moxygen::SubscriptionHandle>(subscription_);
}

void SessionReports::goaway() {
  draining_ = true;
  if (auto subscription = std::move(subscription_)) {
    subscription->finish();
  }
}

void SessionReports::stop() {
  if (auto subscription = std::move(subscription_)) {
    subscription->unsubscribe(moxygen::ResetStreamErrorCode::CANCELLED);
  }
}

} // namespace openmoq::moqx::analytics
