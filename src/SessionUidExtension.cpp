/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "SessionUidExtension.h"

#include <fmt/format.h>
#include <moxygen/MoQVersions.h>

namespace openmoq::moqx {

std::vector<moxygen::SetupParameter> SessionUidExtension::getSetupOptions(uint64_t version) const {
  if (moxygen::getDraftMajorVersion(version) < 18) {
    return {};
  }
  return {moxygen::SetupParameter(kSessionUidOption, uid_)};
}

std::string sessionUidText(uint64_t uid) {
  return fmt::format("{:016x}", uid);
}

} // namespace openmoq::moqx
