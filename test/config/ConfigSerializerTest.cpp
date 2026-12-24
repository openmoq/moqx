/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/ConfigSerializer.h"

#include <map>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <rfl/num_fields.hpp>

// Drift guard: rfl reflects the field count of each resolved Config struct. If
// you add or remove a field in Config.h, the matching assert fails and you must
// bump the count *and* update serializeConfig() in ConfigSerializer.h. This is
// the single tripwire that keeps the serializer in sync with the config types.
//
// rfl lives only in the loader/test targets (moqx_config stays rfl-free), so
// the check lives here rather than next to the serializer.
namespace {
using namespace openmoq::moqx::config;

static_assert(rfl::num_fields<Config> == 13, "Config changed — update serializeConfig()");
static_assert(
    rfl::num_fields<ClusterConfig> == 1,
    "ClusterConfig changed — update serializeConfig()"
);
static_assert(
    rfl::num_fields<FabricConfig> == 10,
    "FabricConfig changed — update serializeConfig()"
);
static_assert(
    rfl::num_fields<FabricTlsConfig> == 2,
    "FabricTlsConfig changed — update serializeConfig()"
);
static_assert(rfl::num_fields<FabricPeer> == 3, "FabricPeer changed — update serializeConfig()");
static_assert(
    rfl::num_fields<ListenerConfig> == 7,
    "ListenerConfig changed — update serializeConfig()"
);
static_assert(rfl::num_fields<TlsConfig> == 4, "TlsConfig changed — update serializeTls()");
static_assert(rfl::num_fields<QuicConfig> == 12, "QuicConfig changed — update serializeQuic()");
static_assert(rfl::num_fields<MvfstConfig> == 17, "MvfstConfig changed — update serializeMvfst()");
static_assert(
    rfl::num_fields<MvfstConfig::BBR> == 5,
    "MvfstConfig::BBR changed — update serializeMvfst()"
);
static_assert(
    rfl::num_fields<MvfstConfig::BBR2> == 11,
    "MvfstConfig::BBR2 changed — update serializeMvfst()"
);
static_assert(
    rfl::num_fields<MvfstConfig::Cubic> == 3,
    "MvfstConfig::Cubic changed — update serializeMvfst()"
);
static_assert(
    rfl::num_fields<MvfstConfig::Copa> == 1,
    "MvfstConfig::Copa changed — update serializeMvfst()"
);
static_assert(
    rfl::num_fields<MvfstConfig::L4S> == 1,
    "MvfstConfig::L4S changed — update serializeMvfst()"
);
static_assert(
    rfl::num_fields<ServiceConfig> == 10,
    "ServiceConfig changed — update serializeConfig()"
);
static_assert(
    rfl::num_fields<ActiveTrackRule> == 4,
    "ActiveTrackRule changed — update serializeTrackScope()"
);
static_assert(
    rfl::num_fields<ServiceConfig::MatchEntry> == 2,
    "MatchEntry changed — update serializeMatch()"
);
static_assert(rfl::num_fields<CacheConfig> == 6, "CacheConfig changed — update serializeCache()");
static_assert(rfl::num_fields<AuthConfig> == 12, "AuthConfig changed — update serializeAuth()");
static_assert(
    rfl::num_fields<AuthConfig::HmacKey> == 2,
    "HmacKey changed — update serializeAuth()"
);
static_assert(
    rfl::num_fields<AuthConfig::Es256Key> == 2,
    "Es256Key changed — update serializeAuth()"
);
static_assert(
    rfl::num_fields<AuthConfig::AnonymousScope> == 5,
    "AnonymousScope changed — update serializeAuth()"
);
static_assert(
    rfl::num_fields<UpstreamConfig> == 5,
    "UpstreamConfig changed — update serializeUpstream()"
);
static_assert(
    rfl::num_fields<UpstreamTlsConfig> == 2,
    "UpstreamTlsConfig changed — update serializeUpstream()"
);
static_assert(rfl::num_fields<AdminConfig> == 6, "AdminConfig changed — update serializeConfig()");
static_assert(
    rfl::num_fields<LoggingConfig> == 3,
    "LoggingConfig changed — update serializeLogging()"
);
static_assert(
    rfl::num_fields<AccessLogConfig> == 4,
    "AccessLogConfig changed — update serializeLogging()"
);
static_assert(
    rfl::num_fields<AccessLogSinkConfig> == 6,
    "AccessLogSinkConfig changed — update serializeLogging()"
);
static_assert(
    rfl::num_fields<AccessLogOtlpOutput> == 5,
    "AccessLogOtlpOutput changed — update serializeLogging()"
);
static_assert(
    rfl::num_fields<AccessLogServiceConfig> == 4,
    "AccessLogServiceConfig changed — update serializeAccessLogService()"
);
static_assert(
    rfl::num_fields<AccessLogSinkSelectionConfig> == 5,
    "AccessLogSinkSelectionConfig changed — update serializeAccessLogService()"
);
static_assert(rfl::num_fields<MLogConfig> == 2, "MLogConfig changed — update serializeLogging()");
static_assert(rfl::num_fields<QLogConfig> == 2, "QLogConfig changed — update serializeLogging()");
static_assert(rfl::num_fields<DrainConfig> == 1, "DrainConfig changed — update serializeConfig()");
static_assert(
    rfl::num_fields<AnalyticsConfig> == 5,
    "AnalyticsConfig changed — update serializeAnalytics()"
);
static_assert(
    rfl::num_fields<AnalyticsOtlpConfig> == 4,
    "AnalyticsOtlpConfig changed — update serializeAnalytics()"
);

// Sink that records every emitted scalar leaf as a flat path -> value map, so
// tests can assert on both structure (paths visited) and values.
class RecordingSink : public ConfigSink {
public:
  std::map<std::string, std::string> scalars; // path -> rendered value
  std::vector<std::string> keyStack;

  std::string path(std::string_view key) const {
    std::string p;
    for (const auto& k : keyStack) {
      if (k.empty()) {
        continue; // root scope contributes no segment
      }
      p += k;
      p += '.';
    }
    p += key.empty() ? "[]" : std::string(key);
    return p;
  }

  void beginObject(std::string_view key) override { keyStack.push_back(segment(key)); }
  void endObject() override { keyStack.pop_back(); }
  void beginArray(std::string_view key) override { keyStack.push_back(segment(key)); }
  void endArray() override { keyStack.pop_back(); }

  void stringField(std::string_view key, std::string_view value) override {
    scalars[path(key)] = std::string(value);
  }
  void boolField(std::string_view key, bool value) override {
    scalars[path(key)] = value ? "true" : "false";
  }
  void intField(std::string_view key, int64_t value) override {
    scalars[path(key)] = std::to_string(value);
  }
  void uintField(std::string_view key, uint64_t value) override {
    scalars[path(key)] = std::to_string(value);
  }
  void doubleField(std::string_view key, double value) override {
    scalars[path(key)] = std::to_string(value);
  }
  void nullField(std::string_view key) override { scalars[path(key)] = "null"; }

private:
  // Root object (empty key, empty stack) adds no path segment; an empty key
  // deeper in the walk marks an array element, rendered as "*".
  std::string segment(std::string_view key) const {
    if (keyStack.empty()) {
      return "";
    }
    return key.empty() ? std::string("*") : std::string(key);
  }
};

Config makeFullConfig() {
  Config cfg;
  cfg.relayID = "test-relay";
  cfg.cluster = ClusterConfig{.hopID = 1001};
  cfg.threads = 4;
  cfg.useRelayThread = true;
  cfg.useLocalForwarders = false;
  cfg.mvfstBpfSteering = true;

  cfg.admin = AdminConfig{};
  cfg.admin->address = folly::SocketAddress("::1", 9999);
  cfg.admin->tls = TlsConfig{"/etc/admin.crt", "/etc/admin.key", {}};

  ListenerConfig l;
  l.name = "main";
  l.address = folly::SocketAddress("::", 4433);
  l.tlsMode = TlsConfig{"/etc/relay.crt", "/etc/relay.key", {}};
  l.moqtVersions = "16";
  l.quicStack = QuicStack::Mvfst;
  cfg.listeners.push_back(l);

  ServiceConfig svc;
  svc.match.push_back(
      {ServiceConfig::MatchEntry::AnyAuthority{}, ServiceConfig::MatchEntry::PrefixPath{"/"}}
  );
  svc.listeners = {"main"};
  svc.cache.maxCachedTracks = 100;
  svc.cache.maxCachedGroupsPerTrack = 3;
  svc.maxSubscriptionBufferKb = 51200;
  svc.auth.enabled = true;
  svc.auth.hmacKeys.push_back({"key-1", "super-secret-value"});
  svc.upstream = UpstreamConfig{};
  svc.upstream->url = "https://upstream.example/relay";
  svc.upstream->tls.caCertFile = "/etc/ca.pem";
  svc.accessLog.sessionSample = 0.25;
  svc.accessLog.periodicIntervalMs = 2000;
  svc.accessLog.sinks = {{.name = "main", .events = {"session"}, .errorsOnly = true}};
  cfg.services.emplace("default", std::move(svc));

  cfg.logging = LoggingConfig{};
  cfg.logging->mlog = MLogConfig{"/var/log/mlog", 0.5f};
  cfg.logging->qlog = QLogConfig{"/var/log/qlog", 1.0f};
  AccessLogSinkConfig accessSink;
  accessSink.name = "main";
  accessSink.output = AccessLogFileOutput{"/var/log/moqx/access.log"};
  accessSink.classFormats["session"] = "$event $session";
  accessSink.eventFormats["FETCH"] = "$event $req";
  cfg.logging->access = AccessLogConfig{
      .queueLimit = 1024,
      .vars = {{"tier", "edge"}},
      .sinks = {accessSink},
      .serviceDefaults = {.sessionSample = 0.5, .sinks = {{.name = "main"}}},
  };

  return cfg;
}

TEST(ConfigSerializerTest, VisitsAllSections) {
  Config cfg = makeFullConfig();
  RecordingSink sink;
  serializeConfig(cfg, sink);

  EXPECT_EQ(sink.scalars["relay_id"], "test-relay");
  EXPECT_EQ(sink.scalars["threads"], "4");
  EXPECT_EQ(sink.scalars["cluster.enabled"], "true");
  EXPECT_EQ(sink.scalars["cluster.hop_id"], "1001");
  EXPECT_EQ(sink.scalars.count("peering.method"), 0u);
  EXPECT_EQ(sink.scalars["fabric"], "null");
  EXPECT_EQ(sink.scalars["admin.address"], "[::1]:9999");
  EXPECT_EQ(sink.scalars["admin.tls.cert_file"], "/etc/admin.crt");

  EXPECT_EQ(sink.scalars["listeners.*.name"], "main");
  EXPECT_EQ(sink.scalars["listeners.*.quic_stack"], "mvfst");
  EXPECT_EQ(sink.scalars["listeners.*.tls.key_file"], "/etc/relay.key");
  EXPECT_EQ(sink.scalars["listeners.*.quic.cc_algo"], "bbr");
  EXPECT_EQ(sink.scalars["listeners.*.mvfst.bbr2.exit_startup_on_loss"], "true");

  EXPECT_EQ(sink.scalars["services.default.cache.enabled"], "true");
  EXPECT_EQ(sink.scalars["services.default.cache.max_cached_tracks"], "100");
  EXPECT_EQ(sink.scalars["services.default.match.*.path.prefix"], "/");
  EXPECT_EQ(sink.scalars["services.default.listeners.[]"], "main");
  EXPECT_EQ(sink.scalars["services.default.upstream.url"], "https://upstream.example/relay");
  EXPECT_EQ(sink.scalars["services.default.upstream.tls.ca_cert_file"], "/etc/ca.pem");
  EXPECT_EQ(sink.scalars["services.default.max_subscription_buffer_kb"], "51200");
  EXPECT_EQ(sink.scalars["services.default.access_log.sample.session"], "0.250000");
  EXPECT_EQ(sink.scalars["services.default.access_log.sample.periodic"], "1.000000");
  EXPECT_EQ(sink.scalars["services.default.access_log.periodic_interval_ms"], "2000");
  EXPECT_EQ(sink.scalars["services.default.access_log.sinks.*.name"], "main");
  EXPECT_EQ(sink.scalars["services.default.access_log.sinks.*.events.[]"], "session");
  EXPECT_EQ(sink.scalars["services.default.access_log.sinks.*.errors_only"], "true");
  EXPECT_EQ(sink.scalars["services.default.access_log.sinks.*.unsampled_errors"], "true");

  EXPECT_EQ(sink.scalars["logging.mlog.dir"], "/var/log/mlog");
  EXPECT_EQ(sink.scalars["logging.mlog.sample_rate"], "0.500000");
  EXPECT_EQ(sink.scalars["logging.qlog.dir"], "/var/log/qlog");
  EXPECT_EQ(sink.scalars["logging.access_log.vars.tier"], "edge");
  EXPECT_EQ(sink.scalars["logging.access_log.queue_limit"], "1024");
  EXPECT_EQ(sink.scalars["logging.access_log.sinks.*.name"], "main");
  EXPECT_EQ(sink.scalars["logging.access_log.sinks.*.file"], "/var/log/moqx/access.log");
  EXPECT_EQ(sink.scalars["logging.access_log.service_defaults.sample.session"], "0.500000");
  EXPECT_EQ(sink.scalars["logging.access_log.service_defaults.sinks.*.name"], "main");
  EXPECT_EQ(sink.scalars["logging.access_log.sinks.*.batch.flush_ms"], "1000");
  EXPECT_EQ(sink.scalars["logging.access_log.sinks.*.format.session"], "$event $session");
  EXPECT_EQ(sink.scalars["logging.access_log.sinks.*.format.event.FETCH"], "$event $req");
}

TEST(ConfigSerializerTest, DisabledClusterOmitsHopID) {
  Config cfg = makeFullConfig();
  cfg.cluster.reset();
  RecordingSink sink;
  serializeConfig(cfg, sink);
  EXPECT_EQ(sink.scalars["cluster.enabled"], "false");
  EXPECT_EQ(sink.scalars.count("cluster.hop_id"), 0u);
}

TEST(ConfigSerializerTest, FabricOmitsClusterHopID) {
  Config cfg = makeFullConfig();
  cfg.cluster.reset();
  cfg.fabric = FabricConfig{};
  cfg.fabric->nodeId = "edge-sea-1";
  cfg.fabric->nodeType = FabricNodeType::Via;
  cfg.fabric->nodeMetric = 100;
  cfg.fabric->listenPort = 33434;
  cfg.fabric->tls = FabricTlsConfig{"/etc/moqx/cert.pem", "/etc/moqx/key.pem"};
  cfg.fabric->peers.push_back(FabricPeer{"192.0.2.10", 33440, 150});
  cfg.fabric->objectTtlMs = 5000;
  cfg.fabric->checkIntervalMs = 5000;
  cfg.fabric->initQueueSize = 5000;
  cfg.fabric->debug = false;

  RecordingSink sink;
  serializeConfig(cfg, sink);
  EXPECT_EQ(sink.scalars["fabric.node_id"], "edge-sea-1");
  EXPECT_EQ(sink.scalars["fabric.node_type"], "via");
  EXPECT_EQ(sink.scalars["fabric.tls.cert_file"], "/etc/moqx/cert.pem");
  EXPECT_EQ(sink.scalars["fabric.tls.key_file"], "/etc/moqx/key.pem");
  EXPECT_EQ(sink.scalars["fabric.peers.*.host"], "192.0.2.10");
  EXPECT_EQ(sink.scalars["fabric.peers.*.metric"], "150");
  EXPECT_EQ(sink.scalars["cluster.enabled"], "false");
  EXPECT_EQ(sink.scalars.count("cluster.hop_id"), 0u);
}

// Regression: a scope without namespace_match (matches ANY namespace) must
// serialize distinguishably from one with an explicit empty segment list
// (matches only the zero-segment namespace) -- collapsing both to [] would
// make a wide-open anonymous claim unauditable over the /config endpoint.
TEST(ConfigSerializerTest, AnonymousClaimAbsentNamespaceMatchSerializesAsNull) {
  Config cfg = makeFullConfig();
  auto& scope = cfg.services.at("default").auth.anonymousClaim.emplace_back();
  scope.actions.push_back(openmoq::moqx::auth::Action::Subscribe);

  RecordingSink sink;
  serializeConfig(cfg, sink);
  EXPECT_EQ(sink.scalars["services.default.auth.anonymous_claim.*.namespace_segments"], "null");
}

TEST(ConfigSerializerTest, AnonymousClaimEmptyNamespaceMatchSerializesAsEmptyArray) {
  Config cfg = makeFullConfig();
  auto& scope = cfg.services.at("default").auth.anonymousClaim.emplace_back();
  scope.actions.push_back(openmoq::moqx::auth::Action::Subscribe);
  scope.namespaceSegments = std::vector<std::string>{};

  RecordingSink sink;
  serializeConfig(cfg, sink);
  // An empty array emits no scalar leaf; the null sentinel must be absent.
  EXPECT_EQ(sink.scalars.count("services.default.auth.anonymous_claim.*.namespace_segments"), 0u);
}

TEST(ConfigSerializerTest, SerializesActiveTracks) {
  Config cfg = makeFullConfig();
  cfg.services.at("default").activeTracks.push_back(ActiveTrackRule{
      .namespaceSegments = std::vector<std::string>{"contrib"},
      .namespaceMatchMode = openmoq::moqx::auth::MatchRuleType::Prefix,
  });

  RecordingSink sink;
  serializeConfig(cfg, sink);
  EXPECT_EQ(sink.scalars["services.default.active_tracks.*.namespace_segments.[]"], "contrib");
  EXPECT_EQ(sink.scalars["services.default.active_tracks.*.namespace_match_mode"], "prefix");
  EXPECT_EQ(sink.scalars["services.default.active_tracks.*.track_name"], "null");
}

TEST(ConfigSerializerTest, SerializesUpstreamsList) {
  Config cfg = makeFullConfig();
  auto& svc = cfg.services.at("default");
  svc.upstream.reset();
  svc.upstreams.push_back(UpstreamConfig{.url = "moqt://a:4433/", .relayCost = 0});
  RecordingSink sink;
  serializeConfig(cfg, sink);
  EXPECT_FALSE(sink.scalars.contains("services.default.upstream.url"));
  EXPECT_EQ(sink.scalars["services.default.upstreams.*.url"], "moqt://a:4433/");
  EXPECT_EQ(sink.scalars["services.default.upstreams.*.relay_cost"], "0");
}

TEST(ConfigSerializerTest, StatelessResetSecretShowsOnlyThePath) {
  Config cfg = makeFullConfig();
  auto& quic = cfg.listeners[0].quic;
  quic.statelessResetSecretFile = "/etc/moqx/reset.key";
  quic.statelessResetSecret.emplace();
  quic.statelessResetSecret->fill(0xab);
  RecordingSink sink;
  serializeConfig(cfg, sink);

  EXPECT_EQ(sink.scalars["listeners.*.quic.stateless_reset_secret_file"], "/etc/moqx/reset.key");
  for (const auto& [path, value] : sink.scalars) {
    EXPECT_EQ(value.find("abab"), std::string::npos) << "secret leaked as hex at " << path;
    EXPECT_EQ(value.find("\xab\xab"), std::string::npos) << "secret leaked as bytes at " << path;
  }
}

TEST(ConfigSerializerTest, RedactsHmacSecret) {
  Config cfg = makeFullConfig();
  RecordingSink sink;
  serializeConfig(cfg, sink);

  EXPECT_EQ(sink.scalars["services.default.auth.hmac_keys.*.id"], "key-1");
  EXPECT_EQ(sink.scalars["services.default.auth.hmac_keys.*.secret"], "<redacted>");
  for (const auto& [_, value] : sink.scalars) {
    EXPECT_NE(value, "super-secret-value") << "secret leaked into serialized config";
  }
}

TEST(ConfigSerializerTest, SerializesEs256PublicKeyConfiguration) {
  Config cfg = makeFullConfig();
  cfg.services.at("default").auth.es256Keys = {
      {.id = "es-key", .publicKeyFile = "/etc/moqx/token-public.pem"}
  };
  RecordingSink sink;
  serializeConfig(cfg, sink);
  EXPECT_EQ(sink.scalars["services.default.auth.es256_keys.*.id"], "es-key");
  EXPECT_EQ(
      sink.scalars["services.default.auth.es256_keys.*.public_key_file"],
      "/etc/moqx/token-public.pem"
  );
}

TEST(ConfigSerializerTest, OtlpHeaderValuesAreRedacted) {
  Config cfg = makeFullConfig();
  AccessLogSinkConfig otel;
  otel.name = "otel";
  otel.output = AccessLogOtlpOutput{
      .endpoint = "https://collector.example:4318/v1/logs",
      .headers = {{"authorization", "Bearer otlp-token-value"}},
      .caCertFile = "/etc/moqx/collector-ca.pem",
  };
  cfg.logging->access->sinks.push_back(otel);
  RecordingSink sink;
  serializeConfig(cfg, sink);

  EXPECT_EQ(sink.scalars["logging.access_log.sinks.*.otlp.headers.authorization"], "<redacted>");
  EXPECT_EQ(sink.scalars["logging.access_log.sinks.*.otlp.ca_cert"], "/etc/moqx/collector-ca.pem");
  for (const auto& [path, value] : sink.scalars) {
    EXPECT_EQ(value.find("otlp-token-value"), std::string::npos) << "header leaked at " << path;
  }
}

TEST(ConfigSerializerTest, AnalyticsIsNullUntilConfigured) {
  Config cfg = makeFullConfig();
  cfg.analytics.reset();
  RecordingSink sink;
  serializeConfig(cfg, sink);

  EXPECT_EQ(sink.scalars["analytics"], "null");
}

TEST(ConfigSerializerTest, AnalyticsOtlpHeaderValuesAreRedacted) {
  Config cfg = makeFullConfig();
  cfg.analytics = AnalyticsConfig{
      .collect = AnalyticsConfig::Collect::Subscribe,
      .otlp =
          AnalyticsOtlpConfig{
              .endpoint = "https://collector.example:4318/v1/logs",
              .headers = {{"authorization", "Bearer otlp-token-value"}},
              .caCertFile = "/etc/moqx/collector-ca.pem",
          },
      .sessionUid = true,
  };
  RecordingSink sink;
  serializeConfig(cfg, sink);

  EXPECT_EQ(sink.scalars["analytics.collect"], "subscribe");
  EXPECT_EQ(sink.scalars["analytics.otlp.endpoint"], "https://collector.example:4318/v1/logs");
  EXPECT_EQ(sink.scalars["analytics.otlp.timeout_ms"], "5000");
  EXPECT_EQ(sink.scalars["analytics.otlp.headers.authorization"], "<redacted>");
  EXPECT_EQ(sink.scalars["analytics.otlp.ca_cert"], "/etc/moqx/collector-ca.pem");
  EXPECT_EQ(sink.scalars["analytics.session_uid"], "true");
  EXPECT_EQ(sink.scalars["analytics.serve"], "false");
  EXPECT_EQ(sink.scalars["analytics.report_interval_ms"], "2000");
  for (const auto& [path, value] : sink.scalars) {
    EXPECT_EQ(value.find("otlp-token-value"), std::string::npos) << "header leaked at " << path;
  }
}

} // namespace
