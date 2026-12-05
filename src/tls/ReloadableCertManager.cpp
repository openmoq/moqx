/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "tls/ReloadableCertManager.h"

#include "util/ForEachExec.h"

#include <fizz/backend/openssl/certificate/CertUtils.h>
#include <fizz/server/DefaultCertManager.h>
#include <folly/FileUtil.h>
#include <folly/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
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
  // Compared to detect an unchanged chain: intermediates and order count, the key does not.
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
  // An explicit empty password: with none, OpenSSL prompts on a terminal for an encrypted key.
  // Fizz checks that the key matches the leaf. The error names no path and no parser detail.
  if (fizz::openssl::CertUtils::makeSelfCert(
          cert,
          err,
          material.certChainPem,
          material.keyPem,
          std::string()
      ) == fizz::Status::Fail) {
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
  current_ = std::move(initial);
  *served_ = current_;
}

CertificateMetadata ReloadableCertManager::metadata() const {
  return current_->metadata;
}

PreparedCertificateUpdate ReloadableCertManager::prepare(const config::TlsMode& tlsMode) const {
  auto expected = current_;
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

void ReloadableCertManager::serveOn(std::vector<folly::EventBase*> evbs) {
  XCHECK(evbs_.empty()) << "serveOn must run only once";
  for (auto* evb : evbs) {
    // Waiting on a loop we are running on would deadlock.
    XCHECK(!evb->inRunningEventBaseThread()) << "serveOn: called from a serving thread";
  }
  evbs_ = std::move(evbs);
  folly::coro::blockingWait(publish(current_));
}

folly::coro::Task<CertificateInstallResult>
ReloadableCertManager::install(PreparedCertificateUpdate prepared) {
  if (!prepared.replacement_ || prepared.expected_ != current_) {
    co_return CertificateInstallResult::Stale;
  }
  if (prepared.replacement_ == current_) {
    co_return CertificateInstallResult::Unchanged;
  }
  current_ = std::move(prepared.replacement_);
  *served_ = current_;
  co_await publish(current_);
  co_return CertificateInstallResult::Applied;
}

folly::coro::Task<void>
ReloadableCertManager::publish(std::shared_ptr<const CertificateSnapshot> snapshot) {
  std::vector<folly::Executor::KeepAlive<>> execs;
  execs.reserve(evbs_.size());
  for (auto* evb : evbs_) {
    execs.push_back(folly::getKeepAliveToken(evb));
  }
  std::vector<std::shared_ptr<const CertificateSnapshot>> snapshots(execs.size(), snapshot);
  co_await forEachExec<folly::Unit>(
      std::move(execs),
      std::move(snapshots),
      [this](std::shared_ptr<const CertificateSnapshot> s) { return swap(std::move(s)); }
  );
}

folly::coro::Task<folly::Unit>
ReloadableCertManager::swap(std::shared_ptr<const CertificateSnapshot> snapshot) {
  *served_ = std::move(snapshot);
  co_return folly::unit;
}

fizz::Status ReloadableCertManager::getCert(
    fizz::CertMatch& ret,
    fizz::Error& err,
    const folly::Optional<std::string>& sni,
    const std::vector<fizz::SignatureScheme>& supportedSigSchemes,
    const std::vector<fizz::SignatureScheme>& peerSigSchemes,
    const fizz::ClientHello& chlo
) const {
  const auto& snapshot = *served_;
  if (!snapshot) {
    XLOG_EVERY_MS(ERR, 1000) << "TLS certificate requested on a thread that does not serve it";
    ret = folly::none;
    return fizz::Status::Success;
  }
  return snapshot->manager->getCert(ret, err, sni, supportedSigSchemes, peerSigSchemes, chlo);
}

std::shared_ptr<fizz::SelfCert> ReloadableCertManager::getCert(const std::string& identity) const {
  const auto& snapshot = *served_;
  return snapshot ? snapshot->manager->getCert(identity) : nullptr;
}

} // namespace openmoq::moqx::tls
