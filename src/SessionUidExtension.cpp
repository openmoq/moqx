/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "SessionUidExtension.h"

#include <fmt/format.h>

namespace openmoq::moqx {

std::vector<moxygen::SetupParameter> SessionUidExtension::getSetupOptions(uint64_t) const {
  return {moxygen::SetupParameter(kSessionUidOption, sessionUidBytes(uid_))};
}

std::string sessionUidBytes(uint64_t uid) {
  std::string bytes(8, '\0');
  for (size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = char(uid >> (56 - 8 * i));
  }
  return bytes;
}

std::string sessionUidText(uint64_t uid) {
  return fmt::format("{:016x}", uid);
}

} // namespace openmoq::moqx
