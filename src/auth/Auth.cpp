/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "auth/Auth.h"
#include "auth/Keys.h"

#include <catapult/claims.hpp>
#include <catapult/key_resolver.hpp>

#include <folly/Conv.h>
#include <folly/Expected.h>
#include <folly/Range.h>
#include <folly/logging/xlog.h>

#include <algorithm>
#include <memory>
#include <span>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace moxygen;

namespace openmoq::moqx::auth {

// moqx's actions are the draft's action codes, which catapult matches scopes on.
static_assert(static_cast<int>(Action::ClientSetup) == catapult::moqt_actions::SETUP);
static_assert(
    static_cast<int>(Action::PublishNamespace) == catapult::moqt_actions::PUBLISH_NAMESPACE
);
static_assert(
    static_cast<int>(Action::SubscribeNamespace) == catapult::moqt_actions::SUBSCRIBE_NAMESPACE
);
static_assert(static_cast<int>(Action::Subscribe) == catapult::moqt_actions::SUBSCRIBE);
static_assert(static_cast<int>(Action::RequestUpdate) == catapult::moqt_actions::REQUEST_UPDATE);
static_assert(static_cast<int>(Action::Publish) == catapult::moqt_actions::PUBLISH);
static_assert(static_cast<int>(Action::Fetch) == catapult::moqt_actions::FETCH);
static_assert(static_cast<int>(Action::TrackStatus) == catapult::moqt_actions::TRACK_STATUS);
static_assert(
    static_cast<int>(Action::SubscribeTracks) == catapult::moqt_actions::SUBSCRIBE_TRACKS
);

namespace {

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

AuthError toAuthError(catapult::CwtRejection rejection) {
  using catapult::CwtRejection;
  switch (rejection) {
  case CwtRejection::AlgorithmMismatch:
  case CwtRejection::UnknownKey:
  case CwtRejection::BadSignature:
    return AuthError::BadSignature;
  case CwtRejection::IssuerNotAllowed:
    return AuthError::Forbidden;
  case CwtRejection::TooLarge:
  case CwtRejection::MalformedBase64:
  case CwtRejection::MalformedCbor:
  case CwtRejection::BadStructure:
  case CwtRejection::BadHeader:
  case CwtRejection::MissingAlgorithm:
  case CwtRejection::UnsupportedAlgorithm:
  case CwtRejection::BadClaims:
    return AuthError::Malformed;
  }
  return AuthError::Malformed;
}

AuthError toAuthError(catapult::CatErrorCode code) {
  using catapult::CatErrorCode;
  switch (code) {
  case CatErrorCode::TOKEN_EXPIRED:
    return AuthError::Expired;
  case CatErrorCode::TOKEN_NOT_YET_VALID:
    return AuthError::NotYetValid;
  case CatErrorCode::INVALID_AUDIENCE:
  case CatErrorCode::INVALID_ISSUER:
  case CatErrorCode::MISSING_REQUIRED_CLAIM: // iss or aud absent where one is required
    return AuthError::Forbidden;
  case CatErrorCode::INVALID_TOKEN_FORMAT:
  case CatErrorCode::INVALID_CBOR:
  case CatErrorCode::INVALID_BASE64:
    return AuthError::Malformed;
  default:
    // A claim the relay does not enforce, a moqt-reval it cannot honor, or a replay or DPoP
    // restriction it has no store for.
    return AuthError::UnsupportedClaim;
  }
}

// A NumericDate as a time point, or nullopt outside the range of a nanosecond clock (1677 to
// April 2262). That is system_clock's range on libstdc++; the same cutoff applies on platforms
// whose clock reaches further, and catapult accepts dates beyond it.
std::optional<std::chrono::system_clock::time_point> asTimePoint(int64_t seconds) {
  using std::chrono::duration_cast;
  using std::chrono::nanoseconds;
  using std::chrono::system_clock;
  constexpr auto kMax = std::min(
      duration_cast<std::chrono::seconds>(nanoseconds::max()).count(),
      duration_cast<std::chrono::seconds>(system_clock::duration::max()).count()
  );
  constexpr auto kMin = std::max(
      duration_cast<std::chrono::seconds>(nanoseconds::min()).count(),
      duration_cast<std::chrono::seconds>(system_clock::duration::min()).count()
  );
  if (seconds > kMax || seconds < kMin) {
    return std::nullopt;
  }
  return system_clock::time_point(std::chrono::seconds(seconds));
}

// Claims the relay enforces, plus informational ones it may ignore. Any other claim restricts the
// token in a way the relay does not check (cnf, catdpop, composites, network or geographic
// restrictions, ...), so the token is refused rather than taken as a broader grant. With
// strict_claims, an informational claim is refused too, and so is iss unless it is checked.
std::vector<int64_t> acceptedClaims(const config::AuthConfig& config) {
  std::vector<int64_t> claims{
      catapult::CLAIM_AUD,
      catapult::CLAIM_EXP,
      catapult::CLAIM_NBF,
      catapult::CLAIM_CATREPLAY,
      catapult::CLAIM_CATV,
      catapult::CLAIM_MOQT,
      catapult::CLAIM_MOQT_REVAL,
  };
  if (!config.strictClaims || !config.issuers.empty()) {
    claims.push_back(catapult::CLAIM_ISS);
  }
  if (!config.strictClaims) {
    claims.insert(claims.end(), {catapult::CLAIM_SUB, catapult::CLAIM_IAT, catapult::CLAIM_CTI});
  }
  return claims;
}

catapult::CatTokenValidator makeClaimValidator(const config::AuthConfig& config) {
  catapult::CatTokenValidator validator;
  validator.withAllowedClaims(acceptedClaims(config))
      .withRejectUnexpectedAudience()
      // Scopes are matched per request against the pooled grants (see allows()), not here.
      .withMoqtScopeContextOptional();
  if (!config.issuers.empty()) {
    validator.withExpectedIssuers(config.issuers);
  }
  if (!config.audiences.empty()) {
    validator.withExpectedAudiences(config.audiences);
  }
  if (config.minRevalidationSeconds > 0) {
    validator.withMoqtRevalidation(std::chrono::seconds(config.minRevalidationSeconds));
  }
  return validator;
}

std::shared_ptr<const catapult::KeyResolver> loadKeys(const config::AuthConfig& config) {
  auto keys = std::make_shared<catapult::StaticKeyResolver>();
  std::unordered_set<std::string> ids;
  auto add = [&](const std::string& id,
                 std::unique_ptr<const catapult::CryptographicAlgorithm> key) {
    if (id.empty() || !ids.insert(id).second) {
      throw std::invalid_argument("auth key IDs must be non-empty and unique across algorithms");
    }
    const auto alg = key->algorithmId();
    keys->add(id, alg, std::move(key));
  };
  for (const auto& key : config.hmacKeys) {
    add(key.id, hmacKey(key.secret));
  }
  for (const auto& key : config.es256Keys) {
    add(key.id, loadEs256PublicKey(key.publicKeyFile));
  }
  return keys;
}

std::span<const uint8_t> asBytes(std::string_view value) {
  return {reinterpret_cast<const uint8_t*>(value.data()), value.size()};
}

} // namespace

AuthTokenVerifier::AuthTokenVerifier(config::AuthConfig config)
    : config_(std::move(config)), claimValidator_(makeClaimValidator(config_)) {
  if (!config_.enabled) {
    return;
  }
  // Tokens from other C4M issuers may omit kid; they are tried against each key of their alg.
  cwtVerifier_.emplace(
      loadKeys(config_),
      catapult::CwtVerifyOptions{.expected_typ = "CAT", .try_keys_without_kid = true}
  );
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

  auto cwt = cwtVerifier_->verify(asBytes(token.tokenValue));
  if (!cwt) {
    return folly::makeUnexpected(toAuthError(cwt.error()));
  }
  std::optional<std::chrono::system_clock::time_point> expiresAt;
  if (const auto exp = cwt->claims.core.exp) {
    expiresAt = asTimePoint(*exp);
    if (!expiresAt) {
      return folly::makeUnexpected(AuthError::Malformed);
    }
  }
  if (const auto nbf = cwt->claims.core.nbf; nbf && !asTimePoint(*nbf)) {
    return folly::makeUnexpected(AuthError::Malformed);
  }
  auto validated = claimValidator_.tryIntoValidated(std::move(cwt->claims));
  if (!validated) {
    // Expiry outranks every other claim error: it is the one a client fixes by fetching a new
    // token, and the only one with its own wire code.
    if (expiresAt && std::chrono::system_clock::now() >= *expiresAt) {
      return folly::makeUnexpected(AuthError::Expired);
    }
    return folly::makeUnexpected(toAuthError(validated.error()));
  }

  const auto& claims = validated->token();
  Grants grants;
  if (expiresAt) {
    grants.expiresAt = *expiresAt;
  }
  if (const auto* moqt = claims.extended.getMoqtClaimsReadOnly()) {
    grants.scopes = *moqt;
  }
  if (const auto interval = validated->revalidationInterval()) {
    if (*interval > kMaxRevalidationInterval) {
      return folly::makeUnexpected(AuthError::UnsupportedClaim);
    }
    grants.revalidateEvery = std::chrono::duration_cast<std::chrono::seconds>(*interval);
  }
  return grants;
}

bool AuthTokenVerifier::allowsAnonymous(
    Action action,
    const TrackNamespace& ns,
    std::optional<std::string_view> trackName
) const {
  if (action == Action::ClientSetup) {
    return false;
  }
  const auto nsBytes = canonicalNamespace(ns);
  const auto matches = [](std::string_view actual, MatchRuleType mode, std::string_view value) {
    switch (mode) {
    case MatchRuleType::Exact:
      return actual == value;
    case MatchRuleType::Prefix:
      return actual.starts_with(value);
    case MatchRuleType::Suffix:
      return actual.ends_with(value);
    case MatchRuleType::Contains:
      return actual.find(value) != std::string_view::npos;
    }
    return false;
  };
  for (const auto& scope : config_.anonymousClaim) {
    if (std::find(scope.actions.begin(), scope.actions.end(), action) == scope.actions.end()) {
      continue;
    }
    if (scope.namespaceSegments && !matches(
                                       nsBytes,
                                       scope.namespaceMatchMode,
                                       canonicalNamespace(TrackNamespace{*scope.namespaceSegments})
                                   )) {
      continue;
    }
    if (scope.trackName &&
        (!trackName || !matches(*trackName, scope.trackMatchMode, *scope.trackName))) {
      continue;
    }
    return true;
  }
  return false;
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

folly::Expected<AuthDecision, AuthError> authorize(
    const AuthTokenVerifier& verifier,
    Action action,
    const Parameters& params,
    const TrackNamespace& ns,
    const std::vector<Grants>& sessionGrants,
    std::optional<std::string_view> trackName,
    std::optional<Action> heldAction
) {
  if (!verifier.enabled()) {
    return AuthDecision{};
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
  const auto now = std::chrono::system_clock::now();
  bool permitted = false;
  if (trackName) {
    const FullTrackName ftn{ns, std::string(*trackName)};
    permitted = allowsAny(requestGrants, action, ftn, now) ||
                allowsAny(sessionGrants, action, ftn, now) ||
                verifier.allowsAnonymous(action, ns, trackName);
  } else {
    permitted = allowsAny(requestGrants, action, ns, now) ||
                allowsAny(sessionGrants, action, ns, now) ||
                verifier.allowsAnonymous(action, ns, std::nullopt);
  }
  if (!permitted) {
    XLOG(DBG1) << "authorize: action=" << static_cast<uint64_t>(action)
               << " not permitted for ns=" << ns;
    return folly::makeUnexpected(denialError(requestGrants, firstError));
  }

  // moqt-reval: the action stays authorized only while some permitting source does. Any source
  // that never expires or never asks for revalidation keeps it authorized indefinitely.
  const Action governed = heldAction.value_or(action);
  bool unconditional = trackName ? verifier.allowsAnonymous(governed, ns, trackName)
                                 : verifier.allowsAnonymous(governed, ns, std::nullopt);
  std::optional<Revalidation> revalidation;
  const auto covers = [&](const Grants& grants) {
    return trackName ? allows(grants, governed, FullTrackName{ns, std::string(*trackName)}, now)
                     : allows(grants, governed, ns, now);
  };
  const auto consider = [&](const std::vector<Grants>& list) {
    for (const auto& grants : list) {
      if (!covers(grants)) {
        continue;
      }
      if (grants.revalidateEvery.count() <= 0 ||
          grants.expiresAt == std::chrono::system_clock::time_point::max()) {
        unconditional = true;
      } else if (!revalidation) {
        revalidation = Revalidation{grants.expiresAt, grants.revalidateEvery};
      } else {
        revalidation->deadline = std::max(revalidation->deadline, grants.expiresAt);
        revalidation->interval = std::min(revalidation->interval, grants.revalidateEvery);
      }
    }
  };
  consider(requestGrants);
  consider(sessionGrants);
  if (unconditional) {
    revalidation.reset();
  }
  const bool renews = heldAction && std::any_of(requestGrants.begin(), requestGrants.end(), covers);
  return AuthDecision{revalidation, renews};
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

namespace {

// A namespace-level check passes std::nullopt for trackName.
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
  std::vector<catapult::MoqtBytes> fields;
  fields.reserve(ns.trackNamespace.size());
  for (const auto& field : ns.trackNamespace) {
    fields.push_back(catapult::moqtBytes(field));
  }
  std::optional<catapult::MoqtBytes> track;
  if (trackName) {
    track = catapult::moqtBytes(*trackName);
  }
  // Strict: a scope that restricts the track never grants a namespace action, and one that pins
  // the namespace length never grants a prefix subscription. The relay forwards every track under
  // an authorized namespace (SUBSCRIBE_TRACKS publishes them with only a namespace-prefix check),
  // so a laxer match would hand out tracks the scope excludes.
  return grants.scopes.isAuthorized(
      static_cast<int>(action),
      catapult::MoqtNamespace(fields),
      track,
      /*strict_namespace_actions=*/true
  );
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
  case AuthError::NotYetValid:
    return "authorization token not yet valid";
  case AuthError::UnsupportedClaim:
    return "unsupported authorization token restriction";
  case AuthError::Forbidden:
    return "authorization token does not permit action";
  case AuthError::TooManyTokens:
    return "too many authorization tokens in message";
  }
  return "authorization failed";
}

} // namespace openmoq::moqx::auth
