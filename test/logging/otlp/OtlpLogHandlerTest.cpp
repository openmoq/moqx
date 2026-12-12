/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpLogHandler.h"

#include <unistd.h>

#include <atomic>
#include <filesystem>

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

OtlpEnvelope testEnvelope() {
  return otlpLogEnvelope({.relayId = "edge-1", .vars = {{"region", "us-east-1"}}});
}

const folly::dynamic* findAttribute(const folly::dynamic& attributes, std::string_view key) {
  for (const auto& attr : attributes) {
    if (attr["key"].asString() == key) {
      return &attr["value"];
    }
  }
  return nullptr;
}

class OtlpLogHandlerTest : public ::testing::Test {
protected:
  std::shared_ptr<OtlpLogHandler> makeHandler(folly::LogHandlerFactory::Options extra = {}) {
    folly::LogHandlerFactory::Options options{{"endpoint", collector_.endpoint()}};
    for (auto& [k, v] : extra) {
      options[k] = v;
    }
    auto parsed = parseOtlpLogHandlerOptions(options);
    EXPECT_TRUE(parsed.hasValue()) << parsed.error();
    auto exporter = OtlpLogExporter::make(parsed->exporter);
    EXPECT_TRUE(exporter.hasValue());
    return std::make_shared<OtlpLogHandler>(
        std::move(*parsed),
        std::move(*exporter),
        folly::LogHandlerConfig("otlp", options)
    );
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
  auto json = folly::parseJson(
      encodeOtlpLogRecord(message(folly::LogLevel::WARN, "line one\ncaf\xc3\xa9 \xff"))
  );
  EXPECT_EQ(json["severityNumber"], 13);
  EXPECT_EQ(json["severityText"], "WARN");
  EXPECT_TRUE(json["timeUnixNano"].isString());
  // Bytes that are not UTF-8 print as \xHH.
  EXPECT_EQ(json["body"]["stringValue"], "line one\ncaf\xc3\xa9 \\xff");
  const auto& attrs = json["attributes"];
  EXPECT_EQ((*findAttribute(attrs, "code.filepath"))["stringValue"], "src/relay/Thing.cpp");
  EXPECT_EQ((*findAttribute(attrs, "code.lineno"))["intValue"], "42");
  EXPECT_EQ((*findAttribute(attrs, "code.function"))["stringValue"], "doThing");
  EXPECT_TRUE((*findAttribute(attrs, "thread.id"))["intValue"].isString());
  EXPECT_EQ((*findAttribute(attrs, "log.category"))["stringValue"], "moqx_otlp_test");
}

TEST(OtlpLogHandlerOptionsTest, OptionsAreChecked) {
  auto parse = [](folly::LogHandlerFactory::Options options) {
    return parseOtlpLogHandlerOptions(options, [](const char* name) -> const char* {
      if (std::string_view(name) == "OTLP_HEADERS") {
        return "authorization=Bearer%20abc, x-tenant = t1";
      }
      if (std::string_view(name) == "BAD_HEADERS") {
        return "authorization=Bearer secret%0d%0aX-Injected: 1";
      }
      return nullptr;
    });
  };
  auto ok = parse(
      {{"endpoint", "http://c:4318/v1/logs"},
       {"headers_env", "OTLP_HEADERS"},
       {"timeout_ms", "250"},
       {"batch_records", "10"},
       {"flush_ms", "20"},
       {"queue_limit", "30"},
       {"level", "WARN"}}
  );
  ASSERT_TRUE(ok.hasValue()) << ok.error();
  EXPECT_EQ(ok->exporter.headers.at("authorization"), "Bearer abc");
  EXPECT_EQ(ok->exporter.headers.at("x-tenant"), "t1");
  EXPECT_EQ(ok->exporter.timeout, 250ms);
  EXPECT_EQ(ok->batchRecords, 10u);
  EXPECT_EQ(ok->flushInterval, 20ms);
  EXPECT_EQ(ok->queueLimit, 30u);
  EXPECT_EQ(ok->level, folly::LogLevel::WARN);

  EXPECT_THAT(parse({}).error(), HasSubstr("endpoint is required"));
  EXPECT_THAT(
      parse({{"endpoint", "http://c/"}, {"color", "red"}}).error(),
      HasSubstr("unknown option 'color'")
  );
  EXPECT_THAT(
      parse({{"endpoint", "http://c/"}, {"timeout_ms", "0"}}).error(),
      HasSubstr("timeout_ms")
  );
  EXPECT_THAT(parse({{"endpoint", "http://c/"}, {"level", "LOUD"}}).error(), HasSubstr("level"));
  EXPECT_THAT(
      parse({{"endpoint", "http://c/"}, {"headers_env", "UNSET"}}).error(),
      HasSubstr("UNSET is not set")
  );
  auto bad = parse({{"endpoint", "http://c/"}, {"headers_env", "BAD_HEADERS"}});
  ASSERT_TRUE(bad.hasError());
  EXPECT_THAT(bad.error(), HasSubstr("contains CR, LF"));
  EXPECT_THAT(bad.error(), ::testing::Not(HasSubstr("secret")));
  EXPECT_TRUE(parseOtlpHeaderList("novalue").hasError());
  EXPECT_TRUE(parseOtlpHeaderList("a=%zz").hasError());
}

TEST(OtlpLogHandlerFactoryTest, ABadOptionFailsTheHandler) {
  OtlpLogHandlerFactory factory;
  EXPECT_THROW(factory.createHandler({{"endpoint", "ftp://x/"}}), std::invalid_argument);
  EXPECT_THROW(
      factory.createHandler({{"endpoint", "http://x/"}, {"nope", "1"}}),
      std::invalid_argument
  );
}

TEST_F(OtlpLogHandlerTest, MessagesWaitForTheResourceAndArriveAsLogRecords) {
  auto handler = makeHandler();
  handler->handleMessage(message(folly::LogLevel::INFO, "before start"), nullptr);
  handler->flush();
  EXPECT_TRUE(collector_.requests().empty());
  handler->start(testEnvelope());
  handler->handleMessage(message(folly::LogLevel::ERR, "after start"), nullptr);
  handler->flush();
  auto requests = collector_.requests();
  ASSERT_EQ(requests.size(), 1u);
  const auto& resourceLogs = requests[0]["resourceLogs"][0];
  const auto& resource = resourceLogs["resource"]["attributes"];
  EXPECT_EQ((*findAttribute(resource, "service.name"))["stringValue"], "moqx");
  EXPECT_EQ((*findAttribute(resource, "service.instance.id"))["stringValue"], "edge-1");
  EXPECT_EQ((*findAttribute(resource, "region"))["stringValue"], "us-east-1");
  EXPECT_NE(findAttribute(resource, "moqx.boot_id"), nullptr);
  EXPECT_EQ(resourceLogs["scopeLogs"][0]["scope"]["name"], "moqx.log");
  auto recs = records();
  ASSERT_EQ(recs.size(), 2u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "before start");
  EXPECT_EQ(recs[1]["body"]["stringValue"], "after start");
  EXPECT_EQ(recs[1]["severityText"], "ERROR");
}

TEST_F(OtlpLogHandlerTest, AFullQueueDropsAndAReportCountsTheDrops) {
  auto handler = makeHandler({{"queue_limit", "2"}});
  for (int i = 0; i < 5; ++i) {
    handler->handleMessage(message(folly::LogLevel::INFO, fmt::format("m{}", i)), nullptr);
  }
  EXPECT_EQ(handler->dropped(), 3u);
  handler->start(testEnvelope());
  handler->flush();
  auto recs = records();
  ASSERT_EQ(recs.size(), 3u);
  EXPECT_EQ(recs[0]["severityText"], "WARN");
  EXPECT_EQ((*findAttribute(recs[0]["attributes"], "moqx.dropped_messages"))["intValue"], "3");
  EXPECT_EQ(recs[1]["body"]["stringValue"], "m0");
  EXPECT_EQ(recs[2]["body"]["stringValue"], "m1");
}

TEST_F(OtlpLogHandlerTest, TheLevelOptionFiltersMessages) {
  auto handler = makeHandler({{"level", "WARN"}});
  handler->start(testEnvelope());
  handler->handleMessage(message(folly::LogLevel::INFO, "quiet"), nullptr);
  handler->handleMessage(message(folly::LogLevel::WARN, "loud"), nullptr);
  handler->flush();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "loud");
}

TEST_F(OtlpLogHandlerTest, MessagesFromTheExportThreadAreNotSent) {
  auto handler = makeHandler();
  handler->start(testEnvelope());
  handler->runOnExportThread([&] {
    handler->handleMessage(message(folly::LogLevel::WARN, "from the export thread"), nullptr);
  });
  handler->handleMessage(message(folly::LogLevel::WARN, "from a relay thread"), nullptr);
  handler->flush();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "from a relay thread");
  EXPECT_EQ(handler->dropped(), 0u);
}

TEST_F(OtlpLogHandlerTest, ARefusedBatchIsDroppedAndReported) {
  collector_.script(test::Reply{.status = 400});
  auto handler = makeHandler();
  handler->start(testEnvelope());
  handler->handleMessage(message(folly::LogLevel::INFO, "refused"), nullptr);
  handler->flush();
  EXPECT_EQ(handler->dropped(), 1u);
}

TEST_F(OtlpLogHandlerTest, ShutdownSendsWhatIsQueued) {
  auto handler = makeHandler({{"flush_ms", "60000"}});
  handler->start(testEnvelope());
  handler->handleMessage(message(folly::LogLevel::INFO, "last words"), nullptr);
  handler->shutdown();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "last words");
}

// Through folly's logging config, as --log-handler and --logging set it.
TEST_F(OtlpLogHandlerTest, ALoggingConfigStringAddsAnOtlpHandler) {
  registerLogHandlerFactories();
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig(fmt::format(
      "moqx_otlp_config=INFO:otel;otel=otlp:endpoint={},flush_ms=20",
      collector_.endpoint()
  )));
  setOtlpLogResource({.relayId = "edge-2"});
  folly::Logger logger("moqx_otlp_config");
  FB_LOG(logger, WARN) << "through the config";
  folly::LoggerDB::get().flushAllHandlers();
  folly::LoggerDB::get().updateConfig(folly::parseLogConfig("moqx_otlp_config=INFO:"));
  shutdownOtlpLogHandlers();
  auto recs = records();
  ASSERT_EQ(recs.size(), 1u);
  EXPECT_EQ(recs[0]["body"]["stringValue"], "through the config");
  EXPECT_EQ(
      (*findAttribute(recs[0]["attributes"], "log.category"))["stringValue"],
      "moqx_otlp_config"
  );
  auto requests = collector_.requests();
  const auto& resource = requests[0]["resourceLogs"][0]["resource"]["attributes"];
  EXPECT_EQ((*findAttribute(resource, "service.instance.id"))["stringValue"], "edge-2");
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
