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
  // Provisional. Even, so the value is one integer, a vi64 on draft 18 and later. Draft 16 sends
  // even values as 62-bit QUIC varints, which cannot hold the ID, so it gets no option.
  static constexpr uint64_t kSessionUidOption = 0xA11C1C;

  explicit SessionUidExtension(uint64_t uid) : uid_(uid) {}

  std::vector<moxygen::SetupParameter> getSetupOptions(uint64_t version) const override;

private:
  uint64_t uid_;
};

// The ID as 16 lowercase hex digits.
std::string sessionUidText(uint64_t uid);

} // namespace openmoq::moqx
