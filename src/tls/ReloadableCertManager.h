/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/Config.h"

#include <fizz/server/CertManager.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace openmoq::moqx::tls {

// Only public certificate metadata is exposed. Generation starts at one and
// advances when the served DER certificate chain changes.
struct CertificateMetadata {
  uint64_t generation{0};
  std::string fingerprintSha256;
  std::string expiresAt; // Leaf notAfter, UTC ISO 8601.
  bool operator==(const CertificateMetadata&) const = default;
};

struct CertificateSnapshot;
class ReloadableCertManager;

class PreparedCertificateUpdate {
public:
  CertificateMetadata metadata() const;

private:
  friend class ReloadableCertManager;
  PreparedCertificateUpdate(
      std::shared_ptr<const CertificateSnapshot> expected,
      std::shared_ptr<const CertificateSnapshot> replacement
  );

  std::shared_ptr<const CertificateSnapshot> expected_;
  std::shared_ptr<const CertificateSnapshot> replacement_;
};

enum class CertificateInstallResult { Applied, Unchanged, Stale };

// Both the Fizz context and its ticket cipher retain this stable object. Each
// lookup uses one immutable snapshot; already-returned certificates remain valid
// across a reload. No Fizz context or ticket encryption key is replaced.
class ReloadableCertManager final : public fizz::server::CertManager {
public:
  explicit ReloadableCertManager(const config::TlsMode& tlsMode);

  CertificateMetadata metadata() const;

  // Reads and validates a candidate without changing serving state. Throws a
  // sanitized error for invalid material. Call for every selected listener
  // before installing any update. Insecure mode is unsupported.
  PreparedCertificateUpdate prepare(const config::TlsMode& tlsMode) const;

  // Performs no parsing or allocation. Rejects preparations made against a
  // superseded snapshot. Atomicity is per manager, not across listeners.
  CertificateInstallResult install(const PreparedCertificateUpdate& prepared) noexcept;

  fizz::Status getCert(
      fizz::CertMatch& ret,
      fizz::Error& err,
      const folly::Optional<std::string>& sni,
      const std::vector<fizz::SignatureScheme>& supportedSigSchemes,
      const std::vector<fizz::SignatureScheme>& peerSigSchemes,
      const fizz::ClientHello& chlo
  ) const override;

  std::shared_ptr<fizz::SelfCert> getCert(const std::string& identity) const override;

private:
  std::atomic<std::shared_ptr<const CertificateSnapshot>> snapshot_;
};

} // namespace openmoq::moqx::tls
