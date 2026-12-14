/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <string_view>

#include <folly/json/dynamic.h>
#include <gtest/gtest.h>

namespace openmoq::moqx::logging::test {

// The typed value of the OTLP attribute with this key, such as {"intValue": "1"}, or null.
inline folly::dynamic otlpAttribute(const folly::dynamic& attributes, std::string_view key) {
  for (const auto& attr : attributes) {
    if (attr["key"].asString() == key) {
      return attr["value"];
    }
  }
  return nullptr;
}

// The same, failing the test when the attribute is missing.
inline folly::dynamic requireOtlpAttribute(const folly::dynamic& attributes, std::string_view key) {
  auto value = otlpAttribute(attributes, key);
  EXPECT_FALSE(value.isNull()) << "no attribute " << key;
  return value.isNull() ? folly::dynamic::object() : value;
}

} // namespace openmoq::moqx::logging::test
