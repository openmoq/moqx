/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/Config.h"
#include "tls/ReloadableCertManager.h"

#include <folly/coro/Task.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace openmoq::moqx::reload {

struct ListenerCertificateResult {
  std::string listener;
  std::string backend;
  std::string status;
  std::string error; // Fixed code, empty on success. Never parser output or key material.
  std::optional<tls::CertificateMetadata> applied;
};

struct CertificateReloadResult {
  uint64_t attempt{0}; // Reload attempts, distinct from service/certificate generations.
  std::string status;
  std::vector<ListenerCertificateResult> listeners;
};

// The manager a listener serves from; null when its backend cannot reload certificates.
struct CertificateListener {
  std::string name;
  config::QuicStack backend;
  bool secure;
  std::shared_ptr<tls::ReloadableCertManager> manager;
};

// Driven by ConfigReloader on the main EventBase. Every supported listener is prepared before any
// is installed; listeners are then installed one after another, with no cross-listener
// transaction. Unsupported backends stay unchanged and are reported even if others apply.
class CertificateReloader {
public:
  explicit CertificateReloader(std::vector<CertificateListener> listeners);

  // Completes once every serving thread of every applied listener has the new certificate.
  // `candidate` must outlive the task.
  folly::coro::Task<CertificateReloadResult> reload(const config::Config& candidate);
  CertificateReloadResult loadFailed();

  // Copies the TLS source of each applied or unchanged listener into `running`; other listener
  // fields stay as they are.
  void applyConfig(
      config::Config& running,
      const config::Config& candidate,
      const CertificateReloadResult& result
  ) const;

private:
  CertificateReloadResult snapshot();
  std::vector<CertificateListener> listeners_;
  uint64_t attempt_{0};
};

} // namespace openmoq::moqx::reload
