/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "auth/AuthTokenIssuer.h"

#include "auth/Action.h"
#include "auth/Keys.h"

#include <catapult/cwt.hpp>
#include <catapult/parse_limits.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace openmoq::moqx::auth {
namespace {

std::string trim(std::string_view value) {
  auto begin = value.begin();
  auto end = value.end();
  while (begin != end && std::isspace(static_cast<unsigned char>(*begin))) {
    ++begin;
  }
  while (begin != end && std::isspace(static_cast<unsigned char>(*(end - 1)))) {
    --end;
  }
  return std::string(begin, end);
}

Action parseAction(std::string_view value) {
  if (auto action = canonicalAction(value)) {
    return *action;
  }
  throw std::invalid_argument("unknown C4M action: " + std::string(value));
}

bool containsAction(const std::vector<Action>& actions, Action action) {
  return std::find(actions.begin(), actions.end(), action) != actions.end();
}

bool isNamespaceAction(Action action) {
  switch (action) {
  case Action::SubscribeTracks:
  case Action::PublishNamespace:
  case Action::SubscribeNamespace:
    return true;
  case Action::ClientSetup:
  case Action::Subscribe:
  case Action::RequestUpdate:
  case Action::Publish:
  case Action::Fetch:
  case Action::TrackStatus:
    return false;
  }
  return false;
}

} // namespace

std::vector<Action> parseActions(std::string_view value) {
  std::vector<Action> actions;
  std::size_t start = 0;
  while (start <= value.size()) {
    const auto comma = value.find(',', start);
    const auto end = comma == std::string_view::npos ? value.size() : comma;
    auto token = trim(value.substr(start, end - start));
    if (!token.empty()) {
      actions.push_back(parseAction(token));
    }
    if (comma == std::string_view::npos) {
      break;
    }
    start = comma + 1;
  }
  if (actions.empty()) {
    throw std::invalid_argument("at least one C4M action is required");
  }
  return actions;
}

moxygen::TrackNamespace parseTrackNamespace(std::string_view value) {
  moxygen::TrackNamespace ns;
  std::size_t start = 0;
  while (start <= value.size()) {
    const auto slash = value.find('/', start);
    const auto end = slash == std::string_view::npos ? value.size() : slash;
    if (end > start) {
      ns.trackNamespace.emplace_back(value.substr(start, end - start));
    }
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }
  if (ns.trackNamespace.empty()) {
    ns.trackNamespace.emplace_back(value);
  }
  return ns;
}

IssuedToken issueToken(const IssueTokenOptions& options) {
  if (options.keyID.empty()) {
    throw std::invalid_argument("C4M key id must be non-empty");
  }
  if (options.secret.empty() == options.privateKeyFile.empty()) {
    throw std::invalid_argument("supply exactly one C4M HMAC secret or ES256 private key file");
  }
  if (options.actions.empty()) {
    throw std::invalid_argument("at least one C4M action is required");
  }
  if (options.ttl <= std::chrono::seconds::zero()) {
    throw std::invalid_argument("C4M ttl must be greater than zero");
  }
  // The relay rejects tokens outside these ranges, so refuse to mint them.
  if (options.revalidateEvery < std::chrono::seconds::zero() ||
      options.revalidateEvery > kMaxRevalidationInterval) {
    throw std::invalid_argument(
        "revalidation interval must be 0 to " + std::to_string(kMaxRevalidationInterval.count()) +
        " seconds"
    );
  }

  catapult::CatToken claims;
  claims.core.exp = std::chrono::duration_cast<std::chrono::seconds>(
                        (options.now + options.ttl).time_since_epoch()
  )
                        .count();
  claims.core.iss = options.issuer;
  if (!options.audiences.empty()) {
    claims.core.aud = options.audiences;
  }
  if (options.revalidateEvery.count() > 0) {
    claims.extended.moqt_reval = options.revalidateEvery;
  }

  auto& scopes = claims.extended.getMoqtClaims();
  if (containsAction(options.actions, Action::ClientSetup)) {
    scopes.addScope(std::vector<uint64_t>{static_cast<uint64_t>(Action::ClientSetup)});
  }

  // Each namespace field must match exactly; exactLength also pins the field count.
  const auto namespaceMatch = [&](bool exactLength) -> std::optional<catapult::MoqtNamespaceMatch> {
    std::vector<catapult::MoqtBinaryMatch> fields;
    for (const auto& field : options.trackNamespace.trackNamespace) {
      fields.push_back(catapult::MoqtBinaryMatch::exact(field));
    }
    if (fields.empty() && !exactLength) {
      return std::nullopt;
    }
    return catapult::MoqtNamespaceMatch(std::move(fields), exactLength);
  };

  std::vector<uint64_t> namespaceActions;
  std::vector<uint64_t> prefixActions;
  std::vector<uint64_t> trackActions;
  for (auto action : options.actions) {
    if (action == Action::ClientSetup) {
      continue;
    }
    // A prefix subscription reaches longer namespaces, so the relay never grants one under a
    // length-pinned scope: those actions get the namespace and everything under it.
    auto& group = action == Action::SubscribeNamespace || action == Action::SubscribeTracks
                      ? prefixActions
                      : (isNamespaceAction(action) ? namespaceActions : trackActions);
    group.push_back(static_cast<uint64_t>(action));
  }
  // A namespace-wide REQUEST_UPDATE also matches track targets, so keep it out of the
  // prefix scope when the operator limits updates to a specific track.
  if (!options.trackName && !prefixActions.empty() &&
      containsAction(options.actions, Action::RequestUpdate)) {
    prefixActions.push_back(static_cast<uint64_t>(Action::RequestUpdate));
  }
  const bool hasNamespace = !options.trackNamespace.trackNamespace.empty();
  if (!namespaceActions.empty()) {
    scopes.addScope(namespaceActions, namespaceMatch(hasNamespace));
  }
  if (!prefixActions.empty()) {
    scopes.addScope(prefixActions, namespaceMatch(false));
  }
  if (!trackActions.empty()) {
    std::optional<catapult::MoqtBinaryMatch> track;
    if (options.trackName) {
      track = catapult::MoqtBinaryMatch::exact(*options.trackName);
    }
    scopes.addScope(
        trackActions,
        namespaceMatch(hasNamespace || options.trackName.has_value()),
        std::move(track)
    );
  }

  // catapult encodes claims its decoder refuses (more than 32 namespace fields or 100
  // audiences, say), and the relay rejects those tokens as malformed, so decode them first.
  try {
    catapult::decodeClaims(catapult::encodeClaims(claims));
  } catch (const catapult::CatError& e) {
    throw std::invalid_argument(
        std::string("the relay would reject these C4M claims: ") + e.what()
    );
  }

  const auto key = options.privateKeyFile.empty() ? hmacKey(options.secret)
                                                  : loadEs256PrivateKey(options.privateKeyFile);
  auto token = signClaims(options.keyID, *key, claims);
  // The relay refuses larger tokens as malformed.
  const auto maxBytes = catapult::ParseLimits::defaults().max_decoded_cbor_bytes;
  if (token.size() > maxBytes) {
    throw std::invalid_argument(
        "C4M token is " + std::to_string(token.size()) + " bytes; the relay accepts at most " +
        std::to_string(maxBytes)
    );
  }
  return IssuedToken{.tokenValue = std::move(token)};
}

std::string signClaims(
    std::string_view keyID,
    const catapult::CryptographicAlgorithm& key,
    const catapult::CatToken& claims
) {
  catapult::CwtIssueOptions options;
  if (!keyID.empty()) {
    options.kid = std::string(keyID);
  }
  const auto token = catapult::issueCwt(claims, key, options);
  return std::string(token.begin(), token.end());
}

std::string signGrants(
    std::string_view keyID,
    const catapult::CryptographicAlgorithm& key,
    const Grants& grants
) {
  catapult::CatToken claims;
  if (grants.expiresAt != std::chrono::system_clock::time_point::max()) {
    claims.core.exp =
        std::chrono::duration_cast<std::chrono::seconds>(grants.expiresAt.time_since_epoch())
            .count();
  }
  if (!grants.scopes.empty()) {
    claims.extended.setMoqtClaims(grants.scopes);
  }
  if (grants.revalidateEvery.count() > 0) {
    claims.extended.moqt_reval = grants.revalidateEvery;
  }
  return signClaims(keyID, key, claims);
}

std::string signGrants(std::string_view keyID, std::string_view secret, const Grants& grants) {
  return signGrants(keyID, *hmacKey(secret), grants);
}

config::AuthConfig::HmacKey selectHmacKey(const config::AuthConfig& auth, std::string_view keyID) {
  if (!auth.enabled) {
    throw std::invalid_argument("service auth is not enabled");
  }
  if (auth.hmacKeys.empty()) {
    throw std::invalid_argument("service auth has no HMAC keys");
  }
  if (keyID.empty()) {
    return auth.hmacKeys.front();
  }
  for (const auto& key : auth.hmacKeys) {
    if (key.id == keyID) {
      return key;
    }
  }
  throw std::invalid_argument("service auth has no HMAC key with id: " + std::string(keyID));
}

} // namespace openmoq::moqx::auth
