/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <memory>

namespace spdlog {
class logger;
}

namespace openmoq::moqx {

// The folly log category that moq-fabric's own log lines go to.
inline constexpr char kFabricLibraryLogCategory[] = "moq-fabric";

// A logger for moq::fabric::Config that writes moq-fabric's lines through folly logging, under
// kFabricLibraryLogCategory, at that category's level when it is made.
std::shared_ptr<spdlog::logger> makeFabricLibraryLogger();

} // namespace openmoq::moqx
