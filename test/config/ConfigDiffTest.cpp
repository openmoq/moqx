/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/ConfigDiff.h"
#include "config/loader/ConfigResolver.h"
#include "config/loader/Loader.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "TestUtils.h"

using namespace openmoq::moqx::config;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::Not;

namespace {

ListenerConfig makeListener(std::string name) {
  ListenerConfig listener{};
  listener.name = std::move(name);
  return listener;
}

ServiceConfig makeService(std::vector<std::string> listeners, std::string authority = "a.test") {
  ServiceConfig svc{};
  svc.match.push_back(ServiceConfig::MatchEntry{
      .authority = ServiceConfig::MatchEntry::ExactAuthority{std::move(authority)},
      .path = ServiceConfig::MatchEntry::PrefixPath{"/"},
  });
  svc.listeners = std::move(listeners);
  svc.maxSubscriptionBufferKb = 1024;
  return svc;
}

Config makeConfig(
    std::vector<std::string> listenerNames,
    std::vector<std::pair<std::string, ServiceConfig>> services
) {
  Config config{};
  config.relayID = "relay";
  config.cluster = ClusterConfig{.hopID = 7};
  for (auto& name : listenerNames) {
    config.listeners.push_back(makeListener(std::move(name)));
  }
  for (auto& [name, svc] : services) {
    config.services.emplace(std::move(name), std::move(svc));
  }
  return config;
}

ResolvedConfig makeCandidate(Config config) {
  return ResolvedConfig{
      .config = std::move(config),
      .warnings = {},
      .relayIdGenerated = false,
      .hopIdGenerated = false,
  };
}

std::vector<std::string> paths(const ReloadPlan& plan) {
  std::vector<std::string> out;
  for (const auto& change : plan.ignored) {
    out.push_back(change.path);
  }
  return out;
}

Config baseConfig() {
  return makeConfig({"public"}, {{"svc", makeService({"public"})}});
}

} // namespace

// --- Globals ---

TEST(PlanReload, IdenticalConfigPlansNothing) {
  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(baseConfig()));
  EXPECT_THAT(plan.ignored, IsEmpty());
  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_TRUE(plan.effective.services.contains("svc"));
}

// Resolves the same file twice so every value the resolver generates differs between the two
// sides. A new generated value that planReload does not account for shows up as an ignored change.
TEST(PlanReload, SameFileResolvedTwicePlansNothing) {
  test::TempYamlFile yaml(R"(
listeners:
  - name: main
    udp:
      socket:
        address: "::"
        port: 9668
    tls:
      insecure: true
services:
  default:
    max_subscription_buffer_kb: 1024
    match:
      - authority: {any: true}
        path: {prefix: "/"}
    cache:
      enabled: true
      max_tracks: 100
      max_groups_per_track: 3
admin:
  port: 9669
  address: "::1"
  plaintext: true
)");

  auto first = resolveConfig(loadConfig(yaml.path()));
  auto second = resolveConfig(loadConfig(yaml.path()));
  ASSERT_TRUE(first.hasValue()) << first.error();
  ASSERT_TRUE(second.hasValue()) << second.error();
  ASSERT_NE(first->config.relayID, second->config.relayID);
  ASSERT_NE(first->config.cluster->hopID, second->config.cluster->hopID);

  auto plan = planReload(*first, *second);

  EXPECT_THAT(plan.ignored, IsEmpty());
  EXPECT_THAT(plan.addedServices, IsEmpty());
}

TEST(PlanReload, GeneratedIdsAreNotReported) {
  auto current = makeCandidate(baseConfig());
  current.relayIdGenerated = true;
  current.hopIdGenerated = true;
  auto candidate = makeCandidate(baseConfig());
  candidate.config.relayID = "random-relay";
  candidate.config.cluster->hopID = 999;
  candidate.relayIdGenerated = true;
  candidate.hopIdGenerated = true;

  EXPECT_THAT(planReload(current, candidate).ignored, IsEmpty());
}

TEST(PlanReload, ExplicitIdChangesAreReported) {
  auto candidate = makeCandidate(baseConfig());
  candidate.config.relayID = "other";
  candidate.config.cluster->hopID = 999;

  EXPECT_THAT(
      paths(planReload(makeCandidate(baseConfig()), candidate)),
      ElementsAre("relay_id", "cluster")
  );
}

TEST(PlanReload, RemovedExplicitIdsAreReported) {
  auto current = makeCandidate(baseConfig());
  auto candidate = makeCandidate(baseConfig());
  candidate.config.relayID = "random-relay";
  candidate.config.cluster->hopID = 999;
  candidate.relayIdGenerated = true;
  candidate.hopIdGenerated = true;

  EXPECT_THAT(paths(planReload(current, candidate)), ElementsAre("relay_id", "cluster"));
}

TEST(PlanReload, NewlyExplicitIdsAreReported) {
  auto current = makeCandidate(baseConfig());
  current.relayIdGenerated = true;
  current.hopIdGenerated = true;
  auto candidate = makeCandidate(baseConfig());
  candidate.config.relayID = "explicit-relay";
  candidate.config.cluster->hopID = 999;

  EXPECT_THAT(paths(planReload(current, candidate)), ElementsAre("relay_id", "cluster"));
}

TEST(PlanReload, ClusterEnablementChangeReportedEvenWhenHopIdGenerated) {
  auto current = makeCandidate(baseConfig());
  current.hopIdGenerated = true;
  auto candidate = makeCandidate(baseConfig());
  candidate.config.cluster.reset();
  candidate.hopIdGenerated = true;

  EXPECT_THAT(paths(planReload(current, candidate)), ElementsAre("cluster"));
}

TEST(PlanReload, GlobalChangeIsIgnored) {
  auto candidate = makeCandidate(baseConfig());
  candidate.config.threads = 8;

  EXPECT_THAT(paths(planReload(makeCandidate(baseConfig()), candidate)), ElementsAre("threads"));
}

TEST(PlanReload, SwitchingClusterToFabricRequiresRestart) {
  auto candidate = makeCandidate(baseConfig());
  candidate.config.cluster.reset();
  candidate.config.fabric = FabricConfig{};

  EXPECT_THAT(
      paths(planReload(makeCandidate(baseConfig()), candidate)),
      ElementsAre("cluster", "fabric")
  );
}

TEST(PlanReload, GeneratedFabricNodeIdIsNotReported) {
  auto current = makeCandidate(baseConfig());
  current.relayIdGenerated = true;
  FabricConfig fabric{};
  fabric.nodeId = current.config.relayID;
  current.config.fabric = fabric;

  auto candidate = makeCandidate(baseConfig());
  candidate.relayIdGenerated = true;
  candidate.config.relayID = "other-generated";
  fabric.nodeId = candidate.config.relayID;
  candidate.config.fabric = fabric;

  EXPECT_THAT(planReload(current, candidate).ignored, IsEmpty());
}

// --- Existing services ---

TEST(PlanReload, RemovedServicesAreReportedInNameOrder) {
  auto current = makeConfig(
      {"public"},
      {{"b", makeService({"public"}, "b.test")}, {"a", makeService({"public"}, "a.test")}}
  );
  auto candidate = makeConfig({"public"}, {});

  EXPECT_THAT(
      paths(planReload(makeCandidate(current), makeCandidate(std::move(candidate)))),
      ElementsAre("services.a", "services.b")
  );
}

TEST(PlanReload, ChangedServiceIsReportedWithoutValues) {
  auto current = baseConfig();
  current.services.at("svc").auth.hmacKeys.push_back({.id = "k1", .secret = "old-secret"});
  auto candidate = current;
  candidate.services.at("svc").auth.hmacKeys[0].secret = "new-secret";

  auto plan = planReload(makeCandidate(current), makeCandidate(std::move(candidate)));

  ASSERT_THAT(paths(plan), ElementsAre("services.svc"));
  EXPECT_THAT(plan.ignored[0].reason, Not(testing::HasSubstr("secret")));
}

TEST(PlanReload, ListenerAddedInFileLeavesOmittedListenersServiceUnchanged) {
  auto candidate = makeConfig({"public", "extra"}, {{"svc", makeService({"public", "extra"})}});

  // Only the listeners section differs; the service resolved against the new file is not reported.
  EXPECT_THAT(
      paths(planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)))),
      ElementsAre("listeners")
  );
}

TEST(PlanReload, ChangedBindingsAreReportedSeparatelyFromOtherFields) {
  auto current = makeConfig({"a", "b"}, {{"svc", makeService({"a"})}});
  auto candidate = makeConfig({"a", "b"}, {{"svc", makeService({"a", "b"})}});

  EXPECT_THAT(
      paths(planReload(makeCandidate(current), makeCandidate(std::move(candidate)))),
      ElementsAre("services.svc.listeners")
  );
}

TEST(PlanReload, BindingsAndOtherFieldsBothReported) {
  auto current = makeConfig({"a", "b"}, {{"svc", makeService({"a"})}});
  auto candidate = makeConfig({"a", "b"}, {{"svc", makeService({"a", "b"})}});
  candidate.services.at("svc").maxSubscriptionBufferKb = 2048;

  EXPECT_THAT(
      paths(planReload(makeCandidate(current), makeCandidate(std::move(candidate)))),
      ElementsAre("services.svc.listeners", "services.svc")
  );
}

TEST(PlanReload, ReorderedListenersAndMatchEntriesAreNotReported) {
  auto current = makeConfig({"a", "b"}, {{"svc", makeService({"a", "b"})}});
  auto& currentMatch = current.services.at("svc").match;
  currentMatch.push_back(ServiceConfig::MatchEntry{
      .authority = ServiceConfig::MatchEntry::ExactAuthority{"b.test"},
      .path = ServiceConfig::MatchEntry::PrefixPath{"/"},
  });
  auto candidate = current;
  std::ranges::reverse(candidate.listeners);
  std::ranges::reverse(candidate.services.at("svc").listeners);
  std::ranges::reverse(candidate.services.at("svc").match);

  auto plan = planReload(makeCandidate(current), makeCandidate(std::move(candidate)));
  EXPECT_THAT(plan.ignored, IsEmpty());
}

// --- New services ---

TEST(PlanReload, NewServiceIsAdded) {
  auto candidate = baseConfig();
  candidate.services.emplace("new", makeService({"public"}, "b.test"));

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.ignored, IsEmpty());
  EXPECT_THAT(plan.addedServices, ElementsAre("new"));
  ASSERT_TRUE(plan.effective.services.contains("new"));
  EXPECT_TRUE(plan.effective.services.contains("svc"));
}

TEST(PlanReload, NewServiceAppliesNextToIgnoredChange) {
  auto candidate = baseConfig();
  candidate.threads = 8;
  candidate.services.emplace("new", makeService({"public"}, "b.test"));

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(paths(plan), ElementsAre("threads"));
  EXPECT_THAT(plan.addedServices, ElementsAre("new"));
}

TEST(PlanReload, NewServiceConflictingOnSharedListenerIsIgnored) {
  auto candidate = baseConfig();
  candidate.services.emplace("new", makeService({"public"}));

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(paths(plan), ElementsAre("services.new"));
  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_FALSE(plan.effective.services.contains("new"));
  EXPECT_THAT(plan.ignored[0].reason, testing::HasSubstr("'svc'"));
}

TEST(PlanReload, SameRuleOnDifferentListenersIsNotAConflict) {
  auto current = makeConfig({"a", "b"}, {{"svc", makeService({"a"})}});
  auto candidate = current;
  candidate.services.emplace("new", makeService({"b"}));

  auto plan = planReload(makeCandidate(std::move(current)), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.ignored, IsEmpty());
  EXPECT_THAT(plan.addedServices, ElementsAre("new"));
}

TEST(PlanReload, RenamedServiceCollidesWithItsOldRules) {
  auto candidate = makeConfig({"public"}, {{"renamed", makeService({"public"})}});

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(paths(plan), ElementsAre("services.svc", "services.renamed"));
  EXPECT_THAT(plan.addedServices, IsEmpty());
}

TEST(PlanReload, TwoNewServicesWithTheSameRuleKeepTheFirstByName) {
  auto candidate = baseConfig();
  candidate.services.emplace("b-new", makeService({"public"}, "n.test"));
  candidate.services.emplace("a-new", makeService({"public"}, "n.test"));

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.addedServices, ElementsAre("a-new"));
  EXPECT_THAT(paths(plan), ElementsAre("services.b-new"));
}

namespace {

// Resolves a file with one listener and the given services section, so rule authorities go
// through the resolver.
folly::Expected<ResolvedConfig, std::string> resolveWithServices(const std::string& services) {
  test::TempYamlFile yaml(R"(
listeners:
  - name: main
    udp:
      socket:
        address: "::"
        port: 9668
    tls:
      insecure: true
admin:
  port: 9669
  address: "::1"
  plaintext: true
)" + services);
  return resolveConfig(loadConfig(yaml.path()));
}

std::string serviceWithAuthorities(const std::string& name, std::vector<std::string> authorities) {
  std::string yaml = "  " + name + ":\n    max_subscription_buffer_kb: 1024\n    match:\n";
  for (const auto& authority : authorities) {
    yaml += "      - authority: {exact: \"" + authority + "\"}\n        path: {prefix: \"/\"}\n";
  }
  yaml += "    cache:\n      enabled: true\n      max_tracks: 100\n      max_groups_per_track: 3\n";
  return yaml;
}

} // namespace

TEST(PlanReload, RuleSpelledWithAPortIsNotAChange) {
  auto current = resolveWithServices("services:\n" + serviceWithAuthorities("svc", {"a.test"}));
  auto candidate =
      resolveWithServices("services:\n" + serviceWithAuthorities("svc", {"a.test", "a.test:443"}));
  ASSERT_TRUE(current.hasValue()) << current.error();
  ASSERT_TRUE(candidate.hasValue()) << candidate.error();

  auto plan = planReload(*current, *candidate);

  EXPECT_THAT(plan.ignored, IsEmpty());
  EXPECT_THAT(plan.addedServices, IsEmpty());
}

TEST(PlanReload, NewServiceDifferingOnlyByPortConflicts) {
  auto current = resolveWithServices("services:\n" + serviceWithAuthorities("running", {"a.test"}));
  auto candidate =
      resolveWithServices("services:\n" + serviceWithAuthorities("new", {"a.test:4433"}));
  ASSERT_TRUE(current.hasValue()) << current.error();
  ASSERT_TRUE(candidate.hasValue()) << candidate.error();

  auto plan = planReload(*current, *candidate);

  EXPECT_THAT(paths(plan), ElementsAre("services.running", "services.new"));
  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_THAT(plan.ignored[1].reason, testing::HasSubstr("'running'"));
}

ServiceConfig scopedService(std::string authority, uint64_t scopeId) {
  auto svc = makeService({"public"}, std::move(authority));
  svc.scopeId = scopeId;
  return svc;
}

Config fabricConfig(std::vector<std::pair<std::string, ServiceConfig>> services) {
  auto config = makeConfig({"public"}, std::move(services));
  config.cluster.reset();
  config.fabric = FabricConfig{};
  return config;
}

// The running service keeps scope 1 because its move to scope 2 needs a restart.
TEST(PlanReload, NewServiceInARunningServicesScopeIsIgnored) {
  auto current = fabricConfig({{"svc", scopedService("a.test", 1)}});
  auto candidate =
      fabricConfig({{"svc", scopedService("a.test", 2)}, {"new", scopedService("b.test", 1)}});

  auto plan = planReload(makeCandidate(std::move(current)), makeCandidate(std::move(candidate)));

  EXPECT_THAT(paths(plan), ElementsAre("services.svc", "services.new.scope_id"));
  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_FALSE(plan.effective.services.contains("new"));
}

TEST(PlanReload, NewServiceInAnUnusedScopeIsAdded) {
  auto current = fabricConfig({{"svc", scopedService("a.test", 1)}});
  auto candidate = current;
  candidate.services.emplace("new", scopedService("b.test", 2));

  auto plan = planReload(makeCandidate(std::move(current)), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.ignored, IsEmpty());
  EXPECT_THAT(plan.addedServices, ElementsAre("new"));
}

TEST(PlanReload, NewUpstreamServiceIsIgnoredWhileFabricRuns) {
  auto current = fabricConfig({{"svc", scopedService("a.test", 1)}});
  auto withUpstream = makeService({"public"}, "b.test");
  withUpstream.upstream = UpstreamConfig{.url = "moqt://upstream.test:4433"};
  auto withUpstreams = makeService({"public"}, "c.test");
  withUpstreams.upstreams = {UpstreamConfig{.url = "moqt://upstream.test:4433"}};
  auto candidate = makeConfig(
      {"public"},
      {{"svc", scopedService("a.test", 1)},
       {"up", std::move(withUpstream)},
       {"ups", std::move(withUpstreams)},
       {"local", makeService({"public"}, "d.test")}}
  );
  candidate.cluster.reset();

  auto plan = planReload(makeCandidate(std::move(current)), makeCandidate(std::move(candidate)));

  EXPECT_THAT(paths(plan), ElementsAre("fabric", "services.up.upstream", "services.ups.upstream"));
  EXPECT_THAT(plan.addedServices, ElementsAre("local"));
}

TEST(PlanReload, SharedScopeWithoutFabricIsNotAConflict) {
  auto current = makeConfig({"public"}, {{"svc", scopedService("a.test", 1)}});
  auto candidate = current;
  candidate.services.emplace("new", scopedService("b.test", 1));

  auto plan = planReload(makeCandidate(std::move(current)), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.ignored, IsEmpty());
  EXPECT_THAT(plan.addedServices, ElementsAre("new"));
}

TEST(PlanReload, NewServiceOnlyOnCandidateOnlyListenerIsIgnored) {
  auto candidate = makeConfig({"public", "extra"}, {{"svc", makeService({"public", "extra"})}});
  candidate.services.emplace("new", makeService({"extra"}, "b.test"));

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_THAT(
      paths(plan),
      ElementsAre("listeners", "services.new.listeners[extra]", "services.new")
  );
}

TEST(PlanReload, NewServiceOnRunningAndCandidateOnlyListenersAppliesOnRunningOnly) {
  auto candidate = makeConfig({"public", "extra"}, {{"svc", makeService({"public", "extra"})}});
  candidate.services.emplace("new", makeService({"public", "extra"}, "b.test"));

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.addedServices, ElementsAre("new"));
  EXPECT_THAT(paths(plan), ElementsAre("listeners", "services.new.listeners[extra]"));
  EXPECT_THAT(plan.effective.services.at("new").listeners, ElementsAre("public"));
}

namespace {

Config withSinks(std::vector<std::string> sinkNames) {
  auto config = baseConfig();
  config.logging = LoggingConfig{.access = AccessLogConfig{}};
  for (auto& name : sinkNames) {
    config.logging->access->sinks.push_back(AccessLogSinkConfig{.name = std::move(name)});
  }
  return config;
}

// Makes the sinks named in `sinkNames` the access log defaults, as service_defaults would.
Config withDefaultSinks(Config config, std::vector<std::string> sinkNames) {
  for (auto& name : sinkNames) {
    config.logging->access->serviceDefaults.sinks.push_back(
        AccessLogSinkSelectionConfig{.name = std::move(name)}
    );
  }
  return config;
}

ServiceConfig serviceSelecting(std::string authority, std::vector<std::string> sinkNames) {
  auto svc = makeService({"public"}, std::move(authority));
  for (auto& name : sinkNames) {
    svc.accessLog.sinks.push_back(AccessLogSinkSelectionConfig{.name = std::move(name)});
  }
  return svc;
}

} // namespace

TEST(PlanReload, NewServiceSelectingSinkMissingFromRunningConfigIsIgnored) {
  auto candidate = withSinks({"a", "b"});
  candidate.services.emplace("new", serviceSelecting("b.test", {"b"}));

  auto plan = planReload(makeCandidate(withSinks({"a"})), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_THAT(paths(plan), ElementsAre("logging", "services.new"));
  EXPECT_FALSE(plan.effective.services.contains("new"));
}

TEST(PlanReload, NewServiceSelectingSinkWithNoRunningAccessLogIsIgnored) {
  auto candidate = withSinks({"a"});
  candidate.services.emplace("new", serviceSelecting("b.test", {"a"}));

  auto plan = planReload(makeCandidate(baseConfig()), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_THAT(paths(plan), ElementsAre("logging", "services.new"));
}

TEST(PlanReload, NewServiceWithTheRunningAccessLogDefaultsIsAdded) {
  auto candidate = withDefaultSinks(withSinks({"a", "b"}), {"a"});
  candidate.services.emplace("new", serviceSelecting("b.test", {"a"}));

  auto plan = planReload(
      makeCandidate(withDefaultSinks(withSinks({"a"}), {"a"})),
      makeCandidate(std::move(candidate))
  );

  EXPECT_THAT(plan.addedServices, ElementsAre("new"));
  EXPECT_THAT(paths(plan), ElementsAre("logging"));
}

// The access log gates a new service by the running defaults, so a different policy would not
// take effect. An empty selection is such a policy.
TEST(PlanReload, NewServiceWithADifferentAccessLogPolicyIsIgnored) {
  auto running = withDefaultSinks(withSinks({"a"}), {"a"});
  auto candidate = running;
  candidate.services.emplace("none", makeService({"public"}, "none.test"));
  candidate.services.emplace("other", serviceSelecting("other.test", {"a"}));
  candidate.services.at("other").accessLog.sessionSample = 0.5;

  auto plan = planReload(makeCandidate(running), makeCandidate(std::move(candidate)));

  EXPECT_THAT(plan.addedServices, IsEmpty());
  EXPECT_THAT(paths(plan), ElementsAre("services.none.access_log", "services.other.access_log"));
}

TEST(PlanReload, SkippedSinkServiceDoesNotBlockLaterServiceOnSameRoute) {
  auto candidate = withDefaultSinks(withSinks({"a", "b"}), {"a"});
  candidate.services.emplace("a-new", serviceSelecting("n.test", {"b"}));
  candidate.services.emplace("b-new", serviceSelecting("n.test", {"a"}));

  auto plan = planReload(
      makeCandidate(withDefaultSinks(withSinks({"a"}), {"a"})),
      makeCandidate(std::move(candidate))
  );

  EXPECT_THAT(plan.addedServices, ElementsAre("b-new"));
  EXPECT_THAT(paths(plan), ElementsAre("logging", "services.a-new"));
}
