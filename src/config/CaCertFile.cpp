/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/CaCertFile.h"

#include <memory>

#include <folly/FileUtil.h>
#include <folly/ssl/OpenSSLCertUtils.h>

namespace openmoq::moqx::config {

folly::Expected<folly::Unit, std::string> useCertKeyPair(SSL_CTX* ctx, const CertKeyPair& pair) {
  bool ok = ctx && SSL_CTX_use_certificate(ctx, pair.certs.front().get()) == 1 &&
            SSL_CTX_use_PrivateKey(ctx, pair.key.get()) == 1;
  for (size_t i = 1; ok && i < pair.certs.size(); ++i) {
    ok = SSL_CTX_add1_chain_cert(ctx, pair.certs[i].get()) == 1;
  }
  if (ok) {
    return folly::unit;
  }
  const auto* reason = ERR_reason_error_string(ERR_peek_last_error());
  ERR_clear_error();
  return folly::makeUnexpected(std::string(reason ? reason : "unknown error"));
}

folly::Expected<std::vector<folly::ssl::X509UniquePtr>, std::string>
loadCaCertFile(const std::string& path) {
  std::string pem;
  if (path.empty() || !folly::readFile(path.c_str(), pem)) {
    return folly::makeUnexpected("failed to read '" + path + "'");
  }
  std::vector<folly::ssl::X509UniquePtr> certs;
  try {
    certs = folly::ssl::OpenSSLCertUtils::readCertsFromBuffer(folly::StringPiece(pem));
  } catch (const std::exception&) {
    return folly::makeUnexpected("'" + path + "' holds a malformed certificate");
  }
  if (certs.empty()) {
    return folly::makeUnexpected("'" + path + "' holds no PEM certificate");
  }
  return certs;
}

folly::Expected<CertKeyPair, std::string>
loadCertKeyFiles(const std::string& certPath, const std::string& keyPath) {
  auto certs = loadCaCertFile(certPath);
  if (certs.hasError()) {
    return folly::makeUnexpected(std::move(certs.error()));
  }
  folly::ssl::BioUniquePtr bio(BIO_new_file(keyPath.c_str(), "r"));
  if (!bio) {
    ERR_clear_error();
    return folly::makeUnexpected("failed to read '" + keyPath + "'");
  }
  // Without a callback, OpenSSL asks for an encrypted key's password on the terminal.
  auto noPassword = [](char*, int, int, void*) { return -1; };
  folly::ssl::EvpPkeyUniquePtr key(PEM_read_bio_PrivateKey(bio.get(), nullptr, noPassword, nullptr)
  );
  const bool matches = key && X509_check_private_key(certs->front().get(), key.get()) == 1;
  ERR_clear_error();
  if (!key) {
    return folly::makeUnexpected("'" + keyPath + "' holds no unencrypted PEM private key");
  }
  if (!matches) {
    return folly::makeUnexpected(
        "the key in '" + keyPath + "' does not match the certificate in '" + certPath + "'"
    );
  }
  CertKeyPair pair{.certs = std::move(*certs), .key = std::move(key)};
  std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(
      SSL_CTX_new(TLS_client_method()),
      SSL_CTX_free
  );
  if (auto used = useCertKeyPair(ctx.get(), pair); used.hasError()) {
    return folly::makeUnexpected(
        "OpenSSL refused the certificate in '" + certPath + "': " + used.error()
    );
  }
  return pair;
}

} // namespace openmoq::moqx::config
