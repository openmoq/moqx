/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "auth/Auth.h"

#include <catapult/crypto.hpp>
#include <catapult/token.hpp>
#include <moxygen/MoQTypes.h>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace openmoq::moqx::auth {

struct IssueTokenOptions {
  std::string keyID;
  std::string secret;
  std::string privateKeyFile; // PEM P-256; set this or secret, not both.
  std::vector<Action> actions;
  moxygen::TrackNamespace trackNamespace;
  std::optional<std::string> trackName;
  std::chrono::seconds ttl{3600};
  std::chrono::system_clock::time_point now{std::chrono::system_clock::now()};
  std::optional<std::string> issuer;       // CWT iss
  std::vector<std::string> audiences;      // CWT aud
  std::chrono::seconds revalidateEvery{0}; // moqt-reval; 0 = none
};

struct IssuedToken {
  std::string tokenValue;
};

IssuedToken issueToken(const IssueTokenOptions& options);

// Signs claims into a tagged C4M CWT (COSE_Mac0 or COSE_Sign1, following the key). Kept out of
// moqx_core so the relay only verifies. An empty keyID leaves kid out.
std::string signClaims(
    std::string_view keyID,
    const catapult::CryptographicAlgorithm& key,
    const catapult::CatToken& claims
);

// signClaims() for grants (exp, moqt and moqt-reval).
std::string signGrants(
    std::string_view keyID,
    const catapult::CryptographicAlgorithm& key,
    const Grants& grants
);
std::string signGrants(std::string_view keyID, std::string_view secret, const Grants& grants);

config::AuthConfig::HmacKey selectHmacKey(const config::AuthConfig& auth, std::string_view keyID);
std::vector<Action> parseActions(std::string_view value);
moxygen::TrackNamespace parseTrackNamespace(std::string_view value);

} // namespace openmoq::moqx::auth
