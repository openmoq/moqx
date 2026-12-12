/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <unistd.h>

#include <string>

#include <fmt/format.h>
#include <folly/Random.h>

namespace openmoq::moqx::logging {

// A random ID for this run of the process, so records from one run can be joined.
inline const std::string& bootId() {
  static const std::string id = fmt::format("{:016x}", folly::Random::rand64());
  return id;
}

inline std::string hostName() {
  // The POSIX limit. macOS does not define HOST_NAME_MAX.
  constexpr size_t kHostNameMax = 255;
  char buf[kHostNameMax + 1] = {};
  if (::gethostname(buf, sizeof(buf) - 1) != 0) {
    return {};
  }
  return buf;
}

} // namespace openmoq::moqx::logging
