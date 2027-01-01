/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogHandler.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>

#include <folly/FileUtil.h>
#include <folly/logging/LogConfigParser.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/Logger.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/xlog.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "logging/LogSetup.h"
#include "logging/otlp/FakeOtlpCollector.h"
#include "logging/otlp/OtlpTestUtils.h"

namespace openmoq::moqx::logging {
namespace {

using namespace std::chrono_literals;
using ::testing::HasSubstr;

folly::LogMessage
message(folly::LogLevel level, std::string text, std::string_view category = "moqx_otlp_test") {
  return folly::LogMessage(
      folly::LoggerDB::get().getCategory(category),
      level,
      "src/relay/Thing.cpp",
      42,
      "doThing",
      std::move(text)
  );
}

std::string record(folly::LogLevel level, std::string text) {
  return encodeOtlpLogRecord(message(level, std::move(text)));
}

OtlpEnvelope testEnvelope() {
  return otlpLogEnvelope({.relayId = "edge-1", .vars = {{"region", "us-east-1"}}});
}

// A port on 127.0.0.1 that nothing listens on, so a connection is refused at once.
uint16_t closedPort() {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  socklen_t len = sizeof(addr);
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  ::close(fd);
  return ntohs(addr.sin_port);
}

class OtlpLogWriterTest : public ::testing::Test {
protected:
  std::shared_ptr<OtlpLogWriter> makeWriter(
      OtlpLogWriterOptions options = {},
      std::string endpoint = {},
      std::chrono::milliseconds timeout = 1000ms
  ) {
    auto exporter = OtlpLogExporter::make({
        .endpoint = endpoint.empty() ? collector_.endpoint() : std::move(endpoint),
        .timeout = timeout,
    });
    EXPECT_TRUE(exporter.hasValue());
    return std::make_shared<OtlpLogWriter>(std::move(*exporter), options);
  }

  // Every log record the collector received, in order.
  std::vector<folly::dynamic> records() {
    std::vector<folly::dynamic> out;
    for (const auto& request : collector_.requests()) {
      for (const auto& rec : request["resourceLogs"][0]["scopeLogs"][0]["logRecords"]) {
        out.push_back(rec);
      }
    }
    return out;
  }

  test::FakeOtlpCollector collector_;
};

TEST(OtlpLogRecordTest, SeverityFollowsTheFollyLevel) {
  using folly::LogLevel;
  EXPECT_EQ(otlpSeverity(LogLevel::DBG9), std::make_pair(int64_t(5), std::string_view("DEBUG")));
  EXPECT_EQ(otlpSeverity(LogLevel::DBG3).first, 5);
  EXPECT_EQ(otlpSeverity(LogLevel::DBG2).first, 6);
  EXPECT_EQ(otlpSeverity(LogLevel::DBG1).first, 7);
  EXPECT_EQ(otlpSeverity(LogLevel::DBG0).first, 8);
  EXPECT_EQ(otlpSeverity(LogLevel::INFO), std::make_pair(int64_t(9), std::string_view("INFO")));
  EXPECT_EQ(otlpSeverity(LogLevel::WARN), std::make_pair(int64_t(13), std::string_view("WARN")));
  EXPECT_EQ(otlpSeverity(LogLevel::ERR), std::make_pair(int64_t(17), std::string_view("ERROR")));
  for (auto level : {LogLevel::CRITICAL, LogLevel::DFATAL, LogLevel::FATAL}) {
    EXPECT_EQ(otlpSeverity(level), std::make_pair(int64_t(21), std::string_view("FATAL")));
  }
}

TEST(OtlpLogRecordTest, ARecordCarriesTheMessageAndWhereItWasLogged) {
  OtlpLogFormatter formatter;
  auto json = folly::parseJson(
      formatter.formatMessage(message(folly::LogLevel::WARN, "line one\ncaf\xc3\xa9 \xff"), nullptr)
  );
  EXPECT_EQ(json["severityNumber"], 13);
  EXPECT_EQ(json["severityText"], "WARN");
  EXPECT_TRUE(json["timeUnixNano"].isString());
  // Bytes that are not UTF-8 print as \xHH.
  EXPECT_EQ(json["body"]["stringValue"], "line one\ncaf\xc3\xa9 \\xff");
  const auto& attrs = json["attributes"];
  EXPECT_EQ(
      test::requireOtlpAttribute(attrs, "code.filepath")["stringValue"],
      "src/relay/Thing.cpp"
  );
  EXPECT_EQ(test::requireOtlpAttribute(attrs, "code.lineno")["intValue"], "42");
  EXPECT_EQ(test::requireOtlpAttribute(attrs, "code.function")["stringValue"], "doThing");
  EXPECT_TRUE(test::requireOtlpAttribute(attrs, "thread.id")["intValue"].isString());
  EXPECT_EQ(test::requireOtlpAttribute(attrs, "log.category")["stringValue"], "moqx_otlp_test");
}

TEST(OtlpLogHeadersTest, TheHeaderListIsPercentDecoded) {
  auto headers = parseOtlpHeaderList("authorization=Bearer%20abc, x-tenant = a+b ,");
  ASSERT_TRUE(headers.hasValue()) << headers.error();
  EXPECT_EQ(headers->at("authorization"), "Bearer abc");
  // + is not a space in this format.
  EXPECT_EQ(headers->at("x-tenant"), "a+b");
  EXPECT_TRUE(parseOtlpHeaderList("novalue").hasError());
  EXPECT_TRUE(parseOtlpHeaderList("a=%zz").hasError());
  auto injected = parseOtlpHeaderList("authorization=Bearer secret%0d%0aX-Injected: 1");
  ASSERT_TRUE(injected.hasError());
  EXPECT_THAT(injected.error(), HasSubstr("contains CR, LF"));
  EXPECT_THAT(injected.error(), ::testing::Not(HasSubstr("secret")));
}

TEST(OtlpLogHandlerFactoryTest, OptionsAreChecked) {
  OtlpLogHandlerFactory factory;
  auto error = [&](folly::LogHandlerFactory::Options options) -> std::string {
    try {
      factory.createHandler(options);
    } catch (const std::invalid_argument& e) {
      return e.what();
    }
    return {};
  };
  const std::string endpoint = "http://127.0.0.1:" + std::to_string(closedPort()) + "/v1/logs";
  EXPECT_THAT(error({}), HasSubstr("endpoint is required"));
  EXPECT_THAT(error({{"endpoint", "ftp://x/"}}), HasSubstr("invalid OTLP endpoint"));
  EXPECT_THAT(error({{"endpoint", endpoint}, {"color", "red"}}), HasSubstr("unknown option"));
  EXPECT_THAT(error({{"endpoint", endpoint}, {"timeout_ms", "0"}}), HasSubstr("timeout_ms"));
  EXPECT_THAT(error({{"endpoint", endpoint}, {"level", "LOUD"}}), HasSubstr("level"));
  EXPECT_THAT(error({{"endpoint", endpoint}, {"sync_level", "WARN"}}), HasSubstr("sync_level"));
  EXPECT_THAT(error({{"endpoint", endpoint}, {"formatter", "glog"}}), HasSubstr("formatter"));
  EXPECT_THAT(
      error({{"endpoint", endpoint}, {"client_cert", "/client.pem"}}),
      HasSubstr("client_cert and client_key must be set together")
  );
  EXPECT_THAT(
      error(
          {{"endpoint", endpoint}, {"client_cert", "/client.pem"}, {"client_key", "/client-key.pem"}
          }
      ),
      HasSubstr("client_cert needs an https:// endpoint")
  );
  ::unsetenv("MOQX_TEST_OTLP_UNSET");
  EXPECT_THAT(
      error({{"endpoint", endpoint}, {"headers_env", "MOQX_TEST_OTLP_UNSET"}}),
      HasSubstr("environment variable 'MOQX_TEST_OTLP_UNSET' (headers_env) is not set")
  );
  ::setenv("MOQX_TEST_OTLP_BAD", "authorization=a%0ab", 1);
  EXPECT_THAT(
      error({{"endpoint", endpoint}, {"headers_env", "MOQX_TEST_OTLP_BAD"}}),
      HasSubstr("contains CR, LF")
  );
  ::setenv("MOQX_TEST_OTLP_GOOD", "authorization=Bearer%20abc", 1);
  EXPECT_EQ(
      error(
          {{"endpoint", endpoint},
           {"headers_env", "MOQX_TEST_OTLP_GOOD"},
           {"level", "WARN"},
           {"batch_records", "10"},
           {"flush_ms", "20"},
           {"max_buffer_size", "4096"}}
      ),
      ""
  );
  shutdownOtlpLogHandlers();
}

TEST_F(OtlpLogWriterTest, MessagesWaitForTheResourceThenArriveAsLogRecords) {
  auto writer = makeWriter();
  writer->writeMessage(record(folly::LogLevel::INFO, "before the resource"));
  std::this_thread::sleep_for(100ms);
  EXPECT_TRUE(collector_.requests().empty());
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::ERR, "after the resource"));
  writer->flush();
  auto requests = collector_.requests();
  ASSERT_GE(requests.size(), 1u);
  const auto& resourceLogs = requests[0]["resourceLogs"][0];
  const auto& resource = resourceLogs["resource"]["attributes"];
  EXPECT_EQ(test::requireOtlpAttribute(resource, "service.instance.id")["stringValue"], "edge-1");
  EXPECT_EQ(test::requireOtlpAttribute(resource, "region")["stringValue"], "us-east-1");
  EXPECT_FALSE(test::otlpAttribute(resource, "moqx.boot_id").isNull());
  EXPECT_EQ(resourceLogs["scopeLogs"][0]["scope"]["name"], "moqx.log");
  auto recs = records();
  ASSERT_EQ(recs.size(), 2u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "before the resource");
  EXPECT_EQ(recs[1]["body"]["stringValue"], "after the resource");
}

TEST_F(OtlpLogWriterTest, AFlushBeforeTheResourceSendsWithoutTheRelayId) {
  auto writer = makeWriter();
  writer->writeMessage(record(folly::LogLevel::CRITICAL, "early"));
  writer->flush();
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& resource = requests[0]["resourceLogs"][0]["resource"]["attributes"];
  EXPECT_TRUE(test::otlpAttribute(resource, "service.instance.id").isNull());
  EXPECT_EQ(records()[0]["body"]["stringValue"], "early");
}

TEST_F(OtlpLogWriterTest, AFullQueueDiscardsAndAReportCountsTheDiscards) {
  auto writer = makeWriter({.maxBufferSize = 4096});
  // The writer thread waits for the resource while the queue fills.
  constexpr int kMessages = 200;
  for (int i = 0; i < kMessages; ++i) {
    writer->writeMessage(record(folly::LogLevel::INFO, fmt::format("m{}", i)));
  }
  writer->setEnvelope(testEnvelope());
  writer->flush();
  auto recs = records();
  ASSERT_FALSE(recs.empty());
  uint64_t reported = 0;
  size_t delivered = 0;
  for (const auto& rec : recs) {
    if (auto count = test::otlpAttribute(rec["attributes"], "dropped"); !count.isNull()) {
      EXPECT_EQ(rec["severityText"], "WARN");
      reported += folly::to<uint64_t>(count["intValue"].asString());
    } else {
      ++delivered;
    }
  }
  EXPECT_GT(reported, 0u);
  EXPECT_EQ(reported + delivered, uint64_t(kMessages));
}

TEST_F(OtlpLogWriterTest, ARefusedBatchIsCountedInTheNextReport) {
  collector_.script(test::Reply{.status = 400});
  auto writer = makeWriter();
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::INFO, "refused"));
  // The flush's next pass reports the refused message on its own.
  writer->flush();
  writer->writeMessage(record(folly::LogLevel::INFO, "accepted"));
  writer->flush();
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 3u);
  const auto& report = requests[1]["resourceLogs"][0]["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(report.size(), 1u);
  EXPECT_EQ(test::requireOtlpAttribute(report[0]["attributes"], "dropped")["intValue"], "1");
  const auto& last = requests[2]["resourceLogs"][0]["scopeLogs"][0]["logRecords"];
  ASSERT_EQ(last.size(), 1u);
  EXPECT_EQ(last[0]["body"]["stringValue"], "accepted");
}

TEST_F(OtlpLogWriterTest, ADropReportDoesNotTakeTheOnlySlotOfABatch) {
  // The collector refuses every batch. Each batch still carries a message next to its report.
  constexpr int kRefusals = 100;
  for (int i = 0; i < kRefusals; ++i) {
    collector_.script(test::Reply{.status = 400});
  }
  auto writer = makeWriter({.batchRecords = 1});
  writer->setEnvelope(testEnvelope());
  for (const char* text : {"a", "b", "c"}) {
    writer->writeMessage(record(folly::LogLevel::INFO, text));
  }
  writer->flush();
  auto requests = collector_.requests();
  EXPECT_LE(requests.size(), 6u);
  std::vector<std::string> bodies;
  for (const auto& rec : records()) {
    if (test::otlpAttribute(rec["attributes"], "dropped").isNull()) {
      bodies.push_back(rec["body"]["stringValue"].asString());
    }
  }
  EXPECT_EQ(bodies, (std::vector<std::string>{"a", "b", "c"}));
}

TEST_F(OtlpLogWriterTest, AFlushDoesNotWaitForAnUnreachableCollector) {
  auto writer = makeWriter(
      {},
      "http://127.0.0.1:" + std::to_string(closedPort()) + "/v1/logs",
      /*timeout=*/500ms
  );
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::WARN, "lost"));
  // Let the writer thread fail once and start waiting to retry.
  std::this_thread::sleep_for(200ms);
  auto start = std::chrono::steady_clock::now();
  writer->flush();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 3s);
}

TEST_F(OtlpLogWriterTest, AConnectionTheCollectorClosedWhileIdleIsNotReused) {
  collector_.script(test::Reply{.close = true});
  auto writer = makeWriter();
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::INFO, "first"));
  writer->flush();
  // The export EventBase keeps running, so the pool sees the close before the next send.
  std::this_thread::sleep_for(200ms);
  auto start = std::chrono::steady_clock::now();
  writer->writeMessage(record(folly::LogLevel::INFO, "second"));
  writer->flush();
  // A send on the dead connection would retry after at least 1 s.
  EXPECT_LT(std::chrono::steady_clock::now() - start, 900ms);
  auto recs = records();
  ASSERT_EQ(recs.size(), 2u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "first");
  EXPECT_EQ(recs[1]["body"]["stringValue"], "second");
  EXPECT_EQ(collector_.connections(), 2u);
}

TEST_F(OtlpLogWriterTest, AFlushDuringABackoffTakesAboutOneTimeout) {
  // A collector that never answers: each POST times out, and the first is retried after 1 s.
  for (int i = 0; i < 8; ++i) {
    collector_.script(test::Reply{.hang = true});
  }
  auto writer = makeWriter({.flushInterval = 10ms}, {}, /*timeout=*/500ms);
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::WARN, "lost"));
  // The first POST times out after 500 ms and the backoff starts.
  std::this_thread::sleep_for(700ms);
  auto start = std::chrono::steady_clock::now();
  writer->flush();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1200ms);
}

TEST_F(OtlpLogWriterTest, ShutdownThenTheDestructorSendsOnce) {
  auto writer = makeWriter({.flushInterval = 60s});
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::INFO, "once"));
  writer->shutdown();
  ASSERT_EQ(collector_.requests().size(), 1u);
  writer.reset();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "once");
}

TEST_F(OtlpLogWriterTest, MessagesFromTheExportThreadAreNotSent) {
  auto writer = makeWriter();
  writer->setEnvelope(testEnvelope());
  {
    OtlpExportThreadScope exportThread;
    writer->writeMessage(record(folly::LogLevel::WARN, "from export work"));
  }
  writer->writeMessage(record(folly::LogLevel::WARN, "from a relay thread"));
  writer->flush();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "from a relay thread");
}

TEST_F(OtlpLogWriterTest, ShutdownSendsWhatIsQueuedAndThenDrops) {
  auto writer = makeWriter({.flushInterval = 60s});
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::INFO, "last words"));
  writer->shutdown();
  writer->writeMessage(record(folly::LogLevel::INFO, "after shutdown"));
  writer->flush();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "last words");
}

TEST_F(OtlpLogWriterTest, TheDestructorSendsWhatIsQueued) {
  auto writer = makeWriter({.flushInterval = 60s});
  writer->setEnvelope(testEnvelope());
  writer->writeMessage(record(folly::LogLevel::INFO, "on the way out"));
  writer.reset();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "on the way out");
}

// Through folly's logging config, as --log-handler and --logging set it.
TEST_F(OtlpLogWriterTest, ALoggingConfigStringAddsAnOtlpHandler) {
  registerLogHandlerFactories();
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig(fmt::format(
      "moqx_otlp_config=INFO:otel;otel=otlp:endpoint={},flush_ms=20,level=WARN",
      collector_.endpoint()
  )));
  setOtlpLogResource({.relayId = "edge-2"});
  folly::Logger logger("moqx_otlp_config");
  FB_LOG(logger, INFO) << "below the handler's level";
  FB_LOG(logger, WARN) << "through the config";
  folly::LoggerDB::get().flushAllHandlers();
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig("moqx_otlp_config=INFO:"));
  shutdownOtlpLogHandlers();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "through the config");
  EXPECT_EQ(
      test::requireOtlpAttribute(recs[0]["attributes"], "log.category")["stringValue"],
      "moqx_otlp_config"
  );
  auto requests = collector_.requests();
  const auto& resource = requests[0]["resourceLogs"][0]["resource"]["attributes"];
  EXPECT_EQ(test::requireOtlpAttribute(resource, "service.instance.id")["stringValue"], "edge-2");
}

TEST(OtlpLogHandlerTlsTest, TheOptionsSetTheClientCertificate) {
  test::TestPki pki;
  test::FakeOtlpCollector https(pki.serverContext(/*requireClientCert=*/true));
  registerLogHandlerFactories();
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig(fmt::format(
      "moqx_otlp_mtls=INFO:otel;"
      "otel=otlp:endpoint={},ca_cert={},client_cert={},client_key={},flush_ms=20",
      https.endpoint(),
      pki.caFile(),
      pki.clientCertFile(),
      pki.clientKeyFile()
  )));
  setOtlpLogResource({.relayId = "edge-3"});
  folly::Logger logger("moqx_otlp_mtls");
  FB_LOG(logger, INFO) << "over mutual TLS";
  folly::LoggerDB::get().flushAllHandlers();
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig("moqx_otlp_mtls=INFO:"));
  shutdownOtlpLogHandlers();
  EXPECT_EQ(https.requests().size(), 1u);
  EXPECT_THAT(https.clientNames(), ::testing::ElementsAre("client-1"));
}

TEST(FileLogHandlerTest, ALoggingConfigStringWritesToAFile) {
  registerLogHandlerFactories();
  auto path =
      std::filesystem::temp_directory_path() / fmt::format("moqx_file_handler_{}.log", ::getpid());
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig(
      fmt::format("moqx_file_config=INFO:f;f=file:path={},async=false", path.string())
  ));
  folly::Logger logger("moqx_file_config");
  FB_LOG(logger, INFO) << "written to a file";
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig("moqx_file_config=INFO:"));
  std::string contents;
  ASSERT_TRUE(folly::readFile(path.c_str(), contents));
  EXPECT_THAT(contents, HasSubstr("written to a file"));
  std::filesystem::remove(path);
}

} // namespace
} // namespace openmoq::moqx::logging
