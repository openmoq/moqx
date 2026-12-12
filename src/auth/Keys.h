/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <catapult/crypto.hpp>

#include <memory>
#include <string>
#include <string_view>

namespace openmoq::moqx::auth {

// HMAC-SHA256 key for a configured secret. The relay and moqx-issuer both derive it here, so the
// HKDF salt and info cannot drift apart (a mismatch yields tokens the relay silently rejects).
std::unique_ptr<const catapult::CryptographicAlgorithm> hmacKey(std::string_view secret);

// ES256 (P-256) key from a PEM file. The relay loads public keys only; moqx-issuer loads private
// ones. Other curves, and a file holding the wrong kind of key, are refused.
std::unique_ptr<const catapult::CryptographicAlgorithm> loadEs256PublicKey(const std::string& path);
std::unique_ptr<const catapult::CryptographicAlgorithm> loadEs256PrivateKey(const std::string& path
);

} // namespace openmoq::moqx::auth
