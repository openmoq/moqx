/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "reload/CertificateReloader.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace openmoq::moqx::reload {
namespace {

std::string backendName(config::QuicStack backend) {
  switch (backend) {
  case config::QuicStack::Mvfst:
    return "mvfst";
  case config::QuicStack::Picoquic:
    return "picoquic";
  case config::QuicStack::ProxygenQmux:
    return "qmux";
  }
  return "unknown";
}

const config::ListenerConfig* findListener(const config::Config& config, const std::string& name) {
  auto it = std::ranges::find(config.listeners, name, &config::ListenerConfig::name);
  return it == config.listeners.end() ? nullptr : &*it;
}

std::string aggregate(const std::vector<ListenerCertificateResult>& results) {
  bool applied = false, confirmed = false, rejected = false, unsupported = false;
  for (const auto& r : results) {
    applied |= r.status == "applied";
    confirmed |= r.status == "applied" || r.status == "unchanged";
    rejected |= r.status == "rejected" || r.status == "not_applied";
    unsupported |= r.status == "unsupported";
  }
  if (confirmed && (rejected || unsupported))
    return "partial";
  if (rejected)
    return "rejected";
  if (unsupported)
    return "unsupported";
  if (applied)
    return "applied";
  return confirmed ? "unchanged" : "not_applicable";
}

} // namespace

CertificateReloader::CertificateReloader(std::vector<CertificateListener> listeners)
    : listeners_(std::move(listeners)) {}

CertificateReloadResult CertificateReloader::snapshot() {
  CertificateReloadResult out;
  out.attempt = ++attempt_;
  for (const auto& listener : listeners_) {
    ListenerCertificateResult r;
    r.listener = listener.name;
    r.backend = backendName(listener.backend);
    if (!listener.secure) {
      r.status = "not_applicable";
    } else if (!listener.manager) {
      r.status = "unsupported";
      r.error = "backend_reload_unavailable";
    } else {
      r.status = "not_applied";
      r.applied = listener.manager->metadata();
    }
    out.listeners.push_back(std::move(r));
  }
  return out;
}

CertificateReloadResult CertificateReloader::loadFailed() {
  auto out = snapshot();
  out.status = "rejected";
  for (auto& r : out.listeners) {
    if (r.status == "not_applied")
      r.error = "configuration_load_failed";
  }
  return out;
}

CertificateReloadResult CertificateReloader::reload(const config::Config& candidate) {
  auto out = snapshot();
  // A certificate update cannot create a new listener, change its backend, or
  // switch between built-in insecure and configured credentials.
  bool topologyChanged = candidate.listeners.size() != listeners_.size();
  for (const auto& listener : listeners_) {
    const auto* next = findListener(candidate, listener.name);
    if (!next || next->quicStack != listener.backend ||
        std::holds_alternative<config::TlsConfig>(next->tlsMode) != listener.secure) {
      topologyChanged = true;
    }
  }
  if (topologyChanged) {
    out.status = "rejected";
    for (auto& r : out.listeners) {
      if (r.status != "unsupported") {
        r.status = "not_applied";
        r.error = "listener_change_requires_restart";
      }
    }
    return out;
  }

  std::vector<std::optional<tls::PreparedCertificateUpdate>> prepared(listeners_.size());
  bool prepareFailed = false;
  for (size_t i = 0; i < listeners_.size(); ++i) {
    const auto& listener = listeners_[i];
    if (!listener.secure || !listener.manager)
      continue;
    try {
      prepared[i] = listener.manager->prepare(findListener(candidate, listener.name)->tlsMode);
    } catch (const std::exception&) {
      prepareFailed = true;
      out.listeners[i].status = "rejected";
      out.listeners[i].error = "invalid_certificate";
    }
  }
  if (prepareFailed) {
    for (auto& r : out.listeners) {
      if (r.status == "not_applied")
        r.error = "batch_preparation_failed";
    }
  } else {
    bool stale = false;
    for (size_t i = 0; i < listeners_.size(); ++i) {
      if (!prepared[i])
        continue;
      auto& r = out.listeners[i];
      if (stale) {
        r.error = "batch_installation_stopped";
        continue;
      }
      switch (listeners_[i].manager->install(*prepared[i])) {
      case tls::CertificateInstallResult::Applied:
        r.status = "applied";
        break;
      case tls::CertificateInstallResult::Unchanged:
        r.status = "unchanged";
        break;
      case tls::CertificateInstallResult::Stale:
        r.status = "rejected";
        r.error = "stale_preparation";
        stale = true;
        break;
      }
    }
  }
  // Observe serving managers, including a superseding update, rather than
  // reporting the intended candidate as installed after failure.
  for (size_t i = 0; i < listeners_.size(); ++i) {
    if (listeners_[i].secure && listeners_[i].manager)
      out.listeners[i].applied = listeners_[i].manager->metadata();
  }
  out.status = aggregate(out.listeners);
  return out;
}

void CertificateReloader::applyConfig(
    config::Config& running,
    const config::Config& candidate,
    const CertificateReloadResult& result
) const {
  for (const auto& r : result.listeners) {
    if (r.status != "applied" && r.status != "unchanged")
      continue;
    auto it = std::ranges::find(running.listeners, r.listener, &config::ListenerConfig::name);
    const auto* next = findListener(candidate, r.listener);
    if (it != running.listeners.end() && next)
      it->tlsMode = next->tlsMode;
  }
}

} // namespace openmoq::moqx::reload
