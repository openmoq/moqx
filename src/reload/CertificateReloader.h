/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/Config.h"
#include "tls/ReloadableCertManager.h"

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

// A handle to the manager actually used by a serving listener. No handle means
// the backend cannot report or replace its certificate through this interface.
struct CertificateListener {
  std::string name;
  config::QuicStack backend;
  bool secure;
  std::shared_ptr<tls::ReloadableCertManager> manager;
};

// Driven exclusively by ConfigReloader on the main EventBase. Preparation of
// every supported listener completes before installation starts. Installation
// is atomic per manager; it is not a cross-listener transaction. Unsupported
// backends remain unchanged and are reported even if supported listeners apply.
class CertificateReloader {
public:
  explicit CertificateReloader(std::vector<CertificateListener> listeners);

  CertificateReloadResult reload(const config::Config& candidate);
  CertificateReloadResult loadFailed();

  // Preserve running TLS source configuration only for confirmed installations.
  // Other listener fields retain the normal restart-required behavior.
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
