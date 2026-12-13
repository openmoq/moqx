/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/loader/ConfigResolver.h"
#include "config/loader/ConfigInit.h"
#include "config/loader/Loader.h"

#include "Pkcs12TestUtils.h"
#include "TestUtils.h"
#include "auth/Action.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <folly/String.h>

#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <unistd.h>
#include <variant>

namespace openmoq::moqx::config {
namespace {

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;

using AuthMatch = ParsedServiceConfig::MatchRule::AuthorityMatch;
using PMatch = ParsedServiceConfig::MatchRule::PathMatch;

// Shorthand for the common "match any path" path matcher.
PMatch anyPath() {
  return PMatch{ParsedServiceConfig::MatchRule::PrefixPath{"/"}};
}

ParsedCacheConfig makeDefaultCache() {
  ParsedCacheConfig cache;
  cache.enabled = std::optional<bool>{true};
  cache.max_tracks = std::optional<uint32_t>{100};
  cache.max_groups_per_track = std::optional<uint32_t>{3};
  return cache;
}

ParsedAdminConfig makeDefaultAdmin() {
  ParsedAdminConfig admin;
  admin.port = uint16_t{9669};
  admin.address = std::string{"::"};
  admin.plaintext = true;
  return admin;
}

ParsedAdminConfig makeAdminWithTls(std::string cert = "/cert.pem", std::string key = "/key.pem") {
  ParsedAdminConfig admin;
  admin.port = uint16_t{9669};
  admin.address = std::string{"::"};
  admin.plaintext = false;
  ParsedAdminTlsConfig tls;
  tls.cert_file = std::move(cert);
  tls.key_file = std::move(key);
  admin.tls = std::optional<ParsedAdminTlsConfig>{std::move(tls)};
  return admin;
}

ParsedServiceConfig makeDefaultService() {
  ParsedServiceConfig svc;
  ParsedServiceConfig::MatchRule entry;
  entry.authority = AuthMatch{ParsedServiceConfig::MatchRule::AnyAuthority{true}};
  entry.path = anyPath();
  svc.match.value().push_back(std::move(entry));
  svc.cache = makeDefaultCache();
  return svc;
}

ParsedServiceDefaultsConfig makeServiceDefaults() {
  ParsedServiceDefaultsConfig defaults;
  defaults.max_subscription_buffer_kb = std::optional<uint32_t>{51200};
  return defaults;
}

ParsedAuthConfig::HmacKey makeAuthKey(std::string id = "key-1", std::string secret = "secret") {
  ParsedAuthConfig::HmacKey key;
  key.id = std::move(id);
  key.secret = std::move(secret);
  return key;
}

ParsedAuthConfig makeAuthConfig(std::vector<ParsedAuthConfig::HmacKey> keys = {makeAuthKey()}) {
  ParsedAuthConfig auth;
  auth.enabled = true;
  auth.token_type = std::optional<uint64_t>{77};
  auth.hmac_keys = std::optional<std::vector<ParsedAuthConfig::HmacKey>>{std::move(keys)};
  auth.require_setup_token = std::optional<bool>{false};
  auth.allow_request_token_override = std::optional<bool>{false};
  auth.strict_claims = std::optional<bool>{true};
  auth.max_tokens_per_message = std::optional<uint32_t>{4};
  return auth;
}

ParsedServiceConfig makeAuthService(ParsedAuthConfig auth = makeAuthConfig()) {
  auto svc = makeDefaultService();
  svc.auth = std::move(auth);
  return svc;
}

using AnonymousScope = ParsedAuthConfig::AnonymousScope;

AnonymousScope::NamespaceMatch prefixNamespaceMatch(std::vector<std::string> segments) {
  AnonymousScope::PrefixNamespace alt;
  alt.prefix = std::move(segments);
  return AnonymousScope::NamespaceMatch{std::move(alt)};
}

AnonymousScope::TrackMatch exactTrackMatch(std::string name) {
  AnonymousScope::ExactTrack alt;
  alt.exact = std::move(name);
  return AnonymousScope::TrackMatch{std::move(alt)};
}

AnonymousScope makeAnonymousScope(
    std::vector<std::string> actions,
    std::optional<AnonymousScope::NamespaceMatch> nsMatch = std::nullopt,
    std::optional<AnonymousScope::TrackMatch> trackMatch = std::nullopt
) {
  AnonymousScope scope;
  scope.actions = std::move(actions);
  scope.namespace_match = std::move(nsMatch);
  scope.track_match = std::move(trackMatch);
  return scope;
}

// Build a minimal valid insecure config with one any-authority service and admin.
ParsedConfig makeMinimalInsecureConfig(std::string name = "test") {
  ParsedConfig cfg;
  ParsedListenerConfig lc;
  lc.name = std::move(name);
  ParsedSocketConfig sock;
  sock.address = std::string("::");
  sock.port = uint16_t{9668};
  ParsedUdpConfig udp;
  udp.socket = std::move(sock);
  lc.udp = std::move(udp);
  ParsedListenerTlsConfig tls;
  tls.insecure = true;
  lc.tls = std::move(tls);
  cfg.listeners.value().push_back(std::move(lc));
  cfg.services.value().emplace("default", makeDefaultService());
  cfg.service_defaults = std::optional<ParsedServiceDefaultsConfig>{makeServiceDefaults()};
  cfg.admin = std::optional<ParsedAdminConfig>{makeDefaultAdmin()};
  return cfg;
}

// Helper to make a service with authority match entries
ParsedServiceConfig makeAuthorityService(std::vector<ParsedServiceConfig::MatchRule> matchEntries) {
  ParsedServiceConfig svc;
  svc.match.value() = std::move(matchEntries);
  svc.cache = makeDefaultCache();
  return svc;
}

ParsedServiceConfig::MatchRule
makeExactAuthorityMatch(std::string authority, PMatch path = anyPath()) {
  ParsedServiceConfig::MatchRule entry;
  entry.authority = AuthMatch{ParsedServiceConfig::MatchRule::ExactAuthority{std::move(authority)}};
  entry.path = std::move(path);
  return entry;
}

ParsedServiceConfig::MatchRule
makeWildcardAuthorityMatch(std::string pattern, PMatch path = anyPath()) {
  ParsedServiceConfig::MatchRule entry;
  entry.authority =
      AuthMatch{ParsedServiceConfig::MatchRule::WildcardAuthority{std::move(pattern)}};
  entry.path = std::move(path);
  return entry;
}

ParsedServiceConfig::MatchRule makeAnyAuthorityMatch(PMatch path = anyPath()) {
  ParsedServiceConfig::MatchRule entry;
  entry.authority = AuthMatch{ParsedServiceConfig::MatchRule::AnyAuthority{true}};
  entry.path = std::move(path);
  return entry;
}

// --- Validation error tests ---

TEST(ResolveConfig, NoListeners) {
  ParsedConfig cfg;
  cfg.services.value().emplace("default", makeDefaultService());
  cfg.admin = std::optional<ParsedAdminConfig>{makeDefaultAdmin()};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("At least one listener"));
}

TEST(ResolveConfig, InsecureFalseNoCerts) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].tls.value().insecure = false;

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cert_file"));
}

TEST(ResolveConfig, PicoquicInsecureRejected) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].quic_stack = ParsedQuicStack::make<"picoquic">();

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("insecure: true is not supported"));
}

TEST(ResolveConfig, PortZero) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].udp.value().socket.value().port = uint16_t{0};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("port"));
}

TEST(ResolveConfig, InsecureWithCertsWarning) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].tls.value().cert_file = std::string("/some/cert.pem");
  cfg.listeners.value()[0].tls.value().key_file = std::string("/some/key.pem");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_FALSE(result.value().warnings.empty());
  EXPECT_THAT(result.value().warnings[0], HasSubstr("ignored"));
}

// #459: an empty/unresolvable bind address must fail as a clean config error,
// not let folly::SocketAddress throw uncaught and abort the process.
TEST(ResolveConfig, ListenerEmptyAddressRejected) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].udp.value().socket.value().address = std::string("");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("address must be non-empty"));
}

TEST(ResolveConfig, ListenerUnresolvableAddressRejected) {
  auto cfg = makeMinimalInsecureConfig();
  // .invalid is a reserved TLD (RFC 2606): guaranteed to fail resolution fast.
  cfg.listeners.value()[0].udp.value().socket.value().address = std::string("no.such.host.invalid");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("invalid bind address"));
}

TEST(ResolveConfig, AdminEmptyAddressRejected) {
  auto cfg = makeMinimalInsecureConfig();
  auto admin = makeDefaultAdmin();
  admin.address = std::string("");
  cfg.admin = std::optional<ParsedAdminConfig>{std::move(admin)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("address must be non-empty"));
}

// --- PKCS#12 TLS tests ---

TEST(ResolveConfig, Pkcs12HappyPathPopulatesMaterial) {
  auto der = test::makeSelfSignedPkcs12Der("s3cret");
  test::TempFile p12(der, ".p12");
  test::TempFile pwFile("s3cret", ".txt");

  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password_file = pwFile.path();

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& mode = result.value().config.listeners[0].tlsMode;
  ASSERT_TRUE(std::holds_alternative<TlsConfig>(mode));
  const auto& resolved = std::get<TlsConfig>(mode);
  ASSERT_TRUE(resolved.material.has_value());
  EXPECT_THAT(resolved.material->certChainPem, HasSubstr("BEGIN CERTIFICATE"));
  EXPECT_THAT(resolved.material->keyPem, HasSubstr("PRIVATE KEY"));
  // Paths are left empty when material is sourced from a bundle.
  EXPECT_THAT(resolved.certFile, IsEmpty());
  EXPECT_THAT(resolved.keyFile, IsEmpty());
}

TEST(ResolveConfig, Pkcs12InlinePasswordWarns) {
  auto der = test::makeSelfSignedPkcs12Der("s3cret");
  test::TempFile p12(der, ".p12");

  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password = std::string("s3cret");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  ASSERT_FALSE(result.value().warnings.empty());
  EXPECT_THAT(result.value().warnings[0], HasSubstr("discouraged"));
}

TEST(ResolveConfig, Pkcs12WrongPasswordError) {
  auto der = test::makeSelfSignedPkcs12Der("s3cret");
  test::TempFile p12(der, ".p12");

  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password = std::string("wrong");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("wrong password"));
}

TEST(ResolveConfig, Pkcs12MutualExclusionWithCertKey) {
  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = std::string("/some/bundle.p12");
  tls.cert_file = std::string("/some/cert.pem");
  tls.key_file = std::string("/some/key.pem");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("mutually exclusive"));
}

TEST(ResolveConfig, Pkcs12PasswordSourcesExclusive) {
  auto der = test::makeSelfSignedPkcs12Der("s3cret");
  test::TempFile p12(der, ".p12");
  test::TempFile pwFile("s3cret", ".txt");

  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password = std::string("s3cret");
  tls.pkcs12_password_file = pwFile.path();

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("set only one"));
}

TEST(ResolveConfig, Pkcs12PicoquicRejected) {
  auto der = test::makeSelfSignedPkcs12Der("s3cret");
  test::TempFile p12(der, ".p12");
  test::TempFile pwFile("s3cret", ".txt");

  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password_file = pwFile.path();
  cfg.listeners.value()[0].quic_stack = ParsedQuicStack::make<"picoquic">();

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("does not support pkcs12_file"));
}

TEST(ResolveConfig, InsecureIgnoresPkcs12Warning) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].tls.value().pkcs12_file = std::string("/some/bundle.p12");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_FALSE(result.value().warnings.empty());
  EXPECT_THAT(result.value().warnings[0], HasSubstr("ignored"));
}

TEST(ResolveConfig, AdminTlsRequiresCertOrPkcs12) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedAdminConfig admin;
  admin.port = uint16_t{9669};
  admin.address = std::string{"::"};
  admin.plaintext = false;
  admin.tls = std::optional<ParsedAdminTlsConfig>{ParsedAdminTlsConfig{}};
  cfg.admin = std::optional<ParsedAdminConfig>{std::move(admin)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("or pkcs12_file"));
}

TEST(ResolveConfig, AdminPkcs12HappyPath) {
  auto der = test::makeSelfSignedPkcs12Der("s3cret");
  test::TempFile p12(der, ".p12");
  test::TempFile pwFile("s3cret", ".txt");

  auto cfg = makeMinimalInsecureConfig();
  ParsedAdminConfig admin;
  admin.port = uint16_t{9669};
  admin.address = std::string{"::"};
  admin.plaintext = false;
  ParsedAdminTlsConfig tls;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password_file = pwFile.path();
  admin.tls = std::optional<ParsedAdminTlsConfig>{std::move(tls)};
  cfg.admin = std::optional<ParsedAdminConfig>{std::move(admin)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  ASSERT_TRUE(result.value().config.admin.has_value());
  ASSERT_TRUE(result.value().config.admin->tls.has_value());
  ASSERT_TRUE(result.value().config.admin->tls->material.has_value());
  EXPECT_THAT(result.value().config.admin->tls->material->keyPem, HasSubstr("PRIVATE KEY"));
}

TEST(ResolveConfig, Pkcs12PasswordFromEnv) {
  auto der = test::makeSelfSignedPkcs12Der("env-secret");
  test::TempFile p12(der, ".p12");
  ::setenv("MOQX_TEST_P12_PW", "env-secret", 1);

  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password_env = std::string("MOQX_TEST_P12_PW");

  auto result = resolveConfig(cfg);
  ::unsetenv("MOQX_TEST_P12_PW");
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& resolved = std::get<TlsConfig>(result.value().config.listeners[0].tlsMode);
  ASSERT_TRUE(resolved.material.has_value());
  EXPECT_THAT(resolved.material->keyPem, HasSubstr("PRIVATE KEY"));
}

TEST(ResolveConfig, Pkcs12PasswordEnvUnset) {
  auto der = test::makeSelfSignedPkcs12Der("whatever");
  test::TempFile p12(der, ".p12");
  ::unsetenv("MOQX_TEST_P12_MISSING");

  auto cfg = makeMinimalInsecureConfig();
  auto& tls = cfg.listeners.value()[0].tls.value();
  tls.insecure = false;
  tls.pkcs12_file = p12.path();
  tls.pkcs12_password_env = std::string("MOQX_TEST_P12_MISSING");

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("is not set"));
}

// --- Service validation error tests ---

TEST(ResolveConfig, NoServices) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("At least one service"));
}

TEST(ResolveConfig, DuplicateExactAuthorityAcrossServices) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "svc1",
      makeAuthorityService({makeExactAuthorityMatch("live.example.com")})
  );
  cfg.services.value().emplace(
      "svc2",
      makeAuthorityService({makeExactAuthorityMatch("live.example.com")})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("Duplicate"));
}

TEST(ResolveConfig, NoCacheAndNoServiceDefaultsCache) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  ParsedServiceConfig svc;
  ParsedServiceConfig::MatchRule entry;
  entry.authority = AuthMatch{ParsedServiceConfig::MatchRule::AnyAuthority{true}};
  entry.path = anyPath();
  svc.match.value().push_back(std::move(entry));
  // No cache set, no service_defaults.cache
  cfg.services.value().emplace("no-cache", std::move(svc));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cache.enabled is required"));
}

TEST(ResolveConfig, InvalidWildcardMissingStar) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace(
      "svc",
      makeAuthorityService({makeWildcardAuthorityMatch("example.com")})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("wildcard must start with '*.'"));
}

TEST(ResolveConfig, InvalidWildcardMultipleStars) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace(
      "svc",
      makeAuthorityService({makeWildcardAuthorityMatch("*.*.example.com")})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("exactly one '*'"));
}

TEST(ResolveConfig, DuplicateWildcardAcrossServices) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "svc1",
      makeAuthorityService({makeWildcardAuthorityMatch("*.example.com")})
  );
  cfg.services.value().emplace(
      "svc2",
      makeAuthorityService({makeWildcardAuthorityMatch("*.example.com")})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("Duplicate"));
}

TEST(ResolveConfig, ExactAuthorityEmpty) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace("svc", makeAuthorityService({makeExactAuthorityMatch("")}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("exact value must be non-empty"));
}

TEST(ResolveConfig, AnyAuthorityFalseRejected) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  ParsedServiceConfig::MatchRule entry;
  entry.authority = AuthMatch{ParsedServiceConfig::MatchRule::AnyAuthority{false}};
  entry.path = anyPath();
  cfg.services.value().emplace("svc", makeAuthorityService({std::move(entry)}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("any must be true"));
}

TEST(ResolveConfig, DuplicateAnySamePath) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  // Two services both with any authority and same path — duplicate
  cfg.services.value().emplace("svc1", makeAuthorityService({makeAnyAuthorityMatch()}));
  cfg.services.value().emplace("svc2", makeAuthorityService({makeAnyAuthorityMatch()}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("Duplicate"));
}

TEST(ResolveConfig, MultipleAnyDifferentPaths) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "svc1",
      makeAuthorityService(
          {makeAnyAuthorityMatch(PMatch{ParsedServiceConfig::MatchRule::ExactPath{"/relay"}})}
      )
  );
  cfg.services.value().emplace(
      "svc2",
      makeAuthorityService(
          {makeAnyAuthorityMatch(PMatch{ParsedServiceConfig::MatchRule::PrefixPath{"/live/"}})}
      )
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
}

// --- Path validation tests ---

TEST(ResolveConfig, PathExactEmpty) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace(
      "svc",
      makeAuthorityService(
          {makeExactAuthorityMatch("a.com", PMatch{ParsedServiceConfig::MatchRule::ExactPath{""}})}
      )
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("path: value must be non-empty"));
}

TEST(ResolveConfig, PathNoSlash) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace(
      "svc",
      makeAuthorityService({makeExactAuthorityMatch(
          "a.com",
          PMatch{ParsedServiceConfig::MatchRule::ExactPath{"no-slash"}}
      )})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("must start with '/'"));
}

TEST(ResolveConfig, DuplicateAuthorityPathTuple) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto path = PMatch{ParsedServiceConfig::MatchRule::ExactPath{"/relay"}};
  cfg.services.value().emplace(
      "svc1",
      makeAuthorityService({makeExactAuthorityMatch("a.com", path)})
  );
  cfg.services.value().emplace(
      "svc2",
      makeAuthorityService({makeExactAuthorityMatch("a.com", path)})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("Duplicate"));
}

TEST(ResolveConfig, SameAuthorityDifferentPaths) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "svc1",
      makeAuthorityService({makeExactAuthorityMatch(
          "a.com",
          PMatch{ParsedServiceConfig::MatchRule::ExactPath{"/relay"}}
      )})
  );
  cfg.services.value().emplace(
      "svc2",
      makeAuthorityService({makeExactAuthorityMatch(
          "a.com",
          PMatch{ParsedServiceConfig::MatchRule::ExactPath{"/other"}}
      )})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
}

TEST(ResolveConfig, AuthEnabledRequiresHmacKeys) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  ParsedAuthConfig auth;
  auth.enabled = true;
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("auth.hmac_keys or auth.es256_keys is required"));
}

TEST(ResolveConfig, AuthEnabledRejectsEmptyHmacKeys) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  ParsedAuthConfig auth;
  auth.enabled = true;
  std::vector<ParsedAuthConfig::HmacKey> keys;
  auth.hmac_keys = std::move(keys);
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("auth.hmac_keys or auth.es256_keys is required"));
}

TEST(ResolveConfig, AuthRejectsDuplicateKeyIDs) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace(
      "svc",
      makeAuthService(makeAuthConfig({makeAuthKey("key-1", "a"), makeAuthKey("key-1", "b")}))
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("duplicates another auth key"));
}

TEST(ResolveConfig, AuthRejectsEmptyKeyIDAndSecret) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace("svc", makeAuthService(makeAuthConfig({makeAuthKey("", "")})));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr(".id must be non-empty"));
  EXPECT_THAT(result.error(), HasSubstr(".secret must be non-empty"));
}

TEST(ResolveConfig, AuthRejectsTokenTypeOutsideQuicVarint) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  auto auth = makeAuthConfig();
  auth.token_type = std::optional<uint64_t>{uint64_t{1} << 62};
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("auth.token_type must fit in a QUIC varint"));
}

TEST(ResolveConfig, AuthAccumulatesMissingKeysAndInvalidTokenType) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  ParsedAuthConfig auth;
  auth.enabled = true;
  auth.token_type = std::optional<uint64_t>{uint64_t{1} << 62};
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("auth.hmac_keys or auth.es256_keys is required"));
  EXPECT_THAT(result.error(), HasSubstr("auth.token_type must fit in a QUIC varint"));
}

TEST(ResolveConfig, AuthDisabledResolvesCleanly) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  ParsedAuthConfig auth;
  auth.enabled = false;
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result.value().config.services.at("svc").auth.enabled);
}

TEST(ResolveConfig, AuthValidConfigRoundTripsAllFields) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace(
      "svc",
      makeAuthService(
          makeAuthConfig({makeAuthKey("key-1", "secret-1"), makeAuthKey("key-2", "secret-2")})
      )
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& auth = result.value().config.services.at("svc").auth;
  EXPECT_TRUE(auth.enabled);
  EXPECT_EQ(auth.tokenType, 77u);
  EXPECT_FALSE(auth.requireSetupToken);
  EXPECT_FALSE(auth.allowRequestTokenOverride);
  EXPECT_TRUE(auth.strictClaims);
  EXPECT_EQ(auth.maxTokensPerMessage, 4u);
  ASSERT_EQ(auth.hmacKeys.size(), 2);
  EXPECT_EQ(auth.hmacKeys[0].id, "key-1");
  EXPECT_EQ(auth.hmacKeys[0].secret, "secret-1");
  EXPECT_EQ(auth.hmacKeys[1].id, "key-2");
  EXPECT_EQ(auth.hmacKeys[1].secret, "secret-2");
}

TEST(ResolveConfig, AuthOptionalFieldsDefaultCorrectly) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  ParsedAuthConfig auth;
  auth.enabled = true;
  std::vector<ParsedAuthConfig::HmacKey> keys{makeAuthKey()};
  auth.hmac_keys = std::move(keys);
  auth.max_tokens_per_message = std::optional<uint32_t>{4};
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& authOut = result.value().config.services.at("svc").auth;
  EXPECT_TRUE(authOut.enabled);
  EXPECT_EQ(authOut.tokenType, 1u);
  EXPECT_TRUE(authOut.requireSetupToken);
  EXPECT_TRUE(authOut.allowRequestTokenOverride);
  EXPECT_FALSE(authOut.strictClaims);
}

TEST(ResolveConfig, AuthEs256PublicKeysWorkWithoutHmacSecrets) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  auto auth = makeAuthConfig({});
  ParsedAuthConfig::Es256Key key;
  key.id = std::string("es-key");
  key.public_key_file = std::string("/etc/moqx/token-public.pem");
  auth.es256_keys = std::optional<std::vector<ParsedAuthConfig::Es256Key>>{{key}};
  cfg.services.value().emplace("svc", makeAuthService(auth));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& resolved = result.value().config.services.at("svc").auth;
  EXPECT_TRUE(resolved.hmacKeys.empty());
  ASSERT_EQ(resolved.es256Keys.size(), 1u);
  EXPECT_EQ(resolved.es256Keys[0].id, "es-key");
  EXPECT_EQ(resolved.es256Keys[0].publicKeyFile, "/etc/moqx/token-public.pem");
}

TEST(ResolveConfig, AuthKeyIdsMustBeUniqueAcrossAlgorithms) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  auto auth = makeAuthConfig();
  ParsedAuthConfig::Es256Key key;
  key.id = std::string("key-1");
  key.public_key_file = std::string("public.pem");
  auth.es256_keys = std::optional<std::vector<ParsedAuthConfig::Es256Key>>{{key}};
  cfg.services.value().emplace("svc", makeAuthService(auth));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("duplicates another auth key"));
}

TEST(ResolveConfig, AuthEs256RejectsEmptyPublicKeyPathAndId) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  auto auth = makeAuthConfig({});
  auth.es256_keys =
      std::optional<std::vector<ParsedAuthConfig::Es256Key>>{{ParsedAuthConfig::Es256Key{}}};
  cfg.services.value().emplace("svc", makeAuthService(auth));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("public_key_file must be non-empty"));
  EXPECT_THAT(result.error(), HasSubstr(".id must be non-empty"));
}

TEST(ResolveConfig, AuthAbsentDefaultsDisabled) {
  auto cfg = makeMinimalInsecureConfig();

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result.value().config.services.at("default").auth.enabled);
}

TEST(ResolveConfig, AuthMaxTokensPerMessageRequiredWhenEnabled) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  ParsedAuthConfig auth;
  auth.enabled = true;
  auth.hmac_keys = std::optional<std::vector<ParsedAuthConfig::HmacKey>>{{makeAuthKey()}};
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("auth.max_tokens_per_message is required"));
}

TEST(ResolveConfig, AuthMaxTokensPerMessageRejectsZero) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  auto auth = makeAuthConfig();
  auth.max_tokens_per_message = std::optional<uint32_t>{0};
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("auth.max_tokens_per_message must be >= 1"));
}

TEST(ResolveConfig, AuthMaxTokensPerMessageInheritsServiceDefaults) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  auto auth = makeAuthConfig();
  auth.max_tokens_per_message = std::nullopt; // not set directly; must come from service_defaults
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  ParsedServiceDefaultsConfig::AuthDefaults authDefaults;
  authDefaults.max_tokens_per_message = std::optional<uint32_t>{6};
  auto defaults = makeServiceDefaults();
  defaults.auth = std::optional<ParsedServiceDefaultsConfig::AuthDefaults>{authDefaults};
  cfg.service_defaults.value() = std::optional<ParsedServiceDefaultsConfig>{defaults};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.services.at("svc").auth.maxTokensPerMessage, 6u);
}

TEST(ResolveConfig, AuthMaxTokensPerMessageServiceOverridesServiceDefaults) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  auto auth = makeAuthConfig();
  auth.max_tokens_per_message = std::optional<uint32_t>{10}; // set directly; wins over the default
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  ParsedServiceDefaultsConfig::AuthDefaults authDefaults;
  authDefaults.max_tokens_per_message = std::optional<uint32_t>{6};
  auto defaults = makeServiceDefaults();
  defaults.auth = std::optional<ParsedServiceDefaultsConfig::AuthDefaults>{authDefaults};
  cfg.service_defaults.value() = std::optional<ParsedServiceDefaultsConfig>{defaults};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.services.at("svc").auth.maxTokensPerMessage, 10u);
}

TEST(ResolveConfig, SubscriptionBufferRequired) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.service_defaults.value()->max_subscription_buffer_kb = std::nullopt;
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("max_subscription_buffer_kb is required"));
}

TEST(ResolveConfig, SubscriptionBufferInheritsAndOverridesServiceDefaults) {
  auto cfg = makeMinimalInsecureConfig();
  auto defaults = makeServiceDefaults();
  defaults.max_subscription_buffer_kb = std::optional<uint32_t>{64};
  cfg.service_defaults.value() = std::optional<ParsedServiceDefaultsConfig>{defaults};

  auto inherited = resolveConfig(cfg);
  ASSERT_TRUE(inherited.hasValue());
  EXPECT_EQ(inherited.value().config.services.at("default").maxSubscriptionBufferKb, 64u);

  cfg.services.value().at("default").max_subscription_buffer_kb = std::optional<uint32_t>{128};
  auto overridden = resolveConfig(cfg);
  ASSERT_TRUE(overridden.hasValue());
  EXPECT_EQ(overridden.value().config.services.at("default").maxSubscriptionBufferKb, 128u);
}

TEST(ResolveConfig, AuthAnonymousClaimRoundTripsAllFields) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto auth = makeAuthConfig();
  auth.anonymous_claim =
      std::optional<std::vector<AnonymousScope>>{std::vector<AnonymousScope>{makeAnonymousScope(
          {"subscribe", "fetch"},
          prefixNamespaceMatch({"live"}),
          exactTrackMatch("video")
      )}};
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& anon = result.value().config.services.at("svc").auth.anonymousClaim;
  ASSERT_EQ(anon.size(), 1u);
  EXPECT_THAT(anon[0].actions, ElementsAre(auth::Action::Subscribe, auth::Action::Fetch));
  ASSERT_TRUE(anon[0].namespaceSegments.has_value());
  EXPECT_THAT(*anon[0].namespaceSegments, ElementsAre("live"));
  EXPECT_EQ(anon[0].namespaceMatchMode, auth::MatchRuleType::Prefix);
  ASSERT_TRUE(anon[0].trackName.has_value());
  EXPECT_EQ(*anon[0].trackName, "video");
  EXPECT_EQ(anon[0].trackMatchMode, auth::MatchRuleType::Exact);
}

TEST(ResolveConfig, AuthAnonymousClaimAbsentResolvesToEmpty) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();
  cfg.services.value().emplace("svc", makeAuthService());

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_THAT(result.value().config.services.at("svc").auth.anonymousClaim, IsEmpty());
}

TEST(ResolveConfig, ActiveTracksResolveEachEntry) {
  auto cfg = makeMinimalInsecureConfig();
  using ActiveTrack = ParsedServiceConfig::ActiveTrack;
  ActiveTrack contrib;
  contrib.namespace_match =
      std::optional<AnonymousScope::NamespaceMatch>{prefixNamespaceMatch({"contrib"})};
  ActiveTrack video;
  video.track_match = std::optional<AnonymousScope::TrackMatch>{exactTrackMatch("video")};
  cfg.services.value().at("default").active_tracks =
      std::optional<std::vector<ActiveTrack>>{std::vector<ActiveTrack>{contrib, video, {}}};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& rules = result.value().config.services.at("default").activeTracks;
  ASSERT_EQ(rules.size(), 3u);
  ASSERT_TRUE(rules[0].namespaceSegments.has_value());
  EXPECT_THAT(*rules[0].namespaceSegments, ElementsAre("contrib"));
  EXPECT_EQ(rules[0].namespaceMatchMode, auth::MatchRuleType::Prefix);
  EXPECT_FALSE(rules[0].trackName.has_value());
  EXPECT_FALSE(rules[1].namespaceSegments.has_value());
  ASSERT_TRUE(rules[1].trackName.has_value());
  EXPECT_EQ(*rules[1].trackName, "video");
  EXPECT_EQ(rules[1].trackMatchMode, auth::MatchRuleType::Exact);
  EXPECT_FALSE(rules[2].namespaceSegments.has_value());
  EXPECT_FALSE(rules[2].trackName.has_value());
}

TEST(ResolveConfig, ActiveTracksAbsentResolvesToEmpty) {
  auto result = resolveConfig(makeMinimalInsecureConfig());
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(result.value().config.services.at("default").activeTracks, IsEmpty());
}

TEST(ResolveConfig, AuthAnonymousClaimOmittedNamespaceAndTrackMatchAnyNamespace) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto auth = makeAuthConfig();
  auth.anonymous_claim = std::optional<std::vector<AnonymousScope>>{
      std::vector<AnonymousScope>{makeAnonymousScope({"subscribe"})}
  };
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& anon = result.value().config.services.at("svc").auth.anonymousClaim;
  ASSERT_EQ(anon.size(), 1u);
  EXPECT_FALSE(anon[0].namespaceSegments.has_value());
  EXPECT_FALSE(anon[0].trackName.has_value());
}

TEST(ResolveConfig, AuthAnonymousClaimRejectsUnknownAction) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto auth = makeAuthConfig();
  auth.anonymous_claim = std::optional<std::vector<AnonymousScope>>{
      std::vector<AnonymousScope>{makeAnonymousScope({"frobnicate"})}
  };
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("is not a recognized C4M action"));
}

// Regression: anonymous_claim must be validated even when auth.enabled is
// false. resolveAuth() resolves it into the config unconditionally.
TEST(ResolveConfig, AuthAnonymousClaimValidatedEvenWhenAuthDisabled) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto auth = makeAuthConfig();
  auth.enabled = false;
  auth.hmac_keys = std::nullopt;
  auth.anonymous_claim = std::optional<std::vector<AnonymousScope>>{
      std::vector<AnonymousScope>{makeAnonymousScope({"frobnicate"})}
  };
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("is not a recognized C4M action"));
}

TEST(ResolveConfig, AuthAnonymousClaimWarnsWhenAuthDisabled) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto auth = makeAuthConfig();
  auth.enabled = false;
  auth.hmac_keys = std::nullopt;
  auth.anonymous_claim = std::optional<std::vector<AnonymousScope>>{
      std::vector<AnonymousScope>{makeAnonymousScope({"subscribe"})}
  };
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_FALSE(result.value().warnings.empty());
  EXPECT_THAT(
      result.value().warnings[0],
      HasSubstr("auth.anonymous_claim has no effect while auth.enabled is false")
  );
}

TEST(ResolveConfig, AuthAnonymousClaimRejectsSetupActions) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto auth = makeAuthConfig();
  auth.anonymous_claim = std::optional<std::vector<AnonymousScope>>{std::vector<AnonymousScope>{
      makeAnonymousScope({"client_setup"}),
      makeAnonymousScope({"setup"}), // alias for client_setup
  }};
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("the anonymous claim never authorizes session setup"));
}

TEST(ResolveConfig, AuthAnonymousClaimRejectsEmptyActionsList) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto auth = makeAuthConfig();
  auth.anonymous_claim =
      std::optional<std::vector<AnonymousScope>>{std::vector<AnonymousScope>{makeAnonymousScope({})}
      };
  cfg.services.value().emplace("svc", makeAuthService(std::move(auth)));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("auth.anonymous_claim[0].actions must be non-empty"));
}

// --- Resolution tests ---

TEST(ResolveConfig, MinimalInsecure) {
  auto cfg = makeMinimalInsecureConfig("main");
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;

  EXPECT_EQ(resolved.listeners[0].name, "main");
  EXPECT_EQ(resolved.listeners[0].address.getPort(), 9668);
  EXPECT_TRUE(std::holds_alternative<Insecure>(resolved.listeners[0].tlsMode));
  EXPECT_EQ(resolved.listeners[0].moqtVersions, "16");
  EXPECT_THAT(result.value().warnings, IsEmpty());

  ASSERT_EQ(resolved.services.size(), 1);
  EXPECT_EQ(resolved.services.at("default").cache.maxCachedTracks, 100u);
  EXPECT_EQ(resolved.services.at("default").cache.maxCachedGroupsPerTrack, 3u);
}

TEST(ResolveConfig, FullTls) {
  ParsedConfig cfg;
  ParsedListenerConfig lc;
  lc.name = std::string("production");
  ParsedSocketConfig sock;
  sock.address = std::string("0.0.0.0");
  sock.port = uint16_t{4443};
  ParsedUdpConfig udp;
  udp.socket = std::move(sock);
  lc.udp = std::move(udp);
  ParsedListenerTlsConfig tls;
  tls.cert_file = std::string("/etc/ssl/cert.pem");
  tls.key_file = std::string("/etc/ssl/key.pem");
  tls.insecure = false;
  lc.tls = std::move(tls);
  lc.moqt_versions = std::vector<uint32_t>{16, 18, 22};
  cfg.listeners.value().push_back(std::move(lc));
  cfg.services.value().emplace("default", makeDefaultService());
  cfg.service_defaults = std::optional<ParsedServiceDefaultsConfig>{makeServiceDefaults()};
  cfg.admin = std::optional<ParsedAdminConfig>{makeDefaultAdmin()};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;

  EXPECT_EQ(resolved.listeners[0].name, "production");
  EXPECT_EQ(resolved.listeners[0].address.getPort(), 4443);
  EXPECT_EQ(resolved.listeners[0].moqtVersions, "16,18,22");

  ASSERT_TRUE(std::holds_alternative<TlsConfig>(resolved.listeners[0].tlsMode));
  const auto& creds = std::get<TlsConfig>(resolved.listeners[0].tlsMode);
  EXPECT_EQ(creds.certFile, "/etc/ssl/cert.pem");
  EXPECT_EQ(creds.keyFile, "/etc/ssl/key.pem");
}

TEST(ResolveConfig, CacheDisabled) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().at("default").cache.value()->enabled = std::optional<bool>{false};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  EXPECT_EQ(resolved.services.at("default").cache.maxCachedTracks, 0u);
  EXPECT_EQ(resolved.services.at("default").cache.maxCachedGroupsPerTrack, 3u);
}

TEST(ResolveConfig, CacheCustomValues) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().at("default").cache.value()->enabled = std::optional<bool>{true};
  cfg.services.value().at("default").cache.value()->max_tracks = std::optional<uint32_t>{200};
  cfg.services.value().at("default").cache.value()->max_groups_per_track =
      std::optional<uint32_t>{5};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  EXPECT_EQ(resolved.services.at("default").cache.maxCachedTracks, 200u);
  EXPECT_EQ(resolved.services.at("default").cache.maxCachedGroupsPerTrack, 5u);
}

TEST(ResolveConfig, CacheInheritanceFromServiceDefaults) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto defaults = makeServiceDefaults();
  ParsedCacheConfig defaultCache;
  defaultCache.enabled = std::optional<bool>{true};
  defaultCache.max_tracks = std::optional<uint32_t>{50};
  defaultCache.max_groups_per_track = std::optional<uint32_t>{2};
  defaults.cache = std::move(defaultCache);
  cfg.service_defaults = std::move(defaults);

  ParsedServiceConfig svc;
  svc.match.value().push_back(makeAnyAuthorityMatch());
  cfg.services.value().emplace("inheritor", std::move(svc));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  ASSERT_EQ(resolved.services.size(), 1);
  EXPECT_EQ(resolved.services.at("inheritor").cache.maxCachedTracks, 50u);
  EXPECT_EQ(resolved.services.at("inheritor").cache.maxCachedGroupsPerTrack, 2u);
}

TEST(ResolveConfig, CachePerServiceOverridesDefaults) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto defaults = makeServiceDefaults();
  ParsedCacheConfig defaultCache;
  defaultCache.enabled = std::optional<bool>{true};
  defaultCache.max_tracks = std::optional<uint32_t>{50};
  defaultCache.max_groups_per_track = std::optional<uint32_t>{2};
  defaults.cache = std::move(defaultCache);
  cfg.service_defaults = std::move(defaults);

  ParsedServiceConfig svc;
  svc.match.value().push_back(makeAnyAuthorityMatch());
  ParsedCacheConfig svcCache;
  svcCache.enabled = std::optional<bool>{true};
  svcCache.max_tracks = std::optional<uint32_t>{300};
  svcCache.max_groups_per_track = std::optional<uint32_t>{8};
  svc.cache = std::move(svcCache);
  cfg.services.value().emplace("custom", std::move(svc));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  EXPECT_EQ(resolved.services.at("custom").cache.maxCachedTracks, 300u);
  EXPECT_EQ(resolved.services.at("custom").cache.maxCachedGroupsPerTrack, 8u);
}

TEST(ResolveConfig, CachePartialOverrideMergesWithDefaults) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto defaults = makeServiceDefaults();
  ParsedCacheConfig defaultCache;
  defaultCache.enabled = std::optional<bool>{true};
  defaultCache.max_tracks = std::optional<uint32_t>{50};
  defaultCache.max_groups_per_track = std::optional<uint32_t>{2};
  defaults.cache = std::move(defaultCache);
  cfg.service_defaults = std::move(defaults);

  // Service only overrides max_tracks — enabled and max_groups_per_track come from defaults.
  ParsedServiceConfig svc;
  svc.match.value().push_back(makeAnyAuthorityMatch());
  ParsedCacheConfig svcCache;
  svcCache.max_tracks = std::optional<uint32_t>{500};
  svc.cache = std::move(svcCache);
  cfg.services.value().emplace("partial", std::move(svc));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  ASSERT_EQ(resolved.services.size(), 1);
  EXPECT_EQ(resolved.services.at("partial").cache.maxCachedTracks, 500u);
  EXPECT_EQ(resolved.services.at("partial").cache.maxCachedGroupsPerTrack, 2u);
}

TEST(ResolveConfig, CachePartialOverrideWithoutDefaultsFails) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  // No service_defaults; service only sets max_tracks — enabled and max_groups_per_track missing.
  ParsedServiceConfig svc;
  svc.match.value().push_back(makeAnyAuthorityMatch());
  ParsedCacheConfig svcCache;
  svcCache.max_tracks = std::optional<uint32_t>{500};
  svc.cache = std::move(svcCache);
  cfg.services.value().emplace("incomplete", std::move(svc));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cache.enabled is required"));
  EXPECT_THAT(result.error(), HasSubstr("cache.max_groups_per_track is required"));
}

TEST(ResolveConfig, ResolveExactAuthority) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "exact-svc",
      makeAuthorityService({makeExactAuthorityMatch("live.example.com")})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& entries = result.value().config.services.at("exact-svc").match;
  ASSERT_EQ(entries.size(), 1);
  ASSERT_TRUE(std::holds_alternative<ServiceConfig::MatchEntry::ExactAuthority>(entries[0].authority
  ));
  EXPECT_EQ(
      std::get<ServiceConfig::MatchEntry::ExactAuthority>(entries[0].authority).value,
      "live.example.com"
  );
  ASSERT_TRUE(std::holds_alternative<ServiceConfig::MatchEntry::PrefixPath>(entries[0].path));
  EXPECT_EQ(std::get<ServiceConfig::MatchEntry::PrefixPath>(entries[0].path).value, "/");
}

TEST(ResolveConfig, ResolveWildcardAuthority) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "wild-svc",
      makeAuthorityService({makeWildcardAuthorityMatch("*.example.com")})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& entries = result.value().config.services.at("wild-svc").match;
  ASSERT_EQ(entries.size(), 1);
  ASSERT_TRUE(
      std::holds_alternative<ServiceConfig::MatchEntry::WildcardAuthority>(entries[0].authority)
  );
  EXPECT_EQ(
      std::get<ServiceConfig::MatchEntry::WildcardAuthority>(entries[0].authority).pattern,
      "*.example.com"
  );
}

TEST(ResolveConfig, ResolveAnyAuthority) {
  auto cfg = makeMinimalInsecureConfig();

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& match = result.value().config.services.at("default").match;
  ASSERT_EQ(match.size(), 1);
  EXPECT_TRUE(std::holds_alternative<ServiceConfig::MatchEntry::AnyAuthority>(match[0].authority));
  ASSERT_TRUE(std::holds_alternative<ServiceConfig::MatchEntry::PrefixPath>(match[0].path));
  EXPECT_EQ(std::get<ServiceConfig::MatchEntry::PrefixPath>(match[0].path).value, "/");
}

TEST(ResolveConfig, ResolveExactPath) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "svc",
      makeAuthorityService({makeExactAuthorityMatch(
          "a.com",
          PMatch{ParsedServiceConfig::MatchRule::ExactPath{"/moq-relay"}}
      )})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& entries = result.value().config.services.at("svc").match;
  ASSERT_EQ(entries.size(), 1);
  ASSERT_TRUE(std::holds_alternative<ServiceConfig::MatchEntry::ExactPath>(entries[0].path));
  EXPECT_EQ(std::get<ServiceConfig::MatchEntry::ExactPath>(entries[0].path).value, "/moq-relay");
}

TEST(ResolveConfig, ResolvePrefixPath) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  cfg.services.value().emplace(
      "svc",
      makeAuthorityService({makeExactAuthorityMatch(
          "a.com",
          PMatch{ParsedServiceConfig::MatchRule::PrefixPath{"/live/"}}
      )})
  );

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& entries = result.value().config.services.at("svc").match;
  ASSERT_EQ(entries.size(), 1);
  ASSERT_TRUE(std::holds_alternative<ServiceConfig::MatchEntry::PrefixPath>(entries[0].path));
  EXPECT_EQ(std::get<ServiceConfig::MatchEntry::PrefixPath>(entries[0].path).value, "/live/");
}

TEST(ResolveConfig, VersionsEmpty) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.listeners[0].moqtVersions, "16");
}

TEST(ResolveConfig, VersionsPopulated) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].moqt_versions = std::vector<uint32_t>{18};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.listeners[0].moqtVersions, "18");
}

TEST(ResolveConfig, VersionsWithDraft22) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].moqt_versions = std::vector<uint32_t>{16, 18, 22};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.listeners[0].moqtVersions, "16,18,22");
}

TEST(ResolveConfig, VersionsOutsideSupportedSetRejected) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].moqt_versions = std::vector<uint32_t>{14, 16, 17, 21, 22};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("moqt_versions entry 14"));
  EXPECT_THAT(result.error(), HasSubstr("moqt_versions entry 17"));
  EXPECT_THAT(result.error(), HasSubstr("moqt_versions entry 21"));
  EXPECT_THAT(result.error(), Not(HasSubstr("moqt_versions entry 16")));
  EXPECT_THAT(result.error(), Not(HasSubstr("moqt_versions entry 22")));
}

TEST(ResolveConfig, AddressResolution) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].udp.value().socket.value().address = std::string("127.0.0.1");
  cfg.listeners.value()[0].udp.value().socket.value().port = uint16_t{8080};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  EXPECT_EQ(resolved.listeners[0].address.getPort(), 8080);
  EXPECT_EQ(resolved.listeners[0].address.getAddressStr(), "127.0.0.1");
}

// --- Admin validation tests ---

TEST(ResolveConfig, AdminPortZero) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.admin.value()->port = uint16_t{0};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("admin.port"));
}

TEST(ResolveConfig, AdminTlsPartialCreds) {
  for (auto [cert, key] : {
           std::pair{"/cert.pem", ""},
           std::pair{"", "/key.pem"},
       }) {
    auto cfg = makeMinimalInsecureConfig();
    cfg.admin = std::optional<ParsedAdminConfig>{makeAdminWithTls(cert, key)};
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasError());
    EXPECT_THAT(result.error(), HasSubstr("cert_file and key_file"));
  }
}

TEST(ResolveConfig, AdminPlaintextAndTlsMutuallyExclusive) {
  auto cfg = makeMinimalInsecureConfig();
  auto admin = makeAdminWithTls();
  admin.plaintext = true;
  cfg.admin = std::optional<ParsedAdminConfig>{std::move(admin)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("mutually exclusive"));
}

TEST(ResolveConfig, AdminNeitherPlaintextNorTls) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.admin.value()->plaintext = false;

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("plaintext or tls"));
}

// --- Admin resolution tests ---

TEST(ResolveConfig, AdminAbsent) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.admin.value() = std::nullopt;

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result.value().config.admin.has_value());
}

TEST(ResolveConfig, AdminNoTls) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.admin.has_value());
  EXPECT_FALSE(result.value().config.admin->tls.has_value());
}

TEST(ResolveConfig, AdminAddress) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.admin.has_value());
  EXPECT_EQ(result.value().config.admin->address.getPort(), 9669);
  EXPECT_EQ(result.value().config.admin->address.getAddressStr(), "::");
}

TEST(ResolveConfig, AdminCustomAddress) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.admin.value()->address = std::string("127.0.0.1");
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.admin.has_value());
  EXPECT_EQ(result.value().config.admin->address.getAddressStr(), "127.0.0.1");
}

TEST(ResolveConfig, AdminTlsResolution) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.admin =
      std::optional<ParsedAdminConfig>{makeAdminWithTls("/etc/ssl/cert.pem", "/etc/ssl/key.pem")};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.admin.has_value());
  ASSERT_TRUE(result.value().config.admin->tls.has_value());
  const auto& tls = *result.value().config.admin->tls;
  EXPECT_EQ(tls.certFile, "/etc/ssl/cert.pem");
  EXPECT_EQ(tls.keyFile, "/etc/ssl/key.pem");
}

TEST(ResolveConfig, AdminTlsDefaultAlpn) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.admin = std::optional<ParsedAdminConfig>{makeAdminWithTls()};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.admin.has_value());
  ASSERT_TRUE(result.value().config.admin->tls.has_value());
  EXPECT_THAT(result.value().config.admin->tls->alpn, ::testing::ElementsAre("h2", "http/1.1"));
}

TEST(ResolveConfig, AdminTlsCustomAlpn) {
  auto cfg = makeMinimalInsecureConfig();
  auto admin = makeAdminWithTls();
  admin.tls.value()->alpn = std::vector<std::string>{"h2"};
  cfg.admin = std::optional<ParsedAdminConfig>{std::move(admin)};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.admin.has_value());
  ASSERT_TRUE(result.value().config.admin->tls.has_value());
  EXPECT_THAT(result.value().config.admin->tls->alpn, ::testing::ElementsAre("h2"));
}

// --- Upstream config tests ---

ParsedUpstreamConfig makeUpstreamConfig(
    std::string url = "moqt://origin.example.com:4433/relay",
    bool insecure = false,
    std::optional<std::string> caCert = std::nullopt
) {
  ParsedUpstreamConfig upstream;
  upstream.url = std::move(url);
  ParsedUpstreamTlsConfig tls;
  tls.insecure = insecure;
  tls.ca_cert = std::move(caCert);
  upstream.tls = std::move(tls);
  return upstream;
}

// Upstream is per-service: set it on the "default" service in the test config.
static void setServiceUpstream(ParsedConfig& cfg, ParsedUpstreamConfig upstream) {
  cfg.services.value().at("default").upstream =
      std::optional<ParsedUpstreamConfig>{std::move(upstream)};
}

TEST(ResolveConfig, UpstreamAbsent) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result.value().config.services.at("default").upstream.has_value());
}

TEST(ResolveConfig, UpstreamsResolveInOrderWithRelayCost) {
  auto cfg = makeMinimalInsecureConfig();
  auto free = makeUpstreamConfig("moqt://a:4433/");
  free.relay_cost = uint64_t{0};
  cfg.services.value().at("default").upstreams =
      std::vector<ParsedUpstreamConfig>{free, makeUpstreamConfig("moqt://b:4433/")};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& svc = result.value().config.services.at("default");
  EXPECT_FALSE(svc.upstream.has_value());
  ASSERT_EQ(svc.upstreams.size(), 2u);
  EXPECT_EQ(svc.upstreams[0].url, "moqt://a:4433/");
  EXPECT_EQ(svc.upstreams[0].relayCost, 0u);
  EXPECT_EQ(svc.upstreams[1].relayCost, 1u);
}

TEST(ResolveConfig, UpstreamAndUpstreamsAreExclusive) {
  auto cfg = makeMinimalInsecureConfig();
  setServiceUpstream(cfg, makeUpstreamConfig());
  cfg.services.value().at("default").upstreams =
      std::vector<ParsedUpstreamConfig>{makeUpstreamConfig()};
  EXPECT_TRUE(resolveConfig(cfg).hasError());
}

TEST(ResolveConfig, UpstreamsEntryIsValidated) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().at("default").upstreams =
      std::vector<ParsedUpstreamConfig>{makeUpstreamConfig("")};
  EXPECT_TRUE(resolveConfig(cfg).hasError());
}

TEST(ResolveConfig, UpstreamInsecureFalseNoCA) {
  auto cfg = makeMinimalInsecureConfig();
  setServiceUpstream(cfg, makeUpstreamConfig());
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.services.at("default").upstream.has_value());
  const auto& up = *result.value().config.services.at("default").upstream;
  EXPECT_EQ(up.url, "moqt://origin.example.com:4433/relay");
  EXPECT_FALSE(up.tls.insecure);
  EXPECT_FALSE(up.tls.caCertFile.has_value());
}

TEST(ResolveConfig, UpstreamInsecureTrue) {
  auto cfg = makeMinimalInsecureConfig();
  setServiceUpstream(cfg, makeUpstreamConfig("moqt://dev:4433/", true));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.services.at("default").upstream.has_value());
  EXPECT_TRUE(result.value().config.services.at("default").upstream->tls.insecure);
}

TEST(ResolveConfig, UpstreamInsecureTrueWithCACertRejected) {
  auto cfg = makeMinimalInsecureConfig();
  setServiceUpstream(cfg, makeUpstreamConfig("moqt://dev:4433/", true, "/path/to/ca.pem"));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("mutually exclusive"));
}

TEST(ResolveConfig, UpstreamEmptyUrlRejected) {
  auto cfg = makeMinimalInsecureConfig();
  setServiceUpstream(cfg, makeUpstreamConfig(""));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("upstream.url must be non-empty"));
}

// --- relayID tests ---

TEST(ResolveConfig, RelayIDAbsentGeneratesNonEmpty) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result.value().config.relayID.empty());
}

TEST(ResolveConfig, RelayIDGeneratedUniquePerCall) {
  auto cfg = makeMinimalInsecureConfig();
  auto r1 = resolveConfig(cfg);
  auto r2 = resolveConfig(cfg);
  ASSERT_TRUE(r1.hasValue());
  ASSERT_TRUE(r2.hasValue());
  EXPECT_NE(r1.value().config.relayID, r2.value().config.relayID);
}

TEST(ResolveConfig, RelayIDExplicitPreserved) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.relay_id = std::optional<std::string>{"my-relay-1"};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.relayID, "my-relay-1");
}

// --- cluster tests ---

TEST(ResolveConfig, ClusterAbsentEnablesWithRandomHopID) {
  auto cfg = makeMinimalInsecureConfig();
  auto r1 = resolveConfig(cfg);
  auto r2 = resolveConfig(cfg);
  ASSERT_TRUE(r1.hasValue());
  ASSERT_TRUE(r2.hasValue());
  ASSERT_TRUE(r1.value().config.cluster && r2.value().config.cluster);
  EXPECT_FALSE(r1.value().config.fabric);
  EXPECT_NE(r1.value().config.cluster->hopID, 0);
  EXPECT_NE(r1.value().config.cluster->hopID, r2.value().config.cluster->hopID);
}

TEST(ResolveConfig, ClusterHopIDZeroStaysAnonymous) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedClusterConfig cluster;
  cluster.hop_id = uint64_t{0};
  cfg.cluster = cluster;
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.cluster);
  EXPECT_EQ(result.value().config.cluster->hopID, 0);
}

TEST(ResolveConfig, ClusterHopIDPreserved) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedClusterConfig cluster;
  cluster.hop_id = uint64_t{1001};
  cfg.cluster = cluster;
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value().config.cluster);
  EXPECT_EQ(result.value().config.cluster->hopID, 1001);
}

TEST(ResolveConfig, ClusterDisabledResolvesUnset) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedClusterConfig cluster;
  cluster.enabled = false;
  cluster.hop_id = uint64_t{1001};
  cfg.cluster = cluster;
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result.value().config.cluster);
}

// --- threads tests ---

TEST(ResolveConfig, ThreadsAbsentDefaultsToOne) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.threads, 1u);
}

TEST(ResolveConfig, ThreadsExplicitOneAccepted) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.threads = std::optional<uint32_t>{1};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.threads, 1u);
}

TEST(ResolveConfig, ThreadsZeroRejected) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.threads = std::optional<uint32_t>{0};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("threads must be >= 1"));
}

TEST(ResolveConfig, ThreadsGreaterThanOneAccepted) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.threads = std::optional<uint32_t>{2};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.threads, 2u);
}

TEST(ResolveConfig, UseRelayThreadFalseWithOneThreadAccepted) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.use_relay_thread = std::optional<bool>{false};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_FALSE(result.value().config.useRelayThread);
}

TEST(ResolveConfig, UseRelayThreadFalseWithMultipleThreadsRejected) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.threads = std::optional<uint32_t>{2};
  cfg.use_relay_thread = std::optional<bool>{false};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("use_relay_thread must be true when threads > 1"));
}

// --- multiple listeners tests ---

TEST(ResolveConfig, MultipleListeners) {
  auto cfg = makeMinimalInsecureConfig("first");

  ParsedListenerConfig lc2;
  lc2.name = std::string("second");
  ParsedSocketConfig sock2;
  sock2.address = std::string("::");
  sock2.port = uint16_t{9669};
  ParsedUdpConfig udp2;
  udp2.socket = std::move(sock2);
  lc2.udp = std::move(udp2);
  ParsedListenerTlsConfig tls2;
  tls2.insecure = true;
  lc2.tls = std::move(tls2);
  cfg.listeners.value().push_back(std::move(lc2));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_EQ(result.value().config.listeners.size(), 2u);
  EXPECT_EQ(result.value().config.listeners[0].name, "first");
  EXPECT_EQ(result.value().config.listeners[0].address.getPort(), 9668);
  EXPECT_EQ(result.value().config.listeners[1].name, "second");
  EXPECT_EQ(result.value().config.listeners[1].address.getPort(), 9669);
}

TEST(ResolveConfig, MultipleListenersDuplicateAddress) {
  auto cfg = makeMinimalInsecureConfig("first");

  ParsedListenerConfig lc2;
  lc2.name = std::string("second");
  lc2.udp = cfg.listeners.value()[0].udp; // same address as first
  ParsedListenerTlsConfig tls2;
  tls2.insecure = true;
  lc2.tls = std::move(tls2);
  cfg.listeners.value().push_back(std::move(lc2));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("Duplicate listener address"));
}

TEST(ResolveConfig, MultipleListenersInvalidPort) {
  auto cfg = makeMinimalInsecureConfig("first");

  ParsedListenerConfig lc2;
  lc2.name = std::string("bad");
  ParsedSocketConfig sock2;
  sock2.address = std::string("::");
  sock2.port = uint16_t{0};
  ParsedUdpConfig udp2;
  udp2.socket = std::move(sock2);
  lc2.udp = std::move(udp2);
  ParsedListenerTlsConfig tls2;
  tls2.insecure = true;
  lc2.tls = std::move(tls2);
  cfg.listeners.value().push_back(std::move(lc2));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("bad"));
  EXPECT_THAT(result.error(), HasSubstr("port"));
}

// --- QuicConfig resolution tests ---

TEST(ResolveConfig, QuicDefaultsUsedWhenNoneSpecified) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& quic = result.value().config.listeners[0].quic;
  EXPECT_EQ(quic.maxData, 67108864u);
  EXPECT_EQ(quic.maxStreamData, 16777216u);
  EXPECT_EQ(quic.maxUniStreams, 8192u);
  EXPECT_EQ(quic.maxBidiStreams, 16u);
  EXPECT_EQ(quic.idleTimeoutMs, 30000u);
  EXPECT_EQ(quic.maxAckDelayUs, 25000u);
  EXPECT_EQ(quic.minAckDelayUs, 1000u);
  EXPECT_EQ(quic.defaultStreamPriority, 2u);
  EXPECT_EQ(quic.defaultDatagramPriority, 1u);
  EXPECT_EQ(quic.ccAlgo, "bbr");
}

TEST(ResolveConfig, ListenerDefaultsQuicApplied) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.max_data = std::optional<uint64_t>{33554432};
  quicCfg.max_uni_streams = std::optional<uint64_t>{4096};
  ParsedListenerDefaultsConfig ld;
  ld.quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};
  cfg.listener_defaults = std::optional<ParsedListenerDefaultsConfig>{std::move(ld)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& quic = result.value().config.listeners[0].quic;
  EXPECT_EQ(quic.maxData, 33554432u);
  EXPECT_EQ(quic.maxStreamData, 16777216u); // unchanged default
  EXPECT_EQ(quic.maxUniStreams, 4096u);
  EXPECT_EQ(quic.maxBidiStreams, 16u); // unchanged default
}

TEST(ResolveConfig, PerListenerQuicOverridesDefaults) {
  auto cfg = makeMinimalInsecureConfig();

  // Set listener_defaults
  ParsedQuicConfig defaultQuic;
  defaultQuic.max_data = std::optional<uint64_t>{33554432};
  defaultQuic.max_uni_streams = std::optional<uint64_t>{4096};
  ParsedListenerDefaultsConfig ld;
  ld.quic = std::optional<ParsedQuicConfig>{std::move(defaultQuic)};
  cfg.listener_defaults = std::optional<ParsedListenerDefaultsConfig>{std::move(ld)};

  // Set per-listener override for max_data only
  ParsedQuicConfig perListenerQuic;
  perListenerQuic.max_data = std::optional<uint64_t>{67108864};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(perListenerQuic)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& quic = result.value().config.listeners[0].quic;
  EXPECT_EQ(quic.maxData, 67108864u);   // per-listener wins
  EXPECT_EQ(quic.maxUniStreams, 4096u); // from listener_defaults
  EXPECT_EQ(quic.maxBidiStreams, 16u);  // struct default
}

TEST(ResolveConfig, PerListenerQuicWithNoDefaults) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig perListenerQuic;
  perListenerQuic.max_bidi_streams = std::optional<uint64_t>{512};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(perListenerQuic)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& quic = result.value().config.listeners[0].quic;
  EXPECT_EQ(quic.maxBidiStreams, 512u);
  EXPECT_EQ(quic.maxData, 67108864u); // struct default
}

TEST(ResolveConfig, QuicConnFcLessThanStreamFcIsError) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.max_data = std::optional<uint64_t>{1000};
  quicCfg.max_stream_data = std::optional<uint64_t>{2000};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("max_data"));
  EXPECT_THAT(result.error(), HasSubstr("max_stream_data"));
}

TEST(ResolveConfig, QuicLowUniStreamsWarning) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.max_uni_streams = std::optional<uint64_t>{10};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_FALSE(result.value().warnings.empty());
  EXPECT_THAT(result.value().warnings[0], HasSubstr("max_uni_streams"));
}

TEST(ResolveConfig, QuicLowBidiStreamsWarning) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.max_bidi_streams = std::optional<uint64_t>{5};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_FALSE(result.value().warnings.empty());
  EXPECT_THAT(result.value().warnings[0], HasSubstr("max_bidi_streams"));
}

TEST(ResolveConfig, QuicValidationUseMergedValues) {
  // max_data set in listener_defaults, max_stream_data overridden per-listener to exceed it
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig defaults;
  defaults.max_data = std::optional<uint64_t>{4096};
  ParsedListenerDefaultsConfig ld;
  ld.quic = std::optional<ParsedQuicConfig>{std::move(defaults)};
  cfg.listener_defaults = std::optional<ParsedListenerDefaultsConfig>{std::move(ld)};

  ParsedQuicConfig perListener;
  perListener.max_stream_data = std::optional<uint64_t>{8192}; // exceeds max_data from defaults
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(perListener)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("max_data"));
}

TEST(ResolveConfig, QuicIdleTimeoutLowWarning) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.idle_timeout_ms = std::optional<uint64_t>{1000};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  ASSERT_FALSE(result.value().warnings.empty());
  EXPECT_THAT(result.value().warnings[0], HasSubstr("idle_timeout_ms"));
}

TEST(ResolveConfig, QuicMaxAckDelayLessThanMinIsError) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.max_ack_delay_us = std::optional<uint32_t>{500};
  quicCfg.min_ack_delay_us = std::optional<uint32_t>{1000};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("max_ack_delay_us"));
  EXPECT_THAT(result.error(), HasSubstr("min_ack_delay_us"));
}

TEST(ResolveConfig, QuicUnknownCcAlgoIsError) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.cc_algo = std::optional<std::string>{"notanalgo"};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cc_algo"));
  EXPECT_THAT(result.error(), HasSubstr("notanalgo"));
}

TEST(ResolveConfig, QuicCcAlgoPicoOnlyRejectedByMvfst) {
  // dcubic is pico-only; rejected on mvfst (default stack), accepted on picoquic
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.cc_algo = std::optional<std::string>{"dcubic"};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{quicCfg};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cc_algo"));
  EXPECT_THAT(result.error(), HasSubstr("dcubic"));

  cfg.listeners.value()[0].quic_stack = ParsedQuicStack::make<"picoquic">();
  cfg.listeners.value()[0].tls.value().insecure = false;
  cfg.listeners.value()[0].tls.value().cert_file = std::optional<std::string>{"cert.pem"};
  cfg.listeners.value()[0].tls.value().key_file = std::optional<std::string>{"key.pem"};
  cfg.mvfst_bpf_steering = std::optional<bool>{false};
  auto result2 = resolveConfig(cfg);
  ASSERT_TRUE(result2.hasValue());
  EXPECT_EQ(result2.value().config.listeners[0].quic.ccAlgo, "dcubic");
}

TEST(ResolveConfig, QuicCcAlgoMvfstOnlyRejectedByPico) {
  // bbr2 is mvfst-only; rejected on picoquic, accepted on mvfst (default stack)
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.cc_algo = std::optional<std::string>{"bbr2"};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{quicCfg};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.listeners[0].quic.ccAlgo, "bbr2");

  cfg.listeners.value()[0].quic_stack = ParsedQuicStack::make<"picoquic">();
  cfg.listeners.value()[0].tls.value().insecure = false;
  cfg.listeners.value()[0].tls.value().cert_file = std::optional<std::string>{"cert.pem"};
  cfg.listeners.value()[0].tls.value().key_file = std::optional<std::string>{"key.pem"};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{quicCfg};
  auto result2 = resolveConfig(cfg);
  ASSERT_TRUE(result2.hasError());
  EXPECT_THAT(result2.error(), HasSubstr("cc_algo"));
  EXPECT_THAT(result2.error(), HasSubstr("bbr2"));
}

TEST(ResolveConfig, QuicCcAlgoRoundTrips) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.cc_algo = std::optional<std::string>{"cubic"};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(result.value().config.listeners[0].quic.ccAlgo, "cubic");
}

// mvfst listeners accept cc_algo bbr3 (mvfst's BBRv3).
TEST(ResolveConfig, MvfstCcAlgoAcceptsBbr3) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.cc_algo = std::optional<std::string>{"bbr3"};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_EQ(result.value().config.listeners[0].quicStack, QuicStack::Mvfst);
  EXPECT_EQ(result.value().config.listeners[0].quic.ccAlgo, "bbr3");
}

// pacing_enabled: false is refused with bbr3, as with the other BBR versions.
TEST(ResolveConfig, MvfstPacingDisabledRejectsBbr3) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedQuicConfig quicCfg;
  quicCfg.cc_algo = std::optional<std::string>{"bbr3"};
  cfg.listeners.value()[0].quic = std::optional<ParsedQuicConfig>{std::move(quicCfg)};
  ParsedMvfstConfig mvfst;
  mvfst.pacing_enabled = std::optional<bool>{false};
  cfg.listeners.value()[0].mvfst = std::optional<ParsedMvfstConfig>{std::move(mvfst)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError()) << "bbr3 with pacing_enabled: false was accepted";
  EXPECT_THAT(result.error(), HasSubstr("pacing_enabled"));
  EXPECT_THAT(result.error(), HasSubstr("bbr3"));
}

// --- WebTransport paths ---

// Helper: make a minimal pico listener config (TLS required for picoquic).
ParsedConfig makeMinimalPicoConfig() {
  auto cfg = makeMinimalInsecureConfig();
  auto& lc = cfg.listeners.value()[0];
  lc.quic_stack = ParsedQuicStack::make<"picoquic">();
  lc.tls.value().insecure = false;
  lc.tls.value().cert_file = std::optional<std::string>{"cert.pem"};
  lc.tls.value().key_file = std::optional<std::string>{"key.pem"};
  cfg.mvfst_bpf_steering = std::optional<bool>{false};
  return cfg;
}

TEST(ResolveConfig, PicoPrefixPathServiceResolvesWithoutWarnings) {
  auto cfg = makeMinimalPicoConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(result.value().warnings, IsEmpty());
}

TEST(ResolveConfig, ListenerEndpointIsDeprecated) {
  auto cfg = makeMinimalInsecureConfig("main");
  cfg.listeners.value()[0].endpoint = std::string("/moq-relay");
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ElementsAre(HasSubstr("Listener 'main': endpoint is deprecated and ignored"))
  );
}

// --- Stateless reset secret tests ---

constexpr std::string_view kResetSecretHex =
    "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
// HMAC-SHA256(kResetSecretHex bytes, ":::9668") and (..., ":::9669").
constexpr std::string_view kDerivedSecretHex9668 =
    "023893b2b74b1bc72873361234241b8e423946fcb9d0f3cd8b460d1ff99c35c2";
constexpr std::string_view kDerivedSecretHex9669 =
    "1ba9ee129319f27f097355c6015692abac946da689b7ecd166dda0d0baaf8102";

ParsedQuicConfig quicWithResetSecretFile(std::string path) {
  ParsedQuicConfig quic;
  quic.stateless_reset_secret_file = std::optional<std::string>{std::move(path)};
  return quic;
}

std::string secretHex(const QuicConfig& quic) {
  if (!quic.statelessResetSecret) {
    return "";
  }
  const auto& s = *quic.statelessResetSecret;
  return folly::hexlify(folly::ByteRange(s.data(), s.size()));
}

TEST(ResolveConfig, StatelessResetSecretUnsetByDefault) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& quic = result.value().config.listeners[0].quic;
  EXPECT_TRUE(quic.statelessResetSecretFile.empty());
  EXPECT_FALSE(quic.statelessResetSecret.has_value());
}

TEST(ResolveConfig, StatelessResetSecretReadFromFile) {
  test::TempFile file(std::string(kResetSecretHex) + "\n", ".key");
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].quic =
      std::optional<ParsedQuicConfig>{quicWithResetSecretFile(file.path())};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& quic = result.value().config.listeners[0].quic;
  EXPECT_EQ(quic.statelessResetSecretFile, file.path());
  EXPECT_EQ(secretHex(quic), kDerivedSecretHex9668);
}

TEST(ResolveConfig, StatelessResetSecretInheritedFromListenerDefaults) {
  test::TempFile file(kResetSecretHex, ".key");
  auto cfg = makeMinimalInsecureConfig();
  ParsedListenerDefaultsConfig ld;
  ld.quic = std::optional<ParsedQuicConfig>{quicWithResetSecretFile(file.path())};
  cfg.listener_defaults = std::optional<ParsedListenerDefaultsConfig>{std::move(ld)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_EQ(secretHex(result.value().config.listeners[0].quic), kDerivedSecretHex9668);
}

TEST(ResolveConfig, StatelessResetSecretDiffersPerListener) {
  test::TempFile file(kResetSecretHex, ".key");
  auto cfg = makeMinimalInsecureConfig("first");
  ParsedListenerConfig lc2;
  lc2.name = std::string("second");
  ParsedSocketConfig sock2;
  sock2.address = std::string("::");
  sock2.port = uint16_t{9669};
  ParsedUdpConfig udp2;
  udp2.socket = std::move(sock2);
  lc2.udp = std::move(udp2);
  ParsedListenerTlsConfig tls2;
  tls2.insecure = true;
  lc2.tls = std::move(tls2);
  lc2.endpoint = std::string("/moq-relay");
  cfg.listeners.value().push_back(std::move(lc2));
  ParsedListenerDefaultsConfig ld;
  ld.quic = std::optional<ParsedQuicConfig>{quicWithResetSecretFile(file.path())};
  cfg.listener_defaults = std::optional<ParsedListenerDefaultsConfig>{std::move(ld)};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& listeners = result.value().config.listeners;
  ASSERT_EQ(listeners.size(), 2u);
  EXPECT_EQ(secretHex(listeners[0].quic), kDerivedSecretHex9668);
  EXPECT_EQ(secretHex(listeners[1].quic), kDerivedSecretHex9669);
}

TEST(ResolveConfig, StatelessResetSecretMissingFileIsError) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].quic =
      std::optional<ParsedQuicConfig>{quicWithResetSecretFile("/nonexistent/moqx-reset.key")};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("failed to read stateless_reset_secret_file"));
}

TEST(ResolveConfig, StatelessResetSecretMalformedFileIsError) {
  const std::string hex(kResetSecretHex);
  for (const std::string& contents :
       {hex.substr(2), hex + "00", "zz" + hex.substr(2), std::string{}}) {
    test::TempFile file(contents, ".key");
    auto cfg = makeMinimalInsecureConfig();
    cfg.listeners.value()[0].quic =
        std::optional<ParsedQuicConfig>{quicWithResetSecretFile(file.path())};

    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasError()) << "contents=" << contents;
    EXPECT_THAT(result.error(), HasSubstr("must hold 64 hex digits"));
    EXPECT_THAT(result.error(), Not(HasSubstr("0405060708090a0b")));
  }
}

TEST(ResolveConfig, StatelessResetSecretFileOverCapIsError) {
  std::string contents(kResetSecretHex);
  contents.resize(4096, ' ');
  contents += "zz";
  test::TempFile file(contents, ".key");
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].quic =
      std::optional<ParsedQuicConfig>{quicWithResetSecretFile(file.path())};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("is larger than 4096 bytes"));
  EXPECT_THAT(result.error(), Not(HasSubstr("0405060708090a0b")));
}

TEST(ResolveConfig, StatelessResetSecretFileAtCapIsRead) {
  std::string contents(kResetSecretHex);
  contents.resize(4096, ' ');
  test::TempFile file(contents, ".key");
  auto cfg = makeMinimalInsecureConfig();
  cfg.listeners.value()[0].quic =
      std::optional<ParsedQuicConfig>{quicWithResetSecretFile(file.path())};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_EQ(secretHex(result.value().config.listeners[0].quic), kDerivedSecretHex9668);
}

TEST(ResolveConfig, StatelessResetSecretOnPicoquic) {
  test::TempFile file(kResetSecretHex, ".key");
  auto cfg = makeMinimalPicoConfig();
  cfg.listeners.value()[0].quic =
      std::optional<ParsedQuicConfig>{quicWithResetSecretFile(file.path())};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_EQ(secretHex(result.value().config.listeners[0].quic), kDerivedSecretHex9668);
  EXPECT_THAT(
      result.value().warnings,
      ::testing::Not(::testing::Contains(HasSubstr("stateless_reset_secret_file")))
  );
}

TEST(ResolveConfig, StatelessResetSecretMissingFileOnPicoquic) {
  auto cfg = makeMinimalPicoConfig();
  cfg.listeners.value()[0].quic =
      std::optional<ParsedQuicConfig>{quicWithResetSecretFile("/nonexistent/moqx-reset.key")};

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("failed to read stateless_reset_secret_file"));
}

// --- maxCacheDuration tests ---

TEST(ResolveConfig, MaxCacheDurationDefaultIs1Day) {
  // When max_cache_duration_s is absent, code default of 1 day is used.
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(
      result.value().config.services.at("default").cache.maxCacheDuration,
      std::chrono::hours(24)
  );
}

TEST(ResolveConfig, CacheDurationExplicitValues) {
  // Both max_cache_duration_s and default_max_cache_duration_s resolve to correct values.
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().at("default").cache.value()->max_cache_duration_s =
      std::optional<uint32_t>{3600};
  cfg.services.value().at("default").cache.value()->default_max_cache_duration_s =
      std::optional<uint32_t>{60};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& cache = result.value().config.services.at("default").cache;
  EXPECT_EQ(cache.maxCacheDuration, std::chrono::seconds(3600));
  EXPECT_EQ(*cache.defaultMaxCacheDuration, std::chrono::seconds(60));
}

TEST(ResolveConfig, MaxCacheDurationZeroIsInvalid) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().at("default").cache.value()->max_cache_duration_s =
      std::optional<uint32_t>{0};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("max_cache_duration_s must not be 0"));
}

// --- defaultMaxCacheDuration tests ---

TEST(ResolveConfig, DefaultCacheDurationAbsentUsesMaxCacheDuration) {
  // When default_max_cache_duration_s is absent, defaultMaxCacheDuration falls back to
  // maxCacheDuration (1 day by default).
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(
      *result.value().config.services.at("default").cache.defaultMaxCacheDuration,
      std::chrono::hours(24)
  );
}

TEST(ResolveConfig, DefaultCacheDurationZeroMeansOptInOnly) {
  // 0 → 0ms: tracks without a publisher-set cache duration are not cached.
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().at("default").cache.value()->default_max_cache_duration_s =
      std::optional<uint32_t>{0};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_EQ(
      *result.value().config.services.at("default").cache.defaultMaxCacheDuration,
      std::chrono::milliseconds(0)
  );
}

TEST(ResolveConfig, CacheDurationMergesWithDefaults) {
  // Both max_cache_duration_s and default_max_cache_duration_s inherit and can be overridden.
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto defaults = makeServiceDefaults();
  ParsedCacheConfig defaultCache;
  defaultCache.enabled = std::optional<bool>{true};
  defaultCache.max_tracks = std::optional<uint32_t>{50};
  defaultCache.max_groups_per_track = std::optional<uint32_t>{2};
  defaultCache.max_cache_duration_s = std::optional<uint32_t>{7200};
  defaultCache.default_max_cache_duration_s = std::optional<uint32_t>{120};
  defaults.cache = std::move(defaultCache);
  cfg.service_defaults = std::move(defaults);

  // "inheritor" takes both defaults; "overrider" replaces both.
  ParsedServiceConfig inheritor;
  inheritor.match.value().push_back(makeAnyAuthorityMatch());
  cfg.services.value().emplace("inheritor", std::move(inheritor));

  ParsedServiceConfig overrider;
  overrider.match.value().push_back(makeExactAuthorityMatch("override.example.com"));
  ParsedCacheConfig svcCache;
  svcCache.max_cache_duration_s = std::optional<uint32_t>{1800};
  svcCache.default_max_cache_duration_s = std::optional<uint32_t>{30};
  overrider.cache = std::move(svcCache);
  cfg.services.value().emplace("overrider", std::move(overrider));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  EXPECT_EQ(resolved.services.at("inheritor").cache.maxCacheDuration, std::chrono::seconds(7200));
  EXPECT_EQ(
      *resolved.services.at("inheritor").cache.defaultMaxCacheDuration,
      std::chrono::seconds(120)
  );
  EXPECT_EQ(resolved.services.at("overrider").cache.maxCacheDuration, std::chrono::seconds(1800));
  EXPECT_EQ(
      *resolved.services.at("overrider").cache.defaultMaxCacheDuration,
      std::chrono::seconds(30)
  );
}

// --- maxCachedMb / minEvictionKb tests ---

TEST(ResolveConfig, CacheByteLimitsDefaults) {
  // max_cached_mb absent → 16 MB; min_eviction_kb absent → 64 KB.
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& cache = result.value().config.services.at("default").cache;
  EXPECT_EQ(cache.maxCachedMb, 16u);
  EXPECT_EQ(cache.minEvictionKb, 64u);
}

TEST(ResolveConfig, CacheMbZeroIsInvalid) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().at("default").cache.value()->max_cached_mb = std::optional<uint32_t>{0};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("max_cached_mb must not be 0"));
}

TEST(ResolveConfig, CacheByteLimitsMergeWithDefaults) {
  // Both max_cached_mb and min_eviction_kb inherit and can be overridden.
  auto cfg = makeMinimalInsecureConfig();
  cfg.services.value().clear();

  auto defaults = makeServiceDefaults();
  ParsedCacheConfig defaultCache;
  defaultCache.enabled = std::optional<bool>{true};
  defaultCache.max_tracks = std::optional<uint32_t>{50};
  defaultCache.max_groups_per_track = std::optional<uint32_t>{2};
  defaultCache.max_cached_mb = std::optional<uint32_t>{256};
  defaultCache.min_eviction_kb = std::optional<uint32_t>{200};
  defaults.cache = std::move(defaultCache);
  cfg.service_defaults = std::move(defaults);

  ParsedServiceConfig inheritor;
  inheritor.match.value().push_back(makeAnyAuthorityMatch());
  cfg.services.value().emplace("inheritor", std::move(inheritor));

  ParsedServiceConfig overrider;
  overrider.match.value().push_back(makeExactAuthorityMatch("override.example.com"));
  ParsedCacheConfig svcCache;
  svcCache.max_cached_mb = std::optional<uint32_t>{64};
  svcCache.min_eviction_kb = std::optional<uint32_t>{512};
  overrider.cache = std::move(svcCache);
  cfg.services.value().emplace("overrider", std::move(overrider));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& resolved = result.value().config;
  EXPECT_EQ(resolved.services.at("inheritor").cache.maxCachedMb, 256u);
  EXPECT_EQ(resolved.services.at("inheritor").cache.minEvictionKb, 200u);
  EXPECT_EQ(resolved.services.at("overrider").cache.maxCachedMb, 64u);
  EXPECT_EQ(resolved.services.at("overrider").cache.minEvictionKb, 512u);
}

// --- MvfstConfig resolution and validation tests ---

static void setListenerMvfst(ParsedConfig& cfg, ParsedMvfstConfig mvfst) {
  cfg.listeners.value()[0].mvfst = std::optional<ParsedMvfstConfig>{std::move(mvfst)};
}

// All struct defaults are correct after resolving a config with no mvfst: block.
TEST(ResolveConfig, MvfstDefaultsRoundTrip) {
  auto cfg = makeMinimalInsecureConfig();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& mvfst = result.value().config.listeners[0].mvfst;
  EXPECT_EQ(mvfst.maxCwndInMss, 860000u);
  EXPECT_TRUE(mvfst.enableGSO);
  EXPECT_EQ(mvfst.maxConnPacketsSentPerLoop, 48u);
  EXPECT_TRUE(mvfst.useRecvmmsg);
  EXPECT_EQ(mvfst.maxServerRecvPacketsPerLoop, 64u);
  EXPECT_EQ(mvfst.numGROBuffers, 1u);
  EXPECT_FALSE(mvfst.canIgnorePathMTU);
  EXPECT_FALSE(mvfst.adaptiveLossTimeThreshold);
  EXPECT_DOUBLE_EQ(mvfst.copa.deltaParam, 0.05);
  EXPECT_FALSE(mvfst.bbr.conservativeRecovery);
  EXPECT_TRUE(mvfst.bbr2.exitStartupOnLoss);
  EXPECT_TRUE(mvfst.bbr2.enableRecoveryInStartup);
  EXPECT_TRUE(mvfst.bbr2.enableRecoveryInProbeStates);
  EXPECT_FLOAT_EQ(mvfst.l4s.ceTarget, 0.0f);
  EXPECT_EQ(mvfst.h3TxnTimeoutMs, 0u);
}

// listener_defaults.mvfst propagates to listeners; per-listener overrides win;
// validation runs on the merged result (not just the per-listener fragment).
TEST(ResolveConfig, MvfstInheritanceAndOverride) {
  // listener_defaults sets max_cwnd=100000, num_gro=4; per-listener bumps max_cwnd to 200000.
  auto cfg = makeMinimalInsecureConfig();
  ParsedMvfstConfig defaults;
  defaults.max_cwnd_in_mss = std::optional<uint64_t>{100000};
  defaults.num_gro_buffers = std::optional<uint32_t>{4};
  defaults.h3_txn_timeout_ms = std::optional<uint64_t>{60000};
  ParsedListenerDefaultsConfig ld;
  ld.mvfst = std::optional<ParsedMvfstConfig>{std::move(defaults)};
  cfg.listener_defaults = std::optional<ParsedListenerDefaultsConfig>{std::move(ld)};

  ParsedMvfstConfig perListener;
  perListener.max_cwnd_in_mss = std::optional<uint64_t>{200000};
  setListenerMvfst(cfg, std::move(perListener));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& mvfst = result.value().config.listeners[0].mvfst;
  EXPECT_EQ(mvfst.maxCwndInMss, 200000u); // per-listener wins
  EXPECT_EQ(mvfst.numGROBuffers, 4u);     // from defaults
  EXPECT_EQ(mvfst.h3TxnTimeoutMs, 60000u);

  // Validation uses merged values: max_conn_packets_sent_per_loop=0 in defaults
  // triggers error even when the per-listener fragment doesn't set it.
  auto cfg2 = makeMinimalInsecureConfig();
  ParsedMvfstConfig badDefaults;
  badDefaults.max_conn_packets_sent_per_loop = std::optional<uint32_t>{0};
  ParsedListenerDefaultsConfig ld2;
  ld2.mvfst = std::optional<ParsedMvfstConfig>{std::move(badDefaults)};
  cfg2.listener_defaults = std::optional<ParsedListenerDefaultsConfig>{std::move(ld2)};
  EXPECT_TRUE(resolveConfig(cfg2).hasError());
}

// Zero values for fields that must be >= 1 all produce distinct error messages.
TEST(ResolveConfig, MvfstZeroValuesAreErrors) {
  struct ZeroCase {
    std::string field;
    std::function<void(ParsedMvfstConfig&)> set;
  };
  std::vector<ZeroCase> cases = {
      {"max_cwnd_in_mss",
       [](ParsedMvfstConfig& m) { m.max_cwnd_in_mss = std::optional<uint64_t>{0}; }},
      {"max_conn_packets_sent_per_loop",
       [](ParsedMvfstConfig& m) { m.max_conn_packets_sent_per_loop = std::optional<uint32_t>{0}; }},
      {"num_gro_buffers",
       [](ParsedMvfstConfig& m) { m.num_gro_buffers = std::optional<uint32_t>{0}; }},
  };
  for (const auto& tc : cases) {
    auto cfg = makeMinimalInsecureConfig();
    ParsedMvfstConfig mvfst;
    tc.set(mvfst);
    setListenerMvfst(cfg, std::move(mvfst));
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasError()) << "expected error for " << tc.field;
    EXPECT_THAT(result.error(), HasSubstr(tc.field));
  }
}

TEST(ResolveConfig, MvfstH3TxnTimeoutAboveAYearIsError) {
  constexpr uint64_t kMax = MvfstConfig::kMaxH3TxnTimeoutMs;
  for (uint64_t bad : {kMax + 1, std::numeric_limits<uint64_t>::max()}) {
    auto cfg = makeMinimalInsecureConfig();
    ParsedMvfstConfig mvfst;
    mvfst.h3_txn_timeout_ms = std::optional<uint64_t>{bad};
    setListenerMvfst(cfg, std::move(mvfst));
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasError()) << "h3_txn_timeout_ms=" << bad;
    EXPECT_THAT(result.error(), HasSubstr("h3_txn_timeout_ms"));
  }
  auto cfg = makeMinimalInsecureConfig();
  ParsedMvfstConfig mvfst;
  mvfst.h3_txn_timeout_ms = std::optional<uint64_t>{kMax};
  setListenerMvfst(cfg, std::move(mvfst));
  EXPECT_FALSE(resolveConfig(cfg).hasError());
}

// copa.delta_param must be in (0, 1); l4s.ce_target must be 0 or in (0, 1).
TEST(ResolveConfig, MvfstBoundsCheckedParamsErrors) {
  auto makeCopa = [](double v) {
    ParsedMvfstConfig m;
    ParsedMvfstConfig::ParsedCopa copa;
    copa.delta_param = std::optional<double>{v};
    m.copa = std::optional<ParsedMvfstConfig::ParsedCopa>{std::move(copa)};
    return m;
  };
  auto makeL4s = [](float v) {
    ParsedMvfstConfig m;
    ParsedMvfstConfig::ParsedL4S l4s;
    l4s.ce_target = std::optional<float>{v};
    m.l4s = std::optional<ParsedMvfstConfig::ParsedL4S>{std::move(l4s)};
    return m;
  };

  for (double bad : {0.0, 1.0}) {
    auto cfg = makeMinimalInsecureConfig();
    setListenerMvfst(cfg, makeCopa(bad));
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasError()) << "copa.delta_param=" << bad;
    EXPECT_THAT(result.error(), HasSubstr("copa.delta_param"));
  }
  for (float bad : {-0.1f, 1.0f}) {
    auto cfg = makeMinimalInsecureConfig();
    setListenerMvfst(cfg, makeL4s(bad));
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasError()) << "l4s.ce_target=" << bad;
    EXPECT_THAT(result.error(), HasSubstr("l4s.ce_target"));
  }
}

// num_gro_buffers > 64 is allowed but produces a warning.
TEST(ResolveConfig, MvfstNumGroBuffersAbove64Warning) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedMvfstConfig mvfst;
  mvfst.num_gro_buffers = std::optional<uint32_t>{65};
  setListenerMvfst(cfg, std::move(mvfst));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  EXPECT_THAT(result.value().warnings, ::testing::Contains(HasSubstr("num_gro_buffers")));
}

// enable_gso toggles between GSO (default) and sendmmsg-only mode.
TEST(ResolveConfig, MvfstBatchingModeRoundTrip) {
  for (bool gso : {true, false}) {
    auto cfg = makeMinimalInsecureConfig();
    ParsedMvfstConfig mvfst;
    mvfst.enable_gso = std::optional<bool>{gso};
    setListenerMvfst(cfg, std::move(mvfst));
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasValue()) << "enable_gso=" << gso;
    EXPECT_EQ(result.value().config.listeners[0].mvfst.enableGSO, gso);
  }
}

// ignore_path_mtu toggles canIgnorePathMTU (default false).
TEST(ResolveConfig, MvfstIgnorePathMtuRoundTrip) {
  for (bool ignore : {true, false}) {
    auto cfg = makeMinimalInsecureConfig();
    ParsedMvfstConfig mvfst;
    mvfst.ignore_path_mtu = std::optional<bool>{ignore};
    setListenerMvfst(cfg, std::move(mvfst));
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasValue()) << "ignore_path_mtu=" << ignore;
    EXPECT_EQ(result.value().config.listeners[0].mvfst.canIgnorePathMTU, ignore);
  }
}

TEST(ResolveConfig, MvfstAdaptiveLossTimeThresholdRoundTrip) {
  for (bool adaptive : {true, false}) {
    auto cfg = makeMinimalInsecureConfig();
    ParsedMvfstConfig mvfst;
    mvfst.adaptive_loss_time_threshold = std::optional<bool>{adaptive};
    setListenerMvfst(cfg, std::move(mvfst));
    auto result = resolveConfig(cfg);
    ASSERT_TRUE(result.hasValue()) << "adaptive_loss_time_threshold=" << adaptive;
    EXPECT_EQ(result.value().config.listeners[0].mvfst.adaptiveLossTimeThreshold, adaptive);
  }
}

// Each algo sub-struct round-trips through resolveConfig correctly.
TEST(ResolveConfig, MvfstAlgoFieldsRoundTrip) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedMvfstConfig mvfst;

  ParsedMvfstConfig::ParsedBBR bbr;
  bbr.conservative_recovery = std::optional<bool>{true};
  bbr.large_probe_rtt_cwnd = std::optional<bool>{true};
  bbr.drain_to_target = std::optional<bool>{true};
  mvfst.bbr = std::optional<ParsedMvfstConfig::ParsedBBR>{std::move(bbr)};

  ParsedMvfstConfig::ParsedBBR2 bbr2;
  bbr2.exit_startup_on_loss = std::optional<bool>{false};
  bbr2.enable_reno_coexistence = std::optional<bool>{true};
  bbr2.override_cruise_pacing_gain = std::optional<float>{1.25f};
  mvfst.bbr2 = std::optional<ParsedMvfstConfig::ParsedBBR2>{std::move(bbr2)};

  ParsedMvfstConfig::ParsedCubic cubic;
  cubic.additive_increase_after_hystart = std::optional<bool>{true};
  cubic.only_grow_cwnd_when_limited = std::optional<bool>{true};
  mvfst.cubic = std::optional<ParsedMvfstConfig::ParsedCubic>{std::move(cubic)};

  ParsedMvfstConfig::ParsedCopa copa;
  copa.delta_param = std::optional<double>{0.1};
  mvfst.copa = std::optional<ParsedMvfstConfig::ParsedCopa>{std::move(copa)};

  ParsedMvfstConfig::ParsedL4S l4s;
  l4s.ce_target = std::optional<float>{0.05f};
  mvfst.l4s = std::optional<ParsedMvfstConfig::ParsedL4S>{std::move(l4s)};

  setListenerMvfst(cfg, std::move(mvfst));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue());
  const auto& out = result.value().config.listeners[0].mvfst;

  EXPECT_TRUE(out.bbr.conservativeRecovery);
  EXPECT_TRUE(out.bbr.largeProbeRttCwnd);
  EXPECT_TRUE(out.bbr.drainToTarget);
  EXPECT_FALSE(out.bbr.probeRttDisabledIfAppLimited); // unchanged default

  EXPECT_FALSE(out.bbr2.exitStartupOnLoss);
  EXPECT_TRUE(out.bbr2.enableRenoCoexistence);
  EXPECT_FLOAT_EQ(out.bbr2.overrideCruisePacingGain, 1.25f);
  EXPECT_TRUE(out.bbr2.enableRecoveryInStartup); // unchanged default

  EXPECT_TRUE(out.cubic.additiveIncreaseAfterHystart);
  EXPECT_TRUE(out.cubic.onlyGrowCwndWhenLimited);
  EXPECT_FALSE(out.cubic.leaveHeadroomForCwndLimited); // unchanged default

  EXPECT_DOUBLE_EQ(out.copa.deltaParam, 0.1);
  EXPECT_FLOAT_EQ(out.l4s.ceTarget, 0.05f);
}

// --- Service listener binding ---

// Appends an insecure mvfst listener on its own port.
void addInsecureListener(ParsedConfig& cfg, std::string name, uint16_t port) {
  ParsedListenerConfig lc;
  lc.name = std::move(name);
  ParsedSocketConfig sock;
  sock.address = std::string("::");
  sock.port = port;
  ParsedUdpConfig udp;
  udp.socket = std::move(sock);
  lc.udp = std::move(udp);
  ParsedListenerTlsConfig tls;
  tls.insecure = true;
  lc.tls = std::move(tls);
  cfg.listeners.value().push_back(std::move(lc));
}

ParsedServiceConfig makeServiceOn(std::vector<std::string> listeners) {
  auto svc = makeDefaultService();
  svc.listeners = std::optional<std::vector<std::string>>{std::move(listeners)};
  return svc;
}

TEST(ResolveConfig, ServiceListenersDefaultToAll) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "internal", 9670);

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().config.services.at("default").listeners,
      ElementsAre("public", "internal")
  );
}

TEST(ResolveConfig, ServiceListenersExplicitSubset) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "internal", 9670);
  cfg.services.value().at("default") = makeServiceOn({"internal"});
  cfg.services.value().emplace("public-svc", makeServiceOn({"public"}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(result.value().config.services.at("default").listeners, ElementsAre("internal"));
  EXPECT_THAT(result.value().config.services.at("public-svc").listeners, ElementsAre("public"));
}

TEST(ResolveConfig, ServiceListenersUnknownNameRejected) {
  auto cfg = makeMinimalInsecureConfig("public");
  cfg.services.value().at("default") = makeServiceOn({"public", "nope"});

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("unknown listener 'nope'"));
}

TEST(ResolveConfig, ServiceListenersListedTwiceRejected) {
  auto cfg = makeMinimalInsecureConfig("public");
  cfg.services.value().at("default") = makeServiceOn({"public", "public"});

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("listed twice"));
}

TEST(ResolveConfig, DuplicateListenerNameRejected) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "public", 9670);

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("Listener name 'public' is used by several listeners"));
}

TEST(ResolveConfig, ServiceListenersEmptyWarns) {
  auto cfg = makeMinimalInsecureConfig("public");
  // Same rule as "default": a service on no listener cannot collide with it.
  cfg.services.value().emplace("unreachable", makeServiceOn({}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ::testing::Contains(HasSubstr("Service 'unreachable': listeners is empty"))
  );
  EXPECT_THAT(result.value().config.services.at("unreachable").listeners, IsEmpty());
}

TEST(ResolveConfig, UnboundListenerWarns) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "idle", 9670);
  cfg.services.value().at("default") = makeServiceOn({"public"});

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ::testing::Contains(HasSubstr("Listener 'idle': no service is available on it"))
  );
  for (const auto& w : result.value().warnings) {
    EXPECT_THAT(w, Not(HasSubstr("Listener 'public'")));
  }
}

TEST(ResolveConfig, ListFormListenersWarnDeprecated) {
  auto cfg = makeMinimalInsecureConfig("main");
  auto noWarning = resolveConfig(cfg);
  ASSERT_TRUE(noWarning.hasValue()) << noWarning.error();
  EXPECT_THAT(noWarning.value().warnings, Not(::testing::Contains(HasSubstr("list form"))));

  std::vector<ParsedDeprecatedListenerListEntry> entries;
  for (const auto& listener : cfg.listeners.value()) {
    entries.push_back({listener.name.value(), static_cast<const ParsedListenerEntry&>(listener)});
  }
  cfg.listeners = ParsedListeners(ParsedListeners::ReflectionType(std::move(entries)));
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ::testing::Contains(HasSubstr("listeners: the list form is deprecated"))
  );
}

// Copies a checked-in fabric identity from test/config/fabric into a temp directory,
// because git does not keep the key's 0600 mode.
struct FabricTlsFiles {
  std::filesystem::path dir;
  std::string cert;
  std::string key;

  explicit FabricTlsFiles(std::string_view keyName = "key.pem") {
    static int seq = 0;
    dir = std::filesystem::temp_directory_path() /
          ("moqx-fabric-" + std::to_string(static_cast<long>(::getpid())) + "-" +
           std::to_string(++seq));
    std::filesystem::create_directories(dir);
    const std::filesystem::path source(FABRIC_TEST_DATA_DIR);
    cert = (dir / "cert.pem").string();
    key = (dir / "key.pem").string();
    std::filesystem::copy_file(source / "cert.pem", cert);
    std::filesystem::copy_file(source / keyName, key);
    std::filesystem::permissions(
        key,
        std::filesystem::perms::owner_read,
        std::filesystem::perm_options::replace
    );
  }

  ~FabricTlsFiles() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }

  FabricTlsFiles(const FabricTlsFiles&) = delete;
  FabricTlsFiles& operator=(const FabricTlsFiles&) = delete;
};

ParsedFabricPeerConfig makeFabricPeer(std::string host, uint16_t port) {
  ParsedFabricPeerConfig peer;
  peer.host = std::move(host);
  peer.port = port;
  return peer;
}

ParsedFabricConfig makeFabric(const FabricTlsFiles& files) {
  ParsedFabricConfig fabric;
  fabric.node_id = std::optional<std::string>{"edge-sea-1"};
  fabric.node_type = ParsedFabricNodeType::make<"edge">();
  fabric.node_metric = uint64_t{100};
  fabric.listen_port = uint16_t{33434};
  ParsedFabricTlsConfig tls;
  tls.cert_file = files.cert;
  tls.key_file = files.key;
  fabric.tls = std::move(tls);
  auto peer = makeFabricPeer("[2001:db8::10]", 33440);
  peer.metric = std::optional<uint64_t>{150};
  fabric.peers = std::optional<std::vector<ParsedFabricPeerConfig>>{
      std::vector<ParsedFabricPeerConfig>{std::move(peer)}
  };
  return fabric;
}

ParsedConfig makeFabricConfig(const FabricTlsFiles& files) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.fabric = makeFabric(files);
  return cfg;
}

void setFabricPeers(ParsedConfig& cfg, std::vector<ParsedFabricPeerConfig> peers) {
  cfg.fabric.value()->peers = std::optional<std::vector<ParsedFabricPeerConfig>>{std::move(peers)};
}

TEST(ResolveConfig, FabricResolvesAndStripsIpv6Brackets) {
  FabricTlsFiles files;
  auto result = resolveConfig(makeFabricConfig(files));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_FALSE(result.value().config.cluster);
  ASSERT_TRUE(result.value().config.fabric);
  const auto& fabric = *result.value().config.fabric;
  EXPECT_EQ(fabric.nodeId, "edge-sea-1");
  EXPECT_EQ(fabric.nodeType, FabricNodeType::Edge);
  EXPECT_EQ(fabric.nodeMetric, 100u);
  EXPECT_EQ(fabric.listenPort, 33434);
  EXPECT_EQ(fabric.tls.certFile, files.cert);
  EXPECT_EQ(fabric.tls.keyFile, files.key);
  ASSERT_EQ(fabric.peers.size(), 1u);
  EXPECT_EQ(fabric.peers[0].host, "2001:db8::10");
  EXPECT_EQ(fabric.peers[0].port, 33440);
  ASSERT_TRUE(fabric.peers[0].metric);
  EXPECT_EQ(*fabric.peers[0].metric, 150u);
  EXPECT_THAT(result.value().warnings, IsEmpty());
}

TEST(ResolveConfig, FabricDefaultsNodeIdToRelayId) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  cfg.relay_id = std::optional<std::string>{"relay-a"};
  cfg.fabric.value()->node_id = std::nullopt;
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_EQ(result.value().config.fabric->nodeId, "relay-a");
}

TEST(ResolveConfig, FabricRejectsClusterBlock) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  cfg.cluster = ParsedClusterConfig{};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cluster and fabric are both set"));
}

TEST(ResolveConfig, FabricRejectsDisabledClusterBlock) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  ParsedClusterConfig cluster;
  cluster.enabled = false;
  cfg.cluster = cluster;
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cluster and fabric are both set"));
}

TEST(ResolveConfig, ClusterBlockSelectsCluster) {
  auto cfg = makeMinimalInsecureConfig();
  cfg.cluster = ParsedClusterConfig{};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_TRUE(result.value().config.cluster);
  EXPECT_FALSE(result.value().config.fabric);
}

TEST(ResolveConfig, FabricRejectsServiceUpstream) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  setServiceUpstream(cfg, makeUpstreamConfig());
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("fabric cannot be combined with service upstreams"));
  EXPECT_THAT(result.error(), HasSubstr("default"));
}

TEST(ResolveConfig, FabricRejectsEncryptedKey) {
  FabricTlsFiles files("key-encrypted.pem");
  auto result = resolveConfig(makeFabricConfig(files));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("fabric.tls: invalid certificate or private key"));
}

TEST(ResolveConfig, FabricRejectsKeyThatDoesNotMatchCertificate) {
  FabricTlsFiles files("other-key.pem");
  auto result = resolveConfig(makeFabricConfig(files));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("fabric.tls: invalid certificate or private key"));
}

TEST(ResolveConfig, FabricRejectsMissingCertificateFile) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  cfg.fabric.value()->tls.value().cert_file = (files.dir / "absent.pem").string();
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("fabric.tls.cert_file: failed to read"));
}

TEST(ResolveConfig, FabricRejectsBadHostAndShortInterval) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  setFabricPeers(cfg, {makeFabricPeer("http://192.0.2.10/path", 33440)});
  cfg.fabric.value()->check_interval_ms = uint64_t{1000};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("not an IP address or a hostname"));
  EXPECT_THAT(result.error(), HasSubstr("check_interval_ms"));
}

TEST(ResolveConfig, FabricRejectsLongInterval) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  cfg.fabric.value()->check_interval_ms = kFabricMaxCheckIntervalMs + 1;
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("check_interval_ms must be between"));

  cfg.fabric.value()->check_interval_ms = kFabricMaxCheckIntervalMs;
  EXPECT_TRUE(resolveConfig(cfg).hasValue());
}

TEST(ResolveConfig, FabricRejectsTwoSpellingsOfOnePeer) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  setFabricPeers(
      cfg,
      {makeFabricPeer("2001:db8::10", 33440),
       makeFabricPeer("[2001:DB8:0::10]", 33440),
       makeFabricPeer("Relay-A.example.com", 33440),
       makeFabricPeer("relay-a.example.com", 33440)}
  );
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("fabric.peers[1] duplicates 2001:db8::10:33440"));
  EXPECT_THAT(result.error(), HasSubstr("fabric.peers[3] duplicates relay-a.example.com:33440"));
}

TEST(ResolveConfig, FabricRejectsPeerThatIsThisNode) {
  FabricTlsFiles files;
  auto cfg = makeFabricConfig(files);
  setFabricPeers(
      cfg,
      {makeFabricPeer("127.0.0.2", 33434),
       makeFabricPeer("::ffff:127.0.0.1", 33434),
       makeFabricPeer("LOCALHOST", 33434),
       makeFabricPeer("127.0.0.1", 33435)}
  );
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("fabric.peers[0] dials this node's own listen port"));
  EXPECT_THAT(result.error(), HasSubstr("fabric.peers[1] dials this node's own listen port"));
  EXPECT_THAT(result.error(), HasSubstr("fabric.peers[2] dials this node's own listen port"));
  EXPECT_THAT(result.error(), Not(HasSubstr("fabric.peers[3]")));
}

TEST(ResolveConfig, FabricWarnsWhenKeyIsGroupReadable) {
  FabricTlsFiles files;
  std::filesystem::permissions(
      files.key,
      std::filesystem::perms::owner_read | std::filesystem::perms::group_read,
      std::filesystem::perm_options::replace
  );
  auto result = resolveConfig(makeFabricConfig(files));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(result.value().warnings, ::testing::Contains(HasSubstr("0600")));
}

size_t countOccurrences(std::string_view haystack, std::string_view needle) {
  size_t n = 0;
  for (auto pos = haystack.find(needle); pos != std::string_view::npos;
       pos = haystack.find(needle, pos + needle.size())) {
    ++n;
  }
  return n;
}

TEST(ResolveConfig, DuplicateRuleOnDisjointListenersAccepted) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "internal", 9670);
  cfg.services.value().at("default") = makeServiceOn({"public"});
  cfg.services.value().emplace("internal-svc", makeServiceOn({"internal"}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
}

TEST(ResolveConfig, DuplicateRuleOnSharedListenerRejected) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "internal", 9670);
  cfg.services.value().at("default") = makeServiceOn({"public", "internal"});
  cfg.services.value().emplace("internal-svc", makeServiceOn({"internal"}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(
      result.error(),
      HasSubstr(
          "Duplicate (authority, path) combination on listener 'internal' in services 'default' "
          "and 'internal-svc'"
      )
  );
  EXPECT_THAT(result.error(), Not(HasSubstr("on listener 'public'")));
}

TEST(ResolveConfig, DuplicateRuleOnSeveralSharedListenersReportedOnce) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "internal", 9670);
  cfg.services.value().at("default") = makeServiceOn({"public", "internal"});
  cfg.services.value().emplace("other-svc", makeServiceOn({"public", "internal"}));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(
      countOccurrences(
          result.error(),
          "Duplicate (authority, path) combination on listeners 'public', 'internal'"
      ),
      1u
  );
  EXPECT_THAT(result.error(), Not(HasSubstr("on listener '")));
}

TEST(ResolveConfig, DuplicateRuleWithinServiceRejectedOnce) {
  auto cfg = makeMinimalInsecureConfig("public");
  addInsecureListener(cfg, "internal", 9670);
  auto& rules = cfg.services.value().at("default").match.value();
  rules.push_back(rules[0]);

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(
      countOccurrences(result.error(), "Duplicate (authority, path) combination in service"),
      1u
  );
  EXPECT_THAT(result.error(), Not(HasSubstr("on listener")));
}

TEST(ResolveConfig, DuplicateRuleWithinUnboundServiceRejected) {
  auto cfg = makeMinimalInsecureConfig("public");
  auto unbound = makeServiceOn({});
  unbound.match.value()[0].path = PMatch{ParsedServiceConfig::MatchRule::PrefixPath{"/other/"}};
  unbound.match.value().push_back(unbound.match.value()[0]);
  cfg.services.value().emplace("unbound", std::move(unbound));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(
      result.error(),
      HasSubstr("Duplicate (authority, path) combination in service 'unbound'")
  );
}

ParsedAccessLogSinkConfig makeAccessSink(std::string name = "main") {
  ParsedAccessLogSinkConfig sink;
  sink.name = std::move(name);
  sink.file = std::string("-");
  return sink;
}

ParsedConfig withAccessSinks(std::vector<ParsedAccessLogSinkConfig> sinks) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedAccessLogConfig access;
  access.sinks = std::move(sinks);
  ParsedLoggingConfig logging;
  logging.access_log = std::move(access);
  cfg.logging = std::move(logging);
  return cfg;
}

TEST(ResolveConfig, AccessLogResolvesSinkAndDefaults) {
  auto sink = makeAccessSink();
  ParsedAccessLogFormatConfig format;
  format.request = std::string("$schema $time $event $req");
  format.event = std::map<std::string, std::string>{{"FETCH", "$schema $time $event $fetch_ms"}};
  sink.format = std::move(format);
  auto cfg = withAccessSinks({std::move(sink)});
  cfg.relay_id = std::string("edge-1");
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& access = result.value().config.logging->access;
  ASSERT_TRUE(access.has_value());
  EXPECT_EQ(access->queueLimit, 65536u);
  ASSERT_EQ(access->sinks.size(), 1u);
  const auto& resolved = access->sinks[0];
  EXPECT_EQ(std::get<AccessLogFileOutput>(resolved.output).path, "-");
  EXPECT_EQ(resolved.batchRecords, 256u);
  EXPECT_EQ(resolved.classFormats.at("request"), "$schema $time $event $req");
  EXPECT_EQ(resolved.eventFormats.at("FETCH"), "$schema $time $event $fetch_ms");
  EXPECT_THAT(result.value().warnings, ::testing::Not(::testing::Contains(HasSubstr("relay_id"))));
  // Without an access_log block, every sink takes every class.
  const auto& serviceLog = result.value().config.services.at("default").accessLog;
  for (const auto* accessLog : {&access->serviceDefaults, &serviceLog}) {
    EXPECT_EQ(accessLog->sessionSample, 1.0);
    EXPECT_EQ(accessLog->periodicSample, 1.0);
    EXPECT_EQ(accessLog->periodicIntervalMs, 5000u);
    ASSERT_EQ(accessLog->sinks.size(), 1u);
    EXPECT_EQ(accessLog->sinks[0].name, "main");
    EXPECT_TRUE(accessLog->sinks[0].events.empty());
    EXPECT_FALSE(accessLog->sinks[0].errorsOnly);
  }
}

ParsedAccessLogSinkSelection selectSink(std::string name) {
  ParsedAccessLogSinkSelection selection;
  selection.name = std::move(name);
  return selection;
}

ParsedAccessLogSampleConfig
samples(std::optional<double> session, std::optional<double> periodic = std::nullopt) {
  ParsedAccessLogSampleConfig sample;
  sample.session = session;
  sample.periodic = periodic;
  return sample;
}

ParsedAccessLogSampleConfig sessionSample(double rate) {
  return samples(rate);
}

TEST(ResolveConfig, AccessLogServiceOverridesTheDefaults) {
  auto cfg = withAccessSinks({makeAccessSink("control"), makeAccessSink("errors")});
  ParsedAccessLogServiceConfig defaults;
  defaults.sample = samples(0.1, 0.5);
  defaults.periodic_interval_ms = 2000u;
  auto errors = selectSink("errors");
  errors.errors_only = true;
  errors.unsampled_errors = false;
  defaults.sinks = std::vector<ParsedAccessLogSinkSelection>{selectSink("control"), errors};
  cfg.service_defaults.value()->access_log = std::move(defaults);

  auto acme = makeAuthorityService({makeExactAuthorityMatch("acme.example")});
  ParsedAccessLogServiceConfig acmeLog;
  acmeLog.sample = samples(std::nullopt, 0.25);
  auto control = selectSink("control");
  control.events = std::vector<std::string>{"session"};
  control.peer_classes = std::vector<std::string>{"participant"};
  acmeLog.sinks = std::vector<ParsedAccessLogSinkSelection>{control};
  acme.access_log = std::move(acmeLog);
  cfg.services.value().emplace("acme", std::move(acme));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& config = result.value().config;
  const auto& fallback = config.logging->access->serviceDefaults;
  EXPECT_EQ(fallback.sessionSample, 0.1);
  ASSERT_EQ(fallback.sinks.size(), 2u);
  EXPECT_TRUE(fallback.sinks[1].errorsOnly);
  EXPECT_TRUE(fallback.sinks[0].unsampledErrors);
  EXPECT_FALSE(fallback.sinks[1].unsampledErrors);
  EXPECT_EQ(config.services.at("default").accessLog.sinks.size(), 2u);
  EXPECT_EQ(fallback.periodicSample, 0.5);
  EXPECT_EQ(fallback.periodicIntervalMs, 2000u);
  // acme keeps the default session sample and interval and replaces the default sinks.
  const auto& acmeResolved = config.services.at("acme").accessLog;
  EXPECT_EQ(acmeResolved.sessionSample, 0.1);
  EXPECT_EQ(acmeResolved.periodicSample, 0.25);
  EXPECT_EQ(acmeResolved.periodicIntervalMs, 2000u);
  ASSERT_EQ(acmeResolved.sinks.size(), 1u);
  EXPECT_EQ(acmeResolved.sinks[0].name, "control");
  EXPECT_EQ(acmeResolved.sinks[0].events, (std::vector<std::string>{"session"}));
  EXPECT_EQ(acmeResolved.sinks[0].peerClasses, (std::vector<std::string>{"participant"}));
}

TEST(ResolveConfig, AccessLogServiceInheritsTheDefaultSinksOrTurnsThemOff) {
  auto cfg = withAccessSinks({makeAccessSink("control"), makeAccessSink("errors")});
  ParsedAccessLogServiceConfig defaults;
  defaults.sinks = std::vector<ParsedAccessLogSinkSelection>{selectSink("errors")};
  cfg.service_defaults.value()->access_log = std::move(defaults);
  ParsedAccessLogServiceConfig sampleOnly;
  sampleOnly.sample = sessionSample(0.5);
  cfg.services.value().at("default").access_log = std::move(sampleOnly);
  auto off = makeAuthorityService({makeExactAuthorityMatch("off.example")});
  ParsedAccessLogServiceConfig offLog;
  offLog.sinks = std::vector<ParsedAccessLogSinkSelection>{};
  off.access_log = std::move(offLog);
  cfg.services.value().emplace("off", std::move(off));

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& services = result.value().config.services;
  const auto& inherited = services.at("default").accessLog;
  EXPECT_EQ(inherited.sessionSample, 0.5);
  ASSERT_EQ(inherited.sinks.size(), 1u);
  EXPECT_EQ(inherited.sinks[0].name, "errors");
  EXPECT_TRUE(services.at("off").accessLog.sinks.empty());
}

TEST(ResolveConfig, AccessLogServiceSinksNeedLoggingAccess) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedAccessLogServiceConfig serviceLog;
  serviceLog.sinks = std::vector<ParsedAccessLogSinkSelection>{selectSink("main")};
  cfg.services.value().at("default").access_log = std::move(serviceLog);
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("sink 'main': not defined in logging.access_log.sinks"));
}

TEST(ResolveConfig, AccessLogRejectsBadServiceSelections) {
  auto cfg = withAccessSinks({makeAccessSink()});
  ParsedAccessLogServiceConfig defaults;
  defaults.sample = samples(1.5, -1.0);
  defaults.periodic_interval_ms = 0u;
  auto bad = selectSink("main");
  bad.events = std::vector<std::string>{"session", "nope", "internal", "LOG_DROPPED"};
  bad.peer_classes = std::vector<std::string>{"participant", "relay_peer"};
  defaults.sinks = std::vector<ParsedAccessLogSinkSelection>{bad, selectSink("main")};
  cfg.service_defaults.value()->access_log = std::move(defaults);
  ParsedAccessLogServiceConfig serviceLog;
  serviceLog.sinks = std::vector<ParsedAccessLogSinkSelection>{selectSink("mian")};
  cfg.services.value().at("default").access_log = std::move(serviceLog);

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("service_defaults.access_log: sample.session must be in"));
  EXPECT_THAT(result.error(), HasSubstr("sample.periodic must be in [0.0, 1.0]"));
  EXPECT_THAT(result.error(), HasSubstr("periodic_interval_ms must be >= 1"));
  EXPECT_THAT(result.error(), HasSubstr("unknown event or class 'nope'"));
  EXPECT_THAT(result.error(), HasSubstr("unknown event or class 'internal'"));
  EXPECT_THAT(result.error(), HasSubstr("unknown event or class 'LOG_DROPPED'"));
  EXPECT_THAT(result.error(), HasSubstr("sink 'main': listed more than once"));
  EXPECT_THAT(result.error(), HasSubstr("unknown peer class 'relay_peer'"));
  EXPECT_THAT(result.error(), Not(HasSubstr("unknown peer class 'participant'")));
  EXPECT_THAT(
      result.error(),
      HasSubstr("service 'default' access_log sink 'mian': not defined in logging.access_log.sinks")
  );
}

ParsedAdminAccessLogSink adminSink(std::string name, std::optional<bool> errorsOnly = {}) {
  ParsedAdminAccessLogSink sink;
  sink.name = std::move(name);
  sink.errors_only = errorsOnly;
  return sink;
}

TEST(ResolveConfig, AccessLogAdminSelectsSinksForTheAdminClass) {
  auto cfg = withAccessSinks({makeAccessSink("main"), makeAccessSink("audit")});
  ParsedAdminAccessLogConfig adminLog;
  adminLog.sinks =
      std::vector<ParsedAdminAccessLogSink>{adminSink("main"), adminSink("audit", true)};
  cfg.admin.value()->access_log = std::move(adminLog);

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& sinks = result.value().config.admin->accessLogSinks;
  ASSERT_EQ(sinks.size(), 2u);
  EXPECT_EQ(sinks[0].name, "main");
  EXPECT_EQ(sinks[0].events, (std::vector<std::string>{"admin"}));
  EXPECT_FALSE(sinks[0].errorsOnly);
  EXPECT_EQ(sinks[1].name, "audit");
  EXPECT_TRUE(sinks[1].errorsOnly);
}

TEST(ResolveConfig, AccessLogAdminSinksAreOffByDefault) {
  auto result = resolveConfig(withAccessSinks({makeAccessSink()}));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_TRUE(result.value().config.admin->accessLogSinks.empty());
}

TEST(ResolveConfig, AccessLogRejectsBadAdminSelections) {
  auto cfg = withAccessSinks({makeAccessSink()});
  ParsedAdminAccessLogConfig adminLog;
  adminLog.sinks = std::vector<ParsedAdminAccessLogSink>{
      adminSink("main"),
      adminSink("main"),
      adminSink("mian")
  };
  cfg.admin.value()->access_log = std::move(adminLog);
  ParsedAccessLogServiceConfig defaults;
  auto selection = selectSink("main");
  selection.events = std::vector<std::string>{"admin", "ADMIN"};
  defaults.sinks = std::vector<ParsedAccessLogSinkSelection>{selection};
  cfg.service_defaults.value()->access_log = std::move(defaults);

  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("admin.access_log sink 'main': listed more than once"));
  EXPECT_THAT(
      result.error(),
      HasSubstr("admin.access_log sink 'mian': not defined in logging.access_log.sinks")
  );
  EXPECT_THAT(result.error(), HasSubstr("unknown event or class 'admin'"));
  EXPECT_THAT(result.error(), HasSubstr("unknown event or class 'ADMIN'"));
}

TEST(ResolveConfig, AccessLogWarnsWithoutRelayId) {
  auto result = resolveConfig(withAccessSinks({makeAccessSink()}));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(result.value().warnings, ::testing::Contains(HasSubstr("relay_id is not set")));
}

TEST(ResolveConfig, AccessLogRejectsBadTemplatesAndNames) {
  auto bad = makeAccessSink("bad");
  ParsedAccessLogFormatConfig format;
  format.session = std::string("$time $session");
  format.event = std::map<std::string, std::string>{{"WHATEVER", "$event"}};
  bad.format = std::move(format);
  auto result = resolveConfig(withAccessSinks({std::move(bad), makeAccessSink("bad")}));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("format.session: template must include $event"));
  EXPECT_THAT(result.error(), HasSubstr("format.event: unknown event 'WHATEVER'"));
  EXPECT_THAT(result.error(), HasSubstr("duplicate sink name"));
}

TEST(ResolveConfig, AccessLogVarsWorkInTemplates) {
  auto sink = makeAccessSink();
  ParsedAccessLogFormatConfig format;
  format.request = std::string("$schema $time $event $region $req");
  sink.format = std::move(format);
  auto cfg = withAccessSinks({std::move(sink)});
  cfg.logging.value()->access_log.value()->vars =
      std::map<std::string, std::string>{{"region", "us-east-1"}};
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_EQ(result.value().config.logging->access->vars.at("region"), "us-east-1");

  cfg.logging.value()->access_log.value()->vars =
      std::map<std::string, std::string>{{"Region", "x"}, {"host", "y"}, {"pop", "a b"}};
  result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("access_log.vars.Region: a name uses only a-z, 0-9 and _"));
  EXPECT_THAT(result.error(), HasSubstr("access_log.vars.host: the name is a built-in variable"));
  EXPECT_THAT(result.error(), HasSubstr("access_log.vars.pop: a value must be non-empty"));
  EXPECT_THAT(result.error(), HasSubstr("unknown variable $region"));
}

TEST(ResolveConfig, AccessLogRejectsTemplatesWithDifferentPrefixes) {
  auto sink = makeAccessSink();
  ParsedAccessLogFormatConfig format;
  format.request = std::string("$time $event $req");
  sink.format = std::move(format);
  auto result = resolveConfig(withAccessSinks({std::move(sink)}));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("must match up to and including $event"));
}

TEST(ResolveConfig, AccessLogRequiresAFile) {
  auto sink = makeAccessSink();
  sink.file = std::nullopt;
  auto result = resolveConfig(withAccessSinks({std::move(sink)}));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("an output is required"));
}

ParsedAccessLogSinkConfig makeOtlpSink(
    std::string endpoint = "http://collector:4318/v1/logs",
    std::optional<std::vector<std::string>> fields = std::nullopt
) {
  auto sink = makeAccessSink();
  sink.file = std::nullopt;
  ParsedAccessLogOtlpConfig otlp;
  otlp.endpoint = std::move(endpoint);
  otlp.fields = std::move(fields);
  sink.otlp = std::move(otlp);
  return sink;
}

TEST(ResolveConfig, AccessLogResolvesAnOtlpSink) {
  auto sink =
      makeOtlpSink("http://collector:4318/v1/logs", std::vector<std::string>{"bytes", "status"});
  auto result = resolveConfig(withAccessSinks({std::move(sink)}));
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& output =
      std::get<AccessLogOtlpOutput>(result.value().config.logging->access->sinks[0].output);
  EXPECT_EQ(output.endpoint, "http://collector:4318/v1/logs");
  EXPECT_EQ(output.timeoutMs, 5000u);
  EXPECT_EQ(output.fields, (std::vector<std::string>{"bytes", "status"}));
}

TEST(ResolveConfig, AccessLogRejectsABadOtlpSink) {
  auto both = makeOtlpSink();
  both.file = std::string("-");
  auto result = resolveConfig(withAccessSinks({std::move(both)}));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("set one output"));

  auto sink = makeOtlpSink("collector:4318", std::vector<std::string>{"nope"});
  ParsedAccessLogFormatConfig format;
  format.request = std::string("$event");
  sink.format = std::move(format);
  result = resolveConfig(withAccessSinks({std::move(sink)}));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("otlp.endpoint must be"));
  EXPECT_THAT(result.error(), HasSubstr("unknown variable 'nope'"));
  EXPECT_THAT(result.error(), HasSubstr("does not take a format"));

  for (const char* endpoint : {"http://", "https://:4318/v1/logs", "http://[]/v1/logs"}) {
    result = resolveConfig(withAccessSinks({makeOtlpSink(endpoint)}));
    ASSERT_TRUE(result.hasError()) << endpoint;
    EXPECT_THAT(result.error(), HasSubstr("otlp.endpoint must be"));
  }
  EXPECT_TRUE(
      resolveConfig(withAccessSinks({makeOtlpSink("https://[::1]:4318/v1/logs")})).hasValue()
  );
}

TEST(ResolveConfig, AccessLogRejectsANanSampleRate) {
  auto cfg = withAccessSinks({makeAccessSink()});
  ParsedAccessLogServiceConfig serviceLog;
  serviceLog.sample = sessionSample(std::numeric_limits<double>::quiet_NaN());
  cfg.services.value().at("default").access_log = std::move(serviceLog);
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("sample.session must be in [0.0, 1.0]"));
}

TEST(ResolveConfig, AccessLogKeepsAQueueLimitWithoutSinks) {
  auto cfg = makeMinimalInsecureConfig();
  ParsedAccessLogConfig access;
  access.queue_limit = 1024u;
  ParsedLoggingConfig logging;
  logging.access_log = std::move(access);
  cfg.logging = std::move(logging);
  auto result = resolveConfig(cfg);
  ASSERT_TRUE(result.hasValue()) << result.error();
  ASSERT_TRUE(result.value().config.logging->access.has_value());
  EXPECT_EQ(result.value().config.logging->access->queueLimit, 1024u);
}

TEST(ResolveConfig, AccessLogRejectsMissingDirectory) {
  auto sink = makeAccessSink();
  sink.file = std::string("/nonexistent-moqx-dir/access.log");
  auto result = resolveConfig(withAccessSinks({std::move(sink)}));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("does not exist"));
}

// --- mvfstr stack: quic_stack "mvfstr" ---
//
// These go through the YAML loader in strict mode, so they also cover the "mvfstr" literal and the
// `mvfstr:` block of the parsed config.

constexpr std::string_view kMvfstrRealTls = R"(    tls:
      insecure: false
      cert_file: /some/cert.pem
      key_file: /some/key.pem
)";

// One listener "main" with quic_stack: mvfstr. tls is the listener's tls block (4-space indent),
// listenerExtra more listener lines (4-space indent), topExtra more top-level lines.
std::string mvfstrConfigYaml(
    std::string_view tls,
    std::string_view listenerExtra = "",
    std::string_view topExtra = ""
) {
  std::string yaml = R"(listeners:
  main:
    udp:
      socket:
        address: "::"
        port: 9668
    quic_stack: mvfstr
)";
  yaml += tls;
  yaml += listenerExtra;
  yaml += R"(services:
  default:
    match:
      - authority: {any: true}
        path: {prefix: "/"}
    cache:
      enabled: true
      max_tracks: 100
      max_groups_per_track: 3
    max_subscription_buffer_kb: 51200
admin:
  port: 9669
  address: "::1"
  plaintext: true
)";
  yaml += topExtra;
  return yaml;
}

folly::Expected<ResolvedConfig, std::string> resolveYaml(const std::string& yaml) {
  test::TempYamlFile file(yaml);
  return resolveConfig(loadConfig(file.path(), /*strict=*/true));
}

std::string ccAlgoBlock(std::string_view algo) {
  return "    quic:\n      cc_algo: " + std::string(algo) + "\n";
}

TEST(ResolveConfig, MvfstrQuicStackLiteralParses) {
  auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock("bbr3")));
  ASSERT_TRUE(result.hasValue()) << result.error();
  ASSERT_EQ(result.value().config.listeners.size(), 1u);
  const auto& listener = result.value().config.listeners[0];
  EXPECT_EQ(listener.quicStack, QuicStack::Mvfstr);
  ASSERT_TRUE(std::holds_alternative<TlsConfig>(listener.tlsMode));
  EXPECT_EQ(std::get<TlsConfig>(listener.tlsMode).certFile, "/some/cert.pem");
  EXPECT_EQ(std::get<TlsConfig>(listener.tlsMode).keyFile, "/some/key.pem");
}

TEST(ResolveConfig, MvfstrInsecureRejected) {
  auto result = resolveYaml(mvfstrConfigYaml(
      R"(    tls:
      insecure: true
)",
      ccAlgoBlock("bbr3")
  ));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("mvfstr"));
  EXPECT_THAT(result.error(), HasSubstr("insecure"));
}

TEST(ResolveConfig, MvfstrPkcs12Rejected) {
  auto der = test::makeSelfSignedPkcs12Der("s3cret");
  test::TempFile p12(der, ".p12");
  test::TempFile pwFile("s3cret", ".txt");

  auto result = resolveYaml(mvfstrConfigYaml(
      "    tls:\n      insecure: false\n      pkcs12_file: " + p12.path() +
          "\n      pkcs12_password_file: " + pwFile.path() + "\n",
      ccAlgoBlock("bbr3")
  ));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("mvfstr"));
  EXPECT_THAT(result.error(), HasSubstr("pkcs12_file"));
}

TEST(ResolveConfig, MvfstrCcAlgoAcceptsBbr3CubicNewreno) {
  for (std::string algo : {"bbr3", "cubic", "newreno"}) {
    auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock(algo)));
    ASSERT_TRUE(result.hasValue()) << algo << ": " << result.error();
    EXPECT_EQ(result.value().config.listeners[0].quic.ccAlgo, algo);
  }
}

// mvfst's "bbr" is BBRv1, so on mvfstr it is refused with a pointer to bbr3.
TEST(ResolveConfig, MvfstrCcAlgoBbrRejectedWithPointerToBbr3) {
  auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock("bbr")));
  ASSERT_TRUE(result.hasError());
  EXPECT_THAT(result.error(), HasSubstr("cc_algo"));
  EXPECT_THAT(result.error(), HasSubstr("bbr3"));
}

TEST(ResolveConfig, MvfstrCcAlgoRejectsTheOtherStacksAlgos) {
  // mvfst-only (bbr2, copa) and picoquic-only (prague, dcubic) names.
  for (std::string algo : {"bbr2", "copa", "prague", "dcubic"}) {
    auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock(algo)));
    ASSERT_TRUE(result.hasError()) << algo << " was accepted on mvfstr";
    EXPECT_THAT(result.error(), HasSubstr("cc_algo"));
    EXPECT_THAT(result.error(), HasSubstr(algo));
  }
}

// mvfstr's own default: a listener that sets no cc_algo runs bbr3.
TEST(ResolveConfig, MvfstrCcAlgoDefaultsToBbr3) {
  auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_EQ(result.value().config.listeners[0].quic.ccAlgo, "bbr3");
}

// The `mvfstr:` defaults.
TEST(ResolveConfig, MvfstrBlockDefaults) {
  auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock("bbr3")));
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& m = result.value().config.listeners[0].mvfstr;
  EXPECT_EQ(m.txtime, MvfstrTxtime::Auto);
  EXPECT_EQ(m.buildHorizonUs, 2000u);
  EXPECT_TRUE(m.pacing);
  EXPECT_EQ(m.steering, MvfstrSteering::Cid);
  EXPECT_EQ(m.workBudgetUs, 250u);
  EXPECT_EQ(m.udpSocketBufferBytes, 16777216u);
  EXPECT_FALSE(m.ignorePathMtu);
  EXPECT_EQ(m.txBatch, 64u);
  EXPECT_EQ(m.txSlots, 2048u);
  EXPECT_EQ(m.maxUnsentKb, 128u);
  EXPECT_EQ(m.rxBatch, 32u);
  EXPECT_TRUE(m.gso);
  EXPECT_FALSE(m.gro);
  EXPECT_EQ(m.maxCwndInMss, 860000u);
  EXPECT_EQ(m.inlineCopyThreshold, 256u);
  EXPECT_EQ(m.releaseHoldUs, 0u) << "the release hold is off by default";
}

// A listener's `mvfstr:` block overrides listener_defaults.mvfstr field by field; a field neither
// sets keeps its default.
TEST(ResolveConfig, MvfstrBlockInheritsListenerDefaultsAndKeepsTheRest) {
  auto result = resolveYaml(mvfstrConfigYaml(
      kMvfstrRealTls,
      ccAlgoBlock("bbr3") + R"(    mvfstr:
      txtime: "off"
      steering: tuple
      work_budget_us: 0
)",
      R"(listener_defaults:
  mvfstr:
    work_budget_us: 1000
    gro: true
    ignore_path_mtu: true
)"
  ));
  ASSERT_TRUE(result.hasValue()) << result.error();
  const auto& m = result.value().config.listeners[0].mvfstr;
  EXPECT_EQ(m.txtime, MvfstrTxtime::Off);
  EXPECT_EQ(m.steering, MvfstrSteering::Tuple);
  EXPECT_EQ(m.workBudgetUs, 0u);
  EXPECT_TRUE(m.gro);
  EXPECT_TRUE(m.ignorePathMtu);
  EXPECT_EQ(m.buildHorizonUs, 2000u);
  EXPECT_TRUE(m.pacing);
  EXPECT_EQ(m.udpSocketBufferBytes, 16777216u);
  EXPECT_EQ(m.txBatch, 64u);
  EXPECT_EQ(m.txSlots, 2048u);
  EXPECT_EQ(m.maxUnsentKb, 128u);
  EXPECT_EQ(m.rxBatch, 32u);
  EXPECT_TRUE(m.gso);
  EXPECT_EQ(m.maxCwndInMss, 860000u);
  EXPECT_EQ(m.inlineCopyThreshold, 256u);
}

// release_hold_us is a key of the `mvfstr:` block, in listener_defaults.mvfstr and on each
// listener, and a listener's value overrides the default's.
TEST(ResolveConfig, MvfstrReleaseHoldParsesAndInheritsListenerDefaults) {
  const auto topExtra = R"(listener_defaults:
  mvfstr:
    release_hold_us: 100
)";
  {
    auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock("bbr3"), topExtra));
    ASSERT_TRUE(result.hasValue()) << result.error();
    const auto& m = result.value().config.listeners[0].mvfstr;
    EXPECT_EQ(m.releaseHoldUs, 100u) << "inherited from listener_defaults";
    EXPECT_EQ(m.buildHorizonUs, 2000u);
  }
  {
    auto result = resolveYaml(mvfstrConfigYaml(
        kMvfstrRealTls,
        ccAlgoBlock("bbr3") + R"(    mvfstr:
      release_hold_us: 50
)",
        topExtra
    ));
    ASSERT_TRUE(result.hasValue()) << result.error();
    EXPECT_EQ(result.value().config.listeners[0].mvfstr.releaseHoldUs, 50u)
        << "the listener's value overrides the default's";
  }
}

// release_hold_us takes 0 (off) up to 1,000,000 us; above that the config is rejected, as the
// mvfstr stack refuses a build horizon past 1 s.
TEST(ResolveConfig, MvfstrReleaseHoldAbove1000000Rejected) {
  auto yaml = [](uint64_t us) {
    return mvfstrConfigYaml(
        kMvfstrRealTls,
        ccAlgoBlock("bbr3") + "    mvfstr:\n      release_hold_us: " + std::to_string(us) + "\n"
    );
  };
  for (uint64_t us : {0ull, 1ull, 1000000ull}) {
    auto result = resolveYaml(yaml(us));
    ASSERT_TRUE(result.hasValue()) << us << ": " << result.error();
    EXPECT_EQ(result.value().config.listeners[0].mvfstr.releaseHoldUs, us);
  }
  auto result = resolveYaml(yaml(1000001));
  ASSERT_TRUE(result.hasError()) << "a release hold of 1000001 us is accepted";
  EXPECT_THAT(result.error(), HasSubstr("main"));
  EXPECT_THAT(result.error(), HasSubstr("release_hold_us"));
  EXPECT_THAT(result.error(), HasSubstr("1000000"));
}

// build_horizon_us takes 1 up to 1,000,000 us, the longest horizon the mvfstr stack accepts; above
// that the config is rejected, not left to fail at the listener's start.
TEST(ResolveConfig, MvfstrBuildHorizonAbove1000000Rejected) {
  auto yaml = [](uint64_t us) {
    return mvfstrConfigYaml(
        kMvfstrRealTls,
        ccAlgoBlock("bbr3") + "    mvfstr:\n      build_horizon_us: " + std::to_string(us) + "\n"
    );
  };
  for (uint64_t us : {1ull, 2000ull, 1000000ull}) {
    auto result = resolveYaml(yaml(us));
    ASSERT_TRUE(result.hasValue()) << us << ": " << result.error();
    EXPECT_EQ(result.value().config.listeners[0].mvfstr.buildHorizonUs, us);
  }
  for (uint64_t us : {0ull, 1000001ull, 4294967295ull}) {
    auto result = resolveYaml(yaml(us));
    ASSERT_TRUE(result.hasError()) << "a build horizon of " << us << " us is accepted";
    EXPECT_THAT(result.error(), HasSubstr("main"));
    EXPECT_THAT(result.error(), HasSubstr("build_horizon_us"));
    EXPECT_THAT(result.error(), HasSubstr("1000000"));
  }
}

// An `mvfst:` block on an mvfstr listener is ignored, with a warning: neither validated (a
// max_cwnd_in_mss of 0 is an error on mvfst listeners) nor applied.
TEST(ResolveConfig, MvfstrIgnoresMvfstBlockWithWarning) {
  auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock("bbr3") + R"(    mvfst:
      max_cwnd_in_mss: 0
)"));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ::testing::Contains(AllOf(HasSubstr("main"), HasSubstr("mvfst"), HasSubstr("ignored")))
  );
}

TEST(ResolveConfig, MvfstrIgnoresMvfstBpfSteeringWithWarning) {
  auto result = resolveYaml(
      mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock("bbr3"), "mvfst_bpf_steering: true\n")
  );
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ::testing::Contains(AllOf(HasSubstr("mvfst_bpf_steering"), HasSubstr("ignored")))
  );
}

// A valid mvfstr config passes --strict_config, which refuses a config that loads with unknown
// fields or resolves with any warning: loaded in strict mode, it resolves with no warning. That
// the listener serves raw QUIC only is said at startup, at INFO, not as a config warning.
TEST(ResolveConfig, MvfstrValidConfigPassesStrictConfig) {
  const std::vector<std::pair<std::string, std::string>> cases{
      {"no mvfstr: block", mvfstrConfigYaml(kMvfstrRealTls)},
      {"mvfstr: blocks at both levels",
       mvfstrConfigYaml(
           kMvfstrRealTls,
           ccAlgoBlock("bbr3") + "    mvfstr:\n      steering: tuple\n",
           "listener_defaults:\n  mvfstr:\n    work_budget_us: 1000\n"
       )},
  };
  for (const auto& [label, yaml] : cases) {
    SCOPED_TRACE(label);
    auto result = resolveYaml(yaml);
    ASSERT_TRUE(result.hasValue()) << result.error();
    EXPECT_THAT(result.value().warnings, IsEmpty());
  }
}

// One listener named `name` on `port` with the real TLS block; an empty `stack` leaves quic_stack
// unset (mvfst). `extra` adds listener lines (4-space indent).
std::string listenerYaml(
    std::string_view name,
    uint32_t port,
    std::string_view stack,
    std::string_view extra = ""
) {
  std::string yaml = "  " + std::string(name) +
                     ":\n    udp:\n      socket:\n        address: \"::\"\n" +
                     "        port: " + std::to_string(port) + "\n" + std::string(kMvfstrRealTls);
  if (!stack.empty()) {
    yaml += "    quic_stack: " + std::string(stack) + "\n";
  }
  yaml += extra;
  return yaml;
}

// A config with the given listener blocks, one service on every listener and a plaintext admin;
// topExtra adds top-level lines.
std::string listenersConfigYaml(std::string_view listeners, std::string_view topExtra = "") {
  std::string yaml = "listeners:\n" + std::string(listeners) + R"(services:
  default:
    match:
      - authority: {any: true}
        path: {prefix: "/"}
    cache:
      enabled: true
      max_tracks: 100
      max_groups_per_track: 3
    max_subscription_buffer_kb: 51200
admin:
  port: 9669
  address: "::1"
  plaintext: true
)";
  yaml += topExtra;
  return yaml;
}

// listener_defaults.mvfst and mvfst_bpf_steering: mvfst settings, which an mvfst listener uses.
constexpr std::string_view kMvfstSettings = R"(listener_defaults:
  mvfst:
    pacing_enabled: true
mvfst_bpf_steering: true
)";

// In a config with an mvfst listener next to the mvfstr one, listener_defaults.mvfst and
// mvfst_bpf_steering are there for the mvfst listener: no warning about either, and none about
// the mvfstr listener serving raw QUIC only.
TEST(ResolveConfig, MvfstrMixedStackConfigDoesNotWarnAboutTheMvfstListenersSettings) {
  auto result = resolveYaml(listenersConfigYaml(
      listenerYaml("edge", 9668, "") + listenerYaml("fast", 9670, "mvfstr"),
      kMvfstSettings
  ));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(result.value().warnings, IsEmpty());
}

// The same mixed config, with an `mvfst:` block on the mvfstr listener itself: that block is the
// one ignored setting, so it gives the one warning, naming the mvfstr listener.
TEST(ResolveConfig, MvfstrMixedStackConfigWarnsOnlyForAnMvfstBlockOnTheMvfstrListener) {
  auto result = resolveYaml(listenersConfigYaml(
      listenerYaml("edge", 9668, "") +
          listenerYaml("fast", 9670, "mvfstr", "    mvfst:\n      max_cwnd_in_mss: 0\n"),
      kMvfstSettings
  ));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ElementsAre(AllOf(
          HasSubstr("'fast'"),
          HasSubstr("mvfst"),
          HasSubstr("ignored"),
          Not(HasSubstr("listener_defaults")),
          Not(HasSubstr("edge"))
      ))
  );
}

// With no mvfst listener in the config, listener_defaults.mvfst and mvfst_bpf_steering apply to
// nothing: each gives one warning, and it is the config's only one.
TEST(ResolveConfig, MvfstrOnlyConfigWarnsOnceForEachIgnoredMvfstSetting) {
  const auto listeners = listenerYaml("fast", 9670, "mvfstr");
  {
    SCOPED_TRACE("listener_defaults.mvfst");
    auto result = resolveYaml(
        listenersConfigYaml(listeners, "listener_defaults:\n  mvfst:\n    pacing_enabled: true\n")
    );
    ASSERT_TRUE(result.hasValue()) << result.error();
    EXPECT_THAT(
        result.value().warnings,
        ElementsAre(AllOf(HasSubstr("listener_defaults.mvfst"), HasSubstr("ignored")))
    );
  }
  {
    SCOPED_TRACE("mvfst_bpf_steering");
    auto result = resolveYaml(listenersConfigYaml(listeners, "mvfst_bpf_steering: true\n"));
    ASSERT_TRUE(result.hasValue()) << result.error();
    EXPECT_THAT(
        result.value().warnings,
        ElementsAre(AllOf(HasSubstr("mvfst_bpf_steering"), HasSubstr("ignored")))
    );
  }
}

// An mvfstr listener derives its stateless reset secret from the file as an mvfst listener on the
// same address and port does, with no warning, whether listener_defaults or the listener's own
// quic: block names the file. A missing file fails the load, as on the other stacks.
TEST(ResolveConfig, MvfstrStatelessResetSecretDerivedAsOnMvfst) {
  test::TempFile file(kResetSecretHex, ".key");
  const std::string defaults =
      "listener_defaults:\n  quic:\n    stateless_reset_secret_file: " + file.path() + "\n";
  auto mvfst = resolveYaml(listenersConfigYaml(listenerYaml("main", 9668, ""), defaults));
  auto mvfstr = resolveYaml(listenersConfigYaml(listenerYaml("main", 9668, "mvfstr"), defaults));
  ASSERT_TRUE(mvfst.hasValue()) << mvfst.error();
  ASSERT_TRUE(mvfstr.hasValue()) << mvfstr.error();
  const auto& listener = mvfstr.value().config.listeners.at(0);
  ASSERT_EQ(listener.quicStack, QuicStack::Mvfstr);
  EXPECT_EQ(secretHex(listener.quic), secretHex(mvfst.value().config.listeners.at(0).quic));
  EXPECT_EQ(secretHex(listener.quic), kDerivedSecretHex9668);
  EXPECT_THAT(
      mvfstr.value().warnings,
      Not(::testing::Contains(HasSubstr("stateless_reset_secret_file")))
  );

  const std::string ownBlock =
      "    quic:\n      stateless_reset_secret_file: " + file.path() + "\n";
  auto own = resolveYaml(listenersConfigYaml(listenerYaml("main", 9668, "mvfstr", ownBlock)));
  ASSERT_TRUE(own.hasValue()) << own.error();
  EXPECT_EQ(secretHex(own.value().config.listeners.at(0).quic), kDerivedSecretHex9668);
  EXPECT_THAT(own.value().warnings, IsEmpty());

  auto missing = resolveYaml(listenersConfigYaml(listenerYaml(
      "main",
      9668,
      "mvfstr",
      "    quic:\n      stateless_reset_secret_file: /nonexistent/moqx-reset.key\n"
  )));
  ASSERT_TRUE(missing.hasError());
  EXPECT_THAT(missing.error(), HasSubstr("failed to read stateless_reset_secret_file"));
}

// A process serves at most 61 mvfstr listeners: each puts one socket on the host of every IO
// thread, and a host's ready mask has 61 socket bits. The resolver refuses a 62nd mvfstr listener
// and names the limit; listeners of the other stacks do not count against it.
TEST(ResolveConfig, MvfstrSixtySecondListenerRejected) {
  auto yaml = [](size_t mvfstr, size_t mvfst) {
    std::string listeners;
    uint32_t port = 10000;
    for (size_t i = 0; i < mvfstr; ++i) {
      listeners += listenerYaml("r" + std::to_string(i), port++, "mvfstr");
    }
    for (size_t i = 0; i < mvfst; ++i) {
      listeners += listenerYaml("m" + std::to_string(i), port++, "");
    }
    return listenersConfigYaml(listeners);
  };
  {
    auto result = resolveYaml(yaml(61, 0));
    ASSERT_TRUE(result.hasValue()) << "61 mvfstr listeners: " << result.error();
    EXPECT_EQ(result.value().config.listeners.size(), 61u);
  }
  {
    auto result = resolveYaml(yaml(61, 1));
    ASSERT_TRUE(result.hasValue()) << "61 mvfstr listeners and an mvfst one: " << result.error();
    EXPECT_EQ(result.value().config.listeners.size(), 62u);
  }
  auto result = resolveYaml(yaml(62, 0));
  ASSERT_TRUE(result.hasError()) << "62 mvfstr listeners are accepted";
  EXPECT_THAT(result.error(), HasSubstr("mvfstr"));
  // The limit itself, not a listener name or port that holds the digits.
  EXPECT_THAT(result.error(), ::testing::ContainsRegex("(^|[^0-9A-Za-z_])61([^0-9]|$)"));
}

// The mvfstr listeners of an IO thread share one work budget, sized by the first of them that
// starts there. mvfstr listeners that set different nonzero work_budget_us get one warning, which
// names each listener's value; equal values, and 0 (no limit) beside another value, get none.
TEST(ResolveConfig, MvfstrListenersWithDifferentWorkBudgetsWarn) {
  auto yaml = [](uint32_t a, uint32_t b) {
    auto budget = [](uint32_t us) {
      return "    mvfstr:\n      work_budget_us: " + std::to_string(us) + "\n";
    };
    return listenersConfigYaml(
        listenerYaml("a", 9668, "mvfstr", budget(a)) + listenerYaml("b", 9670, "mvfstr", budget(b))
    );
  };
  for (const auto& [a, b] : std::vector<std::pair<uint32_t, uint32_t>>{{250, 250}, {250, 0}}) {
    SCOPED_TRACE(std::to_string(a) + " and " + std::to_string(b));
    auto result = resolveYaml(yaml(a, b));
    ASSERT_TRUE(result.hasValue()) << result.error();
    EXPECT_THAT(result.value().warnings, IsEmpty());
  }
  auto result = resolveYaml(yaml(250, 1000));
  ASSERT_TRUE(result.hasValue()) << result.error();
  EXPECT_THAT(
      result.value().warnings,
      ElementsAre(AllOf(HasSubstr("work_budget_us"), HasSubstr("a: 250"), HasSubstr("b: 1000")))
  );
}

// The config loader's listener check: in a build without the mvfstr stack, a listener
// whose resolved quic_stack is mvfstr is refused with the server factory's message; in a build with
// it, nothing is refused. mvfst, picoquic and proxygen_qmux listeners pass in both builds.
TEST(ResolveConfig, CheckListenerStacksRefusesMvfstrOnlyWithoutTheMvfstrStack) {
  auto mvfstr = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls));
  ASSERT_TRUE(mvfstr.hasValue()) << mvfstr.error();
  ASSERT_EQ(mvfstr.value().config.listeners.at(0).quicStack, QuicStack::Mvfstr);
  EXPECT_EQ(
      checkListenerStacks(mvfstr.value().config, /*withMvfstr=*/false),
      std::optional<std::string>(
          "listener 'main': quic_stack mvfstr: this moqx does not include the mvfstr server"
      )
  );
  EXPECT_EQ(checkListenerStacks(mvfstr.value().config, /*withMvfstr=*/true), std::nullopt);

  auto mvfst = resolveConfig(makeMinimalInsecureConfig());
  ASSERT_TRUE(mvfst.hasValue()) << mvfst.error();
  ASSERT_EQ(mvfst.value().config.listeners.at(0).quicStack, QuicStack::Mvfst);
  auto pico = resolveConfig(makeMinimalPicoConfig());
  ASSERT_TRUE(pico.hasValue()) << pico.error();
  ASSERT_EQ(pico.value().config.listeners.at(0).quicStack, QuicStack::Picoquic);
  for (const bool withMvfstr : {false, true}) {
    SCOPED_TRACE(withMvfstr ? "with mvfstr" : "without mvfstr");
    EXPECT_EQ(checkListenerStacks(mvfst.value().config, withMvfstr), std::nullopt);
    EXPECT_EQ(checkListenerStacks(pico.value().config, withMvfstr), std::nullopt);
  }

  // Every listener is checked, not only the first: an mvfstr listener after three listeners of
  // the other stacks is the one refused.
  Config mixed;
  for (const auto& [name, stack] : std::vector<std::pair<std::string, QuicStack>>{
           {"a", QuicStack::Mvfst},
           {"b", QuicStack::Picoquic},
           {"c", QuicStack::ProxygenQmux},
           {"d", QuicStack::Mvfstr},
       }) {
    ListenerConfig listener;
    listener.name = name;
    listener.quicStack = stack;
    mixed.listeners.push_back(std::move(listener));
  }
  EXPECT_EQ(
      checkListenerStacks(mixed, /*withMvfstr=*/false),
      std::optional<std::string>(
          "listener 'd': quic_stack mvfstr: this moqx does not include the mvfstr server"
      )
  );
  EXPECT_EQ(checkListenerStacks(mixed, /*withMvfstr=*/true), std::nullopt);
  mixed.listeners.pop_back();
  EXPECT_EQ(checkListenerStacks(mixed, /*withMvfstr=*/false), std::nullopt);
}

// The lines of a resolver error: "Config validation failed:" and then one "  - " line per error.
std::vector<std::string> errorLines(const std::string& error) {
  std::vector<std::string> lines;
  const std::string sep = "\n  - ";
  size_t pos = error.find(sep);
  while (pos != std::string::npos) {
    const size_t start = pos + sep.size();
    const size_t next = error.find(sep, start);
    lines.push_back(
        error.substr(start, next == std::string::npos ? std::string::npos : next - start)
    );
    pos = next;
  }
  return lines;
}

// A listener `quic:` block (4-space indent) with these `key: value` lines.
std::string quicBlock(const std::vector<std::pair<std::string, std::string>>& fields) {
  std::string block = "    quic:\n";
  for (const auto& [key, value] : fields) {
    block += "      " + key + ": " + value + "\n";
  }
  return block;
}

// The merged `quic:` values of an mvfstr listener stay inside what the mvfstr stack accepts, so a
// config the resolver passes does not fail when the listener starts: max_ack_delay_us at most
// 16,383,000 (advertised in whole milliseconds, below 2^14 ms), max_uni_streams and
// max_bidi_streams at most 2^60 (RFC 9000), and max_data, max_stream_data and idle_timeout_ms below
// 2^62 (a QUIC varint). Each is accepted at its limit and refused one past it, set on the listener
// or inherited from listener_defaults; each refusal is an error of its own that names the listener,
// the field and the limit. mvfst ignores max_ack_delay_us, so an mvfst listener still takes any
// value.
TEST(ResolveConfig, MvfstrQuicValuesPastTheMvfstrLimitsRejected) {
  constexpr std::string_view kAckDelayLimit = "16383000";
  constexpr std::string_view kStreamsLimit = "1152921504606846976"; // 2^60
  constexpr std::string_view kWindowLimit = "4611686018427387903";  // 2^62 - 1
  {
    SCOPED_TRACE("every field at its limit");
    auto result = resolveYaml(mvfstrConfigYaml(
        kMvfstrRealTls,
        quicBlock({
            {"max_ack_delay_us", std::string(kAckDelayLimit)},
            {"max_uni_streams", std::string(kStreamsLimit)},
            {"max_bidi_streams", std::string(kStreamsLimit)},
            {"max_data", std::string(kWindowLimit)},
            {"max_stream_data", std::string(kWindowLimit)},
            {"idle_timeout_ms", std::string(kWindowLimit)},
        })
    ));
    ASSERT_TRUE(result.hasValue()) << result.error();
    const auto& quic = result.value().config.listeners.at(0).quic;
    EXPECT_EQ(quic.maxAckDelayUs, 16'383'000u);
    EXPECT_EQ(quic.maxUniStreams, 1ull << 60);
    EXPECT_EQ(quic.maxBidiStreams, 1ull << 60);
    EXPECT_EQ(quic.maxData, (1ull << 62) - 1);
    EXPECT_EQ(quic.maxStreamData, (1ull << 62) - 1);
    EXPECT_EQ(quic.idleTimeoutMs, (1ull << 62) - 1);
  }

  struct Refused {
    std::string label;
    std::string yaml;
    std::string field;
    // The limit as the error may write it: in digits, or as a power of two.
    std::string limit;
  };
  const std::string kAckDelay = "16383000";
  const std::string kStreams = "(1152921504606846976|2\\^60)";
  const std::string kWindow = "(4611686018427387903|4611686018427387904|2\\^62)";
  const std::vector<Refused> refused{
      {"max_ack_delay_us one past",
       mvfstrConfigYaml(kMvfstrRealTls, quicBlock({{"max_ack_delay_us", "16383001"}})),
       "max_ack_delay_us",
       kAckDelay},
      {"max_ack_delay_us one past, from listener_defaults",
       mvfstrConfigYaml(
           kMvfstrRealTls,
           "",
           "listener_defaults:\n  quic:\n    max_ack_delay_us: 16383001\n"
       ),
       "max_ack_delay_us",
       kAckDelay},
      {"max_uni_streams one past",
       mvfstrConfigYaml(kMvfstrRealTls, quicBlock({{"max_uni_streams", "1152921504606846977"}})),
       "max_uni_streams",
       kStreams},
      {"max_bidi_streams one past",
       mvfstrConfigYaml(kMvfstrRealTls, quicBlock({{"max_bidi_streams", "1152921504606846977"}})),
       "max_bidi_streams",
       kStreams},
      {"max_data at 2^62",
       mvfstrConfigYaml(kMvfstrRealTls, quicBlock({{"max_data", "4611686018427387904"}})),
       "max_data",
       kWindow},
      {"max_stream_data at 2^62",
       mvfstrConfigYaml(
           kMvfstrRealTls,
           quicBlock(
               {{"max_data", std::string(kWindowLimit)}, {"max_stream_data", "4611686018427387904"}}
           )
       ),
       "max_stream_data",
       kWindow},
      {"idle_timeout_ms at 2^62",
       mvfstrConfigYaml(kMvfstrRealTls, quicBlock({{"idle_timeout_ms", "4611686018427387904"}})),
       "idle_timeout_ms",
       kWindow},
      {"idle_timeout_ms at 2^62, from listener_defaults",
       mvfstrConfigYaml(
           kMvfstrRealTls,
           "",
           "listener_defaults:\n  quic:\n    idle_timeout_ms: 4611686018427387904\n"
       ),
       "idle_timeout_ms",
       kWindow},
  };
  for (const auto& c : refused) {
    SCOPED_TRACE(c.label);
    auto result = resolveYaml(c.yaml);
    if (!result.hasError()) {
      ADD_FAILURE() << c.field << " past the mvfstr limit is accepted";
      continue;
    }
    // max_stream_data above max_data is refused by the ordering rule already; the limit's error is
    // another one.
    EXPECT_THAT(
        errorLines(result.error()),
        ::testing::Contains(AllOf(
            HasSubstr("main"),
            HasSubstr(c.field),
            ::testing::ContainsRegex(c.limit),
            Not(HasSubstr(">= max_stream_data"))
        ))
    ) << result.error();
  }

  auto mvfst = resolveYaml(listenersConfigYaml(
      listenerYaml("edge", 9668, "", quicBlock({{"max_ack_delay_us", "16383001"}}))
  ));
  ASSERT_TRUE(mvfst.hasValue()) << "an mvfst listener: " << mvfst.error();
  EXPECT_EQ(mvfst.value().config.listeners.at(0).quic.maxAckDelayUs, 16'383'001u);
}

// mvfstr ignores min_ack_delay_us, so an mvfstr listener's max_ack_delay_us below it, the default
// 1000 or one inherited from listener_defaults, is no error; an mvfst listener keeps the ordering
// rule (QuicMaxAckDelayLessThanMinIsError).
TEST(ResolveConfig, MvfstrMaxAckDelayBelowTheIgnoredMinimumAccepted) {
  const std::vector<std::pair<std::string, std::string>> accepted{
      {"max_ack_delay_us 0, minimum unset",
       mvfstrConfigYaml(kMvfstrRealTls, quicBlock({{"max_ack_delay_us", "0"}}))},
      {"max_ack_delay_us 500, minimum unset",
       mvfstrConfigYaml(kMvfstrRealTls, quicBlock({{"max_ack_delay_us", "500"}}))},
      {"minimum 2000 from listener_defaults",
       mvfstrConfigYaml(
           kMvfstrRealTls,
           quicBlock({{"max_ack_delay_us", "1500"}}),
           "listener_defaults:\n  quic:\n    min_ack_delay_us: 2000\n"
       )},
  };
  for (const auto& [label, yaml] : accepted) {
    SCOPED_TRACE(label);
    auto result = resolveYaml(yaml);
    ASSERT_TRUE(result.hasValue()) << result.error();
  }
}

// mvfstr's BBRv3 paces, as mvfst's BBR family must: `mvfstr: pacing: false` is refused with
// cc_algo bbr3, whether the listener sets it or takes it by default, and with pacing off inherited
// from listener_defaults; the error names the listener, pacing and bbr3. cubic and newreno may run
// unpaced.
TEST(ResolveConfig, MvfstrPacingOffRefusedWithBbr3) {
  const std::string kPacingOff = "    mvfstr:\n      pacing: false\n";
  const std::vector<std::pair<std::string, std::string>> refused{
      {"cc_algo bbr3", mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock("bbr3") + kPacingOff)},
      {"cc_algo unset (bbr3)", mvfstrConfigYaml(kMvfstrRealTls, kPacingOff)},
      {"pacing off from listener_defaults",
       mvfstrConfigYaml(
           kMvfstrRealTls,
           ccAlgoBlock("bbr3"),
           "listener_defaults:\n  mvfstr:\n    pacing: false\n"
       )},
  };
  for (const auto& [label, yaml] : refused) {
    SCOPED_TRACE(label);
    auto result = resolveYaml(yaml);
    if (!result.hasError()) {
      ADD_FAILURE() << "pacing: false with bbr3 is accepted";
      continue;
    }
    EXPECT_THAT(
        errorLines(result.error()),
        ::testing::Contains(AllOf(HasSubstr("main"), HasSubstr("pacing"), HasSubstr("bbr3")))
    ) << result.error();
  }
  for (std::string algo : {"cubic", "newreno"}) {
    SCOPED_TRACE(algo);
    auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, ccAlgoBlock(algo) + kPacingOff));
    ASSERT_TRUE(result.hasValue()) << result.error();
    const auto& listener = result.value().config.listeners.at(0);
    EXPECT_EQ(listener.quic.ccAlgo, algo);
    EXPECT_FALSE(listener.mvfstr.pacing);
  }
}

// work_budget_us takes 0 (none) to 1,000,000 us, inline_copy_threshold 0 to 65,527 bytes (the
// largest UDP payload), and udp_socket_buffer_bytes 0 (the 16 MiB default) to INT_MAX, the most a
// socket buffer option takes; one past each is refused, naming the listener, the field and the
// limit.
TEST(ResolveConfig, MvfstrWorkBudgetInlineCopyThresholdAndSocketBufferRanges) {
  auto yaml = [](const std::string& field, uint64_t value) {
    return mvfstrConfigYaml(
        kMvfstrRealTls,
        "    mvfstr:\n      " + field + ": " + std::to_string(value) + "\n"
    );
  };
  struct Range {
    std::string field;
    std::vector<uint64_t> accepted;
    std::vector<uint64_t> refused;
    std::string limit;
  };
  const std::vector<Range> ranges{
      {"work_budget_us", {0, 1, 1'000'000}, {1'000'001, 4'294'967'295}, "1000000"},
      {"inline_copy_threshold", {0, 256, 65'527}, {65'528, 4'294'967'295}, "65527"},
      {"udp_socket_buffer_bytes", {1, 2'147'483'647}, {2'147'483'648, 4'294'967'296}, "2147483647"},
  };
  for (const auto& r : ranges) {
    for (uint64_t value : r.accepted) {
      SCOPED_TRACE(r.field + ": " + std::to_string(value));
      auto result = resolveYaml(yaml(r.field, value));
      ASSERT_TRUE(result.hasValue()) << result.error();
      const auto& m = result.value().config.listeners.at(0).mvfstr;
      const uint64_t got = r.field == "work_budget_us"          ? m.workBudgetUs
                           : r.field == "inline_copy_threshold" ? m.inlineCopyThreshold
                                                                : m.udpSocketBufferBytes;
      EXPECT_EQ(got, value);
    }
    for (uint64_t value : r.refused) {
      SCOPED_TRACE(r.field + ": " + std::to_string(value));
      auto result = resolveYaml(yaml(r.field, value));
      if (!result.hasError()) {
        ADD_FAILURE() << r.field << " " << value << " is accepted";
        continue;
      }
      EXPECT_THAT(
          errorLines(result.error()),
          ::testing::Contains(AllOf(HasSubstr("main"), HasSubstr(r.field), HasSubstr(r.limit)))
      ) << result.error();
    }
  }
  // 0 keeps the default socket buffer size.
  auto zero = resolveYaml(yaml("udp_socket_buffer_bytes", 0));
  ASSERT_TRUE(zero.hasValue()) << zero.error();
  EXPECT_EQ(zero.value().config.listeners.at(0).mvfstr.udpSocketBufferBytes, 16'777'216u);
}

// mvfstr numbers its workers in 8 bits, one per IO thread, so a config with an mvfstr listener
// takes at most 256 threads; the error names threads and the limit. Without an mvfstr listener,
// threads keeps its own rule.
TEST(ResolveConfig, MvfstrListenerRefusesMoreThan256Threads) {
  {
    auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, "", "threads: 256\n"));
    ASSERT_TRUE(result.hasValue()) << "256 threads: " << result.error();
    EXPECT_EQ(result.value().config.threads, 256u);
  }
  auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, "", "threads: 257\n"));
  if (result.hasError()) {
    EXPECT_THAT(
        errorLines(result.error()),
        ::testing::Contains(AllOf(
            HasSubstr("threads"),
            HasSubstr("mvfstr"),
            ::testing::ContainsRegex("(^|[^0-9])256([^0-9]|$)")
        ))
    ) << result.error();
  } else {
    ADD_FAILURE() << "257 threads with an mvfstr listener are accepted";
  }

  auto mvfst = resolveYaml(listenersConfigYaml(listenerYaml("edge", 9668, ""), "threads: 257\n"));
  ASSERT_TRUE(mvfst.hasValue()) << "257 threads without an mvfstr listener: " << mvfst.error();
  EXPECT_EQ(mvfst.value().config.threads, 257u);
}

// mvfstr has no minimum ACK delay to advertise and no default stream or datagram priority, so an
// explicit min_ack_delay_us, default_stream_priority or default_datagram_priority in an mvfstr
// listener's `quic:` block gives one warning, which names the listener and the field. The same
// block on an mvfst listener gives none.
TEST(ResolveConfig, MvfstrExplicitQuicFieldsItDoesNotUseWarn) {
  const std::vector<std::pair<std::string, std::string>> fields{
      {"min_ack_delay_us", "500"},
      {"default_stream_priority", "3"},
      {"default_datagram_priority", "2"},
  };
  for (const auto& [field, value] : fields) {
    SCOPED_TRACE(field);
    const auto block = quicBlock({{field, value}});
    auto result = resolveYaml(mvfstrConfigYaml(kMvfstrRealTls, block));
    ASSERT_TRUE(result.hasValue()) << result.error();
    EXPECT_THAT(result.value().warnings, ElementsAre(AllOf(HasSubstr("main"), HasSubstr(field))));

    auto mvfst = resolveYaml(listenersConfigYaml(listenerYaml("edge", 9668, "", block)));
    ASSERT_TRUE(mvfst.hasValue()) << "an mvfst listener: " << mvfst.error();
    EXPECT_THAT(mvfst.value().warnings, IsEmpty());
  }
}

} // namespace
} // namespace openmoq::moqx::config
