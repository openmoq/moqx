/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/DrainHandler.h"

#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>

using namespace openmoq::moqx;
using namespace openmoq::moqx::admin;
using namespace std::chrono_literals;
using namespace testing;

namespace {

const DrainRequest kDefaults{.timeout = 5s, .policy = nullptr};

std::optional<std::string> destinationOf(const DrainCommand& command) {
  auto& policy = command.request.policy;
  return policy ? policy->destinationFor({}) : std::nullopt;
}

TEST(ParseDrainCommandTest, TakesDefaults) {
  auto one = parseDrainCommand(R"({"service": "live"})", kDefaults);
  ASSERT_TRUE(one.hasValue()) << one.error();
  EXPECT_EQ(one->service, "live");
  EXPECT_EQ(one->request.timeout, 5s);
  EXPECT_EQ(destinationOf(*one), std::nullopt);
}

TEST(ParseDrainCommandTest, NoServiceDrainsEveryOne) {
  for (const auto* body : {"", "{}", R"({"timeout_ms": 1000})"}) {
    auto all = parseDrainCommand(body, kDefaults);
    ASSERT_TRUE(all.hasValue()) << body << ": " << all.error();
    EXPECT_EQ(all->service, "") << body;
  }
}

TEST(ParseDrainCommandTest, RequestOverridesDefaults) {
  auto command = parseDrainCommand(
      R"({"service": "live", "timeout_ms": 86400000, "destination": "moqt://b:4433"})",
      kDefaults
  );
  ASSERT_TRUE(command.hasValue()) << command.error();
  EXPECT_EQ(command->request.timeout, 24h);
  EXPECT_EQ(destinationOf(*command), "moqt://b:4433");
}

TEST(ParseDrainCommandTest, RejectsInvalidBodies) {
  for (const auto* body :
       {"not json",
        "[]",
        "null",
        R"("live")",
        R"({"all": true})",
        R"({"service": ""})",
        R"({"service": 42})",
        R"({"service": "live", "timeout": 1})",
        R"({"service": "live", "timeout_ms": 0})",
        R"({"service": "live", "timeout_ms": -1})",
        R"({"service": "live", "timeout_ms": 86400001})",
        R"({"service": "live", "timeout_ms": 1.5})",
        R"({"service": "live", "timeout_ms": "1000"})",
        R"({"service": "live", "destination": null})",
        R"({"service": "live", "destination": "https://b"})"}) {
    EXPECT_TRUE(parseDrainCommand(body, kDefaults).hasError()) << body;
  }
}

TEST(ParseDrainCommandTest, NeedsATimeoutWhenTheConfigHasNone) {
  const DrainRequest noTimeout{.timeout = 0s, .policy = nullptr};
  auto command = parseDrainCommand("{}", noTimeout);
  ASSERT_TRUE(command.hasError());
  EXPECT_THAT(command.error(), HasSubstr("timeout_ms is required"));
}

} // namespace
