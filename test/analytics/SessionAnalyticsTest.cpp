/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayContext.h"
#include "MoqxRelaySession.h"
#include "analytics/AnalyticsSink.h"
#include "analytics/SessionTrackFilter.h"
#include "relay/NullConsumers.h"

#include <chrono>
#include <functional>
#include <thread>

#include <folly/coro/BlockingWait.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GTest.h>
#include <moxygen/MoQRelaySession.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/openmoq/extensions/MoQClusterExtension.h>
#include <proxygen/lib/http/webtransport/test/FakeSharedWebTransport.h>

using namespace moxygen;
using namespace openmoq::moqx;

namespace {

constexpr std::string_view kListener = "main";

class RecordingSink : public analytics::AnalyticsSink {
public:
  void clientReport(analytics::ClientReport report) override {
    reports.push_back(std::move(report));
  }

  std::vector<analytics::ClientReport> reports;
};

class RecordingHandle : public SubscriptionHandle {
public:
  explicit RecordingHandle(SubscribeOk ok) : SubscriptionHandle(std::move(ok)) {}

  void unsubscribe(ResetStreamErrorCode) override { unsubscribed = true; }

  folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate update) override {
    RequestOk ok;
    ok.requestID = update.requestID;
    co_return ok;
  }

  bool unsubscribed{false};
};

// A client's side of `.session/analytics`: serves the relay's SUBSCRIBE, or refuses it.
class ReportingClient : public Publisher {
public:
  explicit ReportingClient(bool serve) : serve_(serve) {}

  folly::coro::Task<SubscribeResult>
  subscribe(SubscribeRequest sub, std::shared_ptr<TrackConsumer> callback) override {
    ++subscribes;
    track = sub.fullTrackName;
    if (!serve_) {
      co_return folly::makeUnexpected(
          SubscribeError{sub.requestID, SubscribeErrorCode::DOES_NOT_EXIST, "no reports"}
      );
    }
    consumer = std::move(callback);
    SubscribeOk ok;
    ok.requestID = sub.requestID;
    ok.trackAlias = TrackAlias(sub.requestID.value);
    ok.groupOrder = GroupOrder::OldestFirst;
    handle = std::make_shared<RecordingHandle>(std::move(ok));
    co_return std::static_pointer_cast<SubscriptionHandle>(handle);
  }

  int subscribes{0};
  FullTrackName track;
  std::shared_ptr<TrackConsumer> consumer;
  std::shared_ptr<RecordingHandle> handle;

private:
  bool serve_;
};

// Runs SETUP through the context, as a moqx listener does.
class ContextSetupCallback : public MoQSession::ServerSetupCallback {
public:
  explicit ContextSetupCallback(MoqxRelayContext& context) : context_(context) {}

  folly::Try<Setup> onClientSetup(Setup, const std::shared_ptr<MoQSession>&) override {
    Setup setup;
    // Draft 16 counts requests against this limit.
    setup.params.insertParam(
        SetupParameter(folly::to_underlying(SetupKey::MAX_REQUEST_ID), uint64_t(100))
    );
    return folly::Try<Setup>(std::move(setup));
  }
  folly::Expected<folly::Unit, SessionCloseErrorCode>
  validateAuthority(const Setup& setup, uint64_t version, std::shared_ptr<MoQSession> session)
      override {
    return context_.validateAuthority(context_.listenerMatcher(kListener), setup, version, session);
  }

private:
  MoqxRelayContext& context_;
};

class SessionAnalyticsTest : public ::testing::TestWithParam<uint64_t> {
protected:
  SessionAnalyticsTest()
      : context_(
            {{"svc",
              config::ServiceConfig{
                  .match = {config::ServiceConfig::MatchEntry{
                      .authority = config::ServiceConfig::MatchEntry::AnyAuthority{},
                      .path = config::ServiceConfig::MatchEntry::PrefixPath{"/"},
                  }},
                  .listeners = {std::string(kListener)},
                  .cache = {100, 3},
              }}},
            "test-relay"
        ),
        callback_(context_), exec_(std::make_shared<MoQFollyExecutorImpl>(&evb_)) {
    std::tie(clientWt_, serverWt_) =
        proxygen::test::FakeSharedWebTransport::makeSharedWebTransport();
    clientWt_->setDeliveryExecutor(&evb_);
    serverWt_->setDeliveryExecutor(&evb_);
    client_ = std::make_shared<MoQRelaySession>(
        folly::MaybeManagedPtr<proxygen::WebTransport>(clientWt_.get()),
        GetParam(),
        exec_
    );
    serverWt_->setPeerHandler(client_.get());
    server_ = std::make_shared<MoqxRelaySession>(
        std::string(kListener),
        folly::MaybeManagedPtr<proxygen::WebTransport>(serverWt_.get()),
        GetParam(),
        callback_,
        exec_
    );
    clientWt_->setPeerHandler(server_.get());
  }

  ~SessionAnalyticsTest() override {
    context_.onSessionEnd(server_);
    client_->close(SessionCloseErrorCode::NO_ERROR);
    server_->close(SessionCloseErrorCode::NO_ERROR);
    evb_.loopOnce(EVLOOP_NONBLOCK);
  }

  // The client serves or refuses the relay's SUBSCRIBE, then both ends run SETUP.
  void connect(bool clientServes, moxygen::Setup clientSetup = {}) {
    reporter_ = std::make_shared<ReportingClient>(clientServes);
    client_->setPublishHandler(reporter_);
    context_.onNewSession(context_.listenerMatcher(kListener), server_);
    client_->start();
    server_->start();
    if (useUniControlStreams(client_->getNegotiatedVersion())) {
      EXPECT_TRUE(server_->sendSetup(moxygen::Setup{}).hasValue());
    }
    folly::coro::blockingWait(client_->setup(std::move(clientSetup)), &evb_);
  }

  bool loopUntil(const std::function<bool()>& done) {
    for (int i = 0; i < 2000; ++i) {
      if (done()) {
        return true;
      }
      evb_.loopOnce(EVLOOP_NONBLOCK);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
  }

  // Lets a request that should not happen have its chance.
  void settle() {
    for (int i = 0; i < 50; ++i) {
      evb_.loopOnce(EVLOOP_NONBLOCK);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  bool requestStreams() const { return getDraftMajorVersion(GetParam()) >= 18; }

  folly::EventBase evb_;
  MoqxRelayContext context_;
  ContextSetupCallback callback_;
  std::shared_ptr<MoQExecutor> exec_;
  std::unique_ptr<proxygen::test::FakeSharedWebTransport> clientWt_;
  std::unique_ptr<proxygen::test::FakeSharedWebTransport> serverWt_;
  std::shared_ptr<MoQRelaySession> client_;
  std::shared_ptr<MoqxRelaySession> server_;
  std::shared_ptr<ReportingClient> reporter_;
  RecordingSink sink_;
};

TEST_P(SessionAnalyticsTest, TheRelayCollectsAClientsReports) {
  context_.setClientReportSink(&sink_);
  connect(/*clientServes=*/true);
  if (!requestStreams()) {
    settle();
    EXPECT_EQ(reporter_->subscribes, 0);
    return;
  }
  ASSERT_TRUE(loopUntil([&] { return reporter_->consumer != nullptr; }));
  EXPECT_EQ(reporter_->track, analytics::sessionAnalyticsTrack());

  auto stream = reporter_->consumer->beginSubgroup(1797800000000, 0, kDefaultPriority, {});
  ASSERT_TRUE(stream.hasValue());
  EXPECT_TRUE(
      (*stream)->object(0, folly::IOBuf::copyBuffer("{\"sequence\":0}"), {}, false).hasValue()
  );
  EXPECT_TRUE(
      (*stream)->object(1, folly::IOBuf::copyBuffer("{\"sequence\":1}"), {}, false).hasValue()
  );
  ASSERT_TRUE(loopUntil([&] { return sink_.reports.size() == 2; }));

  EXPECT_EQ(sink_.reports[0].body, "{\"sequence\":0}");
  EXPECT_EQ(sink_.reports[1].body, "{\"sequence\":1}");
  EXPECT_EQ(sink_.reports[0].sessionId, server_->sessionId().value);
  EXPECT_EQ(sink_.reports[0].sessionUid, server_->mlogSessionId());
}

TEST_P(SessionAnalyticsTest, WithoutASinkNoClientIsAsked) {
  connect(/*clientServes=*/true);
  settle();
  EXPECT_EQ(reporter_->subscribes, 0);
}

TEST_P(SessionAnalyticsTest, AClientThatRefusesIsAskedOnce) {
  context_.setClientReportSink(&sink_);
  connect(/*clientServes=*/false);
  if (requestStreams()) {
    ASSERT_TRUE(loopUntil([&] { return reporter_->subscribes == 1; }));
  }
  settle();
  EXPECT_EQ(reporter_->subscribes, requestStreams() ? 1 : 0);
  EXPECT_TRUE(sink_.reports.empty());
}

TEST_P(SessionAnalyticsTest, ARelayPeerIsNotAsked) {
  ASSERT_TRUE(context_.getRelayHopID().has_value());
  context_.setClientReportSink(&sink_);
  moxygen::Setup setup;
  setup.params.insertParam(SetupParameter(MoQClusterExtension::kHopIdOption, uint64_t(7)));
  connect(/*clientServes=*/true, std::move(setup));
  settle();
  EXPECT_EQ(reporter_->subscribes, 0);
}

TEST_P(SessionAnalyticsTest, AGoawayEndsTheCollection) {
  if (!requestStreams()) {
    GTEST_SKIP() << "draft 16 has no session-level tracks";
  }
  context_.setClientReportSink(&sink_);
  connect(/*clientServes=*/true);
  ASSERT_TRUE(loopUntil([&] { return reporter_->handle != nullptr; }));

  server_->goaway(Goaway{});
  EXPECT_TRUE(loopUntil([&] { return reporter_->handle->unsubscribed; }));
}

TEST_P(SessionAnalyticsTest, AClientsRequestsForSessionTracksAreRefused) {
  connect(/*clientServes=*/true);
  for (const auto* name : {"analytics", "other"}) {
    FullTrackName track{TrackNamespace(std::vector<std::string>{".session"}), name};
    auto subscribed = folly::coro::blockingWait(
        client_->subscribe(SubscribeRequest::make(track), std::make_shared<NullTrackConsumer>()),
        &evb_
    );
    ASSERT_TRUE(subscribed.hasError()) << name;
    EXPECT_EQ(subscribed.error().errorCode, SubscribeErrorCode::DOES_NOT_EXIST) << name;

    auto status = folly::coro::blockingWait(client_->trackStatus(TrackStatus::make(track)), &evb_);
    ASSERT_TRUE(status.hasError()) << name;
    EXPECT_EQ(status.error().errorCode, TrackStatusErrorCode::DOES_NOT_EXIST) << name;
  }
}

INSTANTIATE_TEST_SUITE_P(
    Drafts,
    SessionAnalyticsTest,
    ::testing::Values(kVersionDraft16, kVersionDraft18, kVersionDraft22),
    [](const auto& info) { return "d" + std::to_string(getDraftMajorVersion(info.param)); }
);

// A relay behind the filters that counts what reaches it.
class CountingRelay : public Publisher, public Subscriber {
public:
  folly::coro::Task<FetchResult> fetch(Fetch fetch, std::shared_ptr<FetchConsumer>) override {
    ++requests;
    co_return folly::makeUnexpected(
        FetchError{fetch.requestID, FetchErrorCode::INTERNAL_ERROR, "counted"}
    );
  }
  PublishResult publish(PublishRequest pub, std::shared_ptr<moxygen::SubscriptionHandle>) override {
    ++requests;
    return folly::makeUnexpected(
        PublishError{pub.requestID, PublishErrorCode::INTERNAL_ERROR, "counted"}
    );
  }
  folly::coro::Task<PublishNamespaceResult>
  publishNamespace(PublishNamespace pubNs, std::shared_ptr<PublishNamespaceCallback>) override {
    ++requests;
    co_return folly::makeUnexpected(
        PublishNamespaceError{pubNs.requestID, PublishNamespaceErrorCode::INTERNAL_ERROR, "counted"}
    );
  }
  folly::coro::Task<SubscribeNamespaceResult>
  subscribeNamespace(SubscribeNamespace subNs, std::shared_ptr<NamespacePublishHandle>) override {
    ++requests;
    co_return folly::makeUnexpected(SubscribeNamespaceError{
        subNs.requestID,
        SubscribeNamespaceErrorCode::INTERNAL_ERROR,
        "counted"
    });
  }
  folly::coro::Task<SubscribeTracksResult>
  subscribeTracks(SubscribeTracks subTracks, std::shared_ptr<TracksPublishHandle>) override {
    ++requests;
    co_return folly::makeUnexpected(SubscribeTracksError{
        subTracks.requestID,
        SubscribeTracksErrorCode::INTERNAL_ERROR,
        "counted"
    });
  }
  void goaway(Goaway) override {}

  int requests{0};
};

class SessionTrackFilterTest : public ::testing::Test {
protected:
  static TrackNamespace ns(std::vector<std::string> parts) {
    return TrackNamespace(std::move(parts));
  }

  std::shared_ptr<CountingRelay> relay_{std::make_shared<CountingRelay>()};
  analytics::SessionTrackPublisherFilter publisher_{relay_};
  analytics::SessionTrackSubscriberFilter subscriber_{relay_};
};

TEST_F(SessionTrackFilterTest, OnlyTheFirstNamespaceElementReservesATrack) {
  EXPECT_TRUE(analytics::inSessionNamespace(ns({".session"})));
  EXPECT_TRUE(analytics::inSessionNamespace(ns({".session", "x"})));
  EXPECT_FALSE(analytics::inSessionNamespace(ns({})));
  EXPECT_FALSE(analytics::inSessionNamespace(ns({"live", ".session"})));
  EXPECT_FALSE(analytics::inSessionNamespace(ns({".sessions"})));
}

TEST_F(SessionTrackFilterTest, APublishOfASessionTrackStopsAtTheFilter) {
  PublishRequest pub;
  pub.fullTrackName = analytics::sessionAnalyticsTrack();
  auto refused = subscriber_.publish(pub, nullptr);
  ASSERT_TRUE(refused.hasError());
  EXPECT_EQ(refused.error().errorCode, PublishErrorCode::UNINTERESTED);
  EXPECT_EQ(relay_->requests, 0);

  pub.fullTrackName = FullTrackName{ns({"live"}), "video"};
  auto passed = subscriber_.publish(pub, nullptr);
  ASSERT_TRUE(passed.hasError());
  EXPECT_EQ(passed.error().errorCode, PublishErrorCode::INTERNAL_ERROR);
  EXPECT_EQ(relay_->requests, 1);
}

TEST_F(SessionTrackFilterTest, APublishNamespaceUnderSessionStopsAtTheFilter) {
  PublishNamespace pubNs;
  pubNs.trackNamespace = ns({".session"});
  auto refused = folly::coro::blockingWait(subscriber_.publishNamespace(pubNs, nullptr));
  ASSERT_TRUE(refused.hasError());
  EXPECT_EQ(refused.error().errorCode, PublishNamespaceErrorCode::UNINTERESTED);
  EXPECT_EQ(relay_->requests, 0);

  pubNs.trackNamespace = ns({"live"});
  auto passed = folly::coro::blockingWait(subscriber_.publishNamespace(pubNs, nullptr));
  ASSERT_TRUE(passed.hasError());
  EXPECT_EQ(relay_->requests, 1);
}

TEST_F(SessionTrackFilterTest, AFetchOfASessionTrackStopsAtTheFilter) {
  Fetch fetch;
  fetch.fullTrackName = analytics::sessionAnalyticsTrack();
  auto refused = folly::coro::blockingWait(publisher_.fetch(fetch, nullptr));
  ASSERT_TRUE(refused.hasError());
  EXPECT_EQ(refused.error().errorCode, FetchErrorCode::DOES_NOT_EXIST);
  EXPECT_EQ(relay_->requests, 0);

  fetch.fullTrackName = FullTrackName{ns({"live"}), "video"};
  auto passed = folly::coro::blockingWait(publisher_.fetch(fetch, nullptr));
  ASSERT_TRUE(passed.hasError());
  EXPECT_EQ(relay_->requests, 1);
}

TEST_F(SessionTrackFilterTest, ANamespaceOrTracksSubscriptionUnderSessionStopsAtTheFilter) {
  SubscribeNamespace subNs;
  subNs.trackNamespacePrefix = ns({".session", "x"});
  auto refusedNs = folly::coro::blockingWait(publisher_.subscribeNamespace(subNs, nullptr));
  ASSERT_TRUE(refusedNs.hasError());
  EXPECT_EQ(refusedNs.error().errorCode, SubscribeNamespaceErrorCode::DOES_NOT_EXIST);
  SubscribeTracks subTracks;
  subTracks.trackNamespacePrefix = ns({".session"});
  auto refusedTracks = folly::coro::blockingWait(publisher_.subscribeTracks(subTracks, nullptr));
  ASSERT_TRUE(refusedTracks.hasError());
  EXPECT_EQ(refusedTracks.error().errorCode, SubscribeTracksErrorCode::DOES_NOT_EXIST);
  EXPECT_EQ(relay_->requests, 0);

  // The empty prefix and other prefixes pass.
  for (auto prefix : {ns({}), ns({"live"})}) {
    subNs.trackNamespacePrefix = prefix;
    subTracks.trackNamespacePrefix = prefix;
    EXPECT_TRUE(folly::coro::blockingWait(publisher_.subscribeNamespace(subNs, nullptr)).hasError()
    );
    EXPECT_TRUE(folly::coro::blockingWait(publisher_.subscribeTracks(subTracks, nullptr)).hasError()
    );
  }
  EXPECT_EQ(relay_->requests, 4);
}

} // namespace
