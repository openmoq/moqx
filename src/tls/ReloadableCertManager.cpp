/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "tls/ReloadableCertManager.h"

#include <fizz/backend/openssl/certificate/CertUtils.h>
#include <fizz/server/DefaultCertManager.h>
#include <folly/FileUtil.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

#include <array>
#include <cstdio>
#include <ctime>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace openmoq::moqx::tls {

struct CertificateSnapshot {
  std::shared_ptr<const fizz::server::CertManager> manager;
  CertificateMetadata metadata;
  // Equality includes intermediate certificates and ordering, without deriving
  // status from private key bytes or their encoding.
  std::vector<std::string> derChain;
};

namespace {

std::string fingerprint(const std::string& der) {
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest;
  unsigned int size = 0;
  if (EVP_Digest(der.data(), der.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1) {
    throw std::runtime_error("cannot fingerprint TLS certificate");
  }
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  result.reserve(size * 2);
  for (unsigned int i = 0; i < size; ++i) {
    result.push_back(hex[digest[i] >> 4]);
    result.push_back(hex[digest[i] & 0x0f]);
  }
  return result;
}

std::string expiry(const std::string& der) {
  const auto* data = reinterpret_cast<const unsigned char*>(der.data());
  std::unique_ptr<X509, decltype(&X509_free)> cert(
      d2i_X509(nullptr, &data, static_cast<long>(der.size())),
      &X509_free
  );
  std::tm time{};
  if (!cert || ASN1_TIME_to_tm(X509_get0_notAfter(cert.get()), &time) != 1) {
    throw std::runtime_error("cannot read TLS certificate expiry");
  }
  std::array<char, 32> formatted{};
  if (std::strftime(formatted.data(), formatted.size(), "%Y-%m-%dT%H:%M:%SZ", &time) == 0) {
    throw std::runtime_error("cannot format TLS certificate expiry");
  }
  return formatted.data();
}

std::shared_ptr<CertificateSnapshot> loadCertificate(const config::TlsMode& tlsMode) {
  const auto* tlsConfig = std::get_if<config::TlsConfig>(&tlsMode);
  if (!tlsConfig) {
    throw std::runtime_error("certificate reload is unavailable for an insecure listener");
  }

  config::TlsMaterial material;
  if (tlsConfig->material) {
    material = *tlsConfig->material;
  } else {
    if (!folly::readFile(tlsConfig->certFile.c_str(), material.certChainPem)) {
      throw std::runtime_error("cannot read TLS certificate file");
    }
    if (!folly::readFile(tlsConfig->keyFile.c_str(), material.keyPem)) {
      throw std::runtime_error("cannot read TLS private key file");
    }
  }

  std::unique_ptr<fizz::SelfCert> cert;
  fizz::Error err;
  // Fizz validates the leaf/key match. Never expose parser errors, paths or
  // candidate material through the operational result.
  if (fizz::openssl::CertUtils::makeSelfCert(cert, err, material.certChainPem, material.keyPem) ==
      fizz::Status::Fail) {
    throw std::runtime_error("invalid TLS certificate or private key");
  }
  fizz::CertificateMsg message;
  if (cert->getCertMessage(message, err) == fizz::Status::Fail ||
      message.certificate_list.empty()) {
    throw std::runtime_error("cannot read TLS certificate chain");
  }

  auto snapshot = std::make_shared<CertificateSnapshot>();
  for (const auto& entry : message.certificate_list) {
    if (!entry.cert_data) {
      throw std::runtime_error("invalid TLS certificate chain");
    }
    snapshot->derChain.push_back(entry.cert_data->to<std::string>());
  }
  snapshot->metadata.fingerprintSha256 = fingerprint(snapshot->derChain.front());
  snapshot->metadata.expiresAt = expiry(snapshot->derChain.front());
  auto manager = std::make_shared<fizz::server::DefaultCertManager>();
  manager->addCertAndSetDefault(std::move(cert));
  snapshot->manager = std::move(manager);
  return snapshot;
}

} // namespace

PreparedCertificateUpdate::PreparedCertificateUpdate(
    std::shared_ptr<const CertificateSnapshot> expected,
    std::shared_ptr<const CertificateSnapshot> replacement
)
    : expected_(std::move(expected)), replacement_(std::move(replacement)) {}

CertificateMetadata PreparedCertificateUpdate::metadata() const {
  return replacement_->metadata;
}

ReloadableCertManager::ReloadableCertManager(const config::TlsMode& tlsMode) {
  auto initial = loadCertificate(tlsMode);
  initial->metadata.generation = 1;
  snapshot_.store(std::move(initial));
}

CertificateMetadata ReloadableCertManager::metadata() const {
  return snapshot_.load()->metadata;
}

PreparedCertificateUpdate ReloadableCertManager::prepare(const config::TlsMode& tlsMode) const {
  auto expected = snapshot_.load();
  auto replacement = loadCertificate(tlsMode);
  if (replacement->derChain == expected->derChain) {
    return PreparedCertificateUpdate(expected, expected);
  }
  if (expected->metadata.generation == std::numeric_limits<uint64_t>::max()) {
    throw std::runtime_error("TLS certificate generation exhausted");
  }
  replacement->metadata.generation = expected->metadata.generation + 1;
  return PreparedCertificateUpdate(std::move(expected), std::move(replacement));
}

CertificateInstallResult ReloadableCertManager::install(const PreparedCertificateUpdate& prepared
) noexcept {
  auto expected = prepared.expected_;
  if (!expected || !prepared.replacement_ ||
      !snapshot_.compare_exchange_strong(expected, prepared.replacement_)) {
    return CertificateInstallResult::Stale;
  }
  return prepared.expected_ == prepared.replacement_ ? CertificateInstallResult::Unchanged
                                                     : CertificateInstallResult::Applied;
}

fizz::Status ReloadableCertManager::getCert(
    fizz::CertMatch& ret,
    fizz::Error& err,
    const folly::Optional<std::string>& sni,
    const std::vector<fizz::SignatureScheme>& supportedSigSchemes,
    const std::vector<fizz::SignatureScheme>& peerSigSchemes,
    const fizz::ClientHello& chlo
) const {
  return snapshot_.load()
      ->manager->getCert(ret, err, sni, supportedSigSchemes, peerSigSchemes, chlo);
}

std::shared_ptr<fizz::SelfCert> ReloadableCertManager::getCert(const std::string& identity) const {
  return snapshot_.load()->manager->getCert(identity);
}

} // namespace openmoq::moqx::tls
