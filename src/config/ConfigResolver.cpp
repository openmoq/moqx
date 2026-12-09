/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/loader/ConfigResolver.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <map>
#include <random>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <folly/FileUtil.h>
#include <folly/ScopeGuard.h>
#include <folly/SocketAddress.h>
#include <folly/String.h>

#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <proxygen/lib/utils/URL.h>

#include "auth/Action.h"
#include "config/PeerEndpoint.h"
#include "config/Pkcs12.h"
#include "logging/access/AccessLogTemplate.h"
#include "logging/access/TemplateEncoder.h"

namespace openmoq::moqx::config {

namespace {

QuicStack parseQuicStack(const std::optional<ParsedQuicStack>& stack) {
  if (!stack.has_value()) {
    return QuicStack::Mvfst;
  }
  switch (stack->value()) {
  case ParsedQuicStack::value_of<"mvfst">():
    return QuicStack::Mvfst;
  case ParsedQuicStack::value_of<"picoquic">():
    return QuicStack::Picoquic;
  case ParsedQuicStack::value_of<"proxygen_qmux">():
    return QuicStack::ProxygenQmux;
  }
  return QuicStack::Mvfst;
}

// Format a label for error messages: "Service 'name' match[j]"
std::string matchRuleErrorLabel(const std::string& name, size_t j) {
  return "Service '" + name + "' match[" + std::to_string(j) + "]";
}

// Default versions when moqt_versions is unset. Excludes draft-18 (in moxygen's
// kSupportedVersions but not yet interoperable) and draft-22 (partial in moxygen);
// configure moqt_versions to opt in.
constexpr const char* kDefaultMoqtVersions = "16";
// moxygen's kSupportedVersions from draft 16 up; this library does not link moxygen.
constexpr std::array<uint32_t, 3> kSupportedMoqtVersions{16, 18, 22};

std::string moqtVersionsToString(const ParsedListenerConfig& listener) {
  if (!listener.moqt_versions.value().has_value() || listener.moqt_versions.value()->empty()) {
    return kDefaultMoqtVersions;
  }
  return folly::join(',', *listener.moqt_versions.value());
}

// Merge two cache configs: overlay takes precedence over base, field by field.
ParsedCacheConfig
mergeCacheConfigs(const ParsedCacheConfig& base, const ParsedCacheConfig& overlay) {
  ParsedCacheConfig merged;
  merged.enabled =
      overlay.enabled.value().has_value() ? overlay.enabled.value() : base.enabled.value();
  merged.max_tracks =
      overlay.max_tracks.value().has_value() ? overlay.max_tracks.value() : base.max_tracks.value();
  merged.max_groups_per_track = overlay.max_groups_per_track.value().has_value()
                                    ? overlay.max_groups_per_track.value()
                                    : base.max_groups_per_track.value();
  merged.max_cached_mb = overlay.max_cached_mb.value().has_value() ? overlay.max_cached_mb.value()
                                                                   : base.max_cached_mb.value();
  merged.min_eviction_kb = overlay.min_eviction_kb.value().has_value()
                               ? overlay.min_eviction_kb.value()
                               : base.min_eviction_kb.value();
  merged.max_cache_duration_s = overlay.max_cache_duration_s.value().has_value()
                                    ? overlay.max_cache_duration_s.value()
                                    : base.max_cache_duration_s.value();
  merged.default_max_cache_duration_s = overlay.default_max_cache_duration_s.value().has_value()
                                            ? overlay.default_max_cache_duration_s.value()
                                            : base.default_max_cache_duration_s.value();
  return merged;
}

// Both ParsedListenerTlsConfig and ParsedAdminTlsConfig expose identically-named
// pkcs12_* fields; this template validates the password-source fields for either.
template <typename T>
void validatePkcs12PasswordExclusivity(
    const T& tls,
    std::string_view context,
    std::vector<std::string>& errors
) {
  int sources = 0;
  if (tls.pkcs12_password.value().has_value()) {
    ++sources;
  }
  if (tls.pkcs12_password_file.value().has_value() && !tls.pkcs12_password_file.value()->empty()) {
    ++sources;
  }
  if (tls.pkcs12_password_env.value().has_value() && !tls.pkcs12_password_env.value()->empty()) {
    ++sources;
  }
  if (sources > 1) {
    errors.push_back(
        std::string(context) +
        ": set only one of pkcs12_password, pkcs12_password_file, or pkcs12_password_env"
    );
  }
}

void validateListenerTlsConfig(
    const ParsedListenerTlsConfig& tls,
    std::string_view context,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  bool hasCert = tls.cert_file.value().has_value() && !tls.cert_file.value()->empty();
  bool hasKey = tls.key_file.value().has_value() && !tls.key_file.value()->empty();
  bool hasPkcs12 = tls.pkcs12_file.value().has_value() && !tls.pkcs12_file.value()->empty();

  if (tls.insecure.value()) {
    if (hasCert || hasKey || hasPkcs12) {
      warnings.push_back(
          std::string(context) + ": cert_file/key_file/pkcs12_file are ignored when insecure=true"
      );
    }
    return;
  }

  if (hasPkcs12) {
    if (hasCert || hasKey) {
      errors.push_back(
          std::string(context) + ": pkcs12_file is mutually exclusive with cert_file/key_file"
      );
    }
    validatePkcs12PasswordExclusivity(tls, context, errors);
  } else if (!hasCert || !hasKey) {
    errors.push_back(
        std::string(context) +
        ": cert_file and key_file (or pkcs12_file) are required when insecure=false"
    );
  }
}

void validateAdminTlsConfig(const ParsedAdminTlsConfig& tls, std::vector<std::string>& errors) {
  bool hasCert = tls.cert_file.value().has_value() && !tls.cert_file.value()->empty();
  bool hasKey = tls.key_file.value().has_value() && !tls.key_file.value()->empty();
  bool hasPkcs12 = tls.pkcs12_file.value().has_value() && !tls.pkcs12_file.value()->empty();
  if (hasPkcs12) {
    if (hasCert || hasKey) {
      errors.push_back("admin.tls: pkcs12_file is mutually exclusive with cert_file/key_file");
    }
    validatePkcs12PasswordExclusivity(tls, "admin.tls", errors);
  } else if (!hasCert || !hasKey) {
    errors.push_back("admin.tls: cert_file and key_file (or pkcs12_file) are required");
  }
}

TlsConfig
resolveTlsConfig(const ParsedListenerTlsConfig& tls, std::optional<TlsMaterial> material) {
  const bool hasMaterial = material.has_value();
  return TlsConfig{
      .certFile = hasMaterial ? std::string{} : tls.cert_file.value().value_or(""),
      .keyFile = hasMaterial ? std::string{} : tls.key_file.value().value_or(""),
      .alpn = {},
      .material = std::move(material),
  };
}

TlsConfig resolveAdminTlsConfig(
    const ParsedAdminTlsConfig& tls,
    const std::vector<std::string>& defaultAlpn,
    std::optional<TlsMaterial> material
) {
  const bool hasMaterial = material.has_value();
  return TlsConfig{
      .certFile = hasMaterial ? std::string{} : tls.cert_file.value().value_or(""),
      .keyFile = hasMaterial ? std::string{} : tls.key_file.value().value_or(""),
      .alpn = tls.alpn.value().value_or(defaultAlpn),
      .material = std::move(material),
  };
}

// Resolve the PKCS#12 password from a file, environment variable, or inline
// value. Exactly one (or none, for a password-less bundle) is expected;
// structural validation enforces not-more-than-one. Returns the password,
// possibly empty.
folly::Expected<std::string, std::string> resolvePkcs12Password(
    const std::optional<std::string>& inlinePw,
    const std::optional<std::string>& pwFile,
    const std::optional<std::string>& pwEnv
) {
  if (pwFile.has_value() && !pwFile->empty()) {
    std::string pw;
    if (!folly::readFile(pwFile->c_str(), pw)) {
      return folly::makeUnexpected("failed to read pkcs12_password_file '" + *pwFile + "'");
    }
    // Strip a single trailing CR/LF (common when the file ends with a newline).
    if (!pw.empty() && pw.back() == '\n') {
      pw.pop_back();
    }
    if (!pw.empty() && pw.back() == '\r') {
      pw.pop_back();
    }
    // Value and error types are both std::string, so construct explicitly to
    // disambiguate the success path from makeUnexpected.
    return folly::makeExpected<std::string>(std::move(pw));
  }
  if (pwEnv.has_value() && !pwEnv->empty()) {
    const char* val = std::getenv(pwEnv->c_str());
    if (val == nullptr) {
      return folly::makeUnexpected(
          "environment variable '" + *pwEnv + "' (pkcs12_password_env) is not set"
      );
    }
    return folly::makeExpected<std::string>(std::string(val));
  }
  if (inlinePw.has_value()) {
    return folly::makeExpected<std::string>(*inlinePw);
  }
  return folly::makeExpected<std::string>(std::string{});
}

// Transcode the configured PKCS#12 bundle into in-memory PEM material. Returns
// nullopt when no pkcs12_file is set. On any failure, pushes a descriptive error
// (prefixed with context) and returns nullopt. The resolved password copy is
// wiped before returning. T is ParsedListenerTlsConfig or ParsedAdminTlsConfig.
template <typename T>
std::optional<TlsMaterial> resolvePkcs12Material(
    const T& tls,
    const std::string& context,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  const auto& pkcs12File = tls.pkcs12_file.value();
  if (!pkcs12File.has_value() || pkcs12File->empty()) {
    return std::nullopt;
  }
  // If cert_file/key_file are also set, validation already reports the
  // mutual-exclusion error; skip transcoding to avoid a confusing secondary
  // decrypt failure.
  bool hasCert = tls.cert_file.value().has_value() && !tls.cert_file.value()->empty();
  bool hasKey = tls.key_file.value().has_value() && !tls.key_file.value()->empty();
  if (hasCert || hasKey) {
    return std::nullopt;
  }
  if (tls.pkcs12_password.value().has_value()) {
    warnings.push_back(
        context +
        ": inline pkcs12_password is discouraged (it persists in the plaintext config at rest); "
        "prefer pkcs12_password_file"
    );
  }
  auto pw = resolvePkcs12Password(
      tls.pkcs12_password.value(),
      tls.pkcs12_password_file.value(),
      tls.pkcs12_password_env.value()
  );
  if (pw.hasError()) {
    errors.push_back(context + ": " + pw.error());
    return std::nullopt;
  }
  auto material = loadPkcs12File(*pkcs12File, *pw);
  if (!pw->empty()) {
    OPENSSL_cleanse(pw->data(), pw->size());
  }
  if (material.hasError()) {
    errors.push_back(context + ": " + material.error());
    return std::nullopt;
  }
  return std::move(*material);
}

CacheConfig resolveCacheConfig(const ParsedCacheConfig& cache) {
  // All fields must be present after merging (validated earlier).
  // max_cache_duration_s: absent → 1 day default.
  constexpr uint32_t kDefaultMaxCacheDurationS = 86400;
  const std::chrono::milliseconds maxCacheDuration =
      std::chrono::seconds(cache.max_cache_duration_s.value().value_or(kDefaultMaxCacheDurationS));
  // default_max_cache_duration_s: absent → use maxCacheDuration; 0 → 0ms (opt-in only);
  // N → N seconds for tracks without a publisher-set cache duration.
  std::optional<std::chrono::milliseconds> defaultMaxCacheDuration;
  const auto& defaultDurationOpt = cache.default_max_cache_duration_s.value();
  if (defaultDurationOpt.has_value()) {
    defaultMaxCacheDuration = std::chrono::seconds(*defaultDurationOpt);
  } else {
    defaultMaxCacheDuration = maxCacheDuration;
  }
  return CacheConfig{
      .maxCachedTracks =
          *cache.enabled.value() ? static_cast<size_t>(*cache.max_tracks.value()) : 0,
      .maxCachedGroupsPerTrack = static_cast<size_t>(*cache.max_groups_per_track.value()),
      .maxCachedMb = cache.max_cached_mb.value().value_or(16),
      .minEvictionKb = cache.min_eviction_kb.value().value_or(64),
      .maxCacheDuration = maxCacheDuration,
      .defaultMaxCacheDuration = defaultMaxCacheDuration,
  };
}

// Encode an authority + path pair as a composite key for duplicate detection.
std::string makeCompositeKey(
    const std::string& authorityType,
    const std::string& authorityValue,
    const ParsedServiceConfig::MatchRule::PathMatch& path
) {
  std::string key = authorityType + ":" + authorityValue + "|";
  path.visit([&](const auto& alt) {
    using P = std::decay_t<decltype(alt)>;
    if constexpr (std::is_same_v<P, ParsedServiceConfig::MatchRule::ExactPath>) {
      key += "exact:" + alt.exact.value();
    } else {
      key += "prefix:" + alt.prefix.value();
    }
  });
  return key;
}

// --- Listener validation ---

// Validate a bind address so an empty or unresolvable value fails as a clean
// config error rather than letting folly::SocketAddress throw uncaught at
// resolution time, which aborts the process (#459). Literal IPs cost nothing;
// a hostname is resolved once here.
void validateBindAddress(
    const std::string& address,
    uint16_t port,
    const std::string& context,
    std::vector<std::string>& errors
) {
  if (address.empty()) {
    errors.push_back(context + ": address must be non-empty");
    return;
  }
  try {
    folly::SocketAddress probe(address, port);
    (void)probe;
  } catch (const std::exception& e) {
    errors.push_back(context + ": invalid bind address '" + address + "': " + e.what());
  }
}

void validateListener(
    const ParsedListenerConfig& listener,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  const auto& sock = listener.udp.value().socket.value();
  if (sock.port.value() == 0) {
    errors.push_back("Listener '" + listener.name.value() + "' port must be 1-65535, got 0");
  }
  validateBindAddress(
      sock.address.value(),
      sock.port.value(),
      "Listener '" + listener.name.value() + "'",
      errors
  );

  // TLS validation
  validateListenerTlsConfig(
      listener.tls.value(),
      "Listener '" + listener.name.value() + "'",
      errors,
      warnings
  );

  if (listener.endpoint.value()) {
    warnings.push_back(
        "Listener '" + listener.name.value() +
        "': endpoint is deprecated and ignored; the listener accepts WebTransport on every path, "
        "and services' match rules route by path"
    );
  }

  const bool picoquic = parseQuicStack(listener.quic_stack.value()) == QuicStack::Picoquic;
  if (picoquic && listener.tls.value().insecure.value()) {
    errors.push_back(
        "Listener '" + listener.name.value() +
        "': quic_stack \"picoquic\" requires real TLS credentials (insecure: true is not supported)"
    );
  }
  const auto& pkcs12File = listener.tls.value().pkcs12_file.value();
  if (picoquic && pkcs12File.has_value() && !pkcs12File->empty()) {
    errors.push_back(
        "Listener '" + listener.name.value() +
        "': quic_stack \"picoquic\" does not support pkcs12_file yet; use cert_file/key_file"
    );
  }
  if (const auto& versions = listener.moqt_versions.value(); versions.has_value()) {
    for (auto v : *versions) {
      if (std::find(kSupportedMoqtVersions.begin(), kSupportedMoqtVersions.end(), v) ==
          kSupportedMoqtVersions.end()) {
        errors.push_back(
            "Listener '" + listener.name.value() + "': moqt_versions entry " + std::to_string(v) +
            " is unsupported (supported: " + folly::join(", ", kSupportedMoqtVersions) + ")"
        );
      }
    }
  }
}

// --- Admin validation ---

void validateAdmin(const ParsedConfig& config, std::vector<std::string>& errors) {
  const auto& adminOptional = config.admin.value();
  if (adminOptional.has_value()) {
    if (adminOptional->port.value() == 0) {
      errors.push_back("admin.port must be 1-65535, got 0");
    }
    validateBindAddress(
        adminOptional->address.value(),
        adminOptional->port.value(),
        "admin",
        errors
    );
    bool hasTls = adminOptional->tls.value().has_value();
    bool hasPlaintext = adminOptional->plaintext.value();
    if (hasTls && hasPlaintext) {
      errors.push_back("admin: plaintext and tls are mutually exclusive");
    } else if (!hasTls && !hasPlaintext) {
      errors.push_back("admin: one of plaintext or tls must be set");
    }
    if (hasTls) {
      validateAdminTlsConfig(*adminOptional->tls.value(), errors);
    }
  }
}

// --- Match-entry validation helpers ---

struct AuthorityInfo {
  std::string type;  // "exact", "wildcard", or "any"
  std::string value; // authority value (empty for "any")
};

// Returns nullopt if the authority is invalid.
std::optional<AuthorityInfo> validateAuthority(
    const ParsedServiceConfig::MatchRule::AuthorityMatch& authority,
    const std::string& prefix,
    std::vector<std::string>& errors
) {
  std::optional<AuthorityInfo> result;

  authority.visit([&](const auto& alt) {
    using A = std::decay_t<decltype(alt)>;
    if constexpr (std::is_same_v<A, ParsedServiceConfig::MatchRule::ExactAuthority>) {
      if (alt.exact.value().empty()) {
        errors.push_back(prefix + ".authority: exact value must be non-empty");
      } else {
        result = AuthorityInfo{"exact", alt.exact.value()};
      }
    } else if constexpr (std::is_same_v<A, ParsedServiceConfig::MatchRule::WildcardAuthority>) {
      const auto& pat = alt.wildcard.value();
      if (pat.size() < 3 || pat[0] != '*' || pat[1] != '.') {
        errors.push_back(
            prefix + ".authority: wildcard must start with '*.' (e.g. '*.example.com'), got '" +
            pat + "'"
        );
      } else if (pat.substr(2).find('*') != std::string::npos) {
        errors.push_back(
            prefix + ".authority: wildcard must contain exactly one '*' at the start, got '" + pat +
            "'"
        );
      } else {
        result = AuthorityInfo{"wildcard", pat};
      }
    } else { // AnyAuthority
      if (!alt.any.value()) {
        errors.push_back(prefix + ".authority: any must be true");
      } else {
        result = AuthorityInfo{"any", ""};
      }
    }
  });

  return result;
}

// Returns false if the path is invalid.
bool validatePath(
    const ParsedServiceConfig::MatchRule::PathMatch& path,
    const std::string& prefix,
    std::vector<std::string>& errors
) {
  bool valid = true;
  path.visit([&](const auto& alt) {
    using P = std::decay_t<decltype(alt)>;
    const std::string& pathVal = [&]() -> const std::string& {
      if constexpr (std::is_same_v<P, ParsedServiceConfig::MatchRule::ExactPath>) {
        return alt.exact.value();
      } else {
        return alt.prefix.value();
      }
    }();

    if (pathVal.empty()) {
      errors.push_back(prefix + ".path: value must be non-empty");
      valid = false;
    } else if (pathVal[0] != '/') {
      errors.push_back(prefix + ".path: value must start with '/', got '" + pathVal + "'");
      valid = false;
    }
  });
  return valid;
}

// --- Upstream validation and resolution ---

void validateUpstream(const ParsedUpstreamConfig& upstream, std::vector<std::string>& errors) {
  if (upstream.url.value().empty()) {
    errors.push_back("upstream.url must be non-empty");
  }
  const auto& tls = upstream.tls.value();
  if (tls.insecure.value() && tls.ca_cert.value().has_value()) {
    errors.push_back("upstream.tls: insecure=true and ca_cert are mutually exclusive");
  }
}

UpstreamConfig resolveUpstream(const ParsedUpstreamConfig& upstream) {
  const auto& tls = upstream.tls.value();
  return UpstreamConfig{
      .url = upstream.url.value(),
      .tls =
          UpstreamTlsConfig{
              .insecure = tls.insecure.value(),
              .caCertFile = tls.ca_cert.value(),
          },
      .connectTimeout =
          std::chrono::milliseconds(upstream.connect_timeout_ms.value().value_or(5000)),
      .idleTimeout = std::chrono::milliseconds(upstream.idle_timeout_ms.value().value_or(5000)),
      .relayCost = upstream.relay_cost.value().value_or(1),
  };
}

// Minimum HMAC-SHA256 shared-secret length. Short secrets undermine the MAC, so
// reject them at config load when auth is enabled.
constexpr size_t kMinHmacSecretBytes = 16;

// MOQT carries token_type as a QUIC variable-length integer (RFC 9000 Section
// 16), whose maximum encodable value is 2^62 - 1. This bound is a property of
// the wire encoding, not a moqx policy, so it is stable across MOQT drafts: a
// value at or above 2^62 simply cannot be serialized as a varint.
constexpr uint64_t kQuicVarintExclusiveUpperBound = uint64_t{1} << 62;

void validateAuth(
    const std::string& serviceName,
    const ParsedAuthConfig& auth,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  if (auth.enabled.value()) {
    const auto& keys = auth.hmac_keys.value();
    const auto& esKeys = auth.es256_keys.value();
    if ((!keys || keys->empty()) && (!esKeys || esKeys->empty())) {
      errors.push_back(
          "Service '" + serviceName +
          "': auth.hmac_keys or auth.es256_keys is required when auth is enabled"
      );
    }
    std::unordered_set<std::string> keyIDs;
    auto validateId = [&](const std::string& id, const std::string& prefix) {
      if (id.empty()) {
        errors.push_back(prefix + ".id must be non-empty");
      } else if (!keyIDs.insert(id).second) {
        errors.push_back(prefix + ".id duplicates another auth key");
      }
    };
    if (keys) {
      for (size_t i = 0; i < keys->size(); ++i) {
        const auto& key = (*keys)[i];
        const auto prefix =
            "Service '" + serviceName + "': auth.hmac_keys[" + std::to_string(i) + "]";
        validateId(key.id.value(), prefix);
        if (key.secret.value().empty()) {
          errors.push_back(prefix + ".secret must be non-empty");
        }
      }
    }
    if (esKeys) {
      for (size_t i = 0; i < esKeys->size(); ++i) {
        const auto& key = (*esKeys)[i];
        const auto prefix =
            "Service '" + serviceName + "': auth.es256_keys[" + std::to_string(i) + "]";
        validateId(key.id.value(), prefix);
        if (key.public_key_file.value().empty()) {
          errors.push_back(prefix + ".public_key_file must be non-empty");
        }
      }
    }
    // Type 0 remains an explicit private override; the C4M default is 1.
    if (auth.token_type.value().value_or(1) >= kQuicVarintExclusiveUpperBound) {
      errors.push_back("Service '" + serviceName + "': auth.token_type must fit in a QUIC varint");
    }
    for (const auto& [field, values] :
         {std::pair{"audiences", &auth.audiences.value()},
          std::pair{"issuers", &auth.issuers.value()}}) {
      if (!values->has_value()) {
        continue;
      }
      if ((*values)->empty()) {
        errors.push_back("Service '" + serviceName + "': auth." + field + " must not be empty");
      }
      for (const auto& v : **values) {
        if (v.empty()) {
          errors.push_back(
              "Service '" + serviceName + "': auth." + field + " entries must be non-empty"
          );
        }
      }
    }
    const auto& maxTokens = auth.max_tokens_per_message.value();
    if (!maxTokens.has_value()) {
      errors.push_back(
          "Service '" + serviceName +
          "': auth.max_tokens_per_message is required when auth is enabled (set it directly or "
          "via service_defaults.auth)"
      );
    } else if (*maxTokens == 0) {
      errors.push_back("Service '" + serviceName + "': auth.max_tokens_per_message must be >= 1");
    }
  }

  // Validated regardless of `enabled`: resolveAuth() resolves anonymous_claim
  // unconditionally. A malformed entry must not sit un-diagnosed in the
  // resolved config just because auth is off.
  const auto& anonymousClaim = auth.anonymous_claim.value();
  if (!anonymousClaim.has_value()) {
    return;
  }
  if (!auth.enabled.value() && !anonymousClaim->empty()) {
    warnings.push_back(
        "Service '" + serviceName +
        "': auth.anonymous_claim has no effect while auth.enabled is false -- everything is "
        "allowed"
    );
  }
  for (size_t i = 0; i < anonymousClaim->size(); ++i) {
    const auto& scope = (*anonymousClaim)[i];
    const auto prefix =
        "Service '" + serviceName + "': auth.anonymous_claim[" + std::to_string(i) + "]";
    const auto& actions = scope.actions.value();
    if (actions.empty()) {
      errors.push_back(prefix + ".actions must be non-empty");
      continue;
    }
    for (const auto& name : actions) {
      auto action = auth::canonicalAction(name);
      if (!action) {
        errors.push_back(prefix + ".actions: '" + name + "' is not a recognized C4M action");
      } else if (*action == auth::Action::ClientSetup) {
        errors.push_back(
            prefix + ".actions: '" + name +
            "' is not allowed here -- the anonymous claim never authorizes session setup"
        );
      }
    }
  }
}

// Fills the namespace and track fields shared by AnonymousScope and ActiveTrackRule.
template <typename Out>
void resolveTrackScope(
    const std::optional<ParsedAuthConfig::AnonymousScope::NamespaceMatch>& nsMatch,
    const std::optional<ParsedAuthConfig::AnonymousScope::TrackMatch>& trackMatch,
    Out& out
) {
  using Parsed = ParsedAuthConfig::AnonymousScope;
  using MatchMode = auth::MatchRuleType;

  if (nsMatch.has_value()) {
    nsMatch->visit([&](const auto& alt) {
      using N = std::decay_t<decltype(alt)>;
      if constexpr (std::is_same_v<N, Parsed::ExactNamespace>) {
        out.namespaceSegments = alt.exact.value();
        out.namespaceMatchMode = MatchMode::Exact;
      } else if constexpr (std::is_same_v<N, Parsed::PrefixNamespace>) {
        out.namespaceSegments = alt.prefix.value();
        out.namespaceMatchMode = MatchMode::Prefix;
      } else if constexpr (std::is_same_v<N, Parsed::SuffixNamespace>) {
        out.namespaceSegments = alt.suffix.value();
        out.namespaceMatchMode = MatchMode::Suffix;
      } else { // ContainsNamespace
        out.namespaceSegments = alt.contains.value();
        out.namespaceMatchMode = MatchMode::Contains;
      }
    });
  }

  if (trackMatch.has_value()) {
    trackMatch->visit([&](const auto& alt) {
      using T = std::decay_t<decltype(alt)>;
      if constexpr (std::is_same_v<T, Parsed::ExactTrack>) {
        out.trackName = alt.exact.value();
        out.trackMatchMode = MatchMode::Exact;
      } else if constexpr (std::is_same_v<T, Parsed::PrefixTrack>) {
        out.trackName = alt.prefix.value();
        out.trackMatchMode = MatchMode::Prefix;
      } else if constexpr (std::is_same_v<T, Parsed::SuffixTrack>) {
        out.trackName = alt.suffix.value();
        out.trackMatchMode = MatchMode::Suffix;
      } else { // ContainsTrack
        out.trackName = alt.contains.value();
        out.trackMatchMode = MatchMode::Contains;
      }
    });
  }
}

AuthConfig::AnonymousScope resolveAnonymousScope(const ParsedAuthConfig::AnonymousScope& scope) {
  AuthConfig::AnonymousScope out;
  // Resolution runs only on validated input; every name canonicalizes.
  for (const auto& name : scope.actions.value()) {
    out.actions.push_back(*auth::canonicalAction(name));
  }
  resolveTrackScope(scope.namespace_match.value(), scope.track_match.value(), out);
  return out;
}

std::vector<ActiveTrackRule> resolveActiveTracks(const ParsedServiceConfig& svc) {
  std::vector<ActiveTrackRule> rules;
  if (const auto& parsed = svc.active_tracks.value()) {
    for (const auto& entry : *parsed) {
      resolveTrackScope(
          entry.namespace_match.value(),
          entry.track_match.value(),
          rules.emplace_back()
      );
    }
  }
  return rules;
}

AuthConfig resolveAuth(const std::optional<ParsedAuthConfig>& parsed) {
  AuthConfig out;
  if (!parsed) {
    return out;
  }
  out.enabled = parsed->enabled.value();
  out.tokenType = parsed->token_type.value().value_or(1);
  out.requireSetupToken = parsed->require_setup_token.value().value_or(true);
  out.allowRequestTokenOverride = parsed->allow_request_token_override.value().value_or(true);
  out.strictClaims = parsed->strict_claims.value().value_or(false);
  out.maxTokensPerMessage = parsed->max_tokens_per_message.value().value_or(0);
  out.minRevalidationSeconds = parsed->min_revalidation_interval_seconds.value().value_or(10);
  if (parsed->audiences.value()) {
    out.audiences = *parsed->audiences.value();
  }
  if (parsed->issuers.value()) {
    out.issuers = *parsed->issuers.value();
  }
  if (parsed->hmac_keys.value()) {
    for (const auto& key : *parsed->hmac_keys.value()) {
      out.hmacKeys.push_back(AuthConfig::HmacKey{
          .id = key.id.value(),
          .secret = key.secret.value(),
      });
    }
  }
  if (parsed->es256_keys.value()) {
    for (const auto& key : *parsed->es256_keys.value()) {
      out.es256Keys.push_back(
          AuthConfig::Es256Key{.id = key.id.value(), .publicKeyFile = key.public_key_file.value()}
      );
    }
  }
  if (parsed->anonymous_claim.value()) {
    for (const auto& scope : *parsed->anonymous_claim.value()) {
      out.anonymousClaim.push_back(resolveAnonymousScope(scope));
    }
  }
  return out;
}

// Merges service_defaults.auth with service.auth into mergedAuths, then
// validates the result. No-op if the service sets no auth block of its own.
void validateServiceAuth(
    const std::string& name,
    const ParsedServiceConfig& svc,
    const ParsedConfig& config,
    std::unordered_map<std::string, ParsedAuthConfig>& mergedAuths,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  if (!svc.auth.value().has_value()) {
    return;
  }
  auto mergedAuth = *svc.auth.value();
  if (!mergedAuth.max_tokens_per_message.value().has_value() &&
      config.service_defaults.value().has_value() &&
      config.service_defaults.value()->auth.value().has_value()) {
    mergedAuth.max_tokens_per_message =
        config.service_defaults.value()->auth.value()->max_tokens_per_message.value();
  }
  validateAuth(name, mergedAuth, errors, warnings);
  mergedAuths.emplace(name, std::move(mergedAuth));
}

// --- Service validation ---

std::optional<uint32_t>
mergedSubscriptionBufferKb(const ParsedServiceConfig& svc, const ParsedConfig& config) {
  if (svc.max_subscription_buffer_kb.value()) {
    return svc.max_subscription_buffer_kb.value();
  }
  if (config.service_defaults.value()) {
    return config.service_defaults.value()->max_subscription_buffer_kb.value();
  }
  return std::nullopt;
}

// Absent `listeners` binds the service to every listener, in listenerNames order.
std::vector<std::string> resolveServiceListeners(
    const std::string& name,
    const ParsedServiceConfig& svc,
    const std::vector<std::string>& listenerNames,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  const auto& parsed = svc.listeners.value();
  if (!parsed.has_value()) {
    return listenerNames;
  }
  if (parsed->empty()) {
    warnings.push_back(
        "Service '" + name + "': listeners is empty; no incoming session can select the service"
    );
  }
  std::vector<std::string> resolved;
  std::unordered_set<std::string> seen;
  for (const auto& listener : *parsed) {
    if (std::find(listenerNames.begin(), listenerNames.end(), listener) == listenerNames.end()) {
      errors.push_back("Service '" + name + "': unknown listener '" + listener + "'");
    } else if (!seen.insert(listener).second) {
      errors.push_back("Service '" + name + "': listener '" + listener + "' is listed twice");
    } else {
      resolved.push_back(listener);
    }
  }
  return resolved;
}

void validateService(
    const std::string& name,
    const ParsedServiceConfig& svc,
    const ParsedConfig& config,
    const std::vector<std::string>& serviceListeners,
    std::map<std::pair<std::string, std::string>, std::string>& ruleOwners,
    std::unordered_map<std::string, ParsedCacheConfig>& mergedCaches,
    std::unordered_map<std::string, ParsedAuthConfig>& mergedAuths,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {

  // Validate each match entry
  std::unordered_set<std::string> ownKeys;
  const auto& matchEntries = svc.match.value();
  for (size_t j = 0; j < matchEntries.size(); ++j) {
    const auto& entry = matchEntries[j];
    auto prefix = matchRuleErrorLabel(name, j);

    auto authInfo = validateAuthority(entry.authority.value(), prefix, errors);
    if (!authInfo) {
      continue;
    }

    if (!validatePath(entry.path.value(), prefix, errors)) {
      continue;
    }

    auto key = makeCompositeKey(authInfo->type, authInfo->value, entry.path.value());
    if (!ownKeys.insert(key).second) {
      errors.push_back("Duplicate (authority, path) combination in service '" + name + "': " + key);
      continue;
    }
    // Rules of different services only collide when both are reachable on the same listener.
    std::map<std::string, std::vector<std::string>> clashes; // other service → shared listeners
    for (const auto& listener : serviceListeners) {
      auto [it, inserted] = ruleOwners.try_emplace({listener, key}, name);
      if (!inserted) {
        clashes[it->second].push_back(listener);
      }
    }
    for (const auto& [other, shared] : clashes) {
      errors.push_back(
          "Duplicate (authority, path) combination on listener" +
          std::string(shared.size() > 1 ? "s" : "") + " '" + folly::join("', '", shared) +
          "' in services '" + other + "' and '" + name + "': " + key
      );
    }
  }

  // Cache resolution: merge service_defaults.cache with service.cache (field by field).
  const ParsedCacheConfig* defaults = nullptr;
  if (config.service_defaults.value().has_value() &&
      config.service_defaults.value()->cache.value().has_value()) {
    defaults = &(*config.service_defaults.value()->cache.value());
  }

  ParsedCacheConfig merged;
  if (svc.cache.value().has_value() && defaults) {
    merged = mergeCacheConfigs(*defaults, *svc.cache.value());
  } else if (svc.cache.value().has_value()) {
    merged = *svc.cache.value();
  } else if (defaults) {
    merged = *defaults;
  }
  // else: merged has all-nullopt fields

  // Validate that all fields are present after merging.
  if (!merged.enabled.value().has_value()) {
    errors.push_back("Service '" + name + "': cache.enabled is required");
  }
  if (!merged.max_tracks.value().has_value()) {
    errors.push_back("Service '" + name + "': cache.max_tracks is required");
  }
  if (!merged.max_groups_per_track.value().has_value()) {
    errors.push_back("Service '" + name + "': cache.max_groups_per_track is required");
  }

  if (merged.enabled.value().has_value() && *merged.enabled.value() &&
      merged.max_groups_per_track.value().has_value() && *merged.max_groups_per_track.value() < 1) {
    errors.push_back(
        "Service '" + name + "': cache.max_groups_per_track must be >= 1 when cache is enabled"
    );
  }
  if (merged.max_cache_duration_s.value().has_value() &&
      *merged.max_cache_duration_s.value() == 0) {
    errors.push_back("Service '" + name + "': cache.max_cache_duration_s must not be 0");
  }
  if (merged.max_cached_mb.value().has_value() && *merged.max_cached_mb.value() == 0) {
    errors.push_back("Service '" + name + "': cache.max_cached_mb must not be 0");
  }

  mergedCaches.emplace(name, std::move(merged));

  if (!mergedSubscriptionBufferKb(svc, config)) {
    errors.push_back(
        "Service '" + name +
        "': max_subscription_buffer_kb is required (set it directly or in service_defaults)"
    );
  }

  // Validate per-service upstream if present.
  if (svc.upstream.value().has_value()) {
    validateUpstream(*svc.upstream.value(), errors);
  }
  if (const auto& upstreams = svc.upstreams.value()) {
    if (svc.upstream.value().has_value()) {
      errors.push_back("Service '" + name + "': upstream and upstreams are mutually exclusive");
    }
    for (const auto& upstream : *upstreams) {
      validateUpstream(upstream, errors);
    }
  }
  validateServiceAuth(name, svc, config, mergedAuths, errors, warnings);
}

// A service's sessions do not write the admin or internal classes.
bool isAccessLogEventOrClass(const std::string& name) {
  if (name == logging::kAccessLogMessages) {
    return true;
  }
  auto sessionClass = [](logging::AccessLogClass cls) {
    return cls != logging::AccessLogClass::Admin && cls != logging::AccessLogClass::Internal;
  };
  if (auto event = logging::parseAccessLogEvent(name)) {
    return sessionClass(logging::accessLogClass(*event));
  }
  auto cls = logging::parseAccessLogClass(name);
  return cls && sessionClass(*cls);
}

void validateAccessLogTemplate(
    const std::string& label,
    const std::string& text,
    const logging::AccessLogStaticVars& vars,
    std::vector<std::string>& errors
) {
  auto tmpl = logging::AccessLogTemplate::parse(text, vars);
  if (tmpl.hasError()) {
    errors.push_back(label + ": " + tmpl.error());
  }
}

const ParsedAccessLogConfig* accessLogSection(const ParsedLoggingConfig* logging) {
  if (!logging || !logging->access_log.value()) {
    return nullptr;
  }
  return &*logging->access_log.value();
}

void validateAccessLog(
    const ParsedAccessLogConfig& access,
    bool relayIdSet,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  const auto vars = access.vars.value().value_or(logging::AccessLogStaticVars{});
  for (const auto& [name, value] : vars) {
    const std::string label = "logging.access_log.vars." + name;
    if (name.empty() ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos) {
      errors.push_back(label + ": a name uses only a-z, 0-9 and _");
    } else if (logging::findAccessLogVar(name)) {
      errors.push_back(label + ": the name is a built-in variable");
    }
    // A value prints as literal text, so it must not split a field.
    if (value.empty() || std::any_of(value.begin(), value.end(), [](unsigned char c) {
          return c <= ' ' || c == 0x7f;
        })) {
      errors.push_back(label + ": a value must be non-empty, without spaces or control bytes");
    }
  }
  if (access.queue_limit.value().value_or(1) == 0) {
    errors.push_back("logging.access_log.queue_limit must be >= 1");
  }
  const auto& sinks = access.sinks.value();
  if (!sinks || sinks->empty()) {
    return;
  }
  if (sinks->size() > 64) {
    errors.push_back("logging.access_log supports at most 64 sinks");
  }
  if (!relayIdSet) {
    warnings.push_back(
        "logging.access_log: relay_id is not set, so records carry a random relay_id per start"
    );
  }
  std::unordered_set<std::string> names;
  for (const auto& sink : *sinks) {
    const auto& name = sink.name.value();
    const std::string label = "logging.access_log sink '" + name + "'";
    if (name.empty()) {
      errors.push_back("logging.access_log: every sink needs a name");
    } else if (!names.insert(name).second) {
      errors.push_back(label + ": duplicate sink name");
    }
    const auto& file = sink.file.value();
    const auto& otlp = sink.otlp.value();
    if (file && otlp) {
      errors.push_back(label + ": set one output (file or otlp)");
    } else if (otlp) {
      proxygen::URL url(otlp->endpoint.value());
      if (!url.isValid() || !url.hasHost() ||
          (url.getScheme() != "http" && url.getScheme() != "https")) {
        errors.push_back(label + ": otlp.endpoint must be an http:// or https:// URL with a host");
      }
      if (otlp->timeout_ms.value().value_or(1) == 0) {
        errors.push_back(label + ": otlp.timeout_ms must be >= 1");
      }
      for (const auto& field : otlp->fields.value().value_or(std::vector<std::string>{})) {
        if (!logging::findAccessLogVar(field)) {
          errors.push_back(label + ": otlp.fields: unknown variable '" + field + "'");
        }
      }
      if (sink.format.value()) {
        errors.push_back(label + ": an otlp sink does not take a format");
      }
    } else if (!file || file->empty()) {
      errors.push_back(label + ": an output is required (file or otlp)");
    } else if (*file != "-") {
      auto parent = std::filesystem::path(*file).parent_path();
      std::error_code ec;
      if (!parent.empty() && !std::filesystem::is_directory(parent, ec)) {
        errors.push_back(label + ": directory '" + parent.string() + "' does not exist");
      }
    }
    if (auto batch = sink.batch.value()) {
      if (batch->records.value().value_or(1) == 0) {
        errors.push_back(label + ": batch.records must be >= 1");
      }
      if (batch->flush_ms.value().value_or(1) == 0) {
        errors.push_back(label + ": batch.flush_ms must be >= 1");
      }
    }
    if (auto format = sink.format.value()) {
      auto errorsBefore = errors.size();
      std::map<std::string, std::string> classFormats;
      const std::pair<const char*, const std::optional<std::string>&> classes[] = {
          {"session", format->session.value()},
          {"request", format->request.value()},
          {"periodic", format->periodic.value()},
          {"admin", format->admin.value()},
      };
      for (const auto& [cls, text] : classes) {
        if (text) {
          validateAccessLogTemplate(label + " format." + cls, *text, vars, errors);
          classFormats[cls] = *text;
        }
      }
      const auto& eventFormats = format->event.value();
      if (eventFormats) {
        for (const auto& [event, text] : *eventFormats) {
          if (!logging::parseAccessLogEvent(event)) {
            errors.push_back(label + ": format.event: unknown event '" + event + "'");
            continue;
          }
          validateAccessLogTemplate(label + " format.event." + event, text, vars, errors);
        }
      }
      // With every template valid, check that they share one prefix through $event.
      if (errors.size() == errorsBefore) {
        auto encoder = logging::makeTemplateEncoder(
            classFormats,
            eventFormats.value_or(std::map<std::string, std::string>{}),
            vars
        );
        if (encoder.hasError()) {
          errors.push_back(label + ": format: " + encoder.error());
        }
      }
    }
  }
}

std::vector<std::string> accessLogSinkNames(const ParsedAccessLogConfig* access) {
  std::vector<std::string> names;
  if (access) {
    for (const auto& sink :
         access->sinks.value().value_or(std::vector<ParsedAccessLogSinkConfig>{})) {
      names.push_back(sink.name.value());
    }
  }
  return names;
}

// label is "service_defaults.access_log" or "service 'name' access_log".
void validateAccessLogService(
    const std::string& label,
    const ParsedAccessLogServiceConfig& accessLog,
    const std::vector<std::string>& sinkNames,
    std::vector<std::string>& errors
) {
  if (auto sample = accessLog.sample.value()) {
    if (auto rate = sample->session.value(); rate && !(*rate >= 0.0 && *rate <= 1.0)) {
      errors.push_back(label + ": sample.session must be in [0.0, 1.0]");
    }
    if (auto rate = sample->periodic.value(); rate && !(*rate >= 0.0 && *rate <= 1.0)) {
      errors.push_back(label + ": sample.periodic must be in [0.0, 1.0]");
    }
  }
  if (accessLog.periodic_interval_ms.value().value_or(1) == 0) {
    errors.push_back(label + ": periodic_interval_ms must be >= 1");
  }
  std::unordered_set<std::string> seen;
  for (const auto& selection :
       accessLog.sinks.value().value_or(std::vector<ParsedAccessLogSinkSelection>{})) {
    const auto& name = selection.name.value();
    const std::string sinkLabel = label + " sink '" + name + "'";
    if (std::find(sinkNames.begin(), sinkNames.end(), name) == sinkNames.end()) {
      errors.push_back(sinkLabel + ": not defined in logging.access_log.sinks");
    } else if (!seen.insert(name).second) {
      errors.push_back(sinkLabel + ": listed more than once");
    }
    for (const auto& event : selection.events.value().value_or(std::vector<std::string>{})) {
      if (!isAccessLogEventOrClass(event)) {
        errors.push_back(sinkLabel + ": unknown event or class '" + event + "'");
      }
    }
    for (const auto& peerClass :
         selection.peer_classes.value().value_or(std::vector<std::string>{})) {
      if (peerClass != logging::kAccessLogParticipant &&
          peerClass != logging::kAccessLogRelayPeer) {
        errors.push_back(sinkLabel + ": unknown peer class '" + peerClass + "'");
      }
    }
  }
}

// A service's sample and interval override the defaults key by key, and its sinks list
// replaces theirs. Without a list anywhere, every sink takes every class of events.
AccessLogServiceConfig resolveAccessLogService(
    const ParsedAccessLogServiceConfig* defaults,
    const ParsedAccessLogServiceConfig* service,
    const std::vector<std::string>& sinkNames
) {
  AccessLogServiceConfig resolved;
  const std::vector<ParsedAccessLogSinkSelection>* sinks = nullptr;
  for (const auto* layer : {defaults, service}) {
    if (!layer) {
      continue;
    }
    if (auto sample = layer->sample.value()) {
      resolved.sessionSample = sample->session.value().value_or(resolved.sessionSample);
      resolved.periodicSample = sample->periodic.value().value_or(resolved.periodicSample);
    }
    resolved.periodicIntervalMs =
        layer->periodic_interval_ms.value().value_or(resolved.periodicIntervalMs);
    if (const auto& list = layer->sinks.value()) {
      sinks = &*list;
    }
  }
  if (!sinks) {
    for (const auto& name : sinkNames) {
      resolved.sinks.push_back(AccessLogSinkSelectionConfig{.name = name});
    }
    return resolved;
  }
  for (const auto& parsed : *sinks) {
    resolved.sinks.push_back(AccessLogSinkSelectionConfig{
        .name = parsed.name.value(),
        .events = parsed.events.value().value_or(std::vector<std::string>{}),
        .peerClasses = parsed.peer_classes.value().value_or(std::vector<std::string>{}),
        .errorsOnly = parsed.errors_only.value().value_or(false),
        .unsampledErrors = parsed.unsampled_errors.value().value_or(true),
    });
  }
  return resolved;
}

const ParsedAccessLogServiceConfig* serviceDefaultsAccessLog(const ParsedConfig& config) {
  const auto& defaults = config.service_defaults.value();
  if (!defaults || !defaults->access_log.value()) {
    return nullptr;
  }
  return &*defaults->access_log.value();
}

std::optional<AccessLogConfig> resolveAccessLog(
    const ParsedAccessLogConfig* parsedAccess,
    const ParsedAccessLogServiceConfig* serviceDefaults
) {
  if (!parsedAccess) {
    return std::nullopt;
  }
  const auto& sinks = parsedAccess->sinks.value();
  const auto& queueLimit = parsedAccess->queue_limit.value();
  if ((!sinks || sinks->empty()) && !queueLimit) {
    return std::nullopt;
  }
  AccessLogConfig access;
  access.queueLimit = queueLimit.value_or(access.queueLimit);
  access.vars = parsedAccess->vars.value().value_or(std::map<std::string, std::string>{});
  for (const auto& parsed : sinks.value_or(std::vector<ParsedAccessLogSinkConfig>{})) {
    AccessLogSinkConfig sink;
    sink.name = parsed.name.value();
    if (auto otlp = parsed.otlp.value()) {
      AccessLogOtlpOutput output;
      output.endpoint = otlp->endpoint.value();
      output.timeoutMs = otlp->timeout_ms.value().value_or(output.timeoutMs);
      output.fields = otlp->fields.value().value_or(std::vector<std::string>{});
      sink.output = std::move(output);
    } else {
      sink.output = AccessLogFileOutput{parsed.file.value().value_or("")};
    }
    if (auto batch = parsed.batch.value()) {
      sink.batchRecords = batch->records.value().value_or(sink.batchRecords);
      sink.flushMs = batch->flush_ms.value().value_or(sink.flushMs);
    }
    if (auto format = parsed.format.value()) {
      if (auto t = format->session.value()) {
        sink.classFormats["session"] = *t;
      }
      if (auto t = format->request.value()) {
        sink.classFormats["request"] = *t;
      }
      if (auto t = format->periodic.value()) {
        sink.classFormats["periodic"] = *t;
      }
      if (auto t = format->admin.value()) {
        sink.classFormats["admin"] = *t;
      }
      sink.eventFormats = format->event.value().value_or(std::map<std::string, std::string>{});
    }
    access.sinks.push_back(std::move(sink));
  }
  access.serviceDefaults =
      resolveAccessLogService(serviceDefaults, nullptr, accessLogSinkNames(parsedAccess));
  return access;
}

std::string generateRelayID() {
  std::random_device rd;
  const uint64_t val = (static_cast<uint64_t>(rd()) << 32) | static_cast<uint64_t>(rd());
  std::ostringstream oss;
  oss << std::hex << std::setfill('0') << std::setw(16) << val;
  return oss.str();
}

uint64_t generateHopID() {
  std::random_device rd;
  uint64_t val = 0;
  while (val == 0) {
    val = (static_cast<uint64_t>(rd()) << 32) | static_cast<uint64_t>(rd());
  }
  return val;
}

// --- Resolution helpers ---

// Apply parsed quic fields onto a QuicConfig, field by field.
void applyQuicOverride(QuicConfig& base, const ParsedQuicConfig& overlay) {
  if (auto v = overlay.max_data.value())
    base.maxData = *v;
  if (auto v = overlay.max_stream_data.value())
    base.maxStreamData = *v;
  if (auto v = overlay.max_uni_streams.value())
    base.maxUniStreams = *v;
  if (auto v = overlay.max_bidi_streams.value())
    base.maxBidiStreams = *v;
  if (auto v = overlay.idle_timeout_ms.value())
    base.idleTimeoutMs = *v;
  if (auto v = overlay.max_ack_delay_us.value())
    base.maxAckDelayUs = *v;
  if (auto v = overlay.min_ack_delay_us.value())
    base.minAckDelayUs = *v;
  if (auto v = overlay.default_stream_priority.value())
    base.defaultStreamPriority = *v;
  if (auto v = overlay.default_datagram_priority.value())
    base.defaultDatagramPriority = *v;
  if (auto v = overlay.cc_algo.value())
    base.ccAlgo = *v;
  if (auto v = overlay.stateless_reset_secret_file.value())
    base.statelessResetSecretFile = *v;
}

// Merge listener_defaults.quic and per-listener quic override into a resolved QuicConfig.
QuicConfig mergeQuicConfig(
    const std::optional<ParsedQuicConfig>& defaults,
    const std::optional<ParsedQuicConfig>& perListener
) {
  QuicConfig result; // starts with C++ struct defaults
  if (defaults)
    applyQuicOverride(result, *defaults);
  if (perListener)
    applyQuicOverride(result, *perListener);
  return result;
}

void applyMvfstOverride(MvfstConfig& base, const ParsedMvfstConfig& overlay) {
  if (auto v = overlay.max_cwnd_in_mss.value())
    base.maxCwndInMss = *v;
  if (auto v = overlay.pacing_enabled.value())
    base.pacingEnabled = *v;
  if (auto v = overlay.enable_gso.value())
    base.enableGSO = *v;
  if (auto v = overlay.max_conn_packets_sent_per_loop.value())
    base.maxConnPacketsSentPerLoop = *v;
  if (auto v = overlay.use_recvmmsg.value())
    base.useRecvmmsg = *v;
  if (auto v = overlay.max_server_recv_packets_per_loop.value())
    base.maxServerRecvPacketsPerLoop = *v;
  if (auto v = overlay.num_gro_buffers.value())
    base.numGROBuffers = *v;
  if (auto v = overlay.ignore_path_mtu.value())
    base.canIgnorePathMTU = *v;
  if (auto v = overlay.adaptive_loss_time_threshold.value())
    base.adaptiveLossTimeThreshold = *v;
  if (const auto& b = overlay.bbr.value()) {
    if (auto v = b->conservative_recovery.value())
      base.bbr.conservativeRecovery = *v;
    if (auto v = b->large_probe_rtt_cwnd.value())
      base.bbr.largeProbeRttCwnd = *v;
    if (auto v = b->enable_ack_aggregation_in_startup.value())
      base.bbr.enableAckAggregationInStartup = *v;
    if (auto v = b->probe_rtt_disabled_if_app_limited.value())
      base.bbr.probeRttDisabledIfAppLimited = *v;
    if (auto v = b->drain_to_target.value())
      base.bbr.drainToTarget = *v;
  }
  if (const auto& b2 = overlay.bbr2.value()) {
    if (auto v = b2->ignore_inflight_long_term.value())
      base.bbr2.ignoreInflightLongTerm = *v;
    if (auto v = b2->ignore_short_term.value())
      base.bbr2.ignoreShortTerm = *v;
    if (auto v = b2->exit_startup_on_loss.value())
      base.bbr2.exitStartupOnLoss = *v;
    if (auto v = b2->enable_recovery_in_startup.value())
      base.bbr2.enableRecoveryInStartup = *v;
    if (auto v = b2->enable_recovery_in_probe_states.value())
      base.bbr2.enableRecoveryInProbeStates = *v;
    if (auto v = b2->enable_reno_coexistence.value())
      base.bbr2.enableRenoCoexistence = *v;
    if (auto v = b2->pace_init_cwnd.value())
      base.bbr2.paceInitCwnd = *v;
    if (auto v = b2->override_cruise_pacing_gain.value())
      base.bbr2.overrideCruisePacingGain = *v;
    if (auto v = b2->override_cruise_cwnd_gain.value())
      base.bbr2.overrideCruiseCwndGain = *v;
    if (auto v = b2->override_startup_pacing_gain.value())
      base.bbr2.overrideStartupPacingGain = *v;
    if (auto v = b2->override_bw_short_beta.value())
      base.bbr2.overrideBwShortBeta = *v;
  }
  if (const auto& c = overlay.cubic.value()) {
    if (auto v = c->additive_increase_after_hystart.value())
      base.cubic.additiveIncreaseAfterHystart = *v;
    if (auto v = c->only_grow_cwnd_when_limited.value())
      base.cubic.onlyGrowCwndWhenLimited = *v;
    if (auto v = c->leave_headroom_for_cwnd_limited.value())
      base.cubic.leaveHeadroomForCwndLimited = *v;
  }
  if (const auto& cp = overlay.copa.value()) {
    if (auto v = cp->delta_param.value())
      base.copa.deltaParam = *v;
  }
  if (const auto& ls = overlay.l4s.value()) {
    if (auto v = ls->ce_target.value())
      base.l4s.ceTarget = *v;
  }
  if (auto v = overlay.udp_socket_buffer_bytes.value())
    base.udpSocketBufferBytes = *v;
  if (auto v = overlay.h3_txn_timeout_ms.value())
    base.h3TxnTimeoutMs = *v;
}

MvfstConfig mergeMvfstConfig(
    const std::optional<ParsedMvfstConfig>& defaults,
    const std::optional<ParsedMvfstConfig>& perListener
) {
  MvfstConfig result; // starts with C++ struct defaults
  if (defaults)
    applyMvfstOverride(result, *defaults);
  if (perListener)
    applyMvfstOverride(result, *perListener);
  return result;
}

void validateQuicConfig(
    const QuicConfig& quic,
    QuicStack stack,
    const std::string& context,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  if (quic.maxData < quic.maxStreamData) {
    errors.push_back(
        context + " quic: max_data (" + std::to_string(quic.maxData) +
        ") must be >= max_stream_data (" + std::to_string(quic.maxStreamData) + ")"
    );
  }
  if (quic.maxUniStreams < 100) {
    warnings.push_back(
        context + " quic: max_uni_streams (" + std::to_string(quic.maxUniStreams) +
        ") is very low (< 100); this may limit throughput"
    );
  }
  if (quic.maxBidiStreams < 16) {
    warnings.push_back(
        context + " quic: max_bidi_streams (" + std::to_string(quic.maxBidiStreams) +
        ") is very low (< 16)"
    );
  }
  if (quic.idleTimeoutMs < 5000) {
    warnings.push_back(
        context + " quic: idle_timeout_ms (" + std::to_string(quic.idleTimeoutMs) +
        ") is very aggressive (< 5000ms)"
    );
  }
  if (quic.maxAckDelayUs < quic.minAckDelayUs) {
    errors.push_back(
        context + " quic: max_ack_delay_us (" + std::to_string(quic.maxAckDelayUs) +
        ") must be >= min_ack_delay_us (" + std::to_string(quic.minAckDelayUs) + ")"
    );
  }
  // qmux runs over TCP, so QUIC congestion-control selection does not apply.
  if (stack == QuicStack::ProxygenQmux) {
    return;
  }
  // (excluded: mvfst "custom"/"staticcwnd" require programmatic setup)
  static const std::unordered_set<std::string> kPicoCcAlgos =
      {"bbr", "bbr1", "c4", "cubic", "dcubic", "fast", "newreno", "prague", "reno"};
  static const std::unordered_set<std::string> kMvfstCcAlgos =
      {"bbr", "bbr2", "bbr2modular", "bbr3", "copa", "cubic", "newreno", "none"};
  const auto& validAlgos = (stack == QuicStack::Picoquic) ? kPicoCcAlgos : kMvfstCcAlgos;
  const auto& validList = (stack == QuicStack::Picoquic)
                              ? "bbr, bbr1, c4, cubic, dcubic, fast, newreno, prague, reno"
                              : "bbr, bbr2, bbr2modular, bbr3, copa, cubic, newreno, none";
  if (!validAlgos.count(quic.ccAlgo)) {
    errors.push_back(
        context + " quic: cc_algo '" + quic.ccAlgo +
        "' is not valid for this stack"
        " (valid: " +
        validList + ")"
    );
  }
}

// Sets quic.statelessResetSecret to HMAC-SHA256(file secret, listenerAddr).
// Neither stack mixes the port into its tokens, so listeners sharing one file
// would otherwise issue identical tokens. qmux runs over TCP and has no
// stateless reset.
void resolveStatelessResetSecret(
    QuicConfig& quic,
    QuicStack stack,
    const std::string& listenerAddr,
    const std::string& context,
    std::vector<std::string>& errors
) {
  const auto& path = quic.statelessResetSecretFile;
  if (path.empty() || stack == QuicStack::ProxygenQmux) {
    return;
  }
  constexpr size_t kMaxSecretFileBytes = 4096;
  std::string contents;
  std::string bytes;
  auto wipe = folly::makeGuard([&] {
    OPENSSL_cleanse(contents.data(), contents.size());
    OPENSSL_cleanse(bytes.data(), bytes.size());
  });
  // One byte past the cap tells a file that fits from a longer one.
  if (!folly::readFile(path.c_str(), contents, kMaxSecretFileBytes + 1)) {
    errors.push_back(context + " quic: failed to read stateless_reset_secret_file '" + path + "'");
    return;
  }
  if (contents.size() > kMaxSecretFileBytes) {
    errors.push_back(
        context + " quic: stateless_reset_secret_file '" + path + "' is larger than " +
        std::to_string(kMaxSecretFileBytes) + " bytes"
    );
    return;
  }
  auto hex = folly::trimWhitespace(contents);
  if (hex.size() != 2 * kStatelessResetSecretBytes || !folly::unhexlify(hex, bytes)) {
    errors.push_back(
        context + " quic: stateless_reset_secret_file '" + path +
        "' must hold 64 hex digits (32 bytes)"
    );
    return;
  }
  auto& secret = quic.statelessResetSecret.emplace();
  unsigned int len = 0;
  if (!HMAC(
          EVP_sha256(),
          bytes.data(),
          static_cast<int>(bytes.size()),
          reinterpret_cast<const unsigned char*>(listenerAddr.data()),
          listenerAddr.size(),
          secret.data(),
          &len
      ) ||
      len != secret.size()) {
    quic.statelessResetSecret.reset();
    errors.push_back(context + " quic: failed to derive the stateless reset secret");
  }
}

void validateMvfstConfig(
    const MvfstConfig& mvfst,
    const std::string& context,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  if (mvfst.maxCwndInMss == 0) {
    errors.push_back(context + " mvfst: max_cwnd_in_mss must be >= 1");
  }
  if (mvfst.maxConnPacketsSentPerLoop == 0) {
    errors.push_back(context + " mvfst: max_conn_packets_sent_per_loop must be >= 1");
  }
  if (mvfst.numGROBuffers == 0) {
    errors.push_back(context + " mvfst: num_gro_buffers must be >= 1");
  }
  if (mvfst.numGROBuffers > 64) {
    warnings.push_back(
        context + " mvfst: num_gro_buffers (" + std::to_string(mvfst.numGROBuffers) +
        ") exceeds 64; most kernels cap GRO at 64 buffers"
    );
  }
  if (mvfst.h3TxnTimeoutMs > MvfstConfig::kMaxH3TxnTimeoutMs) {
    errors.push_back(
        context + " mvfst: h3_txn_timeout_ms must be <= " +
        std::to_string(MvfstConfig::kMaxH3TxnTimeoutMs) + " (0 = none)"
    );
  }
  if (mvfst.copa.deltaParam <= 0.0 || mvfst.copa.deltaParam >= 1.0) {
    errors.push_back(
        context + " mvfst: copa.delta_param (" + std::to_string(mvfst.copa.deltaParam) +
        ") must be in (0, 1)"
    );
  }
  if (mvfst.l4s.ceTarget < 0.0f || mvfst.l4s.ceTarget >= 1.0f) {
    errors.push_back(
        context + " mvfst: l4s.ce_target (" + std::to_string(mvfst.l4s.ceTarget) +
        ") must be 0 (disabled) or in (0, 1)"
    );
  }
}

ListenerConfig resolveListener(
    const ParsedListenerConfig& listener,
    const QuicConfig& quic,
    const MvfstConfig& mvfst,
    std::optional<TlsMaterial> material
) {
  const auto& sock = listener.udp.value().socket.value();
  const auto& tls = listener.tls.value();

  TlsMode tlsMode;
  if (tls.insecure.value()) {
    tlsMode = Insecure{};
  } else {
    tlsMode = resolveTlsConfig(tls, std::move(material));
  }

  auto quicStack = parseQuicStack(listener.quic_stack.value());

  return ListenerConfig{
      .name = listener.name.value(),
      .address = folly::SocketAddress(sock.address.value(), sock.port.value()),
      .tlsMode = std::move(tlsMode),
      .moqtVersions = moqtVersionsToString(listener),
      .quicStack = quicStack,
      .quic = quic,
      .mvfst = mvfst,
  };
}

ServiceConfig::MatchEntry resolveMatchEntry(const ParsedServiceConfig::MatchRule& entry) {
  using ME = ServiceConfig::MatchEntry;
  std::variant<ME::ExactAuthority, ME::WildcardAuthority, ME::AnyAuthority> resolvedAuth;
  entry.authority.value().visit([&](const auto& alt) {
    using A = std::decay_t<decltype(alt)>;
    if constexpr (std::is_same_v<A, ParsedServiceConfig::MatchRule::ExactAuthority>) {
      resolvedAuth = ME::ExactAuthority{alt.exact.value()};
    } else if constexpr (std::is_same_v<A, ParsedServiceConfig::MatchRule::WildcardAuthority>) {
      resolvedAuth = ME::WildcardAuthority{alt.wildcard.value()};
    } else {
      resolvedAuth = ME::AnyAuthority{};
    }
  });

  ME::PathMatcher resolvedPath;
  entry.path.value().visit([&](const auto& alt) {
    using P = std::decay_t<decltype(alt)>;
    if constexpr (std::is_same_v<P, ParsedServiceConfig::MatchRule::ExactPath>) {
      resolvedPath = ME::ExactPath{alt.exact.value()};
    } else {
      resolvedPath = ME::PrefixPath{alt.prefix.value()};
    }
  });

  return ME{
      .authority = std::move(resolvedAuth),
      .path = std::move(resolvedPath),
  };
}

ServiceConfig resolveService(
    const ParsedServiceConfig& svc,
    std::vector<std::string> listeners,
    const ParsedCacheConfig& cache,
    const std::optional<ParsedAuthConfig>& auth,
    uint32_t maxSubscriptionBufferKb,
    AccessLogServiceConfig accessLog
) {
  std::vector<ServiceConfig::MatchEntry> entries;
  for (const auto& entry : svc.match.value()) {
    entries.push_back(resolveMatchEntry(entry));
  }
  std::optional<UpstreamConfig> upstream;
  if (svc.upstream.value().has_value()) {
    upstream = resolveUpstream(*svc.upstream.value());
  }
  std::vector<UpstreamConfig> upstreams;
  if (const auto& parsed = svc.upstreams.value()) {
    for (const auto& entry : *parsed) {
      upstreams.push_back(resolveUpstream(entry));
    }
  }
  return ServiceConfig{
      .match = std::move(entries),
      .listeners = std::move(listeners),
      .cache = resolveCacheConfig(cache),
      .upstream = std::move(upstream),
      .auth = resolveAuth(auth),
      .upstreams = std::move(upstreams),
      .maxSubscriptionBufferKb = maxSubscriptionBufferKb,
      .accessLog = std::move(accessLog),
      .activeTracks = resolveActiveTracks(svc),
  };
}

struct BioDelete {
  void operator()(BIO* bio) const { BIO_free(bio); }
};
struct X509Delete {
  void operator()(X509* cert) const { X509_free(cert); }
};
struct PKeyDelete {
  void operator()(EVP_PKEY* key) const { EVP_PKEY_free(key); }
};

std::string opensslError() {
  char buf[256];
  unsigned long err = ERR_get_error();
  ERR_clear_error();
  if (err == 0) {
    return "unreadable PEM";
  }
  ERR_error_string_n(err, buf, sizeof(buf));
  return buf;
}

// A null PEM password callback prompts on the terminal. Returning -1 rejects an
// encrypted key without asking for a password. An unencrypted key never calls it.
int rejectEncryptedPemKey(char* /*buf*/, int /*size*/, int /*rwflag*/, void* /*userdata*/) {
  return -1;
}

// Reads the certificate and key only to check them, then frees both. The key
// bytes are not copied into a std::string and are not logged.
void validatePeeringMaterial(
    const std::string& certPath,
    const std::string& keyPath,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  auto rejectPath = [](const std::string& path) -> std::optional<std::string> {
    if (path.empty() || path.size() > 4096 || path.find('\n') != std::string::npos ||
        path.find('\r') != std::string::npos) {
      return std::string("path is empty or contains a newline");
    }
    return std::nullopt;
  };
  if (auto problem = rejectPath(certPath)) {
    errors.push_back("fabric.tls.cert_file: " + *problem);
    return;
  }
  if (auto problem = rejectPath(keyPath)) {
    errors.push_back("fabric.tls.key_file: " + *problem);
    return;
  }

  auto checkRegular = [&](const std::string& path, const char* field) -> bool {
    std::error_code ec;
    const auto st = std::filesystem::status(path, ec);
    if (ec || !std::filesystem::exists(st)) {
      errors.push_back(std::string(field) + ": file does not exist");
      return false;
    }
    if (!std::filesystem::is_regular_file(st)) {
      errors.push_back(std::string(field) + ": not a regular file");
      return false;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size == 0 || size > 1024 * 1024) {
      errors.push_back(std::string(field) + ": file must be between 1 byte and 1MB");
      return false;
    }
    return true;
  };
  if (!checkRegular(certPath, "fabric.tls.cert_file") ||
      !checkRegular(keyPath, "fabric.tls.key_file")) {
    return;
  }

  std::unique_ptr<BIO, BioDelete> certBio(BIO_new_file(certPath.c_str(), "r"));
  std::unique_ptr<X509, X509Delete> cert(
      certBio ? PEM_read_bio_X509(certBio.get(), nullptr, nullptr, nullptr) : nullptr
  );
  if (!cert) {
    errors.push_back("fabric.tls.cert_file: not a PEM certificate (" + opensslError() + ")");
    return;
  }
  ERR_clear_error();

  const ASN1_TIME* notBefore = X509_get0_notBefore(cert.get());
  const ASN1_TIME* notAfter = X509_get0_notAfter(cert.get());
  if (!notBefore || X509_cmp_current_time(notBefore) > 0) {
    errors.push_back("fabric.tls.cert_file: certificate is not yet valid");
  }
  if (!notAfter || X509_cmp_current_time(notAfter) < 0) {
    errors.push_back("fabric.tls.cert_file: certificate is expired");
  }

  // The signature NID does not name the digest for every algorithm. ECDSA with SHA-1 is
  // NID_ecdsa_with_SHA1, which is neither NID_sha1 nor NID_sha1WithRSAEncryption.
  int digest = NID_undef;
  const bool haveDigest =
      X509_get_signature_info(cert.get(), &digest, nullptr, nullptr, nullptr) == 1;
  const int signature = X509_get_signature_nid(cert.get());
  const bool weakDigest = haveDigest && (digest == NID_sha1 || digest == NID_md5);
  const bool weakAlgorithm = signature == NID_md5WithRSAEncryption ||
                             signature == NID_sha1WithRSAEncryption || signature == NID_md5 ||
                             signature == NID_sha1 || signature == NID_ecdsa_with_SHA1;
  if (weakDigest || weakAlgorithm) {
    errors.push_back("fabric.tls.cert_file: certificate signature uses MD5 or SHA-1");
  }

  std::unique_ptr<EVP_PKEY, PKeyDelete> publicKey(X509_get_pubkey(cert.get()));
  if (!publicKey) {
    errors.push_back("fabric.tls.cert_file: certificate has no public key");
  } else {
    const int baseId = EVP_PKEY_get_base_id(publicKey.get());
    const int bits = EVP_PKEY_get_bits(publicKey.get());
    if (baseId == EVP_PKEY_RSA && bits < 2048) {
      errors.push_back("fabric.tls.cert_file: RSA key is shorter than 2048 bits");
    } else if (baseId == EVP_PKEY_EC && bits < 256) {
      errors.push_back("fabric.tls.cert_file: EC key is shorter than 256 bits");
    } else if (baseId != EVP_PKEY_RSA && baseId != EVP_PKEY_EC) {
      errors.push_back("fabric.tls.cert_file: public key must be RSA or EC");
    }
  }

  std::unique_ptr<BIO, BioDelete> keyBio(BIO_new_file(keyPath.c_str(), "r"));
  std::unique_ptr<EVP_PKEY, PKeyDelete> privateKey(
      keyBio ? PEM_read_bio_PrivateKey(keyBio.get(), nullptr, rejectEncryptedPemKey, nullptr)
             : nullptr
  );
  if (!privateKey) {
    errors.push_back(
        "fabric.tls.key_file: key is encrypted or not a PEM private key (" + opensslError() + ")"
    );
    return;
  }
  ERR_clear_error();
  if (X509_check_private_key(cert.get(), privateKey.get()) != 1) {
    errors.push_back("fabric.tls.key_file: private key does not match the certificate");
    ERR_clear_error();
  }

  std::error_code ec;
  const auto perms = std::filesystem::status(keyPath, ec).permissions();
  using std::filesystem::perms;
  const auto exposed = perms::group_read | perms::group_write | perms::group_exec |
                       perms::others_read | perms::others_write | perms::others_exec;
  if (!ec && (perms & exposed) != perms::none) {
    warnings.push_back(
        "fabric.tls.key_file is readable by group or others; restrict it to the "
        "relay user (0600): " +
        keyPath
    );
  }
}

bool nodeIdOk(const std::string& id, std::vector<std::string>& errors) {
  if (auto problem = validateNodeId(id)) {
    errors.push_back("fabric.node_id: " + *problem);
    return false;
  }
  return true;
}

void validateMoqPeering(
    const ParsedConfig& config,
    const ParsedMoqPeeringConfig& parsed,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  if (const auto& nodeId = parsed.node_id.value()) {
    nodeIdOk(*nodeId, errors);
  } else if (const auto& relayId = config.relay_id.value()) {
    if (auto problem = validateNodeId(*relayId)) {
      errors.push_back("relay_id is used as the moq-fabric node_id: " + *problem);
    }
  }

  const uint16_t listenPort = parsed.listen_port.value().value_or(33434);
  if (listenPort == 0) {
    errors.push_back("fabric.listen_port must be from 1 to 65535");
  } else {
    for (const auto& listener : config.listeners.value()) {
      if (listener.udp.value().socket.value().port.value() == listenPort) {
        warnings.push_back(
            "fabric.listen_port " + std::to_string(listenPort) + " is also a MoQT listener port (" +
            listener.name.value() + ")"
        );
      }
    }
  }

  if (const auto& interval = parsed.check_interval_ms.value()) {
    if (*interval < 2000) {
      errors.push_back("fabric.check_interval_ms must be at least 2000");
    }
  }
  if (const auto& queue = parsed.init_queue_size.value()) {
    if (*queue == 0) {
      errors.push_back("fabric.init_queue_size must be at least 1");
    }
  }

  std::unordered_set<std::string> seen;
  const auto& peers = parsed.peers.value();
  if (peers && peers->size() > 128) {
    errors.push_back("fabric.peers is limited to 128 entries");
  }
  if (peers) {
    for (size_t i = 0; i < peers->size(); ++i) {
      const auto& peer = (*peers)[i];
      const std::string label = "fabric.peers[" + std::to_string(i) + "]";
      std::string host;
      if (auto problem = normalizePeerHost(peer.host.value(), host)) {
        errors.push_back(label + ": " + *problem);
        continue;
      }
      const auto port = peer.port.value();
      if (auto problem = validatePeerPort(port)) {
        errors.push_back(label + ": " + *problem);
        continue;
      }
      if ((host == "127.0.0.1" || host == "::1" || host == "localhost") && port == listenPort) {
        errors.push_back(label + " dials this node's own listen port");
      }
      const std::string key = host + "\n" + std::to_string(port);
      if (!seen.insert(key).second) {
        errors.push_back(label + " duplicates " + host + ":" + std::to_string(port));
      }
    }
  }

  validatePeeringMaterial(
      parsed.tls.value().cert_file.value(),
      parsed.tls.value().key_file.value(),
      errors,
      warnings
  );

  std::vector<std::string> upstreamServices;
  for (const auto& [name, svc] : config.services.value()) {
    if (svc.upstream.value() || (svc.upstreams.value() && !svc.upstreams.value()->empty())) {
      upstreamServices.push_back(name);
    }
  }
  if (!upstreamServices.empty()) {
    warnings.push_back(
        "peering.method is fabric, so service upstreams are not dialed (" +
        folly::join(", ", upstreamServices) + ")"
    );
  }
}

PeeringMethod peeringMethodOf(const ParsedConfig& config) {
  const auto& peering = config.peering.value();
  if (!peering || !peering->method.value()) {
    return PeeringMethod::Cluster;
  }
  if (peering->method.value()->str() == "fabric") {
    return PeeringMethod::MoqPeering;
  }
  return PeeringMethod::Cluster;
}

void validatePeeringSelection(
    const ParsedConfig& config,
    std::vector<std::string>& errors,
    std::vector<std::string>& warnings
) {
  const auto method = peeringMethodOf(config);
  const bool hasFabric = config.fabric.value().has_value();
  if (method == PeeringMethod::Cluster && hasFabric) {
    errors.push_back("fabric is set, but peering.method is cluster. Only one peering method is used"
    );
  }
  if (method == PeeringMethod::MoqPeering && !hasFabric) {
    errors.push_back("peering.method is fabric, so fabric is required");
  }
  if (method == PeeringMethod::MoqPeering && config.cluster.value() &&
      config.cluster.value()->enabled.value().value_or(true)) {
    errors.push_back("cluster is enabled, but peering.method is fabric. Omit cluster or set "
                     "cluster.enabled: false. Only one peering method is used");
  }
  if (method == PeeringMethod::MoqPeering && hasFabric) {
    validateMoqPeering(config, *config.fabric.value(), errors, warnings);
  }
}

MoqPeeringNodeType resolveNodeType(const ParsedMoqPeeringConfig& parsed) {
  if (!parsed.node_type.value()) {
    return MoqPeeringNodeType::Edge;
  }
  const auto name = parsed.node_type.value()->str();
  if (name == "via") {
    return MoqPeeringNodeType::Via;
  }
  if (name == "stub") {
    return MoqPeeringNodeType::Stub;
  }
  return MoqPeeringNodeType::Edge;
}

MoqPeeringConfig
resolveMoqPeering(const ParsedMoqPeeringConfig& parsed, const std::string& relayID) {
  MoqPeeringConfig resolved;
  resolved.nodeId = parsed.node_id.value().value_or(relayID);
  resolved.nodeType = resolveNodeType(parsed);
  resolved.nodeMetric = parsed.node_metric.value().value_or(100);
  resolved.listenPort = parsed.listen_port.value().value_or(33434);
  resolved.objectTtlMs = parsed.object_ttl_ms.value().value_or(5000);
  resolved.checkIntervalMs = parsed.check_interval_ms.value().value_or(5000);
  resolved.initQueueSize = parsed.init_queue_size.value().value_or(5000);
  resolved.debug = parsed.debug.value().value_or(false);
  resolved.tls.certFile = parsed.tls.value().cert_file.value();
  resolved.tls.keyFile = parsed.tls.value().key_file.value();
  if (const auto& peers = parsed.peers.value()) {
    resolved.peers.reserve(peers->size());
    for (const auto& peer : *peers) {
      MoqPeeringPeer out;
      std::string host;
      // Validation already accepted this host. Normalize again so brackets are stored off.
      (void)normalizePeerHost(peer.host.value(), host);
      out.host = std::move(host);
      out.port = peer.port.value();
      out.metric = peer.metric.value();
      resolved.peers.push_back(std::move(out));
    }
  }
  return resolved;
}

} // namespace

folly::Expected<ResolvedConfig, std::string> resolveConfig(const ParsedConfig& config) {
  std::vector<std::string> errors;
  std::vector<std::string> warnings;

  // === Validate listeners ===

  if (config.listeners.value().empty()) {
    return folly::makeUnexpected(std::string("At least one listener is required"));
  }

  // Extract listener_defaults for use in per-listener merge
  std::optional<ParsedQuicConfig> quicDefaults;
  std::optional<ParsedMvfstConfig> mvfstDefaults;
  if (auto ld = config.listener_defaults.value()) {
    quicDefaults = ld->quic.value();
    mvfstDefaults = ld->mvfst.value();
  }

  std::vector<QuicConfig> mergedQuicConfigs;
  std::vector<MvfstConfig> mergedMvfstConfigs;
  std::vector<std::optional<TlsMaterial>> listenerTlsMaterials;
  std::vector<std::string> listenerNames; // unique, in config.listeners order
  if (config.listeners.value().listForm()) {
    warnings.push_back("listeners: the list form is deprecated; key each listener by its name");
  }
  {
    std::unordered_set<std::string> listenerAddrs;
    std::unordered_set<std::string> seenNames;
    std::unordered_set<std::string> duplicateNames;
    for (const auto& listener : config.listeners.value()) {
      if (seenNames.insert(listener.name.value()).second) {
        listenerNames.push_back(listener.name.value());
      } else if (duplicateNames.insert(listener.name.value()).second) {
        errors.push_back(
            "Listener name '" + listener.name.value() + "' is used by several listeners"
        );
      }
      validateListener(listener, errors, warnings);
      // Transcode any PKCS#12 bundle now (skipped for insecure listeners) so a
      // bad password/file surfaces as a load-time config error.
      std::optional<TlsMaterial> material;
      if (!listener.tls.value().insecure.value()) {
        material = resolvePkcs12Material(
            listener.tls.value(),
            "Listener '" + listener.name.value() + "'",
            errors,
            warnings
        );
      }
      listenerTlsMaterials.push_back(std::move(material));
      auto addr = listener.udp.value().socket.value().address.value() + ":" +
                  std::to_string(listener.udp.value().socket.value().port.value());
      if (!listenerAddrs.insert(addr).second) {
        errors.push_back("Duplicate listener address: " + addr);
      }
      auto quic = mergeQuicConfig(quicDefaults, listener.quic.value());
      const auto stack = parseQuicStack(listener.quic_stack.value());
      validateQuicConfig(quic, stack, "Listener '" + listener.name.value() + "'", errors, warnings);
      resolveStatelessResetSecret(
          quic,
          stack,
          addr,
          "Listener '" + listener.name.value() + "'",
          errors
      );
      mergedQuicConfigs.push_back(quic);
      mergedMvfstConfigs.push_back(mergeMvfstConfig(mvfstDefaults, listener.mvfst.value()));
      // mvfst tunables don't apply to picoquic (PicoTransportConfig) or qmux
      // (TCP); validating them on those stacks only yields spurious errors.
      if (stack == QuicStack::Mvfst) {
        validateMvfstConfig(
            mergedMvfstConfigs.back(),
            "Listener '" + listener.name.value() + "'",
            errors,
            warnings
        );
        if (!mergedMvfstConfigs.back().pacingEnabled) {
          const auto& cc = quic.ccAlgo;
          if (cc == "bbr" || cc == "bbr2" || cc == "bbr2modular" || cc == "bbr3") {
            errors.push_back(
                "Listener '" + listener.name.value() +
                "': mvfst: pacing_enabled: false is incompatible with cc_algo '" + cc +
                "' (bbr, bbr2, bbr2modular, and bbr3 require pacing)"
            );
          }
        }
      }
    }
  }

  // === Validate admin ===
  validateAdmin(config, errors);

  // Transcode the admin PKCS#12 bundle (if any) during validation so failures
  // are reported as config errors alongside everything else.
  std::optional<TlsMaterial> adminMaterial;
  {
    const auto& adminOpt = config.admin.value();
    if (adminOpt.has_value() && adminOpt->tls.value().has_value()) {
      adminMaterial = resolvePkcs12Material(*adminOpt->tls.value(), "admin.tls", errors, warnings);
    }
  }

  // === Validate services ===
  // Per-service upstream config is validated inside validateService().

  const auto& services = config.services.value();
  if (services.empty()) {
    errors.push_back("At least one service is required");
  }

  // (listener, rule key) → the service that holds the rule there
  std::map<std::pair<std::string, std::string>, std::string> ruleOwners;
  std::unordered_map<std::string, std::vector<std::string>> serviceListeners;
  std::unordered_set<std::string> boundListeners;
  std::unordered_map<std::string, ParsedCacheConfig> mergedCaches;
  std::unordered_map<std::string, ParsedAuthConfig> mergedAuths;

  for (const auto& [name, svc] : services) {
    auto& bound = serviceListeners[name] =
        resolveServiceListeners(name, svc, listenerNames, errors, warnings);
    boundListeners.insert(bound.begin(), bound.end());
    validateService(
        name,
        svc,
        config,
        bound,
        ruleOwners,
        mergedCaches,
        mergedAuths,
        errors,
        warnings
    );
  }

  for (const auto& name : listenerNames) {
    if (!boundListeners.contains(name)) {
      warnings.push_back(
          "Listener '" + name + "': no service is available on it; all sessions are rejected"
      );
    }
  }

  // === Validate threads ===
  const uint32_t threads = config.threads.value().value_or(1);
  if (threads == 0) {
    errors.push_back("threads must be >= 1");
  }

  const bool useRelayThread = config.use_relay_thread.value().value_or(true);
  if (threads > 1 && !useRelayThread) {
    errors.push_back("use_relay_thread must be true when threads > 1");
  }

  const bool useLocalForwarders = config.use_local_forwarders.value().value_or(false);
  if (useLocalForwarders && !useRelayThread) {
    errors.push_back("use_local_forwarders requires use_relay_thread to be true");
  }

  const bool mvfstBpfSteering = config.mvfst_bpf_steering.value().value_or(true);

  // === Validate logging ===
  if (config.logging.value().has_value()) {
    const auto& logging = *config.logging.value();
    if (logging.mlog.value().has_value()) {
      const auto& mlog = *logging.mlog.value();
      if (mlog.sample_rate.value().has_value()) {
        float rate = *mlog.sample_rate.value();
        if (rate < 0.0f || rate > 1.0f) {
          errors.push_back(
              "logging.mlog.sample_rate must be in [0.0, 1.0], got " + std::to_string(rate)
          );
        }
      }
    }
    if (const auto* access = accessLogSection(&logging)) {
      validateAccessLog(*access, config.relay_id.value().has_value(), errors, warnings);
    }
  }
  const ParsedLoggingConfig* loggingSection =
      config.logging.value() ? &*config.logging.value() : nullptr;
  const auto accessLogSinks = accessLogSinkNames(accessLogSection(loggingSection));
  const auto* accessLogDefaults = serviceDefaultsAccessLog(config);
  if (accessLogDefaults) {
    validateAccessLogService(
        "service_defaults.access_log",
        *accessLogDefaults,
        accessLogSinks,
        errors
    );
  }
  for (const auto& [name, svc] : config.services.value()) {
    if (const auto& accessLog = svc.access_log.value()) {
      validateAccessLogService(
          "service '" + name + "' access_log",
          *accessLog,
          accessLogSinks,
          errors
      );
    }
  }
  if (const auto& admin = config.admin.value(); admin && admin->access_log.value()) {
    std::unordered_set<std::string> seen;
    for (const auto& sink : admin->access_log.value()->sinks.value()) {
      const auto& name = sink.name.value();
      const std::string label = "admin.access_log sink '" + name + "'";
      if (std::find(accessLogSinks.begin(), accessLogSinks.end(), name) == accessLogSinks.end()) {
        errors.push_back(label + ": not defined in logging.access_log.sinks");
      } else if (!seen.insert(name).second) {
        errors.push_back(label + ": listed more than once");
      }
    }
  }

  validatePeeringSelection(config, errors, warnings);

  if (!errors.empty()) {
    return folly::makeUnexpected("Config validation failed:\n  - " + folly::join("\n  - ", errors));
  }

  // === Resolve ===

  folly::F14FastMap<std::string, ServiceConfig> resolvedServices;
  for (const auto& [name, svc] : services) {
    auto authIt = mergedAuths.find(name);
    std::optional<ParsedAuthConfig> auth = authIt != mergedAuths.end()
                                               ? std::optional<ParsedAuthConfig>(authIt->second)
                                               : std::nullopt;
    resolvedServices.emplace(
        name,
        resolveService(
            svc,
            std::move(serviceListeners.at(name)),
            mergedCaches.at(name),
            auth,
            *mergedSubscriptionBufferKb(svc, config),
            resolveAccessLogService(
                accessLogDefaults,
                svc.access_log.value() ? &*svc.access_log.value() : nullptr,
                accessLogSinks
            )
        )
    );
  }

  // Resolve admin config
  const auto& adminOptional = config.admin.value();
  std::optional<AdminConfig> adminConfig;
  if (adminOptional.has_value()) {
    static const std::vector<std::string> kDefaultAdminAlpn = {"h2", "http/1.1"};
    std::optional<TlsConfig> adminTls;
    if (adminOptional->tls.value().has_value()) {
      adminTls = resolveAdminTlsConfig(
          *adminOptional->tls.value(),
          kDefaultAdminAlpn,
          std::move(adminMaterial)
      );
    }
    AdminConfig resolved{
        .address =
            folly::SocketAddress(adminOptional->address.value(), adminOptional->port.value()),
        .tls = std::move(adminTls),
    };
    if (auto enabled = adminOptional->track_metrics_enabled.value()) {
      resolved.trackMetricsEnabled = *enabled;
    }
    if (auto limit = adminOptional->track_metrics_endpoint_default_limit.value()) {
      resolved.trackMetricsLimit = *limit;
    }
    if (auto maxLimit = adminOptional->track_metrics_endpoint_max_limit.value()) {
      if (*maxLimit <= 0) {
        return folly::makeUnexpected(folly::to<std::string>(
            "admin.track_metrics_endpoint_max_limit must be greater than 0, got ",
            *maxLimit
        ));
      }
      resolved.trackMetricsMaxLimit = *maxLimit;
    }
    if (const auto& accessLog = adminOptional->access_log.value()) {
      for (const auto& sink : accessLog->sinks.value()) {
        resolved.accessLogSinks.push_back(AccessLogSinkSelectionConfig{
            .name = sink.name.value(),
            .events = {std::string(logging::accessLogClassName(logging::AccessLogClass::Admin))},
            .errorsOnly = sink.errors_only.value().value_or(false),
        });
      }
    }
    if (resolved.trackMetricsLimit > resolved.trackMetricsMaxLimit) {
      return folly::makeUnexpected(folly::to<std::string>(
          "admin.track_metrics_endpoint_default_limit (",
          resolved.trackMetricsLimit,
          ") exceeds admin.track_metrics_endpoint_max_limit (",
          resolved.trackMetricsMaxLimit,
          ")"
      ));
    }
    adminConfig = std::move(resolved);
  }

  // Resolve relayID: use configured value or generate a random hex string
  const auto& configuredRelayID = config.relay_id.value();
  const bool relayIdGenerated = !configuredRelayID.has_value();
  std::string relayID = configuredRelayID.value_or(generateRelayID());

  const auto peeringMethod = peeringMethodOf(config);
  std::optional<MoqPeeringConfig> moqPeering;
  std::optional<ClusterConfig> cluster;
  bool hopIdGenerated = false;
  if (peeringMethod == PeeringMethod::MoqPeering) {
    // The cluster method stays off even when the cluster block is absent.
    moqPeering = resolveMoqPeering(*config.fabric.value(), relayID);
  } else {
    const auto& parsedCluster = config.cluster.value();
    if (!parsedCluster) {
      hopIdGenerated = true;
      cluster = ClusterConfig{.hopID = generateHopID()};
    } else if (parsedCluster->enabled.value().value_or(true)) {
      const auto& configuredHopID = parsedCluster->hop_id.value();
      hopIdGenerated = !configuredHopID.has_value();
      cluster = ClusterConfig{.hopID = configuredHopID.value_or(generateHopID())};
    }
  }

  // Resolve logging config
  std::optional<LoggingConfig> loggingConfig;
  if (config.logging.value().has_value()) {
    const auto& parsedLogging = *config.logging.value();
    LoggingConfig resolved;
    if (parsedLogging.mlog.value().has_value()) {
      const auto& parsedMlog = *parsedLogging.mlog.value();
      MLogConfig mlogConfig;
      mlogConfig.dir = parsedMlog.dir.value();
      mlogConfig.sampleRate = parsedMlog.sample_rate.value().value_or(0.0f);
      if (!mlogConfig.dir.empty()) {
        std::error_code ec;
        const auto st = std::filesystem::status(mlogConfig.dir, ec);
        // A missing directory is not an error here: LogSetup creates it
        // (via create_directories) before logging starts. Only reject
        // genuine access failures (e.g. permission denied on a parent
        // directory).
        if (ec && st.type() != std::filesystem::file_type::not_found) {
          return folly::makeUnexpected(
              "Failed to access mlog directory '" + mlogConfig.dir + "': " + ec.message()
          );
        }
        if (std::filesystem::exists(st) && !std::filesystem::is_directory(st)) {
          return folly::makeUnexpected(
              "logging.mlog.dir must be a directory path: '" + mlogConfig.dir + "'"
          );
        }
      }
      resolved.mlog = std::move(mlogConfig);
    }
    if (parsedLogging.qlog.value().has_value()) {
      const auto& parsedQlog = *parsedLogging.qlog.value();
      QLogConfig qlogConfig;
      qlogConfig.dir = parsedQlog.dir.value();
      qlogConfig.sampleRate = parsedQlog.sample_rate.value().value_or(0.0f);

      if (qlogConfig.sampleRate < 0.0f || qlogConfig.sampleRate > 1.0f) {
        return folly::makeUnexpected(
            "qlog.sample_rate must be in range [0.0, 1.0], got " +
            std::to_string(qlogConfig.sampleRate)
        );
      }

      resolved.qlog = std::move(qlogConfig);
    }
    resolved.access = resolveAccessLog(accessLogSection(&parsedLogging), accessLogDefaults);
    loggingConfig = std::move(resolved);
  }

  return ResolvedConfig{
      .config =
          Config{
              .listeners =
                  [&] {
                    std::vector<ListenerConfig> v;
                    v.reserve(config.listeners.value().size());
                    const auto& listeners = config.listeners.value();
                    for (size_t i = 0; i < listeners.size(); ++i) {
                      v.push_back(resolveListener(
                          listeners[i],
                          mergedQuicConfigs[i],
                          mergedMvfstConfigs[i],
                          std::move(listenerTlsMaterials[i])
                      ));
                    }
                    return v;
                  }(),
              .services = std::move(resolvedServices),
              .admin = std::move(adminConfig),
              .relayID = std::move(relayID),
              .threads = threads,
              .useRelayThread = useRelayThread,
              .useLocalForwarders = useLocalForwarders,
              .mvfstBpfSteering = mvfstBpfSteering,
              .logging = std::move(loggingConfig),
              .cluster = cluster,
              .peeringMethod = peeringMethod,
              .moqPeering = std::move(moqPeering),
          },
      .warnings = std::move(warnings),
      .relayIdGenerated = relayIdGenerated,
      .hopIdGenerated = hopIdGenerated,
  };
}

} // namespace openmoq::moqx::config
