/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "auth/Keys.h"

#include <catapult/key_material.hpp>

#include <stdexcept>

namespace openmoq::moqx::auth {
namespace {

// Fixed, non-secret domain separation for HKDF-SHA256 (RFC 5869), so the same configured secret
// cannot yield the same key material if it is reused for another purpose. HKDF adds no entropy:
// operators should still configure a long, random secret.
constexpr std::string_view kHkdfSalt = "moqx-catapult-v1";
constexpr std::string_view kHkdfInfo = "moqx-catapult-hmac-token-verify";

std::unique_ptr<const catapult::CryptographicAlgorithm>
loadEs256(const std::string& path, bool privateKey) {
  const auto kind = std::string(privateKey ? "private" : "public");
  catapult::KeyMaterial key;
  try {
    key = catapult::KeyMaterial::readFile(path);
  } catch (const catapult::CatError& error) {
    throw std::runtime_error(
        "cannot read ES256 " + kind + " key file " + path + ": " + error.what()
    );
  }
  if (key.alg != catapult::ALG_ES256 || key.has_private != privateKey) {
    throw std::invalid_argument("ES256 requires a PEM P-256 " + kind + " key: " + path);
  }
  return key.tokenAlgorithm();
}

} // namespace

std::unique_ptr<const catapult::CryptographicAlgorithm> hmacKey(std::string_view secret) {
  return std::make_unique<catapult::HmacSha256Algorithm>(catapult::hkdfSha256(
      {reinterpret_cast<const uint8_t*>(secret.data()), secret.size()},
      kHkdfSalt,
      kHkdfInfo
  ));
}

std::unique_ptr<const catapult::CryptographicAlgorithm> loadEs256PublicKey(const std::string& path
) {
  return loadEs256(path, false);
}

std::unique_ptr<const catapult::CryptographicAlgorithm> loadEs256PrivateKey(const std::string& path
) {
  return loadEs256(path, true);
}

} // namespace openmoq::moqx::auth
