/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace openmoq::moqx::config {

inline constexpr std::string_view kDrainDestinationScheme = "moqt://";

// GOAWAY's limit on the New Session URI, in bytes.
inline constexpr size_t kMaxNewSessionUriLength = 8192;

// Why uri cannot be a drain destination, or nullopt when it can. A destination is a moqt:// URI
// with a host, and without userinfo or a fragment.
std::optional<std::string> drainDestinationError(std::string_view uri);

} // namespace openmoq::moqx::config
