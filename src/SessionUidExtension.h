/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <moxygen/MoQExtension.h>

namespace openmoq::moqx {

// Sends the SESSION_UID SETUP option: the relay's ID for one session, MoQSession::mlogSessionId().
// Attached to a server session only, so the option goes server to client.
class SessionUidExtension : public moxygen::MoQExtension {
public:
  // Provisional. Odd, so the value is length-prefixed bytes: 8 to 16, and moqx sends 8.
  static constexpr uint64_t kSessionUidOption = 0xA11C1D;

  explicit SessionUidExtension(uint64_t uid) : uid_(uid) {}

  std::vector<moxygen::SetupParameter> getSetupOptions(uint64_t version) const override;

private:
  uint64_t uid_;
};

// The ID's 8 bytes, big-endian, as SESSION_UID carries them.
std::string sessionUidBytes(uint64_t uid);
// The ID as 16 lowercase hex digits: the hex of sessionUidBytes().
std::string sessionUidText(uint64_t uid);

} // namespace openmoq::moqx
