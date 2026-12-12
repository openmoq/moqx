/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/OtlpSink.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>

#include <folly/String.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Timeout.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/json/json.h>
#include <gtest/gtest.h>

namespace openmoq::moqx::logging {
namespace {

using namespace std::chrono_literals;

// A scripted response. A hung response does not answer until the client closes.
struct Reply {
  int status{200};
  std::string headers;
  std::string body;
  bool hang{false};
  // Closes the connection partway through the body.
  bool truncate{false};
};

// An HTTP/1.1 server on 127.0.0.1 that records each request body and answers from a
// script, then with 200.
class FakeCollector {
public:
  FakeCollector() {
    listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(::listen(listenFd_, 4), 0);
    socklen_t len = sizeof(addr);
    ::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { serve(); });
  }

  ~FakeCollector() {
    stopping_ = true;
    ::shutdown(listenFd_, SHUT_RDWR);
    ::close(listenFd_);
    thread_.join();
  }

  std::string endpoint() const { return fmt::format("http://127.0.0.1:{}/v1/logs", port_); }

  void script(Reply reply) {
    std::lock_guard g(mutex_);
    script_.push_back(std::move(reply));
  }

  size_t connections() const { return connections_; }

  std::vector<folly::dynamic> requests() {
    std::lock_guard g(mutex_);
    return requests_;
  }

private:
  void serve() {
    while (!stopping_) {
      int fd = ::accept(listenFd_, nullptr, nullptr);
      if (fd < 0) {
        return;
      }
      connections_++;
      while (handleRequest(fd)) {
      }
      ::close(fd);
    }
  }

  // Returns false when the connection should close.
  bool handleRequest(int fd) {
    std::string data;
    size_t headerEnd;
    while ((headerEnd = data.find("\r\n\r\n")) == std::string::npos) {
      if (!readMore(fd, data)) {
        return false;
      }
    }
    size_t contentLength = 0;
    std::string head = data.substr(0, headerEnd);
    folly::toLowerAscii(head);
    std::vector<std::string_view> lines;
    folly::split("\r\n", head, lines);
    for (auto line : lines) {
      if (line.starts_with("content-length:")) {
        contentLength = std::stoul(std::string(line.substr(15)));
      }
    }
    while (data.size() < headerEnd + 4 + contentLength) {
      if (!readMore(fd, data)) {
        return false;
      }
    }
    Reply reply;
    {
      std::lock_guard g(mutex_);
      requests_.push_back(folly::parseJson(data.substr(headerEnd + 4, contentLength)));
      if (!script_.empty()) {
        reply = std::move(script_.front());
        script_.pop_front();
      }
    }
    if (reply.hang) {
      std::string rest;
      while (readMore(fd, rest)) {
      }
      return false;
    }
    auto response = fmt::format(
        "HTTP/1.1 {} X\r\nContent-Length: {}\r\n{}\r\n{}",
        reply.status,
        reply.body.size() + (reply.truncate ? 10 : 0),
        reply.headers,
        reply.body
    );
    auto sent = ::send(fd, response.data(), response.size(), MSG_NOSIGNAL);
    return !reply.truncate && sent == ssize_t(response.size());
  }

  static bool readMore(int fd, std::string& data) {
    char buf[4096];
    auto n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      return false;
    }
    data.append(buf, n);
    return true;
  }

  int listenFd_{-1};
  uint16_t port_{0};
  std::atomic<bool> stopping_{false};
  std::atomic<size_t> connections_{0};
  std::mutex mutex_;
  std::deque<Reply> script_;
  std::vector<folly::dynamic> requests_;
  std::thread thread_;
};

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
  r->reason = "caf\xc3\xa9\\";
  return r;
}

// Runs the sink's writes on an EventBase thread, as the access log does.
class OtlpSinkTest : public ::testing::Test {
protected:
  std::unique_ptr<OtlpSink> makeSink(OtlpSinkOptions otlp = {}, size_t batchRecords = 256) {
    if (otlp.endpoint.empty()) {
      otlp.endpoint = collector_.endpoint();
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

// The attribute's typed value, keyed by the value type, such as intValue.
folly::dynamic attribute(const folly::dynamic& attributes, std::string_view key) {
  for (const auto& attr : attributes) {
    if (attr["key"].asString() == key) {
      return attr["value"];
    }
  }
  return nullptr;
}

TEST_F(OtlpSinkTest, RecordsArriveAsOtlpLogRecordsWithTypedAttributes) {
  auto sink = makeSink();
  sink->append(*request(1234, AccessLogStatus::Error), 0);
  EXPECT_EQ(flush(*sink), AccessLogWriteStatus::Ok);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& resourceLogs = requests[0]["resourceLogs"][0];
  const auto& resource = resourceLogs["resource"]["attributes"];
  EXPECT_EQ(attribute(resource, "service.instance.id")["stringValue"], "edge-1");
  EXPECT_EQ(attribute(resource, "host.name")["stringValue"], "host-a");
  EXPECT_EQ(attribute(resource, "region")["stringValue"], "us-east-1");
  const auto& logRecords = resourceLogs["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(logRecords.size(), 1u);
  const auto& rec = logRecords[0];
  EXPECT_EQ(rec["eventName"], "SUBSCRIBE");
  EXPECT_EQ(rec["severityText"], "ERROR");
  EXPECT_EQ(rec["severityNumber"], 17);
  EXPECT_TRUE(rec["timeUnixNano"].isString());
  EXPECT_EQ(attribute(rec["attributes"], "bytes")["intValue"], "1234");
  EXPECT_EQ(attribute(rec["attributes"], "seq")["intValue"], "1");
  // Free text prints a backslash and bytes outside printable ASCII as \xHH.
  EXPECT_EQ(attribute(rec["attributes"], "reason")["stringValue"], "caf\\xc3\\xa9\\x5c");
  // Relay-wide values are on the resource only.
  EXPECT_TRUE(attribute(rec["attributes"], "relay_id").isNull());
  EXPECT_TRUE(attribute(rec["attributes"], "time").isNull());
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
  EXPECT_EQ(attribute(defaults, "path")["stringValue"], "/moq");
  EXPECT_TRUE(attribute(defaults, "path_raw").isNull());
  const auto& selected =
      requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(attribute(selected, "path_raw")["stringValue"], "/moq?token=secret");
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
  EXPECT_EQ(attribute(defaults, "session")["intValue"], "5");
  EXPECT_TRUE(attribute(defaults, "session_uid").isNull());
  const auto& selected =
      requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"][0]["attributes"];
  EXPECT_EQ(attribute(selected, "session_uid")["stringValue"], "0123456789abcdef");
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

} // namespace
} // namespace openmoq::moqx::logging
