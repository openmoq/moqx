/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <string>
#include <vector>

#include <folly/Expected.h>
#include <folly/Unit.h>
#include <folly/portability/OpenSSL.h>
#include <folly/ssl/OpenSSLPtrTypes.h>

namespace openmoq::moqx::config {

// The certificates in a PEM CA bundle, or why the file cannot be used.
folly::Expected<std::vector<folly::ssl::X509UniquePtr>, std::string>
loadCaCertFile(const std::string& path);

struct CertKeyPair {
  // The certificate, then any intermediates.
  std::vector<folly::ssl::X509UniquePtr> certs;
  folly::ssl::EvpPkeyUniquePtr key;
};

// Makes the TLS context present the pair, or returns why OpenSSL refuses it, such as a key that is
// too short. The context keeps its own references. A null context is an error.
folly::Expected<folly::Unit, std::string> useCertKeyPair(SSL_CTX* ctx, const CertKeyPair& pair);

// A PEM certificate chain and its unencrypted private key that OpenSSL accepts for TLS, or why the
// files cannot be used. An error never quotes the key.
folly::Expected<CertKeyPair, std::string>
loadCertKeyFiles(const std::string& certPath, const std::string& keyPath);

} // namespace openmoq::moqx::config
