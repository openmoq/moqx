/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "auth/Auth.h"
#include "auth/CborReader.h"
#include "auth/HmacKey.h"
#include "util/ExhaustiveSwitch.h"

#include <catapult/claims.hpp>
#include <catapult/crypto.hpp>
#include <catapult/cwt.hpp>
#include <catapult/error.hpp>
#include <catapult/moqt_claims.hpp>
#include <folly/Conv.h>
#include <folly/Expected.h>
#include <folly/Range.h>
#include <folly/logging/xlog.h>

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace moxygen;

namespace openmoq::moqx::auth {
namespace {

std::vector<uint8_t> toBytes(std::string_view value) {
  return std::vector<uint8_t>(
      reinterpret_cast<const uint8_t*>(value.data()),
      reinterpret_cast<const uint8_t*>(value.data()) + value.size()
  );
}

std::string toString(const std::vector<uint8_t>& bytes) {
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

// catapult's CBOR decoder (parse_bin_match, cwt.cpp) falls back to EXACT for
// an unrecognized BinaryMatchType, so the XLOG below is a tripwire against
// that decoder changing; the exhaustive-switch check covers a missed case.
ENFORCE_EXHAUSTIVE_SWITCH_BEGIN
MatchRule::Type fromCatapultMatchType(catapult::BinaryMatchType type) {
  switch (type) {
  case catapult::BinaryMatchType::EXACT:
    return MatchRule::Type::Exact;
  case catapult::BinaryMatchType::PREFIX:
    return MatchRule::Type::Prefix;
  case catapult::BinaryMatchType::SUFFIX:
    return MatchRule::Type::Suffix;
  case catapult::BinaryMatchType::CONTAINS:
    return MatchRule::Type::Contains;
  }
  XLOG(ERR) << "catapult BinaryMatchType " << static_cast<int>(type)
            << " unrecognized; falling back to EXACT";
  return MatchRule::Type::Exact;
}
ENFORCE_EXHAUSTIVE_SWITCH_END

std::vector<MatchRule> fromCatapultMatch(const catapult::MoqtCompoundMatch& match) {
  if (match.is_empty()) {
    return {};
  }
  std::vector<MatchRule> rules;
  rules.reserve(match.conditions().size());
  for (const auto& cond : match.conditions()) {
    rules.push_back(MatchRule{
        .type = fromCatapultMatchType(cond.match_type),
        .value = toString(cond.pattern),
    });
  }
  return rules;
}

Grants grantsFromToken(const catapult::CatToken& token) {
  Grants grants;
  if (token.core.exp.has_value()) {
    grants.expiresAt = std::chrono::system_clock::time_point(std::chrono::seconds(*token.core.exp));
  }

  const auto* moqt = token.extended.getMoqtClaimsReadOnly();
  if (!moqt) {
    return grants;
  }

  for (const auto& catScope : moqt->getScopes()) {
    Scope scope;
    scope.actions.reserve(catScope.actions.size());
    for (auto action : catScope.actions) {
      if (action < 0) {
        continue;
      }
      scope.actions.push_back(static_cast<Action>(static_cast<uint64_t>(action)));
    }
    scope.namespaceMatches = fromCatapultMatch(catScope.namespace_match);
    scope.trackMatches = fromCatapultMatch(catScope.track_match);
    grants.scopes.push_back(std::move(scope));
  }
  return grants;
}

// strict_claims accepts only the claims that grantsFromToken enforces.
bool hasOnlyEnforcedClaims(std::string_view cwtBytes) {
  CborReader cose(cwtBytes);
  uint64_t coseLen = 0;
  std::string_view payload;
  // COSE_Mac0 and COSE_Sign1 are [protected, unprotected, payload, tag].
  if (!cose.readArrayLen(coseLen) || coseLen != 4 || !cose.skip() || !cose.skip() ||
      !cose.readBytes(payload)) {
    return false;
  }
  CborReader claims(payload);
  uint64_t numClaims = 0;
  if (!claims.readMapLen(numClaims)) {
    return false;
  }
  bool seenExp = false;
  bool seenMoqt = false;
  for (uint64_t i = 0; i < numClaims; ++i) {
    int64_t key = 0;
    if (!claims.readInt(key)) {
      return false;
    }
    if (key == catapult::CLAIM_EXP) {
      // catapult drops any other exp, which leaves the token without an expiry.
      uint64_t exp = 0;
      if (std::exchange(seenExp, true) || !claims.readUInt(exp) ||
          exp > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return false;
      }
    } else if (key == catapult::CLAIM_MOQT) {
      if (std::exchange(seenMoqt, true) || !claims.skip()) {
        return false;
      }
    } else {
      return false;
    }
  }
  return claims.eof();
}

Grants buildAnonymousGrants(const std::vector<config::AuthConfig::AnonymousScope>& configScopes) {
  Grants grants; // expiresAt stays time_point::max() -- a static claim never expires
  for (const auto& configScope : configScopes) {
    Scope scope;
    scope.actions = configScope.actions;
    if (configScope.namespaceSegments) {
      scope.namespaceMatches.push_back(MatchRule{
          .type = configScope.namespaceMatchMode,
          .value = canonicalNamespace(TrackNamespace{*configScope.namespaceSegments}),
      });
    }
    if (configScope.trackName) {
      scope.trackMatches.push_back(MatchRule{
          .type = configScope.trackMatchMode,
          .value = *configScope.trackName,
      });
    }
    grants.scopes.push_back(std::move(scope));
  }
  return grants;
}

struct VerifiedTokens {
  std::vector<Grants> grants;
  std::optional<AuthError> firstError;
};

// Picks the error for a denial after token verification: with at least one
// verified token the problem is scope (Forbidden), not the crypto/format
// problem `firstError` holds for the *other* tokens that failed to verify.
AuthError
denialError(const std::vector<Grants>& verifiedGrants, std::optional<AuthError> firstError) {
  return verifiedGrants.empty() ? firstError.value_or(AuthError::Forbidden) : AuthError::Forbidden;
}

// Verifies every token, pooling grants from the ones that succeed. A token
// that fails to verify is dropped as a non-viable candidate; `firstError`
// keeps the earliest failure for a caller with nothing else to report.
VerifiedTokens
verifyTokens(const AuthTokenVerifier& verifier, const std::vector<AuthToken>& tokens) {
  VerifiedTokens result;
  for (const auto& token : tokens) {
    auto verified = verifier.verify(token);
    if (verified.hasError()) {
      if (!result.firstError) {
        result.firstError = verified.error();
      }
      continue;
    }
    result.grants.push_back(std::move(verified.value()));
  }
  return result;
}

} // namespace

AuthTokenVerifier::AuthTokenVerifier(config::AuthConfig config) : config_(std::move(config)) {
  derivedKeys_.reserve(config_.hmacKeys.size());
  for (const auto& key : config_.hmacKeys) {
    const std::size_t idx = derivedKeys_.size();
    derivedKeys_.push_back(DerivedKey{.id = key.id, .key = deriveHmacKey(key.secret)});
    if (!key.id.empty()) {
      keyIdIndex_.emplace(key.id, idx);
    }
  }
  anonymousGrants_ = buildAnonymousGrants(config_.anonymousClaim);
}

folly::Expected<Grants, AuthError> AuthTokenVerifier::verify(const AuthToken& token) const {
  if (!config_.enabled) {
    return Grants{};
  }
  if (token.tokenType != config_.tokenType) {
    return folly::makeUnexpected(AuthError::WrongTokenType);
  }
  if (token.tokenValue.empty()) {
    return folly::makeUnexpected(AuthError::Malformed);
  }

  const auto tokenBytes = toBytes(token.tokenValue);
  const auto span = std::span<const uint8_t>(tokenBytes.data(), tokenBytes.size());

  // Peek the COSE protected header to extract kid without any crypto.
  std::optional<std::string> tokenKid;
  try {
    auto header = catapult::Cwt::decodeHeader(span);
    tokenKid = header.kid;
  } catch (const catapult::CatError&) {
    return folly::makeUnexpected(AuthError::Malformed);
  }

  auto tryVerify = [&](const DerivedKey& derived) -> folly::Expected<Grants, AuthError> {
    try {
      catapult::HmacSha256Algorithm hmac(derived.key);
      auto cwt = catapult::Cwt::validateCwt(span, hmac);
      auto grants = grantsFromToken(cwt.payload);
      // Report Expired before Malformed so that the client refreshes its token.
      if (grants.expiresAt <= std::chrono::system_clock::now()) {
        return folly::makeUnexpected(AuthError::Expired);
      }
      if (config_.strictClaims && !hasOnlyEnforcedClaims(token.tokenValue)) {
        return folly::makeUnexpected(AuthError::Malformed);
      }
      return grants;
    } catch (const catapult::CryptoError&) {
      return folly::makeUnexpected(AuthError::BadSignature);
    } catch (const catapult::CatError&) {
      return folly::makeUnexpected(AuthError::Malformed);
    }
  };

  if (tokenKid.has_value()) {
    auto it = keyIdIndex_.find(*tokenKid);
    if (it == keyIdIndex_.end()) {
      return folly::makeUnexpected(AuthError::BadSignature);
    }
    return tryVerify(derivedKeys_[it->second]);
  }

  // No kid — trial-verify against all configured keys.
  for (const auto& derived : derivedKeys_) {
    auto result = tryVerify(derived);
    if (result.hasValue() || result.error() != AuthError::BadSignature) {
      return result;
    }
  }
  return folly::makeUnexpected(AuthError::BadSignature);
}

folly::Expected<std::shared_ptr<const std::vector<Grants>>, AuthError>
authenticateSetup(const AuthTokenVerifier& verifier, const Parameters& setupParams) {
  if (!verifier.enabled()) {
    return std::shared_ptr<const std::vector<Grants>>{};
  }

  auto tokens = findAuthTokens(setupParams, verifier.tokenType());
  if (tokens.size() > verifier.maxTokensPerMessage()) {
    XLOG(WARN) << "authenticateSetup: " << tokens.size() << " setup tokens exceeds "
               << "max_tokens_per_message=" << verifier.maxTokensPerMessage() << "; rejecting";
    return folly::makeUnexpected(AuthError::TooManyTokens);
  }
  auto [verifiedGrants, firstError] = verifyTokens(verifier, tokens);

  if (verifier.requireSetupToken()) {
    if (tokens.empty()) {
      return folly::makeUnexpected(AuthError::Missing);
    }
    // Session is authorized iff any verified setup token grants ClientSetup;
    // all verified tokens' scopes still pool into the session grants below,
    // not just the one that granted it.
    if (!allowsAny(verifiedGrants, Action::ClientSetup, TrackNamespace{})) {
      return folly::makeUnexpected(denialError(verifiedGrants, firstError));
    }
  }
  return std::make_shared<const std::vector<Grants>>(std::move(verifiedGrants));
}

folly::Expected<folly::Unit, AuthError> authorize(
    const AuthTokenVerifier& verifier,
    Action action,
    const Parameters& params,
    const TrackNamespace& ns,
    const std::vector<Grants>& sessionGrants,
    std::optional<std::string_view> trackName
) {
  if (!verifier.enabled()) {
    return folly::unit;
  }

  auto tokens = findAuthTokens(params, verifier.tokenType());
  if (tokens.size() > verifier.maxTokensPerMessage()) {
    XLOG(WARN) << "authorize: " << tokens.size() << " request tokens exceeds "
               << "max_tokens_per_message=" << verifier.maxTokensPerMessage()
               << " for action=" << static_cast<uint64_t>(action) << "; rejecting";
    return folly::makeUnexpected(AuthError::TooManyTokens);
  }

  std::vector<Grants> requestGrants;
  std::optional<AuthError> firstError;
  if (verifier.allowRequestTokenOverride()) {
    auto verified = verifyTokens(verifier, tokens);
    requestGrants = std::move(verified.grants);
    firstError = verified.firstError;
  } else if (!tokens.empty()) {
    XLOG(DBG1) << "authorize: ignoring request AUTHORIZATION_TOKEN(s) for action="
               << static_cast<uint64_t>(action) << " (allow_request_token_override is disabled)";
  }

  // Any one of three sources is sufficient.
  const auto& anonymousGrants = verifier.anonymousGrants();
  const auto now = std::chrono::system_clock::now();
  bool permitted = false;
  if (trackName) {
    const FullTrackName ftn{ns, std::string(*trackName)};
    permitted = allowsAny(requestGrants, action, ftn, now) ||
                allowsAny(sessionGrants, action, ftn, now) ||
                allows(anonymousGrants, action, ftn, now);
  } else {
    permitted = allowsAny(requestGrants, action, ns, now) ||
                allowsAny(sessionGrants, action, ns, now) ||
                allows(anonymousGrants, action, ns, now);
  }
  if (!permitted) {
    XLOG(DBG1) << "authorize: action=" << static_cast<uint64_t>(action)
               << " not permitted for ns=" << ns;
    return folly::makeUnexpected(denialError(requestGrants, firstError));
  }
  return folly::unit;
}

std::vector<AuthToken> findAuthTokens(const Parameters& params, uint64_t tokenType) {
  const auto authKey = folly::to_underlying(TrackRequestParamKey::AUTHORIZATION_TOKEN);
  std::vector<AuthToken> tokens;
  for (const auto& param : params) {
    if (param.key == authKey && param.asAuthToken.tokenType == tokenType) {
      tokens.push_back(param.asAuthToken);
    }
  }
  return tokens;
}

bool matches(const MatchRule& rule, std::string_view actual) {
  const auto expected = std::string_view(rule.value);
  switch (rule.type) {
  case MatchRule::Type::Exact:
    return actual == expected;
  case MatchRule::Type::Prefix:
    return actual.starts_with(expected);
  case MatchRule::Type::Suffix:
    return actual.size() >= expected.size() &&
           actual.substr(actual.size() - expected.size()) == expected;
  case MatchRule::Type::Contains:
    return actual.find(expected) != std::string_view::npos;
  }
  return false;
}

namespace {

// A namespace-level check passes std::nullopt for trackName (the track match
// rules then see empty bytes).
bool allowsImpl(
    const Grants& grants,
    Action action,
    const TrackNamespace& ns,
    std::optional<std::string_view> trackName,
    std::chrono::system_clock::time_point now
) {
  if (grants.expiresAt <= now) {
    return false;
  }
  const auto nsBytes = canonicalNamespace(ns);
  const auto trackBytes = trackName.value_or(std::string_view());
  for (const auto& scope : grants.scopes) {
    if (std::find(scope.actions.begin(), scope.actions.end(), action) == scope.actions.end()) {
      continue;
    }
    auto rulesMatch = [](std::string_view actual, const std::vector<MatchRule>& rules) {
      return std::all_of(rules.begin(), rules.end(), [&](const auto& rule) {
        return matches(rule, actual);
      });
    };
    if (rulesMatch(nsBytes, scope.namespaceMatches) && rulesMatch(trackBytes, scope.trackMatches)) {
      return true;
    }
  }
  return false;
}

} // namespace

bool allows(
    const Grants& grants,
    Action action,
    const TrackNamespace& ns,
    std::chrono::system_clock::time_point now
) {
  return allowsImpl(grants, action, ns, std::nullopt, now);
}

bool allows(
    const Grants& grants,
    Action action,
    const FullTrackName& ftn,
    std::chrono::system_clock::time_point now
) {
  return allowsImpl(grants, action, ftn.trackNamespace, std::string_view(ftn.trackName), now);
}

bool allowsAny(
    const std::vector<Grants>& grantsList,
    Action action,
    const TrackNamespace& ns,
    std::chrono::system_clock::time_point now
) {
  return std::any_of(grantsList.begin(), grantsList.end(), [&](const Grants& grants) {
    return allows(grants, action, ns, now);
  });
}

bool allowsAny(
    const std::vector<Grants>& grantsList,
    Action action,
    const FullTrackName& ftn,
    std::chrono::system_clock::time_point now
) {
  return std::any_of(grantsList.begin(), grantsList.end(), [&](const Grants& grants) {
    return allows(grants, action, ftn, now);
  });
}

const char* toString(AuthError error) {
  switch (error) {
  case AuthError::Missing:
    return "missing authorization token";
  case AuthError::WrongTokenType:
    return "wrong authorization token type";
  case AuthError::Malformed:
    return "malformed authorization token";
  case AuthError::BadSignature:
    return "invalid authorization token signature";
  case AuthError::Expired:
    return "expired authorization token";
  case AuthError::Forbidden:
    return "authorization token does not permit action";
  case AuthError::TooManyTokens:
    return "too many authorization tokens in message";
  }
  return "authorization failed";
}

} // namespace openmoq::moqx::auth
