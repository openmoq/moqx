/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "SessionUidExtension.h"

#include <folly/String.h>
#include <folly/lang/Bits.h>

namespace openmoq::moqx {

std::vector<moxygen::SetupParameter> SessionUidExtension::getSetupOptions(uint64_t) const {
  return {moxygen::SetupParameter(kSessionUidOption, sessionUidBytes(uid_))};
}

std::string sessionUidBytes(uint64_t uid) {
  const uint64_t bigEndian = folly::Endian::big(uid);
  return std::string(reinterpret_cast<const char*>(&bigEndian), sizeof(bigEndian));
}

std::string sessionUidText(uint64_t uid) {
  return folly::hexlify(sessionUidBytes(uid));
}

} // namespace openmoq::moqx
