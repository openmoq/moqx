/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogExporter.h"

#include <deque>

#include <folly/coro/BlockingWait.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <gtest/gtest.h>

#include "logging/otlp/FakeOtlpCollector.h"

namespace openmoq::moqx::logging {
namespace {

using namespace std::chrono_literals;
using test::FakeOtlpCollector;
using test::Reply;
using test::TestPki;

const folly::dynamic* findAttribute(const folly::dynamic& attributes, std::string_view key) {
  for (const auto& attr : attributes) {
    if (attr["key"].asString() == key) {
      return &attr["value"];
    }
  }
  return nullptr;
}

OtlpEnvelope testEnvelope() {
  return OtlpEnvelope{
      .relayId = "edge-1",
      .bootId = "0123456789abcdef",
      .host = "host-a",
      .version = "v1.2.3",
      .attributes = {{"region", "us-east-1"}},
      .scope = "moqx.test",
  };
}

// Sends on an EventBase thread, as the exporter's users do.
class OtlpLogExporterTest : public ::testing::Test {
protected:
  std::unique_ptr<OtlpLogExporter> makeExporter(OtlpExporterOptions options = {}) {
    if (options.endpoint.empty()) {
      options.endpoint = collector_.endpoint();
    }
    auto exporter = OtlpLogExporter::make(std::move(options));
    EXPECT_TRUE(exporter.hasValue()) << exporter.error();
    (*exporter)->setEnvelope(testEnvelope());
    return std::move(*exporter);
  }

  OtlpExportResult
  send(OtlpLogExporter& exporter, const std::deque<std::string>& records, size_t count) {
    return folly::coro::blockingWait(
        folly::coro::co_withExecutor(evb_.getEventBase(), exporter.send(records, count))
    );
  }

  void close(OtlpLogExporter& exporter) {
    evb_.getEventBase()->runInEventBaseThreadAndWait([&] { exporter.close(); });
  }

  FakeOtlpCollector collector_;
  folly::ScopedEventBaseThread evb_;
};

TEST_F(OtlpLogExporterTest, ABatchCarriesTheEnvelopeAndTheRecords) {
  auto exporter = makeExporter(OtlpExporterOptions{.headers = {{"authorization", "Bearer abc"}}});
  std::deque<std::string> records{R"({"severityText":"INFO"})", R"({"severityText":"WARN"})", "x"};
  auto result = send(*exporter, records, 2);
  EXPECT_EQ(result.status, OtlpExportStatus::Ok);
  EXPECT_EQ(result.rejected, 0u);
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& resourceLogs = requests[0]["resourceLogs"][0];
  const auto& resource = resourceLogs["resource"]["attributes"];
  EXPECT_EQ((*findAttribute(resource, "service.name"))["stringValue"], "moqx");
  EXPECT_EQ((*findAttribute(resource, "service.instance.id"))["stringValue"], "edge-1");
  EXPECT_EQ((*findAttribute(resource, "service.version"))["stringValue"], "v1.2.3");
  EXPECT_EQ((*findAttribute(resource, "host.name"))["stringValue"], "host-a");
  EXPECT_EQ((*findAttribute(resource, "moqx.boot_id"))["stringValue"], "0123456789abcdef");
  EXPECT_EQ((*findAttribute(resource, "region"))["stringValue"], "us-east-1");
  const auto& scopeLogs = resourceLogs["scopeLogs"][0];
  EXPECT_EQ(scopeLogs["scope"]["name"], "moqx.test");
  EXPECT_EQ(scopeLogs["scope"]["version"], "v1.2.3");
  ASSERT_EQ(scopeLogs["logRecords"].size(), 2u);
  EXPECT_EQ(scopeLogs["logRecords"][1]["severityText"], "WARN");
  auto headers = collector_.requestHeaders();
  EXPECT_EQ(headers[0]["authorization"], "Bearer abc");
  EXPECT_EQ(headers[0]["content-type"], "application/json");
  close(*exporter);
}

TEST_F(OtlpLogExporterTest, TheResponseDecidesTheResult) {
  collector_.script(Reply{.body = R"({"partialSuccess":{"rejectedLogRecords":"5"}})"});
  collector_.script(Reply{.status = 503, .headers = "Retry-After: 7\r\n"});
  collector_.script(Reply{.status = 400});
  auto exporter = makeExporter();
  std::deque<std::string> records{"{}", "{}"};

  auto partial = send(*exporter, records, 2);
  EXPECT_EQ(partial.status, OtlpExportStatus::Ok);
  // At most the batch size.
  EXPECT_EQ(partial.rejected, 2u);

  auto busy = send(*exporter, records, 2);
  EXPECT_EQ(busy.status, OtlpExportStatus::Retry);
  EXPECT_EQ(busy.retryAfter, 7s);

  EXPECT_EQ(send(*exporter, records, 2).status, OtlpExportStatus::Failed);
  EXPECT_EQ(send(*exporter, records, 2).status, OtlpExportStatus::Ok);
  close(*exporter);
}

TEST_F(OtlpLogExporterTest, ACollectorThatDoesNotAnswerIsRetried) {
  collector_.script(Reply{.hang = true});
  auto exporter = makeExporter(OtlpExporterOptions{.timeout = 200ms});
  std::deque<std::string> records{"{}"};
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Retry);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  close(*exporter);
}

TEST_F(OtlpLogExporterTest, AnHttpsCollectorIsVerifiedAgainstTheCaFile) {
  TestPki pki;
  TestPki other;
  FakeOtlpCollector https(pki.serverContext());
  std::deque<std::string> records{"{}"};

  auto trusted =
      makeExporter(OtlpExporterOptions{.endpoint = https.endpoint(), .caFile = pki.caFile()});
  EXPECT_EQ(send(*trusted, records, 1).status, OtlpExportStatus::Ok);
  close(*trusted);

  auto untrusted = makeExporter(
      OtlpExporterOptions{.endpoint = https.endpoint(), .timeout = 1s, .caFile = other.caFile()}
  );
  EXPECT_EQ(send(*untrusted, records, 1).status, OtlpExportStatus::Retry);
  close(*untrusted);
  EXPECT_EQ(https.requests().size(), 1u);
  EXPECT_GE(https.handshakeFailures(), 1u);
}

TEST(OtlpLogExporterMakeTest, BadOptionsFail) {
  EXPECT_FALSE(OtlpLogExporter::make({.endpoint = "ftp://x/"}).hasValue());
  EXPECT_FALSE(OtlpLogExporter::make({.endpoint = "http://"}).hasValue());
  auto header = OtlpLogExporter::make(
      {.endpoint = "http://c:4318/v1/logs", .headers = {{"authorization", "a\nb"}}}
  );
  ASSERT_TRUE(header.hasError());
  EXPECT_EQ(header.error().find("a\nb"), std::string::npos);
  EXPECT_FALSE(
      OtlpLogExporter::make({.endpoint = "http://c:4318/v1/logs", .caFile = "/x.pem"}).hasValue()
  );
  EXPECT_FALSE(OtlpLogExporter::make({.endpoint = "https://c:4318/v1/logs",
                                      .caFile = "/nonexistent.pem"})
                   .hasValue());
}

TEST(OtlpLogExporterEncodingTest, TextKeepsUtf8AndEscapesOtherBytes) {
  EXPECT_EQ(otlpText("plain \\ text\n"), "plain \\ text\n");
  EXPECT_EQ(otlpText("caf\xc3\xa9 \xf0\x9f\x8e\xa5"), "caf\xc3\xa9 \xf0\x9f\x8e\xa5");
  EXPECT_EQ(
      otlpText("a\xff"
               "b"),
      "a\\xffb"
  );
  // An encoded surrogate, an overlong '/', and a sequence cut short.
  EXPECT_EQ(otlpText("\xed\xa0\x80"), "\\xed\\xa0\\x80");
  EXPECT_EQ(otlpText("\xc0\xaf"), "\\xc0\\xaf");
  EXPECT_EQ(otlpText("x\xe2\x82"), "x\\xe2\\x82");
}

TEST(OtlpLogExporterEncodingTest, AttributesUseProto3Json) {
  folly::IOBufQueue queue;
  folly::io::QueueAppender app(&queue, 64);
  admin::JsonWriter w(app);
  w.beginArray();
  writeOtlpStringAttribute(w, "k", "v");
  writeOtlpIntAttribute(w, "n", -42);
  w.endArray();
  auto json = folly::parseJson(queue.move()->to<std::string>());
  EXPECT_EQ(json[0]["value"]["stringValue"], "v");
  EXPECT_EQ(json[1]["value"]["intValue"], "-42");
  EXPECT_EQ(
      otlpUnixNanos(std::chrono::system_clock::time_point(std::chrono::milliseconds(1500))),
      "1500000000"
  );
}

} // namespace
} // namespace openmoq::moqx::logging
