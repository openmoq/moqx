/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/ConfigDiff.h"

#include <algorithm>
#include <string>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <folly/String.h>

namespace openmoq::moqx::config {

namespace {

template <typename T>
void compareGlobal(
    std::vector<IgnoredChange>& ignored,
    std::string path,
    const T& current,
    const T& candidate
) {
  if (!(current == candidate)) {
    ignored.push_back({std::move(path), "requires restart"});
  }
}

// Equality ignoring order, for lists that are lookup sets.
template <typename T> bool sameElements(const std::vector<T>& a, const std::vector<T>& b) {
  return a.size() == b.size() && std::ranges::is_permutation(a, b);
}

void diffGlobals(
    const ResolvedConfig& currentResolved,
    const ResolvedConfig& candidate,
    std::vector<IgnoredChange>& ignored
) {
  const Config& candidateConfig = candidate.config;
  // A new Config field fails to compile here: decide whether reload can apply it, then compare
  // it below. Services are diffed separately.
  const auto& [listeners, services, admin, relayID, threads, useRelayThread, useLocalForwarders, mvfstBpfSteering, logging, cluster, fabric, mosh, drain] =
      currentResolved.config;
  (void)services;

  if (!sameElements(listeners, candidateConfig.listeners)) {
    ignored.push_back({"listeners", "requires restart"});
  }
  compareGlobal(ignored, "admin", admin, candidateConfig.admin);
  compareGlobal(ignored, "logging", logging, candidateConfig.logging);
  compareGlobal(ignored, "drain", drain, candidateConfig.drain);
  compareGlobal(ignored, "threads", threads, candidateConfig.threads);
  compareGlobal(ignored, "use_relay_thread", useRelayThread, candidateConfig.useRelayThread);
  compareGlobal(
      ignored,
      "use_local_forwarders",
      useLocalForwarders,
      candidateConfig.useLocalForwarders
  );
  compareGlobal(ignored, "mvfst_bpf_steering", mvfstBpfSteering, candidateConfig.mvfstBpfSteering);

  // A generated ID is random per resolve, so it only compares equal when both sides were
  // generated. An explicit ID that was removed (or newly set) is a real change.
  if (!(currentResolved.relayIdGenerated && candidate.relayIdGenerated)) {
    compareGlobal(ignored, "relay_id", relayID, candidateConfig.relayID);
  }

  // Same for hop_id, but keep comparing the rest of the cluster config.
  auto candidateCluster = candidateConfig.cluster;
  if (candidateCluster && cluster && currentResolved.hopIdGenerated && candidate.hopIdGenerated) {
    candidateCluster->hopID = cluster->hopID;
  }
  compareGlobal(ignored, "cluster", cluster, candidateCluster);

  // Peering starts with the process. A generated node id follows relay_id, so it is not a
  // separate change when both sides generated that id.
  auto candidateFabric = candidateConfig.fabric;
  if (candidateFabric && fabric && currentResolved.relayIdGenerated && candidate.relayIdGenerated &&
      candidateFabric->nodeId == candidateConfig.relayID && fabric->nodeId == relayID) {
    candidateFabric->nodeId = fabric->nodeId;
  }
  compareGlobal(ignored, "fabric", fabric, candidateFabric);

  auto candidateMosh = candidateConfig.mosh;
  if (candidateMosh && mosh && currentResolved.moshNodeIdGenerated &&
      candidate.moshNodeIdGenerated) {
    candidateMosh->nodeId = mosh->nodeId;
  }
  compareGlobal(ignored, "mosh", mosh, candidateMosh);
}

std::vector<std::string>
sortedServiceNames(const folly::F14FastMap<std::string, ServiceConfig>& services) {
  std::vector<std::string> names;
  names.reserve(services.size());
  for (const auto& [name, _] : services) {
    names.push_back(name);
  }
  std::sort(names.begin(), names.end());
  return names;
}

// Candidate order, minus listeners that are not running.
std::vector<std::string> bindingsOnCurrentListeners(
    const std::vector<std::string>& candidateListeners,
    const std::unordered_set<std::string>& currentListenerNames
) {
  std::vector<std::string> kept;
  for (const auto& listener : candidateListeners) {
    if (currentListenerNames.contains(listener)) {
      kept.push_back(listener);
    }
  }
  return kept;
}

std::vector<std::string> sharedListeners(
    const std::vector<std::string>& listeners,
    const std::vector<std::string>& otherListeners
) {
  std::vector<std::string> shared;
  for (const auto& listener : listeners) {
    if (std::ranges::find(otherListeners, listener) != otherListeners.end()) {
      shared.push_back(listener);
    }
  }
  return shared;
}

bool sharesMatchRule(const ServiceConfig& a, const ServiceConfig& b) {
  return std::ranges::any_of(a.match, [&](const auto& entry) {
    return std::ranges::find(b.match, entry) != b.match.end();
  });
}

void diffExistingServices(
    const Config& current,
    const Config& candidate,
    const std::unordered_set<std::string>& currentListenerNames,
    std::vector<IgnoredChange>& ignored
) {
  for (const auto& name : sortedServiceNames(current.services)) {
    const auto path = "services." + name;
    auto it = candidate.services.find(name);
    if (it == candidate.services.end()) {
      ignored.push_back({path, "removed from the file; the service keeps running"});
      continue;
    }
    ServiceConfig candidateService = it->second;
    candidateService.listeners =
        bindingsOnCurrentListeners(candidateService.listeners, currentListenerNames);
    const ServiceConfig& currentService = current.services.at(name);
    if (!sameElements(candidateService.listeners, currentService.listeners)) {
      ignored.push_back(
          {path + ".listeners", "bindings differ from the running service; restart required"}
      );
    }
    candidateService.listeners = currentService.listeners;
    if (sameElements(candidateService.match, currentService.match)) {
      candidateService.match = currentService.match;
    }
    if (!(currentService == candidateService)) {
      ignored.push_back({path, "changed; restart required"});
    }
  }
}

// Sinks come from the running logging config, since logging changes need a restart.
const AccessLogSinkSelectionConfig* findMissingSink(
    const AccessLogServiceConfig& accessLog,
    const std::optional<LoggingConfig>& logging
) {
  for (const auto& selection : accessLog.sinks) {
    const bool defined = logging && logging->access &&
                         std::ranges::any_of(logging->access->sinks, [&](const auto& sink) {
                           return sink.name == selection.name;
                         });
    if (!defined)
      return &selection;
  }
  return nullptr;
}

void planNewServices(
    const Config& current,
    const Config& candidate,
    const std::unordered_set<std::string>& currentListenerNames,
    ReloadPlan& plan
) {
  for (const auto& name : sortedServiceNames(candidate.services)) {
    if (current.services.contains(name))
      continue;
    auto svc = candidate.services.at(name);
    const auto path = "services." + name;
    auto finalListeners = bindingsOnCurrentListeners(svc.listeners, currentListenerNames);
    for (const auto& listener : svc.listeners) {
      if (!currentListenerNames.contains(listener)) {
        plan.ignored.push_back(
            {path + ".listeners[" + listener + "]", "listener is not running; restart required"}
        );
      }
    }
    if (finalListeners.empty()) {
      plan.ignored.push_back({path, "no running listener to bind to"});
      continue;
    }

    if (const auto* missing = findMissingSink(svc.accessLog, plan.effective.logging)) {
      plan.ignored.push_back(
          {path,
           "access log sink '" + missing->name +
               "' is not in the running logging config; restart required"}
      );
      continue;
    }

    // The access log's per-service table is built at startup, so a new service is gated by the
    // running defaults. Add it only if its resolved policy is the same.
    const auto* access = plan.effective.logging && plan.effective.logging->access
                             ? &*plan.effective.logging->access
                             : nullptr;
    if (access && !access->sinks.empty() && !(svc.accessLog == access->serviceDefaults)) {
      plan.ignored.push_back(
          {path + ".access_log", "differs from the running service_defaults; restart required"}
      );
      continue;
    }

    // Fabric runs until a restart, even when the file removes it.
    if (plan.effective.fabric && (svc.upstream || !svc.upstreams.empty())) {
      plan.ignored.push_back(
          {path + ".upstream",
           "fabric is running and cannot be combined with an upstream; "
           "restart required"}
      );
      continue;
    }

    // plan.effective holds the running services plus the ones added so far.
    bool conflicted = false;
    for (const auto& other : sortedServiceNames(plan.effective.services)) {
      const auto& otherSvc = plan.effective.services.at(other);
      // A running service keeps its scope across reloads, so check against it, not the file.
      // MOSH reads an absent scope_id as Scope 0.
      const bool fabricClash =
          plan.effective.fabric && svc.scopeId && svc.scopeId == otherSvc.scopeId;
      const bool moshClash =
          plan.effective.mosh && svc.scopeId.value_or(0) == otherSvc.scopeId.value_or(0);
      if (fabricClash || moshClash) {
        conflicted = true;
        plan.ignored.push_back(
            {path + ".scope_id",
             "scope_id " + std::to_string(svc.scopeId.value_or(0)) + " is used by service '" +
                 other + "'; restart required"}
        );
        continue;
      }
      auto shared = sharedListeners(finalListeners, otherSvc.listeners);
      if (shared.empty() || !sharesMatchRule(svc, otherSvc))
        continue;
      conflicted = true;
      plan.ignored.push_back(
          {path,
           "route conflicts with service '" + other + "' on listener(s) '" +
               folly::join("', '", shared) + "'; restart required"}
      );
    }
    if (conflicted)
      continue;

    svc.listeners = std::move(finalListeners);
    plan.addedServices.push_back(name);
    plan.effective.services.emplace(name, std::move(svc));
  }
}

} // namespace

ReloadPlan planReload(const ResolvedConfig& current, const ResolvedConfig& candidate) {
  std::unordered_set<std::string> currentListenerNames;
  for (const auto& listener : current.config.listeners) {
    currentListenerNames.insert(listener.name);
  }

  ReloadPlan plan{.effective = current.config};
  diffGlobals(current, candidate, plan.ignored);
  diffExistingServices(current.config, candidate.config, currentListenerNames, plan.ignored);
  planNewServices(current.config, candidate.config, currentListenerNames, plan);
  return plan;
}

} // namespace openmoq::moqx::config
