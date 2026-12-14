/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace openmoq::moqx::logging {

// The most bytes of records that a log output holds while its destination is slow or down.
inline constexpr size_t kLogOutputBufferBytes = 64 << 20;

// The wait before writing again after a failed write: 1 s, doubling to 30 s, or Retry-After when
// that is longer, up to 30 s.
class LogRetryBackoff {
public:
  std::chrono::milliseconds next(std::chrono::milliseconds retryAfter = {}) {
    delay_ = std::min(std::max({retryAfter, kMin, delay_ * 2}), kMax);
    return delay_;
  }
  void reset() { delay_ = {}; }

private:
  static constexpr std::chrono::milliseconds kMin{1000};
  static constexpr std::chrono::milliseconds kMax{30000};
  std::chrono::milliseconds delay_{0};
};

} // namespace openmoq::moqx::logging
