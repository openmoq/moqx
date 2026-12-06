/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/Config.h"
#include "tls/ReloadableCertManager.h"

#include <folly/coro/Task.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace openmoq::moqx::reload {

struct ListenerCertificateResult {
  std::string listener;
  std::string status; // applied, rejected or unsupported
  std::string error;  // Why it was not applied. Names no path or key material.
  std::optional<tls::CertificateMetadata> serving; // Empty when unsupported.
};

// A secure listener. `manager` is null when its backend cannot reload certificates.
struct CertificateListener {
  std::string name;
  std::shared_ptr<tls::ReloadableCertManager> manager;
};

// Driven by ConfigReloader on the main EventBase. Listeners install one after another; one that
// fails keeps its certificate and does not stop the others.
class CertificateReloader {
public:
  explicit CertificateReloader(std::vector<CertificateListener> listeners);

  // Completes once every serving thread of every applied listener has its new certificate.
  // `candidate` must outlive the task.
  folly::coro::Task<std::vector<ListenerCertificateResult>> reload(const config::Config& candidate);

  // Copies the TLS source of each applied listener into `running`.
  void applyConfig(
      config::Config& running,
      const config::Config& candidate,
      const std::vector<ListenerCertificateResult>& results
  ) const;

private:
  std::vector<CertificateListener> listeners_;
};

} // namespace openmoq::moqx::reload
