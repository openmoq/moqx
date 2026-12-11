/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricLog.h"

#include <folly/logging/LogCategory.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <spdlog/details/null_mutex.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <string>

namespace openmoq::moqx {
namespace {

folly::LogLevel toFolly(spdlog::level::level_enum level) {
  switch (level) {
  case spdlog::level::trace:
    return folly::LogLevel::DBG5;
  case spdlog::level::debug:
    return folly::LogLevel::DBG2;
  case spdlog::level::info:
    return folly::LogLevel::INFO;
  case spdlog::level::warn:
    return folly::LogLevel::WARN;
  case spdlog::level::err:
    return folly::LogLevel::ERR;
  case spdlog::level::critical:
  case spdlog::level::off:
  case spdlog::level::n_levels:
    break;
  }
  return folly::LogLevel::CRITICAL;
}

// The most verbose spdlog level that the folly level still admits.
spdlog::level::level_enum toSpdlog(folly::LogLevel level) {
  if (level <= folly::LogLevel::DBG5) {
    return spdlog::level::trace;
  }
  if (level <= folly::LogLevel::DBG2) {
    return spdlog::level::debug;
  }
  if (level <= folly::LogLevel::INFO) {
    return spdlog::level::info;
  }
  if (level <= folly::LogLevel::WARN) {
    return spdlog::level::warn;
  }
  if (level <= folly::LogLevel::ERR) {
    return spdlog::level::err;
  }
  return spdlog::level::critical;
}

// Lock-free: sink_it_ touches only the message and a fixed category, and folly
// synchronizes its own handlers.
class FollySink : public spdlog::sinks::base_sink<spdlog::details::null_mutex> {
public:
  explicit FollySink(folly::LogCategory* category) : category_(category) {}

protected:
  void sink_it_(const spdlog::details::log_msg& msg) override {
    const auto level = toFolly(msg.level);
    if (!category_->logCheck(level)) {
      return;
    }
    folly::LogMessage message{
        category_,
        level,
        msg.time,
        msg.source.filename ? msg.source.filename : "",
        static_cast<unsigned int>(msg.source.line > 0 ? msg.source.line : 0),
        msg.source.funcname ? msg.source.funcname : "",
        std::string(msg.payload.data(), msg.payload.size())
    };
    category_->admitMessage(message);
  }

  void flush_() override {}

private:
  folly::LogCategory* category_;
};

} // namespace

std::shared_ptr<spdlog::logger> makeFabricLibraryLogger() {
  auto* category = folly::LoggerDB::get().getCategory(kFabricLibraryLogCategory);
  auto logger =
      std::make_shared<spdlog::logger>("moq-fabric", std::make_shared<FollySink>(category));
  // spdlog formats a line before the sink sees it, so the logger drops what folly would.
  logger->set_level(toSpdlog(category->getEffectiveLevel()));
  return logger;
}

} // namespace openmoq::moqx
