/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayTestFixture.h"

#include <folly/coro/Invoke.h>

#include <atomic>
#include <mutex>

#include <folly/system/ThreadId.h>

#include "logging/access/AccessLog.h"
#include "logging/access/AccessLogFilters.h"
#include "logging/access/AccessLogTemplate.h"
#include "logging/access/MoQSessionAccessLog.h"

namespace openmoq::moqx::test {

namespace {

using logging::AccessLogDir;
using logging::AccessLogEvent;
using logging::AccessLogRecord;
using logging::AccessLogSessionContext;

// Takes every record. Sessions on different executors write to it.
class CapturingLog : public logging::AccessLog {
public:
  logging::AccessLogSessionGate
  gateSession(std::string_view, std::string_view, std::string_view) const override {
    return {.matched = 1, .sampled = true};
  }
  logging::AccessLogSinkMask
  eventMask(const logging::AccessLogSessionGate&, AccessLogEvent, bool) const override {
    return 1;
  }
  void submit(std::unique_ptr<AccessLogRecord> record, logging::AccessLogSinkMask) override {
    std::lock_guard lock(mutex_);
    records_.push_back(*record);
  }
  std::chrono::milliseconds periodicInterval(const logging::AccessLogSessionGate&) const override {
    return std::chrono::milliseconds(0);
  }

  std::vector<AccessLogRecord> lines(AccessLogEvent event) const {
    std::lock_guard lock(mutex_);
    std::vector<AccessLogRecord> out;
    for (const auto& record : records_) {
      if (record.event == event) {
        out.push_back(record);
      }
    }
    return out;
  }

  std::vector<AccessLogRecord> lines(AccessLogEvent event, AccessLogDir dir) const {
    std::lock_guard lock(mutex_);
    std::vector<AccessLogRecord> out;
    for (const auto& record : records_) {
      if (record.event == event && record.dir == dir) {
        out.push_back(record);
      }
    }
    return out;
  }

private:
  mutable std::mutex mutex_;
  std::vector<AccessLogRecord> records_;
};

std::shared_ptr<AccessLogSessionContext> makeContext(
    const std::shared_ptr<logging::AccessLog>& log,
    const std::shared_ptr<MockMoQSession>& session
) {
  auto context = std::make_shared<AccessLogSessionContext>(log, logging::AccessLogOpenedBy::Peer);
  context->setup(
      logging::accessLogSource(session),
      logging::accessLogSetup(*session, "live", "participant")
  );
  return context;
}

void answerUpstreamSubscribe(MockMoQSession& session) {
  SubscribeOk ok;
  ok.requestID = RequestID(1);
  ok.trackAlias = TrackAlias(1);
  ok.expires = std::chrono::milliseconds(0);
  ok.groupOrder = GroupOrder::OldestFirst;
  ok.largest = AbsoluteLocation{5, 0};
  EXPECT_CALL(session, subscribe(_, _)).WillOnce([ok](const auto&, auto) {
    return folly::coro::makeTask<Publisher::SubscribeResult>(
        folly::Expected<std::shared_ptr<SubscriptionHandle>, SubscribeError>(
            std::make_shared<NiceMock<MockSubscriptionHandle>>(ok)
        )
    );
  });
}

void acceptFill(MockTrackConsumer& consumer, RequestID requestID) {
  auto fill = std::make_shared<NiceMock<MockFetchConsumer>>();
  ON_CALL(*fill, endOfFetch())
      .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
  EXPECT_CALL(consumer, beginFill(requestID))
      .WillOnce(Return(
          folly::makeExpected<MoQPublishError>(std::shared_ptr<FetchConsumer>(std::move(fill)))
      ));
}

SubscribeRequest subscribeWithFill(RequestID requestID) {
  SubscribeRequest sub;
  sub.fullTrackName = kTestTrackName;
  sub.requestID = requestID;
  sub.filter = LocationFilter::nextObject();
  sub.fill = FillParameters{};
  sub.fill->locationFilter = LocationFilter::absoluteStart({3, 0});
  return sub;
}

} // namespace

// A session's records carry the OS thread ID of the thread that set up its log.
TEST_P(MoQRelayTest, SessionRecordsCarryTheSetupThreadId) {
  auto log = std::make_shared<CapturingLog>();
  auto session = createMockSession();
  auto context = makeContext(log, session);
  context->write(AccessLogEvent::SETUP, false, [](AccessLogRecord&) {});

  auto setups = log->lines(AccessLogEvent::SETUP);
  ASSERT_EQ(setups.size(), 1u);
  ASSERT_NE(setups[0].session, nullptr);
  EXPECT_EQ(setups[0].session->tid, folly::getOSThreadID());
  auto tmpl = logging::AccessLogTemplate::parse("$event $tid");
  ASSERT_TRUE(tmpl.hasValue());
  logging::AccessLogRelayInfo relayInfo;
  std::string out;
  tmpl->render(setups[0], logging::AccessLogRenderContext{relayInfo}, out);
  EXPECT_EQ(out, "SETUP " + std::to_string(folly::getOSThreadID()));

  removeSession(session);
  driveIfMultiThread();
}

// The relay's upstream SUBSCRIBE and the FETCH for the subscriber's fill both name the
// subscriber's SUBSCRIBE. A second subscriber joins without an upstream SUBSCRIBE, and only
// its own fill names it.
TEST_P(MoQRelayTest, UpstreamRequestsNameTheSubscribeThatCausedThem) {
  auto log = std::make_shared<CapturingLog>();
  auto publisherSession = createMockSession();
  auto firstSession = createMockSession(kVersionDraft22);
  auto secondSession = createMockSession(kVersionDraft22);
  accessLogContexts_[publisherSession.get()] = makeContext(log, publisherSession);
  auto firstLog = makeContext(log, firstSession);
  auto secondLog = makeContext(log, secondSession);
  doPublishNamespace(publisherSession, kTestNamespace);
  answerUpstreamSubscribe(*publisherSession);
  EXPECT_CALL(*publisherSession, fetch(_, _))
      .Times(2)
      .WillRepeatedly([](Fetch, std::shared_ptr<FetchConsumer> consumer) {
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{5, 0}, {}}
        ));
      });

  std::shared_ptr<Publisher> relayPublisher = publisherInterface_;
  if (!relayPublisher) {
    relayPublisher = relay_;
  }
  auto subscribeLogged = [&](const std::shared_ptr<MockMoQSession>& session,
                             std::shared_ptr<AccessLogSessionContext> context,
                             RequestID requestID) {
    auto consumer = createMockConsumer();
    acceptFill(*consumer, requestID);
    auto rx = logging::logPublisher(relayPublisher, std::move(context), AccessLogDir::Rx);
    PendingSubscribe pending;
    withSessionContext(session, [&]() {
      auto task = rx->subscribe(subscribeWithFill(requestID), consumer);
      co_withExecutor(
          folly::getKeepAliveToken(sessionExec()),
          folly::coro::co_invoke(
              [t = std::move(task), result = pending.result, done = pending.done](
              ) mutable -> folly::coro::Task<void> {
                *result = co_await folly::coro::co_awaitTry(std::move(t));
                done->store(true);
              }
          )
      ).start();
    });
    ASSERT_TRUE(driveUntil([&] { return pending.ready(); }));
    getOrCreateMockState(session)->subscribeHandles.push_back(pending.handle());
  };

  subscribeLogged(firstSession, firstLog, RequestID(1));
  subscribeLogged(secondSession, secondLog, RequestID(2));
  ASSERT_TRUE(driveUntil([&] {
    return log->lines(AccessLogEvent::FETCH, AccessLogDir::Tx).size() == 2;
  }));

  auto subscribes = log->lines(AccessLogEvent::SUBSCRIBE, AccessLogDir::Tx);
  ASSERT_EQ(subscribes.size(), 1u);
  EXPECT_EQ(subscribes[0].parentSession, firstLog->sessionId());
  EXPECT_EQ(subscribes[0].parentRequestID, 1);
  auto fetches = log->lines(AccessLogEvent::FETCH, AccessLogDir::Tx);
  std::set<std::pair<std::optional<uint64_t>, std::optional<uint64_t>>> fetchParents;
  for (const auto& fetch : fetches) {
    fetchParents.emplace(fetch.parentSession, fetch.parentRequestID);
  }
  EXPECT_EQ(
      fetchParents,
      (std::set<std::pair<std::optional<uint64_t>, std::optional<uint64_t>>>{
          {firstLog->sessionId(), 1},
          {secondLog->sessionId(), 2},
      })
  );

  removeSession(publisherSession);
  removeSession(firstSession);
  removeSession(secondSession);
  driveIfMultiThread();
}

// The cache misses the first FETCH and sends it upstream. It answers the second from the
// cached object at {2, 0} and fetches the groups before it upstream after the reply.
TEST_P(MoQRelayTest, CacheFetchesUpstreamNameTheFetchThatCausedThem) {
  resetRelay(config::CacheConfig{.maxCachedTracks = 10});
  auto log = std::make_shared<CapturingLog>();
  auto publisherSession = createMockSession();
  auto fetchSession = createMockSession();
  accessLogContexts_[publisherSession.get()] = makeContext(log, publisherSession);
  auto fetchLog = makeContext(log, fetchSession);
  doPublishNamespace(publisherSession, kTestNamespace);
  int upstreamFetches = 0;
  EXPECT_CALL(*publisherSession, fetch(_, _))
      .Times(2)
      .WillRepeatedly([&upstreamFetches](Fetch, std::shared_ptr<FetchConsumer> consumer) {
        if (upstreamFetches++ == 0) {
          EXPECT_TRUE(consumer->object(2, 0, 0, folly::IOBuf::copyBuffer("a")).hasValue());
        }
        consumer->endOfFetch();
        return folly::coro::makeTask<Publisher::FetchResult>(std::make_shared<MockFetchHandle>(
            FetchOk{RequestID(0), GroupOrder::OldestFirst, 0, AbsoluteLocation{2, 1}, {}}
        ));
      });

  std::shared_ptr<Publisher> relayPublisher = publisherInterface_;
  if (!relayPublisher) {
    relayPublisher = relay_;
  }
  auto rx = logging::logPublisher(relayPublisher, fetchLog, AccessLogDir::Rx);
  std::vector<std::shared_ptr<Publisher::FetchHandle>> handles;
  auto fetchLogged = [&](RequestID requestID, AbsoluteLocation start) {
    auto consumer = std::make_shared<NiceMock<MockFetchConsumer>>();
    ON_CALL(*consumer, object(_, _, _, _, _, _, _))
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    ON_CALL(*consumer, endOfFetch())
        .WillByDefault(Return(folly::makeExpected<MoQPublishError>(folly::unit)));
    withSessionContext(fetchSession, [&]() {
      auto result = folly::coro::blockingWait(
          rx->fetch(Fetch(requestID, kTestTrackName, start, AbsoluteLocation{2, 1}), consumer),
          exec_.get()
      );
      ASSERT_TRUE(result.hasValue());
      handles.push_back(std::move(result.value()));
    });
  };
  fetchLogged(RequestID(1), AbsoluteLocation{2, 0});
  fetchLogged(RequestID(3), AbsoluteLocation{0, 0});
  ASSERT_TRUE(driveUntil([&] {
    return log->lines(AccessLogEvent::FETCH, AccessLogDir::Tx).size() == 2;
  }));

  std::set<std::pair<std::optional<uint64_t>, std::optional<uint64_t>>> parents;
  for (const auto& fetch : log->lines(AccessLogEvent::FETCH, AccessLogDir::Tx)) {
    parents.emplace(fetch.parentSession, fetch.parentRequestID);
  }
  EXPECT_EQ(
      parents,
      (std::set<std::pair<std::optional<uint64_t>, std::optional<uint64_t>>>{
          {fetchLog->sessionId(), 1},
          {fetchLog->sessionId(), 3},
      })
  );

  handles.clear();
  removeSession(publisherSession);
  removeSession(fetchSession);
  driveIfMultiThread();
}

// Each PUBLISH that the relay forwards to a SUBSCRIBE_NAMESPACE subscriber names the
// publisher's PUBLISH.
TEST_P(MoQRelayTest, AForwardedPublishNamesThePublishThatCausedIt) {
  auto log = std::make_shared<CapturingLog>();
  auto subscriberSession = createMockSession();
  auto publisherSession = createMockSession();
  accessLogContexts_[subscriberSession.get()] = makeContext(log, subscriberSession);
  auto publisherLog = makeContext(log, publisherSession);
  setupPublishSucceeds(subscriberSession);
  doSubscribeNamespace(subscriberSession, kTestNamespace);

  std::shared_ptr<Subscriber> relaySubscriber = subscriberInterface_;
  if (!relaySubscriber) {
    relaySubscriber = relay_;
  }
  auto rx = logging::logSubscriber(relaySubscriber, publisherLog, AccessLogDir::Rx);
  PublishRequest pub;
  pub.fullTrackName = kTestTrackName;
  pub.requestID = RequestID(3);
  // The publish consumer takes calls, including the cleanup's PUBLISH_DONE, only after the reply.
  auto replied = std::make_shared<std::atomic<bool>>(false);
  withSessionContext(publisherSession, [&]() {
    auto res = rx->publish(std::move(pub), createMockSubscriptionHandle());
    ASSERT_TRUE(res.hasValue());
    getOrCreateMockState(publisherSession)->publishConsumers.push_back(res->consumer);
    co_withExecutor(
        sessionExec(),
        folly::coro::co_invoke(
            [reply = std::move(res->reply), replied]() mutable -> folly::coro::Task<void> {
              co_await std::move(reply);
              *replied = true;
            }
        )
    ).start();
  });
  ASSERT_TRUE(driveUntil([&] {
    return *replied && !log->lines(AccessLogEvent::PUBLISH, AccessLogDir::Tx).empty();
  }));

  auto forwarded = log->lines(AccessLogEvent::PUBLISH, AccessLogDir::Tx);
  ASSERT_EQ(forwarded.size(), 1u);
  EXPECT_EQ(forwarded[0].parentSession, publisherLog->sessionId());
  EXPECT_EQ(forwarded[0].parentRequestID, 3);

  removeSession(subscriberSession);
  removeSession(publisherSession);
  driveIfMultiThread();
}

} // namespace openmoq::moqx::test
