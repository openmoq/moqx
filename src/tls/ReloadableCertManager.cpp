/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "tls/ReloadableCertManager.h"

#include "util/ForEachExec.h"

#include <fizz/backend/openssl/certificate/CertUtils.h>
#include <fizz/server/DefaultCertManager.h>
#include <fmt/chrono.h>
#include <folly/FileUtil.h>
#include <folly/String.h>
#include <folly/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <folly/ssl/OpenSSLCertUtils.h>

#include <ctime>
#include <stdexcept>
#include <utility>
#include <vector>

namespace openmoq::moqx::tls {

struct CertificateSnapshot {
  std::shared_ptr<const fizz::server::CertManager> manager;
  CertificateMetadata metadata;
};

namespace {

CertificateMetadata readMetadata(const std::string& der) {
  using folly::ssl::OpenSSLCertUtils;
  const auto cert = OpenSSLCertUtils::derDecode(folly::StringPiece(der));
  // Not asnTimeToTimepoint(): its nanosecond time_point overflows after 2262.
  std::tm expiry{};
  if (ASN1_TIME_to_tm(X509_get0_notAfter(cert.get()), &expiry) != 1) {
    throw std::runtime_error("cannot read TLS certificate expiry");
  }
  const auto digest = OpenSSLCertUtils::getDigestSha256(*cert);
  return {
      .fingerprintSha256 = folly::hexlify(folly::ByteRange(digest)),
      .expiresAt = fmt::format("{:%FT%TZ}", expiry),
  };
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
  const auto leaf = cert->getDER();
  if (!leaf) {
    throw std::runtime_error("cannot read TLS certificate");
  }
  auto snapshot = std::make_shared<CertificateSnapshot>();
  snapshot->metadata = readMetadata(*leaf);
  auto manager = std::make_shared<fizz::server::DefaultCertManager>();
  manager->addCertAndSetDefault(std::move(cert));
  snapshot->manager = std::move(manager);
  return snapshot;
}

} // namespace

ReloadableCertManager::ReloadableCertManager(const config::TlsMode& tlsMode)
    : current_(loadCertificate(tlsMode)) {
  *served_ = current_;
}

CertificateMetadata ReloadableCertManager::metadata() const {
  return current_->metadata;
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

folly::coro::Task<void> ReloadableCertManager::install(config::TlsMode tlsMode) {
  std::shared_ptr<const CertificateSnapshot> next = loadCertificate(tlsMode);
  co_await publish(next);
  *served_ = next;
  current_ = std::move(next);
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
