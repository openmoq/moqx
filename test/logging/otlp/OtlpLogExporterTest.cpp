/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogExporter.h"

#include <deque>

#include <folly/coro/BlockingWait.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "logging/otlp/FakeOtlpCollector.h"
#include "logging/otlp/OtlpTestUtils.h"

namespace openmoq::moqx::logging {
namespace {

using namespace std::chrono_literals;
using test::FakeOtlpCollector;
using test::Reply;
using test::TestPki;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;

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

// Captures the exporter's messages at INFO and above while it lives.
class ExportLog {
public:
  ExportLog() : root_(folly::LoggerDB::get().getCategory("")), saved_(root_->getHandlers()) {
    root_->replaceHandlers({handler_});
  }
  ~ExportLog() { root_->replaceHandlers(saved_); }

  // Each message as "LEVEL text".
  std::vector<std::string> messages() const { return handler_->messages.copy(); }

private:
  struct Handler : folly::LogHandler {
    void handleMessage(const folly::LogMessage& message, const folly::LogCategory*) override {
      if (message.getLevel() < folly::LogLevel::INFO ||
          message.getMessage().find("OTLP exports to ") == std::string::npos) {
        return;
      }
      // An otlp log handler drops the messages of a marked thread.
      EXPECT_TRUE(OtlpExportThreadScope::active());
      messages.wlock()->push_back(
          (message.getLevel() == folly::LogLevel::WARN ? "WARN " : "INFO ") + message.getMessage()
      );
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override {
      return folly::LogHandlerConfig{"capture"};
    }

    folly::Synchronized<std::vector<std::string>> messages;
  };

  folly::LogCategory* root_;
  std::vector<std::shared_ptr<folly::LogHandler>> saved_;
  std::shared_ptr<Handler> handler_{std::make_shared<Handler>()};
};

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
  EXPECT_EQ(test::requireOtlpAttribute(resource, "service.name")["stringValue"], "moqx");
  EXPECT_EQ(test::requireOtlpAttribute(resource, "service.instance.id")["stringValue"], "edge-1");
  EXPECT_EQ(test::requireOtlpAttribute(resource, "service.version")["stringValue"], "v1.2.3");
  EXPECT_EQ(test::requireOtlpAttribute(resource, "host.name")["stringValue"], "host-a");
  EXPECT_EQ(
      test::requireOtlpAttribute(resource, "moqx.boot_id")["stringValue"],
      "0123456789abcdef"
  );
  EXPECT_EQ(test::requireOtlpAttribute(resource, "region")["stringValue"], "us-east-1");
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
  // The POST went out, so the retry came from the reply's timeout.
  EXPECT_EQ(collector_.requests().size(), 1u);
  close(*exporter);
}

TEST_F(OtlpLogExporterTest, AnHttpsCollectorIsVerifiedAgainstTheCaFile) {
  TestPki pki;
  TestPki other;
  FakeOtlpCollector https(pki.serverContext());
  std::deque<std::string> records{"{}"};

  auto trusted =
      makeExporter(OtlpExporterOptions{.endpoint = https.endpoint(), .caCert = pki.caFile()});
  EXPECT_EQ(send(*trusted, records, 1).status, OtlpExportStatus::Ok);
  close(*trusted);

  auto untrusted = makeExporter(
      OtlpExporterOptions{.endpoint = https.endpoint(), .timeout = 1s, .caCert = other.caFile()}
  );
  EXPECT_EQ(send(*untrusted, records, 1).status, OtlpExportStatus::Retry);
  close(*untrusted);
  EXPECT_EQ(https.requests().size(), 1u);
  EXPECT_TRUE(https.waitForHandshakeFailure(5s));
}

TEST_F(OtlpLogExporterTest, ACollectorThatAsksForAClientCertificateGetsIt) {
  TestPki pki;
  FakeOtlpCollector https(pki.serverContext(/*requireClientCert=*/true));
  auto exporter = makeExporter(OtlpExporterOptions{
      .endpoint = https.endpoint(),
      .caCert = pki.caFile(),
      .clientCert = pki.clientCertFile(),
      .clientKey = pki.clientKeyFile(),
  });
  std::deque<std::string> records{"{}"};
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  EXPECT_EQ(https.requests().size(), 1u);
  EXPECT_THAT(https.clientNames(), ElementsAre("client-1"));
  close(*exporter);
}

TEST_F(OtlpLogExporterTest, WithoutAClientCertificateTheRefusalIsLoggedOnce) {
  TestPki pki;
  FakeOtlpCollector https(pki.serverContext(/*requireClientCert=*/true));
  ExportLog log;
  auto exporter = makeExporter(OtlpExporterOptions{
      .endpoint = https.endpoint() + "?key=secret",
      .timeout = 1s,
      .caCert = pki.caFile(),
      .warnAfter = 0ms,
  });
  std::deque<std::string> records{"{}"};
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Retry);
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Retry);
  close(*exporter);
  EXPECT_TRUE(https.requests().empty());
  EXPECT_TRUE(https.waitForHandshakeFailure(5s));
  auto messages = log.messages();
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_THAT(messages[0], HasSubstr("WARN OTLP exports to " + https.endpoint() + " have failed"));
  EXPECT_THAT(messages[0], Not(HasSubstr("secret")));
}

TEST_F(OtlpLogExporterTest, ARenewedClientCertificateIsUsedOnANewConnection) {
  TestPki pki;
  FakeOtlpCollector https(pki.serverContext(/*requireClientCert=*/true));
  auto exporter = makeExporter(OtlpExporterOptions{
      .endpoint = https.endpoint(),
      .caCert = pki.caFile(),
      .clientCert = pki.clientCertFile(),
      .clientKey = pki.clientKeyFile(),
  });
  std::deque<std::string> records{"{}"};
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  EXPECT_THAT(https.clientNames(), ElementsAre("client-1"));

  pki.issueClientCert("client-2", test::makeKey(), /*keepTime=*/true);
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  EXPECT_THAT(https.clientNames(), ElementsAre("client-1", "client-2"));

  // A pair that does not load, or that OpenSSL refuses, leaves the connection and its certificate
  // in use.
  pki.writeClientFile(pki.clientKeyFile(), "not a key");
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  pki.issueClientCert("short-key", test::makeShortKey());
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  EXPECT_THAT(https.clientNames(), ElementsAre("client-1", "client-2"));

  pki.issueClientCert("client-3");
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  EXPECT_THAT(https.clientNames(), ElementsAre("client-1", "client-2", "client-3"));
  EXPECT_EQ(https.requests().size(), 6u);
  close(*exporter);
}

TEST_F(OtlpLogExporterTest, FailuresAndTheRecoveryAreLoggedOnce) {
  collector_.script(Reply{.status = 503});
  collector_.script(Reply{.status = 400});
  ExportLog log;
  auto exporter = makeExporter(OtlpExporterOptions{.warnAfter = 0ms});
  std::deque<std::string> records{"{}"};
  for (int i = 0; i < 4; ++i) {
    send(*exporter, records, 1);
  }
  close(*exporter);
  EXPECT_THAT(
      log.messages(),
      ElementsAre(
          HasSubstr(
              "WARN OTLP exports to " + collector_.endpoint() +
              " have failed for 0 s: "
              "HTTP status 503"
          ),
          HasSubstr("INFO OTLP exports to " + collector_.endpoint() + " work again")
      )
  );
}

TEST_F(OtlpLogExporterTest, AShortFailureIsNotLogged) {
  collector_.script(Reply{.status = 503});
  ExportLog log;
  auto exporter = makeExporter();
  std::deque<std::string> records{"{}"};
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Retry);
  EXPECT_EQ(send(*exporter, records, 1).status, OtlpExportStatus::Ok);
  close(*exporter);
  EXPECT_THAT(log.messages(), ElementsAre());
}

TEST(OtlpLogExporterMakeTest, ABadClientCertificateFails) {
  TestPki pki;
  TestPki other;
  auto error = [](std::string cert, std::string key, std::string endpoint = "https://c:4318/") {
    auto exporter = OtlpLogExporter::make({
        .endpoint = std::move(endpoint),
        .clientCert = std::move(cert),
        .clientKey = std::move(key),
    });
    return exporter.hasError() ? exporter.error() : "";
  };
  EXPECT_EQ(error(pki.clientCertFile(), pki.clientKeyFile()), "");
  EXPECT_THAT(error(pki.clientCertFile(), ""), HasSubstr("must be set together"));
  EXPECT_THAT(error("", pki.clientKeyFile()), HasSubstr("must be set together"));
  EXPECT_THAT(
      error(pki.clientCertFile(), pki.clientKeyFile(), "http://c:4318/"),
      HasSubstr("client_cert needs an https:// endpoint")
  );
  EXPECT_THAT(error("/nonexistent.pem", pki.clientKeyFile()), HasSubstr("/nonexistent.pem"));
  EXPECT_THAT(error(pki.clientCertFile(), "/nonexistent.pem"), HasSubstr("/nonexistent.pem"));
  EXPECT_THAT(error(pki.clientCertFile(), other.clientKeyFile()), HasSubstr("does not match"));
  other.issueClientCert("short-key", test::makeShortKey());
  EXPECT_THAT(
      error(other.clientCertFile(), other.clientKeyFile()),
      HasSubstr("OpenSSL refused the certificate in")
  );
}

TEST(OtlpLogExporterMakeTest, BadOptionsFail) {
  EXPECT_FALSE(OtlpLogExporter::make({.endpoint = "ftp://x/"}).hasValue());
  EXPECT_FALSE(OtlpLogExporter::make({.endpoint = "http://"}).hasValue());
  EXPECT_FALSE(
      OtlpLogExporter::make({.endpoint = "http://c:4318/v1/logs", .caCert = "/x.pem"}).hasValue()
  );
  EXPECT_FALSE(OtlpLogExporter::make({.endpoint = "https://c:4318/v1/logs",
                                      .caCert = "/nonexistent.pem"})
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
