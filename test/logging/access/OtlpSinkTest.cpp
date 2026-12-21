/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/OtlpSink.h"

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Timeout.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/json/json.h>
#include <gtest/gtest.h>

#include "logging/otlp/FakeOtlpCollector.h"
#include "logging/otlp/OtlpTestUtils.h"

namespace openmoq::moqx::logging {
namespace {

using namespace std::chrono_literals;

using FakeCollector = test::FakeOtlpCollector;
using test::otlpAttribute;
using test::Reply;
using test::TestPki;

std::shared_ptr<const AccessLogRelayInfo> testRelayInfo() {
  static const auto relayInfo = std::make_shared<const AccessLogRelayInfo>(AccessLogRelayInfo{
      .relayId = "edge-1",
      .host = "host-a",
      .vars = {{"region", "us-east-1"}},
  });
  return relayInfo;
}

std::unique_ptr<AccessLogRecord> request(uint64_t bytes, AccessLogStatus status) {
  auto r = std::make_unique<AccessLogRecord>();
  r->event = AccessLogEvent::SUBSCRIBE;
  r->time = std::chrono::system_clock::now();
  r->status = status;
  r->bytes = bytes;
  r->reason = "caf\xc3\xa9\\ \xff";
  return r;
}

// Runs the sink's writes on an EventBase thread, as the access log does.
class OtlpSinkTest : public ::testing::Test {
protected:
  std::unique_ptr<OtlpSink> makeSink(OtlpSinkOptions otlp = {}, size_t batchRecords = 256) {
    return makeSinkFor(collector_, std::move(otlp), batchRecords);
  }

  std::unique_ptr<OtlpSink>
  makeSinkFor(FakeCollector& collector, OtlpSinkOptions otlp, size_t batchRecords = 256) {
    if (otlp.endpoint.empty()) {
      otlp.endpoint = collector.endpoint();
    }
    AccessLogSinkOptions options;
    options.name = "otlp";
    options.batchRecords = batchRecords;
    auto sink = OtlpSink::make(std::move(options), testRelayInfo(), std::move(otlp));
    EXPECT_TRUE(sink.hasValue());
    return std::move(*sink);
  }

  AccessLogWriteStatus flush(AccessLogSink& sink) {
    return folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), sink.flush())
    );
  }

  void close(AccessLogSink& sink) {
    folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), sink.close(0)));
  }

  FakeCollector collector_;
  folly::ScopedEventBaseThread evb_;
};

TEST_F(OtlpSinkTest, RecordsArriveAsOtlpLogRecordsWithTypedAttributes) {
  auto sink = makeSink();
  sink->append(*request(1234, AccessLogStatus::Error), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& resourceLogs = requests[0]["resourceLogs"][0];
  const auto& resource = resourceLogs["resource"]["attributes"];
  EXPECT_EQ(otlpAttribute(resource, "service.instance.id")["stringValue"], "edge-1");
  EXPECT_EQ(otlpAttribute(resource, "host.name")["stringValue"], "host-a");
  EXPECT_EQ(otlpAttribute(resource, "region")["stringValue"], "us-east-1");
  const auto& logRecords = resourceLogs["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(logRecords.size(), 1u);
  const auto& rec = logRecords[0];
  EXPECT_EQ(rec["eventName"], "SUBSCRIBE");
  EXPECT_EQ(rec["severityText"], "ERROR");
  EXPECT_EQ(rec["severityNumber"], 17);
  EXPECT_TRUE(rec["timeUnixNano"].isString());
  EXPECT_EQ(otlpAttribute(rec["attributes"], "bytes")["intValue"], "1234");
  EXPECT_EQ(otlpAttribute(rec["attributes"], "seq")["intValue"], "1");
  // Free text keeps valid UTF-8 and prints other bytes as \xHH.
  EXPECT_EQ(otlpAttribute(rec["attributes"], "reason")["stringValue"], "caf\xc3\xa9\\ \\xff");
  // Relay-wide values are on the resource only.
  EXPECT_TRUE(otlpAttribute(rec["attributes"], "relay_id").isNull());
  EXPECT_TRUE(otlpAttribute(rec["attributes"], "time").isNull());
  EXPECT_EQ(resourceLogs["scopeLogs"][0]["scope"]["name"], "moqx.access");
  close(*sink);
}

TEST_F(OtlpSinkTest, ThePathWithItsQueryIsSentOnlyWhenListed) {
  auto session = std::make_shared<AccessLogSessionInfo>();
  session->path = "/moq";
  session->pathRaw = "/moq?token=secret";
  auto withPath = [&] {
    auto r = request(1, AccessLogStatus::Ok);
    r->session = session;
    return r;
  };
  auto byDefault = makeSink();
  byDefault->append(*withPath(), 0);
  flush(*byDefault);
  close(*byDefault);
  auto listed = makeSink(OtlpSinkOptions{.fields = {"path_raw"}});
  listed->append(*withPath(), 0);
  flush(*listed);
  close(*listed);

  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 2u);
  const auto& defaults =
      requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(otlpAttribute(defaults, "path")["stringValue"], "/moq");
  EXPECT_TRUE(otlpAttribute(defaults, "path_raw").isNull());
  const auto& selected =
      requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(otlpAttribute(selected, "path_raw")["stringValue"], "/moq?token=secret");
}

TEST_F(OtlpSinkTest, TheSessionUidIsSentOnlyWhenListed) {
  auto session = std::make_shared<AccessLogSessionInfo>();
  session->sessionId = 5;
  session->sessionUid = "0123456789abcdef";
  auto withUid = [&] {
    auto r = request(1, AccessLogStatus::Ok);
    r->session = session;
    return r;
  };
  auto byDefault = makeSink();
  byDefault->append(*withUid(), 0);
  flush(*byDefault);
  close(*byDefault);
  auto listed = makeSink(OtlpSinkOptions{.fields = {"session", "session_uid"}});
  listed->append(*withUid(), 0);
  flush(*listed);
  close(*listed);

  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 2u);
  const auto& defaults =
      requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(otlpAttribute(defaults, "session")["intValue"], "5");
  EXPECT_TRUE(otlpAttribute(defaults, "session_uid").isNull());
  const auto& selected =
      requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(otlpAttribute(selected, "session_uid")["stringValue"], "0123456789abcdef");
}

TEST_F(OtlpSinkTest, ARequestAndTheRequestsThatItCausedShareATrace) {
  auto downstream = std::make_shared<AccessLogSessionInfo>();
  downstream->sessionId = 17;
  auto upstream = std::make_shared<AccessLogSessionInfo>();
  upstream->sessionId = 3;
  auto line = [](std::shared_ptr<AccessLogSessionInfo> session, std::optional<uint64_t> id) {
    auto r = request(0, AccessLogStatus::Ok);
    r->session = std::move(session);
    r->requestID = id;
    return r;
  };
  auto rx = line(downstream, 4);
  auto tx = line(upstream, 12);
  tx->parentSession = 17;
  tx->parentRequestID = 4;
  auto rxEnd = line(downstream, 4);
  rxEnd->event = AccessLogEvent::UNSUBSCRIBE;
  auto unrelated = line(downstream, 6);
  auto txWithoutId = line(upstream, std::nullopt);
  txWithoutId->parentSession = 17;
  txWithoutId->parentRequestID = 4;
  auto withoutRequest = line(downstream, std::nullopt);

  auto sink = makeSink();
  for (const auto* r : {&rx, &tx, &rxEnd, &unrelated, &txWithoutId, &withoutRequest}) {
    sink->append(**r, 0);
  }
  flush(*sink);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& recs = requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(recs.size(), 6u);
  EXPECT_EQ(recs[0]["traceId"].asString().size(), 32u);
  EXPECT_EQ(recs[0]["spanId"].asString().size(), 16u);
  EXPECT_EQ(recs[1]["traceId"], recs[0]["traceId"]);
  EXPECT_NE(recs[1]["spanId"], recs[0]["spanId"]);
  EXPECT_EQ(recs[2]["spanId"], recs[0]["spanId"]);
  EXPECT_NE(recs[3]["traceId"], recs[0]["traceId"]);
  EXPECT_EQ(recs[4]["traceId"], recs[0]["traceId"]);
  EXPECT_EQ(recs[4].count("spanId"), 0u);
  EXPECT_EQ(recs[5].count("traceId"), 0u);
  close(*sink);
}

TEST_F(OtlpSinkTest, FieldsSelectTheAttributes) {
  auto sink = makeSink(OtlpSinkOptions{.fields = {"bytes"}});
  sink->append(*request(7, AccessLogStatus::Ok), 0);
  flush(*sink);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& attributes =
      requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  ASSERT_EQ(attributes.size(), 1u);
  EXPECT_EQ(attributes[0]["key"], "bytes");
  close(*sink);
}

TEST_F(OtlpSinkTest, AnUnknownFieldOrABadEndpointFails) {
  EXPECT_FALSE(OtlpSink::make(
                   {},
                   testRelayInfo(),
                   OtlpSinkOptions{.endpoint = "ftp://x/", .fields = {}}
  ).hasValue());
  EXPECT_FALSE(OtlpSink::make(
                   {},
                   testRelayInfo(),
                   OtlpSinkOptions{.endpoint = collector_.endpoint(), .fields = {"nope"}}
  )
                   .hasValue());
  EXPECT_FALSE(OtlpSink::make(
                   {},
                   testRelayInfo(),
                   OtlpSinkOptions{.endpoint = collector_.endpoint(), .fields = {"bytes", "bytes"}}
  )
                   .hasValue());
}

TEST_F(OtlpSinkTest, EachPostCarriesAtMostOneBatch) {
  auto sink = makeSink({}, /*batchRecords=*/2);
  for (int i = 0; i < 5; ++i) {
    sink->append(*request(i, AccessLogStatus::Ok), 0);
  }
  while (sink->hasPending()) {
    ASSERT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  }
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 3u);
  EXPECT_EQ(requests[0]["resourceLogs"][0]["scopeLogs"][0]["logRecords"].size(), 2u);
  EXPECT_EQ(requests[2]["resourceLogs"][0]["scopeLogs"][0]["logRecords"].size(), 1u);
  EXPECT_EQ(sink->stats().records, 5u);
  EXPECT_EQ(sink->stats().writeErrors, 0u);
  // The posts share one connection.
  EXPECT_EQ(collector_.connections(), 1u);
  close(*sink);
}

TEST_F(OtlpSinkTest, TooManyRequestsRetriesAfterRetryAfter) {
  collector_.script(Reply{.status = 429, .headers = "Retry-After: 3\r\n"});
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_TRUE(sink->hasPending());
  EXPECT_GT(sink->retryAt() - std::chrono::steady_clock::now(), 2s);
  close(*sink);
  // close() sent the record again.
  EXPECT_EQ(collector_.requests().size(), 2u);
  EXPECT_EQ(sink->stats().records, 1u);
}

TEST_F(OtlpSinkTest, ARefusedBatchIsDropped) {
  collector_.script(Reply{.status = 400});
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  sink->append(*request(2, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Failed);
  EXPECT_FALSE(sink->hasPending());
  EXPECT_EQ(sink->stats().dropped, 2u);
  EXPECT_EQ(sink->stats().writeErrors, 1u);
  close(*sink);
}

TEST_F(OtlpSinkTest, ARefusalWithATruncatedBodyIsStillDropped) {
  collector_.script(Reply{.status = 400, .body = "bad", .truncate = true});
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Failed);
  EXPECT_FALSE(sink->hasPending());
  EXPECT_EQ(sink->stats().dropped, 1u);
  close(*sink);
}

TEST_F(OtlpSinkTest, ACollectorNameThatDoesNotResolveRetries) {
  auto sink = makeSink(
      OtlpSinkOptions{.endpoint = "http://collector.invalid:4318/v1/logs", .timeout = 500ms}
  );
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  EXPECT_TRUE(sink->hasPending());
  // Every retry fails, so close() runs until its deadline.
  auto closeBy = [&]() -> folly::coro::Task<void> {
    co_await folly::coro::co_awaitTry(folly::coro::timeout(sink->close(0), 1s));
  };
  folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), closeBy()));
}

TEST_F(OtlpSinkTest, PartialSuccessCountsTheRejectedRecords) {
  collector_.script(Reply{.body = R"({"partialSuccess":{"rejectedLogRecords":"1"}})"});
  auto sink = makeSink();
  for (int i = 0; i < 3; ++i) {
    sink->append(*request(i, AccessLogStatus::Ok), 0);
  }
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  EXPECT_EQ(sink->stats().records, 2u);
  EXPECT_EQ(sink->stats().dropped, 1u);
  // The next record reports the loss.
  sink->append(*request(9, AccessLogStatus::Ok), 0);
  flush(*sink);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 2u);
  const auto& logRecords = requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(logRecords.size(), 2u);
  EXPECT_EQ(logRecords[0]["eventName"], "LOG_DROPPED");
  close(*sink);
}

TEST_F(OtlpSinkTest, AnOversizedResponseBodyIsNotParsed) {
  // Valid JSON that rejects one record, padded past the 64 KiB limit.
  collector_.script(
      Reply{.body = R"({"partialSuccess":{"rejectedLogRecords":"1"}})" + std::string(70 << 10, ' ')}
  );
  auto sink = makeSink();
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  EXPECT_EQ(sink->stats().records, 1u);
  EXPECT_EQ(sink->stats().dropped, 0u);
  close(*sink);
}

TEST_F(OtlpSinkTest, ARejectedLogDroppedRecordIsNotReplacedUntilAnotherRecordArrives) {
  for (int i = 0; i < 3; ++i) {
    collector_.script(Reply{.body = R"({"partialSuccess":{"rejectedLogRecords":"1"}})"});
  }
  auto sink = makeSink();
  // close() stores a LOG_DROPPED record for the queue's drops, and the collector rejects it.
  folly::coro::blockingWait(
      folly::coro::co_withExecutor(evb_.getEventBase(), sink->close(/*queueDropped=*/3))
  );
  ASSERT_EQ(collector_.requests().size(), 1u);
  EXPECT_EQ(sink->stats().dropped, 1u);
}

TEST_F(OtlpSinkTest, ACollectorThatDoesNotAnswerTimesOutAndRetries) {
  collector_.script(Reply{.hang = true});
  auto sink = makeSink(OtlpSinkOptions{.timeout = 200ms});
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  EXPECT_TRUE(sink->hasPending());
  close(*sink);
}

TEST_F(OtlpSinkTest, EveryPostCarriesTheConfiguredHeaders) {
  auto sink = makeSink(OtlpSinkOptions{
      .headers = {{"authorization", "Bearer abc"}, {"X-Scope-OrgID", "tenant-1"}},
  });
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  flush(*sink);
  sink->append(*request(2, AccessLogStatus::Ok), 0);
  flush(*sink);
  auto headers = collector_.requestHeaders();
  ASSERT_EQ(headers.size(), 2u);
  for (auto& h : headers) {
    EXPECT_EQ(h["authorization"], "Bearer abc");
    EXPECT_EQ(h["x-scope-orgid"], "tenant-1");
    EXPECT_EQ(h["content-type"], "application/json");
  }
  close(*sink);
}

TEST_F(OtlpSinkTest, ABadCaCertFails) {
  auto make = [&](OtlpSinkOptions otlp) {
    if (otlp.endpoint.empty()) {
      otlp.endpoint = collector_.endpoint();
    }
    return OtlpSink::make({}, testRelayInfo(), std::move(otlp));
  };
  TestPki pki;
  // A CA bundle needs https.
  EXPECT_TRUE(make(OtlpSinkOptions{.caCert = pki.caFile()}).hasError());
  auto missing = make(OtlpSinkOptions{
      .endpoint = "https://127.0.0.1:4318/v1/logs",
      .caCert = "/nonexistent/ca.pem",
  });
  ASSERT_TRUE(missing.hasError());
  EXPECT_NE(missing.error().find("/nonexistent/ca.pem"), std::string::npos);
  EXPECT_TRUE(make(OtlpSinkOptions{
                       .endpoint = "https://127.0.0.1:4318/v1/logs",
                       .caCert = pki.caFile(),
                   })
                  .hasValue());
}

TEST_F(OtlpSinkTest, ACollectorThatAsksForAClientCertificateGetsIt) {
  TestPki pki;
  FakeCollector https(pki.serverContext(/*requireClientCert=*/true));
  auto sink = makeSinkFor(
      https,
      OtlpSinkOptions{
          .caCert = pki.caFile(),
          .clientCert = pki.clientCertFile(),
          .clientKey = pki.clientKeyFile(),
      }
  );
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  EXPECT_EQ(https.requests().size(), 1u);
  EXPECT_EQ(https.clientNames(), std::vector<std::string>{"client-1"});
  close(*sink);

  auto noKey = OtlpSink::make(
      {},
      testRelayInfo(),
      OtlpSinkOptions{.endpoint = https.endpoint(), .clientCert = pki.clientCertFile()}
  );
  EXPECT_TRUE(noKey.hasError());
}

TEST_F(OtlpSinkTest, AnHttpsCollectorIsVerifiedAgainstTheCaCert) {
  TestPki pki;
  FakeCollector https(pki.serverContext());
  auto sink = makeSinkFor(
      https,
      OtlpSinkOptions{.headers = {{"authorization", "Bearer abc"}}, .caCert = pki.caFile()}
  );
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  ASSERT_EQ(https.requests().size(), 1u);
  EXPECT_EQ(https.requestHeaders()[0]["authorization"], "Bearer abc");
  EXPECT_EQ(https.handshakeFailures(), 0u);
  close(*sink);
}

TEST_F(OtlpSinkTest, AnHttpsCollectorThatTheCaCertDidNotSignIsRefused) {
  TestPki pki;
  TestPki other;
  FakeCollector https(pki.serverContext());
  auto sink = makeSinkFor(https, OtlpSinkOptions{.timeout = 1s, .caCert = other.caFile()});
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  EXPECT_TRUE(sink->hasPending());
  EXPECT_TRUE(https.requests().empty());
  EXPECT_TRUE(https.waitForHandshakeFailure(5s));
  auto closeBy = [&]() -> folly::coro::Task<void> {
    co_await folly::coro::co_awaitTry(folly::coro::timeout(sink->close(0), 1s));
  };
  folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), closeBy()));
}

TEST_F(OtlpSinkTest, WithoutACaCertAnHttpsCollectorIsCheckedAgainstTheSystemTrustStore) {
  TestPki pki;
  FakeCollector https(pki.serverContext());
  auto sink = makeSinkFor(https, OtlpSinkOptions{.timeout = 1s});
  sink->append(*request(1, AccessLogStatus::Ok), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Retry);
  // The client reached the handshake and refused the test CA's certificate.
  EXPECT_TRUE(https.waitForHandshakeFailure(5s));
  EXPECT_TRUE(https.requests().empty());
  auto closeBy = [&]() -> folly::coro::Task<void> {
    co_await folly::coro::co_awaitTry(folly::coro::timeout(sink->close(0), 1s));
  };
  folly::coro::blockingWait(folly::coro::co_withExecutor(evb_.getEventBase(), closeBy()));
}

} // namespace
} // namespace openmoq::moqx::logging
