/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricLog.h"

#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <string>
#include <vector>

namespace openmoq::moqx {
namespace {

struct Captured {
  folly::LogLevel level;
  std::string file;
  unsigned int line;
  std::string text;
};

class CaptureHandler : public folly::LogHandler {
public:
  void handleMessage(const folly::LogMessage& message, const folly::LogCategory*) override {
    messages.push_back(
        {message.getLevel(),
         message.getFileName().str(),
         message.getLineNumber(),
         message.getMessage()}
    );
  }
  void flush() override {}
  folly::LogHandlerConfig getConfig() const override { return folly::LogHandlerConfig{"capture"}; }

  std::vector<Captured> messages;
};

// moq-fabric's lines reach folly logging under their own category, at the mapped level, with
// the library's source location. Lines below the category's level are not formatted.
TEST(FabricLogTest, LibraryLinesGoThroughFollyLogging) {
  auto* category = folly::LoggerDB::get().getCategory(kFabricLibraryLogCategory);
  category->setLevel(folly::LogLevel::INFO, /*inherit=*/false);
  auto handler = std::make_shared<CaptureHandler>();
  category->addHandler(handler);

  auto logger = makeFabricLibraryLogger();
  logger->log(
      spdlog::source_loc{"engine.cc", 433, "Announce"},
      spdlog::level::info,
      "announced {}",
      7
  );
  logger->log(spdlog::source_loc{"engine.cc", 9, "Detail"}, spdlog::level::debug, "hidden");
  logger->log(spdlog::source_loc{"engine.cc", 10, "Warn"}, spdlog::level::warn, "careful");

  category->clearHandlers();
  ASSERT_EQ(handler->messages.size(), 2u);
  EXPECT_EQ(handler->messages[0].level, folly::LogLevel::INFO);
  EXPECT_EQ(handler->messages[0].file, "engine.cc");
  EXPECT_EQ(handler->messages[0].line, 433u);
  EXPECT_EQ(handler->messages[0].text, "announced 7");
  EXPECT_EQ(handler->messages[1].level, folly::LogLevel::WARN);
  EXPECT_EQ(handler->messages[1].text, "careful");
}

} // namespace
} // namespace openmoq::moqx
