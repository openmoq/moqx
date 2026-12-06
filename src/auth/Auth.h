/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "auth/Action.h"
#include "config/Config.h"

#include <catapult/cwt.hpp>
#include <catapult/moqt_claims.hpp>
#include <catapult/validator.hpp>

#include <folly/Expected.h>
#include <folly/Unit.h>
#include <folly/lang/Bits.h>
#include <moxygen/MoQTypes.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace openmoq::moqx::auth {

enum class AuthError {
  Missing,
  WrongTokenType,
  Malformed,
  BadSignature,
  Expired,
  Forbidden,
  TooManyTokens,
  NotYetValid,
  UnsupportedClaim,
};

// What one verified token grants: its moqt scopes (draft-ietf-moq-c4m-02 section 2.1), until it
// expires.
struct Grants {
  std::chrono::system_clock::time_point expiresAt{std::chrono::system_clock::time_point::max()};
  catapult::MoqtClaims scopes;
  std::chrono::seconds revalidateEvery{0}; // moqt-reval; 0 = none
};

// Longest moqt-reval interval the relay accepts and moqx-issuer mints.
constexpr std::chrono::seconds kMaxRevalidationInterval = std::chrono::days(365);

// Encoding for local anonymous-policy matching only. C4M token scopes match
// individual fields and never use this representation.
inline std::string canonicalNamespace(const moxygen::TrackNamespace& ns) {
  std::string out;
  for (const auto& field : ns.trackNamespace) {
    const uint32_t lenBigEndian = folly::Endian::big(static_cast<uint32_t>(field.size()));
    out.append(reinterpret_cast<const char*>(&lenBigEndian), sizeof(lenBigEndian));
    out.append(field);
  }
  return out;
}

class AuthTokenVerifier {
public:
  explicit AuthTokenVerifier(config::AuthConfig config);

  bool enabled() const { return config_.enabled; }
  uint64_t tokenType() const { return config_.tokenType; }
  bool requireSetupToken() const { return config_.requireSetupToken; }
  bool allowRequestTokenOverride() const { return config_.allowRequestTokenOverride; }

  // Caps how many AUTHORIZATION_TOKEN params of the configured tokenType()
  // one message may carry; a message over the cap is rejected outright, not
  // truncated. Params of other token types are not counted. 0 would reject
  // every message carrying a matching token. Config validation requires >=1
  // when enabled().
  uint32_t maxTokensPerMessage() const { return config_.maxTokensPerMessage; }

  bool allowsAnonymous(
      Action action,
      const moxygen::TrackNamespace& ns,
      std::optional<std::string_view> trackName
  ) const;

  folly::Expected<Grants, AuthError> verify(const moxygen::AuthToken& token) const;

private:
  config::AuthConfig config_;
  // Set when enabled(). Keys are loaded once; ES256 entries hold only a public key, and a key is
  // used only for the algorithm it was configured with.
  std::optional<catapult::CwtVerifier> cwtVerifier_;
  catapult::CatTokenValidator claimValidator_;
};

// Returns every AUTHORIZATION_TOKEN parameter matching tokenType, not just the
// first — a message may carry more than one, and a request is authorized if
// any one of them verifies and covers the action (see authorize()).
std::vector<moxygen::AuthToken>
findAuthTokens(const moxygen::Parameters& params, uint64_t tokenType);

// Namespace-level authorization (e.g. PublishNamespace, SubscribeNamespace, setup).
bool allows(
    const Grants& grants,
    Action action,
    const moxygen::TrackNamespace& ns,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now()
);

// Track-level authorization (e.g. Subscribe, Publish, Fetch, TrackStatus).
bool allows(
    const Grants& grants,
    Action action,
    const moxygen::FullTrackName& ftn,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now()
);

// True if any element of grantsList allows the action (namespace-level).
bool allowsAny(
    const std::vector<Grants>& grantsList,
    Action action,
    const moxygen::TrackNamespace& ns,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now()
);

// True if any element of grantsList allows the action (track-level).
bool allowsAny(
    const std::vector<Grants>& grantsList,
    Action action,
    const moxygen::FullTrackName& ftn,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now()
);

const char* toString(AuthError error);

// Verifies the setup AUTHORIZATION_TOKEN(s): null when auth is disabled,
// else every successfully-verified token's grants. When requireSetupToken()
// is set, connecting is additionally gated on whether any one of them
// permits Action::ClientSetup; without it, verified grants pool into the
// session with no ClientSetup check.
folly::Expected<std::shared_ptr<const std::vector<Grants>>, AuthError>
authenticateSetup(const AuthTokenVerifier& verifier, const moxygen::Parameters& setupParams);

// Present only when every source that authorizes an action expires and asks to be revalidated: the
// action must end at `deadline`, the latest expiry among them. `interval` is the shortest one asked
// for.
struct Revalidation {
  std::chrono::system_clock::time_point deadline;
  std::chrono::seconds interval;
};

struct AuthDecision {
  std::optional<Revalidation> revalidation;
  // Only with a heldAction: a request token covers that action too, so it replaces what authorized
  // the action before, and `revalidation` is the action's rather than the message's.
  bool renewsHeldAction{false};
};

// Authorizes a request against session grants, or per-request token(s) when
// allow_request_token_override is set. Permitted if any verified request
// token, or any session grant, covers the action. Returns Unit when permitted.
folly::Expected<AuthDecision, AuthError> authorize(
    const AuthTokenVerifier& verifier,
    Action action,
    const moxygen::Parameters& params,
    const moxygen::TrackNamespace& ns,
    const std::vector<Grants>& sessionGrants,
    std::optional<std::string_view> trackName = std::nullopt,
    // The ongoing action that a REQUEST_UPDATE modifies; see AuthDecision.
    std::optional<Action> heldAction = std::nullopt
);

} // namespace openmoq::moqx::auth
