/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/Config.h"

#include <fizz/server/CertManager.h>
#include <folly/ThreadLocal.h>
#include <folly/coro/Task.h>
#include <folly/io/async/EventBase.h>

#include <memory>
#include <string>
#include <vector>

namespace openmoq::moqx::tls {

// Public identity of a served certificate.
struct CertificateMetadata {
  std::string fingerprintSha256; // Leaf DER, lowercase hex.
  std::string expiresAt;         // Leaf notAfter, UTC ISO 8601.
  bool operator==(const CertificateMetadata&) const = default;
};

struct CertificateSnapshot;

// Shared by the Fizz context and its ticket cipher, so a reload keeps both and the ticket keys.
// Each serving thread reads its own copy, swapped on its EventBase, so a handshake takes no lock.
// All but getCert() run on one thread at a time (main in the relay), which also holds a copy.
class ReloadableCertManager final : public fizz::server::CertManager {
public:
  explicit ReloadableCertManager(const config::TlsMode& tlsMode);

  CertificateMetadata metadata() const;

  // The listener's I/O threads. Gives each the current certificate and blocks until all have it.
  // Call once, before the listener accepts, and never from one of `evbs`.
  void serveOn(std::vector<folly::EventBase*> evbs);

  // Loads `tlsMode` and completes once every serving thread has it. If it does not load, throws an
  // error that names no path or material and keeps the current certificate. Insecure mode is
  // unsupported. Never await it from a serving thread.
  folly::coro::Task<void> install(config::TlsMode tlsMode);

  // A thread that holds no copy finds no certificate.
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
  folly::coro::Task<void> publish(std::shared_ptr<const CertificateSnapshot> snapshot);
  folly::coro::Task<folly::Unit> swap(std::shared_ptr<const CertificateSnapshot> snapshot);

  std::shared_ptr<const CertificateSnapshot> current_;
  std::vector<folly::EventBase*> evbs_;
  folly::ThreadLocal<std::shared_ptr<const CertificateSnapshot>> served_;
};

} // namespace openmoq::moqx::tls
