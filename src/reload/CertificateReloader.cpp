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

const config::ListenerConfig* findListener(const config::Config& config, const std::string& name) {
  auto it = std::ranges::find(config.listeners, name, &config::ListenerConfig::name);
  return it == config.listeners.end() ? nullptr : &*it;
}

} // namespace

std::string_view certificateStatusName(CertificateStatus status) {
  switch (status) {
  case CertificateStatus::Applied:
    return "applied";
  case CertificateStatus::Rejected:
    return "rejected";
  case CertificateStatus::Unsupported:
    return "unsupported";
  }
  return "unknown";
}

CertificateReloader::CertificateReloader(std::vector<CertificateListener> listeners)
    : listeners_(std::move(listeners)) {}

folly::coro::Task<std::vector<ListenerCertificateResult>>
CertificateReloader::reload(const config::Config& candidate) {
  std::vector<ListenerCertificateResult> out;
  for (const auto& listener : listeners_) {
    auto& r = out.emplace_back();
    r.listener = listener.name;
    if (!listener.manager) {
      r.status = CertificateStatus::Unsupported;
      r.error = "this listener's backend cannot reload certificates";
      continue;
    }
    const auto* next = findListener(candidate, listener.name);
    if (!next || !std::holds_alternative<config::TlsConfig>(next->tlsMode)) {
      r.status = CertificateStatus::Rejected;
      r.error = "the new config has no TLS certificate for this listener";
    } else {
      try {
        co_await listener.manager->install(next->tlsMode);
        r.status = CertificateStatus::Applied;
      } catch (const std::exception& ex) {
        r.status = CertificateStatus::Rejected;
        r.error = ex.what();
      }
    }
    r.serving = listener.manager->metadata();
  }
  co_return out;
}

void CertificateReloader::applyConfig(
    config::Config& running,
    const config::Config& candidate,
    const std::vector<ListenerCertificateResult>& results
) const {
  for (const auto& r : results) {
    if (r.status != CertificateStatus::Applied) {
      continue;
    }
    auto it = std::ranges::find(running.listeners, r.listener, &config::ListenerConfig::name);
    const auto* next = findListener(candidate, r.listener);
    if (it != running.listeners.end() && next) {
      it->tlsMode = next->tlsMode;
    }
  }
}

} // namespace openmoq::moqx::reload
