/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "auth/Auth.h"
#include "auth/AuthTokenIssuer.h"
#include "auth/Keys.h"
#include "config/Pkcs12TestUtils.h"

#include <catapult/cwt.hpp>
#include <gmock/gmock.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <array>
#include <folly/String.h>
#include <folly/portability/GTest.h>
#include <future>
#include <memory>

using namespace openmoq::moqx;
using namespace openmoq::moqx::auth;
using namespace moxygen;
using catapult::MoqtBinaryMatch;

namespace {

config::AuthConfig makeConfig() {
  return config::AuthConfig{
      .enabled = true,
      .tokenType = 77,
      .hmacKeys = {config::AuthConfig::HmacKey{.id = "k1", .secret = "secret"}},
      .requireSetupToken = true,
      .allowRequestTokenOverride = true,
      .maxTokensPerMessage = 4,
  };
}

catapult::MoqtScope makeScope(
    std::vector<Action> actions,
    std::vector<MoqtBinaryMatch> namespaceMatches = {},
    std::optional<MoqtBinaryMatch> trackMatch = std::nullopt,
    bool exactNamespace = false
) {
  std::vector<uint64_t> codes;
  for (auto action : actions) {
    codes.push_back(static_cast<uint64_t>(action));
  }
  std::optional<catapult::MoqtNamespaceMatch> ns;
  if (!namespaceMatches.empty() || exactNamespace) {
    ns.emplace(std::move(namespaceMatches), exactNamespace);
  }
  return catapult::MoqtScope(std::move(codes), std::move(ns), std::move(trackMatch));
}

// One scope; the namespace match list leaves the namespace length open.
Grants makeGrants(
    std::vector<Action> actions,
    std::vector<MoqtBinaryMatch> namespaceMatches = {},
    std::optional<MoqtBinaryMatch> trackMatch = std::nullopt
) {
  Grants grants;
  grants.expiresAt = std::chrono::system_clock::now() + std::chrono::hours(1);
  grants.scopes.addScope(
      makeScope(std::move(actions), std::move(namespaceMatches), std::move(trackMatch))
  );
  return grants;
}

AuthToken
makeToken(Grants grants, std::string_view secret = "secret", std::string_view keyID = "k1") {
  return AuthToken{
      .tokenType = 77,
      .tokenValue = signGrants(keyID, secret, grants),
      .alias = AuthToken::DontRegister,
  };
}

std::vector<uint8_t> cborBytes(const std::vector<uint8_t>& data) {
  std::vector<uint8_t> out;
  if (data.size() < 24) {
    out.push_back(static_cast<uint8_t>(0x40 | data.size()));
  } else {
    out.push_back(0x58);
    out.push_back(static_cast<uint8_t>(data.size()));
  }
  out.insert(out.end(), data.begin(), data.end());
  return out;
}

// Builds a COSE_Mac0 token from hex claims and protected-header maps, so that a test can send any
// claim or header value. The default header is {alg: HMAC 256/256} with no kid. `tag` is the COSE
// tag byte: d1 for Mac0, d8 3d d1 for Mac0 wrapped in the CWT tag, empty for none.
AuthToken makeRawCwt(
    std::string_view claimsHex,
    std::string_view headerHex = "a10105",
    std::string_view unprotectedHex = "a0",
    std::string_view tagHex = "d1"
) {
  const auto bytes = [](std::string_view hex) {
    const auto raw = folly::unhexlify(hex);
    return std::vector<uint8_t>(raw.begin(), raw.end());
  };
  const auto header = bytes(headerHex);
  const auto payload = bytes(claimsHex);
  std::vector<uint8_t> input{0x84, 0x64, 'M', 'A', 'C', '0'};
  for (const auto& part : {cborBytes(header), std::vector<uint8_t>{0x40}, cborBytes(payload)}) {
    input.insert(input.end(), part.begin(), part.end());
  }
  const auto tag = hmacKey("secret")->sign(input);
  auto cwt = bytes(tagHex);
  cwt.push_back(0x84);
  for (const auto& part :
       {cborBytes(header), bytes(unprotectedHex), cborBytes(payload), cborBytes(tag)}) {
    cwt.insert(cwt.end(), part.begin(), part.end());
  }
  return AuthToken{
      .tokenType = 77,
      .tokenValue = std::string(cwt.begin(), cwt.end()),
      .alias = AuthToken::DontRegister,
  };
}

folly::Expected<Grants, AuthError> verifyStrict(const AuthToken& token) {
  auto config = makeConfig();
  config.strictClaims = true;
  return AuthTokenVerifier(config).verify(token);
}

config::AuthConfig::AnonymousScope makeAnonymousConfigScope(
    std::vector<Action> actions,
    std::optional<std::vector<std::string>> namespaceSegments = std::nullopt,
    std::optional<std::string> trackName = std::nullopt
) {
  return config::AuthConfig::AnonymousScope{
      .actions = std::move(actions),
      .namespaceSegments = std::move(namespaceSegments),
      .trackName = std::move(trackName),
  };
}

} // namespace

TEST(AuthTest, MixedAlgorithmKeysRejectAlgorithmConfusionAndTryNoKidWithinFamily) {
  auto config = makeConfig();
  config.es256Keys = {
      {.id = "es-key", .publicKeyFile = std::string(TEST_C4M_KEY_DIR) + "/c4m_es256_public.pem"}
  };
  AuthTokenVerifier verifier(config);
  auto privateKey = loadEs256PrivateKey(std::string(TEST_C4M_KEY_DIR) + "/c4m_es256_private.pem");
  auto grants = makeGrants({Action::ClientSetup}, {}, {});
  auto token = AuthToken{
      .tokenType = 77,
      .tokenValue = signGrants("es-key", *privateKey, grants),
      .alias = AuthToken::DontRegister
  };
  EXPECT_TRUE(verifier.verify(token).hasValue());
  token.tokenValue = signGrants("", *privateKey, grants);
  EXPECT_TRUE(verifier.verify(token).hasValue());
  token.tokenValue = signGrants("k1", *privateKey, grants);
  auto confused = verifier.verify(token);
  ASSERT_TRUE(confused.hasError());
  EXPECT_EQ(confused.error(), AuthError::BadSignature);
  token.tokenValue = signGrants("es-key", "secret", grants);
  confused = verifier.verify(token);
  ASSERT_TRUE(confused.hasError());
  EXPECT_EQ(confused.error(), AuthError::BadSignature);
}

TEST(AuthTest, TokensWithoutKidAreTriedAgainstEveryKeyOfTheirAlgorithm) {
  auto config = makeConfig();
  config.hmacKeys.push_back({.id = "k2", .secret = "second"});
  AuthTokenVerifier verifier(config);
  const auto grants = makeGrants({Action::ClientSetup}, {}, {});
  const auto verify = [&](std::string tokenValue) {
    return verifier.verify(AuthToken{
        .tokenType = 77,
        .tokenValue = std::move(tokenValue),
        .alias = AuthToken::DontRegister
    });
  };
  EXPECT_TRUE(verify(signGrants("", "secret", grants)).hasValue());
  EXPECT_TRUE(verify(signGrants("", "second", grants)).hasValue());

  auto unknown = verify(signGrants("", "third", grants));
  ASSERT_TRUE(unknown.hasError());
  EXPECT_EQ(unknown.error(), AuthError::BadSignature);
  // A kid pins the key: k1 is not retried as k2.
  auto pinned = verify(signGrants("k1", "second", grants));
  ASSERT_TRUE(pinned.hasError());
  EXPECT_EQ(pinned.error(), AuthError::BadSignature);
  // No key of the token's algorithm: nothing to try.
  auto privateKey = loadEs256PrivateKey(std::string(TEST_C4M_KEY_DIR) + "/c4m_es256_private.pem");
  auto otherAlg = verify(signGrants("", *privateKey, grants));
  ASSERT_TRUE(otherAlg.hasError());
  EXPECT_EQ(otherAlg.error(), AuthError::BadSignature);
}

TEST(AuthTest, DisabledAuthDoesNotLoadEs256FilesAndDuplicateKeyIdsFailClosed) {
  auto config = makeConfig();
  config.enabled = false;
  config.es256Keys = {{.id = "es-key", .publicKeyFile = "missing.pem"}};
  EXPECT_NO_THROW(AuthTokenVerifier{config});
  config.enabled = true;
  config.es256Keys = {
      {.id = "k1", .publicKeyFile = std::string(TEST_C4M_KEY_DIR) + "/c4m_es256_public.pem"}
  };
  EXPECT_THROW(AuthTokenVerifier{config}, std::invalid_argument);
}

TEST(AuthTest, Es256VerifierCanBeSharedAcrossThreads) {
  auto config = makeConfig();
  config.hmacKeys.clear();
  config.es256Keys = {
      {.id = "es-key", .publicKeyFile = std::string(TEST_C4M_KEY_DIR) + "/c4m_es256_public.pem"}
  };
  const AuthTokenVerifier verifier(config);
  const auto privateKey =
      loadEs256PrivateKey(std::string(TEST_C4M_KEY_DIR) + "/c4m_es256_private.pem");
  const auto token = AuthToken{
      .tokenType = 77,
      .tokenValue = signGrants("es-key", *privateKey, makeGrants({Action::ClientSetup}, {}, {})),
      .alias = AuthToken::DontRegister
  };
  std::vector<std::future<bool>> workers;
  for (size_t i = 0; i < 8; ++i) {
    workers.push_back(std::async(std::launch::async, [&] {
      for (size_t n = 0; n < 64; ++n) {
        const auto result = verifier.verify(token);
        if (!result.hasValue() || !allows(result.value(), Action::ClientSetup, TrackNamespace{})) {
          return false;
        }
      }
      return true;
    }));
  }
  for (auto& worker : workers) {
    EXPECT_TRUE(worker.get());
  }
}

TEST(AuthTest, VerifiesSignedTokenAndAllowsMatchingAction) {
  TrackNamespace ns{{"live", "event"}};
  AuthTokenVerifier verifier(makeConfig());
  auto token = makeToken(makeGrants(
      {Action::Subscribe},
      {MoqtBinaryMatch::exact("live"), MoqtBinaryMatch::exact("event")},
      MoqtBinaryMatch::exact("video")
  ));
  auto grants = verifier.verify(token);
  ASSERT_TRUE(grants.hasValue());
  EXPECT_TRUE(allows(grants.value(), Action::Subscribe, FullTrackName{ns, "video"}));
  EXPECT_FALSE(allows(grants.value(), Action::Publish, FullTrackName{ns, "video"}));
  EXPECT_FALSE(allows(grants.value(), Action::Subscribe, FullTrackName{ns, "audio"}));
}

TEST(AuthTest, AllowsPerFieldPrefixAndSuffixMatchRules) {
  TrackNamespace ns{{"live", "event"}};
  auto grants = makeGrants(
      {Action::Subscribe},
      {MoqtBinaryMatch::prefix("liv"), MoqtBinaryMatch::suffix("vent")},
      MoqtBinaryMatch::prefix("vid")
  );
  EXPECT_TRUE(allows(grants, Action::Subscribe, FullTrackName{ns, "video"}));
  EXPECT_FALSE(
      allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"vod", "event"}}, "video"})
  );
  EXPECT_FALSE(
      allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"live", "other"}}, "video"})
  );
  EXPECT_FALSE(allows(grants, Action::Subscribe, FullTrackName{ns, "audio"}));
}

TEST(AuthTest, EmptyNamespaceAndTrackRulesMatchEverything) {
  auto grants = makeGrants({Action::Subscribe}, {}, {});

  EXPECT_TRUE(allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"live"}}, "video"}));
  EXPECT_TRUE(allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{}, ""}));
}

TEST(AuthTest, AllowsRejectsEmptyScopesAndExpiredGrants) {
  Grants emptyScopes;
  emptyScopes.expiresAt = std::chrono::system_clock::now() + std::chrono::hours(1);
  EXPECT_FALSE(
      allows(emptyScopes, Action::Subscribe, FullTrackName{TrackNamespace{{"live"}}, "video"})
  );

  auto grants = makeGrants({Action::Subscribe}, {}, {});
  const auto now = std::chrono::system_clock::now();
  grants.expiresAt = now - std::chrono::seconds(1);
  EXPECT_FALSE(
      allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"live"}}, "video"}, now)
  );
}

TEST(AuthTest, AllowsAnyPermitsWhenAnyElementAllows) {
  TrackNamespace ns{{"live"}};
  std::vector<Grants> grantsList{
      makeGrants({Action::Publish}, {}, {}),
      makeGrants({Action::Subscribe, Action::SubscribeNamespace}, {}, {}),
  };
  EXPECT_TRUE(allowsAny(grantsList, Action::SubscribeNamespace, ns));
  EXPECT_FALSE(allowsAny(grantsList, Action::PublishNamespace, ns));
  EXPECT_TRUE(allowsAny(grantsList, Action::Subscribe, FullTrackName{ns, "video"}));
  EXPECT_FALSE(allowsAny(grantsList, Action::Fetch, FullTrackName{ns, "video"}));
}

TEST(AuthTest, AllowsAnyDeniesWhenNoElementAllows) {
  std::vector<Grants> grantsList{makeGrants({Action::Publish}, {}, {})};
  TrackNamespace ns{{"live"}};
  EXPECT_FALSE(allowsAny(grantsList, Action::Subscribe, ns));
  EXPECT_FALSE(allowsAny(grantsList, Action::Subscribe, FullTrackName{ns, "video"}));
}

TEST(AuthTest, AllowsAnyOnEmptyVectorIsFalse) {
  std::vector<Grants> empty;
  TrackNamespace ns{{"live"}};
  EXPECT_FALSE(allowsAny(empty, Action::Subscribe, ns));
  EXPECT_FALSE(allowsAny(empty, Action::Subscribe, FullTrackName{ns, "video"}));
}

TEST(AuthTest, FindAuthTokensSelectsMatchingAuthorizationToken) {
  Parameters params(FrameType::SUBSCRIBE);
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              AuthToken{.tokenType = 76, .tokenValue = "wrong", .alias = AuthToken::DontRegister}
          ))
          .hasValue()
  );
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              AuthToken{.tokenType = 77, .tokenValue = "right", .alias = AuthToken::DontRegister}
          ))
          .hasValue()
  );

  auto tokens = findAuthTokens(params, 77);
  ASSERT_EQ(tokens.size(), 1);
  EXPECT_EQ(tokens[0].tokenValue, "right");
  EXPECT_TRUE(findAuthTokens(params, 78).empty());
}

TEST(AuthTest, FindAuthTokensReturnsAllMatchingTokens) {
  Parameters params(FrameType::SUBSCRIBE);
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              AuthToken{.tokenType = 77, .tokenValue = "first", .alias = AuthToken::DontRegister}
          ))
          .hasValue()
  );
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      AuthToken{
                          .tokenType = 76,
                          .tokenValue = "other-type",
                          .alias = AuthToken::DontRegister
                      }
                  ))
                  .hasValue());
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              AuthToken{.tokenType = 77, .tokenValue = "second", .alias = AuthToken::DontRegister}
          ))
          .hasValue()
  );

  auto tokens = findAuthTokens(params, 77);
  ASSERT_EQ(tokens.size(), 2);
  EXPECT_EQ(tokens[0].tokenValue, "first");
  EXPECT_EQ(tokens[1].tokenValue, "second");
}

TEST(AuthTest, RejectsBadSignature) {
  auto token = makeToken(makeGrants({Action::ClientSetup}, {}, {}));
  token.tokenValue.back() ^= 0x01;
  AuthTokenVerifier verifier(makeConfig());
  auto grants = verifier.verify(token);
  ASSERT_TRUE(grants.hasError());
  EXPECT_EQ(grants.error(), AuthError::BadSignature);
}

TEST(AuthTest, SelectsConfiguredKeyByID) {
  auto config = makeConfig();
  config.hmacKeys.push_back(config::AuthConfig::HmacKey{.id = "k2", .secret = "secret-2"});

  AuthTokenVerifier verifier(config);
  auto grants =
      verifier.verify(makeToken(makeGrants({Action::ClientSetup}, {}, {}), "secret-2", "k2"));
  ASSERT_TRUE(grants.hasValue());

  auto missingKey =
      verifier.verify(makeToken(makeGrants({Action::ClientSetup}, {}, {}), "secret-3", "k3"));
  ASSERT_TRUE(missingKey.hasError());
  EXPECT_EQ(missingKey.error(), AuthError::BadSignature);
}

TEST(AuthTest, RejectsWrongTokenType) {
  auto token = makeToken(makeGrants({Action::ClientSetup}, {}, {}));
  token.tokenType = 78;
  AuthTokenVerifier verifier(makeConfig());

  auto grants = verifier.verify(token);
  ASSERT_TRUE(grants.hasError());
  EXPECT_EQ(grants.error(), AuthError::WrongTokenType);
}

TEST(AuthTest, RejectsEmptyTokenAsMalformed) {
  AuthTokenVerifier verifier(makeConfig());

  auto empty = makeToken(makeGrants({Action::ClientSetup}, {}, {}));
  empty.tokenValue.clear();
  auto emptyRes = verifier.verify(empty);
  ASSERT_TRUE(emptyRes.hasError());
  EXPECT_EQ(emptyRes.error(), AuthError::Malformed);
}

// Non-empty garbage that isn't a valid COSE/CWT structure must be rejected
// cleanly (no crash). Either Malformed (CBOR/COSE decode fails) or BadSignature
// (decodes but no key validates) is acceptable.
TEST(AuthTest, RejectsGarbageBytesAsMalformedOrBadSig) {
  AuthTokenVerifier verifier(makeConfig());
  AuthToken token{
      .tokenType = 77,
      .tokenValue = std::string("\xde\xad\xbe\xef", 4),
      .alias = AuthToken::DontRegister,
  };
  auto result = verifier.verify(token);
  ASSERT_TRUE(result.hasError());
  EXPECT_TRUE(result.error() == AuthError::Malformed || result.error() == AuthError::BadSignature);
}

TEST(AuthTest, RejectsExpiredToken) {
  auto expired = makeGrants({Action::ClientSetup}, {}, {});
  expired.expiresAt = std::chrono::system_clock::time_point(std::chrono::seconds(1'735'689'600));
  AuthTokenVerifier verifier(makeConfig());
  auto grants = verifier.verify(makeToken(expired));
  ASSERT_TRUE(grants.hasError());
  EXPECT_EQ(grants.error(), AuthError::Expired);
}

TEST(AuthTest, VerifiesC4mCwtWithOpenScope) {
  AuthTokenVerifier verifier(makeConfig());
  auto grants = verifier.verify(makeToken(makeGrants({Action::ClientSetup}, {}, {})));

  ASSERT_TRUE(grants.hasValue());
  EXPECT_TRUE(allows(grants.value(), Action::ClientSetup, TrackNamespace{}));
}

TEST(AuthTest, StrictClaimsAcceptsOnlyEnforcedClaims) {
  auto config = makeConfig();
  config.strictClaims = true;
  AuthTokenVerifier verifier(config);
  EXPECT_TRUE(verifier.verify(makeToken(makeGrants({Action::ClientSetup}, {}, {}))).hasValue());
}

TEST(AuthTest, StrictClaimsRejectsUnenforcedClaim) {
  auto token = makeRawCwt("a2041af4865700016178"); // {exp: 4102444800, iss: "x"}

  EXPECT_TRUE(AuthTokenVerifier(makeConfig()).verify(token).hasValue());

  auto config = makeConfig();
  config.strictClaims = true;
  auto strict = AuthTokenVerifier(config).verify(token);
  ASSERT_TRUE(strict.hasError());
  EXPECT_EQ(strict.error(), AuthError::UnsupportedClaim);
}

TEST(AuthTest, StrictClaimsAcceptsRawCwtWithoutKid) {
  auto token = makeRawCwt("a1041af4865700"); // {exp: 4102444800}
  EXPECT_TRUE(AuthTokenVerifier(makeConfig()).verify(token).hasValue());
  EXPECT_TRUE(verifyStrict(token).hasValue());
}

TEST(AuthTest, StrictClaimsRejectsMalformedExp) {
  for (auto claims : {
           "a1046a31373030303030303030", // {exp: "1700000000"}
           "a2041af4865700041af4865700", // exp twice
       }) {
    SCOPED_TRACE(claims);
    auto strict = verifyStrict(makeRawCwt(claims));
    ASSERT_TRUE(strict.hasError());
    EXPECT_EQ(strict.error(), AuthError::Malformed);
  }
}

TEST(AuthTest, MoqtRevalIsHonoredAtOrAboveTheConfiguredMinimum) {
  // {exp, moqt-reval: 60}: a restriction the relay enforces, not an informational claim.
  const auto token = makeRawCwt("a2041af48657003a00010001183c");
  auto accepted = verifyStrict(token);
  ASSERT_TRUE(accepted.hasValue());
  EXPECT_EQ(accepted.value().revalidateEvery, std::chrono::seconds(60));

  auto config = makeConfig();
  config.minRevalidationSeconds = 61; // the relay cannot revalidate that often
  auto tooFrequent = AuthTokenVerifier(config).verify(token);
  ASSERT_TRUE(tooFrequent.hasError());
  EXPECT_EQ(tooFrequent.error(), AuthError::UnsupportedClaim);
}

TEST(AuthTest, MoqtRevalIsRejectedWhenRevalidationIsDisabled) {
  auto config = makeConfig();
  config.minRevalidationSeconds = 0; // draft-02 2.2: unable to revalidate, so reject all
  auto rejected = AuthTokenVerifier(config).verify(makeRawCwt("a2041af48657003a00010001183c"));
  ASSERT_TRUE(rejected.hasError());
  EXPECT_EQ(rejected.error(), AuthError::UnsupportedClaim);
}

TEST(AuthTest, StrictClaimsReportsExpiryFirst) {
  auto strict = verifyStrict(makeRawCwt("a20401016178")); // {exp: 1, iss: "x"}
  ASSERT_TRUE(strict.hasError());
  EXPECT_EQ(strict.error(), AuthError::Expired);
}

TEST(AuthTest, RejectsScopesThatC4mCannotRepresent) {
  // A track match needs a namespace match (draft-02 section 2.1), and a scope needs an action.
  EXPECT_THROW(
      makeScope({Action::Subscribe}, {}, MoqtBinaryMatch::prefix("live-")),
      catapult::CatError
  );
  EXPECT_THROW(makeScope({}), catapult::CatError);
}

// --- authorize(): multi-token, any-satisfies pooling ---

namespace {

Parameters withAuthToken(FrameType frameType, AuthToken token) {
  Parameters params(frameType);
  auto ok = params.insertParam(
      Parameter(static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN), std::move(token))
  );
  EXPECT_TRUE(ok.hasValue());
  return params;
}

} // namespace

TEST(AuthTest, AuthorizeRequestTokenGrantsWhenSessionGrantsDoNot) {
  TrackNamespace ns{{"live"}};
  AuthTokenVerifier verifier(makeConfig());
  auto params =
      withAuthToken(FrameType::SUBSCRIBE, makeToken(makeGrants({Action::Subscribe}, {}, {})));

  std::vector<Grants> sessionGrants; // empty: session alone doesn't cover Subscribe
  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  EXPECT_TRUE(result.hasValue());
}

TEST(AuthTest, AuthorizeSessionGrantsGrantWhenNoRequestToken) {
  TrackNamespace ns{{"live"}};
  AuthTokenVerifier verifier(makeConfig());
  Parameters params(FrameType::SUBSCRIBE); // no request-level token
  std::vector<Grants> sessionGrants{makeGrants({Action::Subscribe}, {}, {})};

  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  EXPECT_TRUE(result.hasValue());
}

TEST(AuthTest, AuthorizeGarbageRequestTokenDoesNotBlockSessionGrants) {
  TrackNamespace ns{{"live"}};
  AuthTokenVerifier verifier(makeConfig());
  auto params = withAuthToken(
      FrameType::SUBSCRIBE,
      AuthToken{
          .tokenType = 77,
          .tokenValue = std::string("\xde\xad\xbe\xef", 4),
          .alias = AuthToken::DontRegister
      }
  );
  std::vector<Grants> sessionGrants{makeGrants({Action::Subscribe}, {}, {})};

  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  EXPECT_TRUE(result.hasValue());
}

TEST(AuthTest, AuthorizeReturnsMostSpecificErrorWhenNothingPermits) {
  TrackNamespace ns{{"live"}};
  AuthTokenVerifier verifier(makeConfig());
  auto badToken = makeToken(makeGrants({Action::Subscribe}, {}, {}));
  badToken.tokenValue.back() ^= 0x01; // corrupt signature
  auto params = withAuthToken(FrameType::SUBSCRIBE, std::move(badToken));
  std::vector<Grants> sessionGrants; // doesn't cover the action either

  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::BadSignature);
}

// Regression: a corrupted request token must not eclipse a sibling token that
// verified fine but simply lacked scope -- the latter makes Forbidden the
// correct error, not the former's BadSignature.
TEST(AuthTest, AuthorizePrefersForbiddenOverBadSignature) {
  TrackNamespace ns{{"live"}};
  AuthTokenVerifier verifier(makeConfig());
  Parameters params(FrameType::SUBSCRIBE);
  auto badToken = makeToken(makeGrants({Action::Subscribe}, {}, {}));
  badToken.tokenValue.back() ^= 0x01; // corrupt signature
  ASSERT_TRUE(
      params
          .insertParam(
              Parameter(static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN), badToken)
          )
          .hasValue()
  );
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::Publish}, {}, {})) // verifies, but wrong action
                  ))
                  .hasValue());
  std::vector<Grants> sessionGrants; // doesn't cover the action either

  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::Forbidden);
}

TEST(AuthTest, AuthorizeReturnsForbiddenWhenNothingCoversAction) {
  TrackNamespace ns{{"live"}};
  AuthTokenVerifier verifier(makeConfig());
  Parameters params(FrameType::SUBSCRIBE);                                  // no request token
  std::vector<Grants> sessionGrants{makeGrants({Action::Publish}, {}, {})}; // different action

  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::Forbidden);
}

// --- authenticateSetup(): multi-token, any-satisfies pooling ---

TEST(AuthTest, AuthenticateSetupAcceptsAnyOfMultipleSetupTokens) {
  AuthTokenVerifier verifier(makeConfig());
  auto badToken = makeToken(makeGrants({Action::ClientSetup}, {}, {}));
  badToken.tokenValue.back() ^= 0x01; // corrupt signature

  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(
      params
          .insertParam(
              Parameter(static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN), badToken)
          )
          .hasValue()
  );
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::ClientSetup}, {}, {}))
                  ))
                  .hasValue());

  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value());
  // Only the token that actually verified pools; the corrupted one is dropped.
  EXPECT_EQ(result.value()->size(), 1u);
}

TEST(AuthTest, AuthenticateSetupPoolsAllVerifiedTokensRegardlessOfWhichGrantsClientSetup) {
  AuthTokenVerifier verifier(makeConfig());
  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::ClientSetup}, {}, {}))
                  ))
                  .hasValue());
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::Subscribe}, {}, {}))
                  ))
                  .hasValue());

  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value());
  ASSERT_EQ(result.value()->size(), 2u);
  EXPECT_TRUE(
      allowsAny(*result.value(), Action::Subscribe, FullTrackName{TrackNamespace{}, "video"})
  );
}

TEST(AuthTest, AuthenticateSetupRejectsWhenNoTokenGrantsClientSetup) {
  AuthTokenVerifier verifier(makeConfig());
  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::Subscribe}, {}, {}))
                  ))
                  .hasValue());

  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::Forbidden);
}

// Regression: a corrupted setup token must not eclipse a sibling token that
// verified fine but simply didn't grant ClientSetup -- the latter makes
// Forbidden the correct error, not the former's BadSignature.
TEST(AuthTest, AuthenticateSetupPrefersForbiddenOverBadSignature) {
  AuthTokenVerifier verifier(makeConfig());
  auto badToken = makeToken(makeGrants({Action::ClientSetup}, {}, {}));
  badToken.tokenValue.back() ^= 0x01; // corrupt signature

  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(
      params
          .insertParam(
              Parameter(static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN), badToken)
          )
          .hasValue()
  );
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              makeToken(makeGrants({Action::Subscribe}, {}, {})) // verifies, but not ClientSetup
          ))
          .hasValue()
  );

  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::Forbidden);
}

TEST(AuthTest, AuthenticateSetupSurfacesMostSpecificErrorWhenNothingGrantsClientSetup) {
  AuthTokenVerifier verifier(makeConfig());
  auto badToken = makeToken(makeGrants({Action::ClientSetup}, {}, {}));
  badToken.tokenValue.back() ^= 0x01; // corrupt signature

  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(
      params
          .insertParam(
              Parameter(static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN), badToken)
          )
          .hasValue()
  );

  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::BadSignature);
}

// Regression: require_setup_token=false must never fail the connection over
// the setup token, even when one is presented and doesn't grant ClientSetup.
TEST(AuthTest, AuthenticateSetupNotRequiredPoolsGrantsWithoutClientSetup) {
  auto config = makeConfig();
  config.requireSetupToken = false;
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              makeToken(makeGrants({Action::Subscribe}, {}, {})) // verifies, but not ClientSetup
          ))
          .hasValue()
  );

  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value());
  ASSERT_EQ(result.value()->size(), 1u);
  EXPECT_TRUE(
      allowsAny(*result.value(), Action::Subscribe, FullTrackName{TrackNamespace{}, "video"})
  );
}

// Regression: same as above, but the only presented token fails to verify
// outright -- connecting still must not fail, just with no pooled grants.
TEST(AuthTest, AuthenticateSetupNotRequiredConnectsDespiteFailedToken) {
  auto config = makeConfig();
  config.requireSetupToken = false;
  AuthTokenVerifier verifier(config);

  auto badToken = makeToken(makeGrants({Action::ClientSetup}, {}, {}));
  badToken.tokenValue.back() ^= 0x01; // corrupt signature

  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(
      params
          .insertParam(
              Parameter(static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN), badToken)
          )
          .hasValue()
  );

  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasValue());
  ASSERT_TRUE(result.value());
  EXPECT_TRUE(result.value()->empty());
}

// --- max_tokens_per_message: caps per-message verification cost ---

// Regression: a message over the cap is rejected outright, not truncated to
// the first N tokens -- a covering token past the cap must not silently lose
// to a non-covering one that happened to arrive first.
TEST(AuthTest, AuthorizeRejectsRequestTokensBeyondMaxTokensPerMessage) {
  TrackNamespace ns{{"live"}};
  auto config = makeConfig();
  config.maxTokensPerMessage = 1;
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::SUBSCRIBE);
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::Publish}, {}, {})) // 1st token: wrong action
                  ))
                  .hasValue());
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              makeToken(makeGrants({Action::Subscribe}, {}, {})) // 2nd token: would grant it
          ))
          .hasValue()
  );
  std::vector<Grants> sessionGrants; // doesn't cover the action either

  // 2 tokens > cap of 1: the whole message is rejected, regardless of what
  // either token would have granted.
  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::TooManyTokens);
}

// Regression: disabled allow_request_token_override must not exempt a
// message from the cap -- the cap is checked before request tokens are
// considered at all, so an anonymous_claim that would otherwise permit the
// action can't rescue an over-cap message.
TEST(AuthTest, AuthorizeEnforcesTokenCapWhenOverrideDisabled) {
  TrackNamespace ns{{"live"}};
  auto config = makeConfig();
  config.allowRequestTokenOverride = false;
  config.maxTokensPerMessage = 1;
  config.anonymousClaim = {makeAnonymousConfigScope({Action::Subscribe})};
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::SUBSCRIBE);
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::Publish}, {}, {}))
                  ))
                  .hasValue());
  ASSERT_TRUE(params
                  .insertParam(Parameter(
                      static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
                      makeToken(makeGrants({Action::Subscribe}, {}, {}))
                  ))
                  .hasValue());
  std::vector<Grants> sessionGrants;

  auto result = authorize(verifier, Action::Subscribe, params, ns, sessionGrants, "video");
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::TooManyTokens);
}

TEST(AuthTest, AuthenticateSetupRejectsSetupTokensBeyondMaxTokensPerMessage) {
  auto config = makeConfig();
  config.maxTokensPerMessage = 1;
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::CLIENT_SETUP);
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              makeToken(makeGrants({Action::Subscribe}, {}, {})) // 1st token: not ClientSetup
          ))
          .hasValue()
  );
  ASSERT_TRUE(
      params
          .insertParam(Parameter(
              static_cast<uint64_t>(TrackRequestParamKey::AUTHORIZATION_TOKEN),
              makeToken(makeGrants({Action::ClientSetup}, {}, {})) // 2nd token: would grant it
          ))
          .hasValue()
  );

  // 2 tokens > cap of 1: the whole message is rejected, regardless of what
  // either token would have granted.
  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::TooManyTokens);
}

// --- Anonymous claim: a static, config-driven floor ---

TEST(AuthTest, AuthorizeAnonymousClaimCoversWhatNeitherSessionNorRequestTokenCover) {
  TrackNamespace ns{{"live"}};
  auto config = makeConfig();
  config.anonymousClaim = {makeAnonymousConfigScope({Action::Fetch})};
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::FETCH);                                        // no request token
  std::vector<Grants> sessionGrants{makeGrants({Action::Subscribe}, {}, {})}; // doesn't cover Fetch

  auto result = authorize(verifier, Action::Fetch, params, ns, sessionGrants, "video");
  EXPECT_TRUE(result.hasValue());
}

TEST(AuthTest, AuthorizeAnonymousClaimDoesNotCoverActionsOutsideItsScope) {
  TrackNamespace ns{{"live"}};
  auto config = makeConfig();
  config.anonymousClaim = {makeAnonymousConfigScope({Action::Fetch})};
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::PUBLISH); // no request token
  std::vector<Grants> sessionGrants;     // empty

  auto result = authorize(verifier, Action::Publish, params, ns, sessionGrants, "video");
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::Forbidden);
}

// The anonymous claim never satisfies the ClientSetup gate, even if
// (hypothetically, bypassing config validation) it were configured to grant
// it -- authenticateSetup() never consults allowsAnonymous() at all.
TEST(AuthTest, AuthenticateSetupAnonymousClaimNeverSatisfiesClientSetupGate) {
  auto config = makeConfig();
  config.anonymousClaim = {makeAnonymousConfigScope({Action::ClientSetup})};
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::CLIENT_SETUP); // no setup token at all
  auto result = authenticateSetup(verifier, params);
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::Missing);
}

TEST(AuthTest, AuthorizeAnonymousClaimNamespaceMatchRestrictsToConfiguredPrefix) {
  auto config = makeConfig();
  config.anonymousClaim = {config::AuthConfig::AnonymousScope{
      .actions = {Action::Fetch},
      .namespaceSegments = std::vector<std::string>{"live"},
      .namespaceMatchMode = MatchRuleType::Prefix,
  }};
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::FETCH); // no request token
  std::vector<Grants> sessionGrants;   // empty

  auto liveResult = authorize(
      verifier,
      Action::Fetch,
      params,
      TrackNamespace{{"live", "event1"}},
      sessionGrants,
      "video"
  );
  EXPECT_TRUE(liveResult.hasValue());

  auto otherResult =
      authorize(verifier, Action::Fetch, params, TrackNamespace{{"vod"}}, sessionGrants, "video");
  ASSERT_TRUE(otherResult.hasError());
  EXPECT_EQ(otherResult.error(), AuthError::Forbidden);
}

// Suffix and contains compare whole segments, even when a segment's bytes end in a length field
// and the configured segment.
TEST(AuthTest, AuthorizeAnonymousClaimSuffixAndContainsMatchWholeSegments) {
  for (auto mode : {MatchRuleType::Suffix, MatchRuleType::Contains}) {
    auto config = makeConfig();
    config.anonymousClaim = {config::AuthConfig::AnonymousScope{
        .actions = {Action::Fetch},
        .namespaceSegments = std::vector<std::string>{"live"},
        .namespaceMatchMode = mode,
    }};
    AuthTokenVerifier verifier(config);
    Parameters params(FrameType::FETCH);
    std::vector<Grants> sessionGrants;
    auto allowed = [&](std::vector<std::string> ns) {
      return authorize(
                 verifier,
                 Action::Fetch,
                 params,
                 TrackNamespace(std::move(ns)),
                 sessionGrants,
                 "video"
      )
          .hasValue();
    };
    EXPECT_TRUE(allowed({"event1", "live"}));
    EXPECT_EQ(allowed({"a", "live", "b"}), mode == MatchRuleType::Contains);
    // One segment whose bytes end in the length field and bytes of "live".
    EXPECT_FALSE(allowed({std::string("x\0\0\0\4live", 9)}));
  }
}

// Regression: an explicitly-configured empty namespace segment list (e.g.
// `namespace_match: {exact: []}`) must restrict to the zero-segment
// namespace, not silently behave like "no namespace_match configured".
TEST(AuthTest, AuthorizeAnonymousClaimEmptyNamespaceListIsRestrictive) {
  auto config = makeConfig();
  config.anonymousClaim = {makeAnonymousConfigScope({Action::Fetch}, std::vector<std::string>{})};
  AuthTokenVerifier verifier(config);

  Parameters params(FrameType::FETCH); // no request token
  std::vector<Grants> sessionGrants;   // empty

  auto result =
      authorize(verifier, Action::Fetch, params, TrackNamespace{{"live"}}, sessionGrants, "video");
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error(), AuthError::Forbidden);
}

// ---- moqt-reval: which grants keep an action alive ----

namespace {
Grants revalGrants(std::chrono::seconds expiresIn, std::chrono::seconds every) {
  auto grants = makeGrants({Action::Subscribe}, {}, {});
  grants.expiresAt = std::chrono::system_clock::now() + expiresIn;
  grants.revalidateEvery = every;
  return grants;
}

Parameters noParams() {
  return Parameters(FrameType::SUBSCRIBE);
}
} // namespace

TEST(AuthTest, AuthorizeReportsRevalidationForAnExpiringRevalidatedGrant) {
  AuthTokenVerifier verifier(makeConfig());
  const auto grants =
      std::vector<Grants>{revalGrants(std::chrono::seconds(100), std::chrono::seconds(10))};
  auto decision =
      authorize(verifier, Action::Subscribe, noParams(), TrackNamespace{{"live"}}, grants, "v");
  ASSERT_TRUE(decision.hasValue());
  ASSERT_TRUE(decision.value().revalidation.has_value());
  EXPECT_EQ(decision.value().revalidation->interval, std::chrono::seconds(10));
  EXPECT_EQ(decision.value().revalidation->deadline, grants[0].expiresAt);
}

TEST(AuthTest, AuthorizeReportsNoRevalidationWhenAnyPermittingSourceDoesNotExpire) {
  AuthTokenVerifier verifier(makeConfig());
  // Asks for revalidation, but never expires, so there is nothing to revalidate against.
  auto plain = makeGrants({Action::Subscribe}, {}, {});
  plain.revalidateEvery = std::chrono::seconds(10);
  plain.expiresAt = std::chrono::system_clock::time_point::max();
  auto decision = authorize(
      verifier,
      Action::Subscribe,
      noParams(),
      TrackNamespace{{"live"}},
      std::vector<Grants>{revalGrants(std::chrono::seconds(100), std::chrono::seconds(10)), plain},
      "v"
  );
  ASSERT_TRUE(decision.hasValue());
  EXPECT_FALSE(decision.value().revalidation.has_value());

  // Revalidated grants that do not permit the action are irrelevant to it.
  auto other = revalGrants(std::chrono::seconds(100), std::chrono::seconds(10));
  other.scopes.clear();
  other.scopes.addScope(makeScope({Action::Fetch}));
  auto onlyOther = authorize(
      verifier,
      Action::Subscribe,
      noParams(),
      TrackNamespace{{"live"}},
      std::vector<Grants>{other, plain},
      "v"
  );
  ASSERT_TRUE(onlyOther.hasValue());
  EXPECT_FALSE(onlyOther.value().revalidation.has_value());
}

TEST(AuthTest, AuthorizeCombinesRevalidatedGrantsByLatestExpiryAndShortestInterval) {
  AuthTokenVerifier verifier(makeConfig());
  const auto a = revalGrants(std::chrono::seconds(100), std::chrono::seconds(10));
  const auto b = revalGrants(std::chrono::seconds(500), std::chrono::seconds(30));
  auto decision = authorize(
      verifier,
      Action::Subscribe,
      noParams(),
      TrackNamespace{{"live"}},
      std::vector<Grants>{a, b},
      "v"
  );
  ASSERT_TRUE(decision.hasValue());
  ASSERT_TRUE(decision.value().revalidation.has_value());
  EXPECT_EQ(decision.value().revalidation->deadline, b.expiresAt);
  EXPECT_EQ(decision.value().revalidation->interval, std::chrono::seconds(10));
}

TEST(AuthTest, AuthorizeWithoutRevalidationClaimIsUnchanged) {
  AuthTokenVerifier verifier(makeConfig());
  auto decision = authorize(
      verifier,
      Action::Subscribe,
      noParams(),
      TrackNamespace{{"live"}},
      std::vector<Grants>{makeGrants({Action::Subscribe}, {}, {})},
      "v"
  );
  ASSERT_TRUE(decision.hasValue());
  EXPECT_FALSE(decision.value().revalidation.has_value());
}

// ---- C4M tokens through catapult: the relay's configuration of the verifier ----

namespace {

constexpr std::string_view kFarExp = "041af4865700"; // exp: 4102444800

folly::Expected<Grants, AuthError> verifyRaw(const AuthToken& token, config::AuthConfig config) {
  return AuthTokenVerifier(std::move(config)).verify(token);
}

folly::Expected<Grants, AuthError> verifyRaw(const AuthToken& token) {
  return verifyRaw(token, makeConfig());
}
} // namespace

TEST(AuthTest, HmacKeyIsTheDerivationEarlierReleasesUsed) {
  // Tokens minted by an older moqx-issuer from the same secret must keep verifying. The key is
  // what deriveHmacKey("secret") in src/auth/HmacKey.cpp returned at 39de2187, before the move to
  // catapult: HKDF-SHA256, salt "moqx-catapult-v1", info "moqx-catapult-hmac-token-verify".
  const auto earlier =
      folly::unhexlify("393ffbbd5b19f8f17e8655d6b0a7bd1bea75b6d59fba9fd4593477cb7e3c336d");
  const catapult::HmacSha256Algorithm before(std::vector<uint8_t>(earlier.begin(), earlier.end()));
  const std::vector<uint8_t> input{'c', '4', 'm'};
  EXPECT_EQ(hmacKey("secret")->sign(input), before.sign(input));
}

TEST(AuthTest, Es256KeyFilesRequireTheExpectedKeyKind) {
  const auto dir = std::string(TEST_C4M_KEY_DIR);
  EXPECT_THROW(loadEs256PublicKey(dir + "/c4m_es256_private.pem"), std::invalid_argument);
  EXPECT_THROW(loadEs256PrivateKey(dir + "/c4m_es256_public.pem"), std::invalid_argument);
  EXPECT_THROW(loadEs256PublicKey(dir + "/missing-public-key.pem"), std::runtime_error);
  EXPECT_THROW(loadEs256PublicKey(dir + "/test_cert.pem"), std::exception);
  EXPECT_NO_THROW(loadEs256PublicKey(dir + "/c4m_es256_public.pem"));
  EXPECT_NO_THROW(loadEs256PrivateKey(dir + "/c4m_es256_private.pem"));
}

TEST(AuthTest, Es256KeyFilesRejectOtherEcCurves) {
  using config::test::TempFile;
  using testing::HasSubstr;
  using testing::ThrowsMessage;

  const auto pem = [](BIO* output) {
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output, &data);
    return std::string_view(data, static_cast<size_t>(size));
  };
  for (const auto* group : {"secp384r1", "secp256k1"}) {
    SCOPED_TRACE(group);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_EC_gen(group), EVP_PKEY_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> publicPem(BIO_new(BIO_s_mem()), BIO_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> privatePem(BIO_new(BIO_s_mem()), BIO_free);
    ASSERT_TRUE(key);
    ASSERT_TRUE(publicPem);
    ASSERT_TRUE(privatePem);
    ASSERT_EQ(PEM_write_bio_PUBKEY(publicPem.get(), key.get()), 1);
    ASSERT_EQ(
        PEM_write_bio_PrivateKey(
            privatePem.get(),
            key.get(),
            nullptr,
            nullptr,
            0,
            nullptr,
            nullptr
        ),
        1
    );

    const TempFile publicKey(pem(publicPem.get()), ".pem");
    const TempFile privateKey(pem(privatePem.get()), ".pem");
    const auto loadPublic = [&] { loadEs256PublicKey(publicKey.path()); };
    const auto loadPrivate = [&] { loadEs256PrivateKey(privateKey.path()); };
    if (std::string_view(group) == "secp384r1") {
      // Catapult identifies P-384 as ES384. The ES256 loader rejects it.
      const auto wrongAlgorithm =
          ThrowsMessage<std::invalid_argument>(HasSubstr("ES256 requires a PEM P-256"));
      EXPECT_THAT(loadPublic, wrongAlgorithm);
      EXPECT_THAT(loadPrivate, wrongAlgorithm);
    } else {
      // Catapult decodes the PEM and rejects the unsupported EC group.
      const auto unsupportedCurve =
          ThrowsMessage<std::runtime_error>(HasSubstr("unsupported EC curve"));
      EXPECT_THAT(loadPublic, unsupportedCurve);
      EXPECT_THAT(loadPrivate, unsupportedCurve);
    }
  }
}

TEST(AuthTest, VerifiesThePublishedEs256VectorBeforeCheckingItsClaims) {
  // draft-ietf-moq-c4m-02 Appendix A.3, token_es256: no kid, and long expired.
  const auto raw = folly::unhexlify("d28448a201261063434154a05849a401781868747470733a2f2f6175"
                                    "74682e6578616d706c652e636f6d0381781d68747470733a2f2f6d6f"
                                    "712d72656c61792e6578616d706c652e636f6d041a65554280051a65"
                                    "53f1005840ed8cf586f32ba410f2b3097642eb32255c8dc555e9e058"
                                    "c48084809df557887bc5ee4974a9ef5c4557c1557de799628b634caf"
                                    "aa1b74c936968e0c9c3a48f222");
  auto config = makeConfig();
  config.es256Keys = {
      {.id = "es-key", .publicKeyFile = std::string(TEST_C4M_KEY_DIR) + "/c4m_es256_public.pem"}
  };
  config.audiences = {"https://moq-relay.example.com"};
  AuthToken token{.tokenType = 77, .tokenValue = raw, .alias = AuthToken::DontRegister};
  auto expired = verifyRaw(token, config);
  ASSERT_TRUE(expired.hasError());
  EXPECT_EQ(expired.error(), AuthError::Expired); // the signature verified first

  token.tokenValue.back() ^= 1;
  auto tampered = verifyRaw(token, config);
  ASSERT_TRUE(tampered.hasError());
  EXPECT_EQ(tampered.error(), AuthError::BadSignature);
}

TEST(AuthTest, AcceptsTheEnvelopesOtherC4mIssuersProduce) {
  const auto claims = std::string("a1") + std::string(kFarExp);
  struct Case {
    const char* name;
    AuthToken token;
  };
  for (const auto& [name, token] : {
           Case{"no kid", makeRawCwt(claims)},
           Case{"kid as a byte string", makeRawCwt(claims, "a2010504426b31")},
           Case{"kid as a text string", makeRawCwt(claims, "a2010504626b31")},
           Case{"kid in the unprotected header", makeRawCwt(claims, "a10105", "a104426b31")},
           Case{"typ CAT", makeRawCwt(claims, "a201051063434154")},
           Case{"wrapped in the CWT tag", makeRawCwt(claims, "a10105", "a0", "d83dd1")},
           Case{"untagged", makeRawCwt(claims, "a10105", "a0", "")},
       }) {
    SCOPED_TRACE(name);
    EXPECT_TRUE(verifyRaw(token).hasValue());
  }
}

TEST(AuthTest, RejectsMisroutedOrMistypedEnvelopes) {
  const auto claims = std::string("a1") + std::string(kFarExp);
  // An unknown kid is never trial-verified against the other keys.
  auto unknownKid = verifyRaw(makeRawCwt(claims, "a2010504426b39"));
  ASSERT_TRUE(unknownKid.hasError());
  EXPECT_EQ(unknownKid.error(), AuthError::BadSignature);
  for (const auto& [name, token] : {
           std::pair{"typ other than CAT", makeRawCwt(claims, "a201051063585958")},
           std::pair{"Mac0 under the Sign1 tag", makeRawCwt(claims, "a10105", "a0", "d2")},
           std::pair{"CWT tag twice", makeRawCwt(claims, "a10105", "a0", "d83dd83dd1")},
           std::pair{"critical header", makeRawCwt(claims, "a20105028104")},
       }) {
    SCOPED_TRACE(name);
    auto rejected = verifyRaw(token);
    ASSERT_TRUE(rejected.hasError());
    EXPECT_EQ(rejected.error(), AuthError::Malformed);
  }
}

TEST(AuthTest, RejectsRestrictionsTheRelayDoesNotEnforce) {
  for (const auto* claim : {
           "19013401",       // catreplay 1: no usage store
           "19013402",       // catreplay 2: no usage store
           "19013701810102", // catnip: network restriction
           "190141a0",       // catdpop
           "190143a0",       // catr renewal
       }) {
    SCOPED_TRACE(claim);
    auto rejected = verifyRaw(makeRawCwt("a2" + std::string(kFarExp) + claim));
    ASSERT_TRUE(rejected.hasError());
    EXPECT_NE(rejected.error(), AuthError::Expired);
  }
  // Replay protection is reported as unsupported, not as the cti or exp it would also need.
  for (const auto& claims : {
           std::string("a1") + "19013401",                        // no exp, no cti
           std::string("a2") + std::string(kFarExp) + "19013401", // no cti
           std::string("a2") + "0743010203" + "19013402",         // cti, no exp
       }) {
    SCOPED_TRACE(claims);
    auto rejected = verifyRaw(makeRawCwt(claims));
    ASSERT_TRUE(rejected.hasError());
    EXPECT_EQ(rejected.error(), AuthError::UnsupportedClaim);
  }
  // catreplay 0 permits reuse, the same as leaving it out.
  EXPECT_TRUE(verifyRaw(makeRawCwt("a2" + std::string(kFarExp) + "19013400")).hasValue());
}

TEST(AuthTest, RejectsTextClaimKeysAndUnknownMoqtKeys) {
  for (const auto* claims : {
           "a2041af4865700636f72a0",                         // "or": a provisional composite label
           "a2041af48657003a00010000a200818181040100",       // moqt map key other than 0
           "a2041af48657003a00010000a10081828104816161",     // tstr namespace field
           "a2041af48657003a00010000a100818281048182034161", // contains is not a C4M match
       }) {
    SCOPED_TRACE(claims);
    EXPECT_TRUE(verifyRaw(makeRawCwt(claims)).hasError());
  }
}

TEST(AuthTest, ChecksTimeClaims) {
  auto expired = verifyRaw(makeRawCwt("a1041a6553f100"));
  ASSERT_TRUE(expired.hasError());
  EXPECT_EQ(expired.error(), AuthError::Expired);
  auto early = verifyRaw(makeRawCwt("a2" + std::string(kFarExp) + "051af4865600"));
  ASSERT_TRUE(early.hasError());
  EXPECT_EQ(early.error(), AuthError::NotYetValid);
  // No exp: the grants never expire.
  auto open = verifyRaw(makeRawCwt("a0"));
  ASSERT_TRUE(open.hasValue());
  EXPECT_EQ(open.value().expiresAt, std::chrono::system_clock::time_point::max());
}

TEST(AuthTest, RejectsExpiryDatesTheClockCannotHold) {
  // 10000000000 is in 2286, past the end of a nanosecond clock, on every platform.
  auto far = verifyRaw(makeRawCwt("a1041b00000002540be400"));
  ASSERT_TRUE(far.hasError());
  EXPECT_EQ(far.error(), AuthError::Malformed);
  // The same date beside a rejected claim (catdpop): it is not misreported as expired.
  auto farWithBadClaim = verifyRaw(makeRawCwt("a2041b00000002540be400190141a0"));
  ASSERT_TRUE(farWithBadClaim.hasError());
  EXPECT_EQ(farWithBadClaim.error(), AuthError::Malformed);
  auto farNotBefore = verifyRaw(makeRawCwt("a2" + std::string(kFarExp) + "051b00000002540be400"));
  ASSERT_TRUE(farNotBefore.hasError());
  EXPECT_EQ(farNotBefore.error(), AuthError::Malformed);
}

TEST(AuthTest, ChecksAudienceAndIssuerAgainstTheConfiguration) {
  const auto withAud = [](std::string_view aud) {
    return makeRawCwt("a2" + std::string(kFarExp) + std::string(aud));
  };
  // No configured audience: a token naming one cannot be honored.
  EXPECT_TRUE(verifyRaw(withAud("036772656c61792d61")).hasError());

  auto config = makeConfig();
  config.audiences = {"relay-a", "relay-b"};
  EXPECT_TRUE(verifyRaw(withAud("036772656c61792d61"), config).hasValue()); // "relay-a"
  EXPECT_TRUE(verifyRaw(withAud("03826578787878786772656c61792d62"), config).hasValue());
  auto other = verifyRaw(withAud("036772656c61792d63"), config); // "relay-c"
  ASSERT_TRUE(other.hasError());
  EXPECT_EQ(other.error(), AuthError::Forbidden);
  auto none = verifyRaw(makeRawCwt("a1" + std::string(kFarExp)), config);
  ASSERT_TRUE(none.hasError());
  EXPECT_EQ(none.error(), AuthError::Forbidden);

  config = makeConfig();
  config.issuers = {"issuer-1"};
  EXPECT_TRUE(verifyRaw(withAud("01686973737565722d31"), config).hasValue());
}

TEST(AuthTest, RevalidationIntervalMayBeAnyCborNumber) {
  const auto token = [](std::string_view value) {
    return makeRawCwt("a2" + std::string(kFarExp) + "3a00010001" + std::string(value));
  };
  // 300.0 at each float width, then 300.5, which counts as 300.
  for (const auto* value :
       {"19012c", "f95cb0", "fa43960000", "fb4072c00000000000", "fb4072c80000000000"}) {
    SCOPED_TRACE(value);
    auto grants = verifyRaw(token(value));
    ASSERT_TRUE(grants.hasValue());
    EXPECT_EQ(grants.value().revalidateEvery, std::chrono::seconds(300));
  }
  auto zero = verifyRaw(token("f90000"));
  ASSERT_TRUE(zero.hasValue());
  EXPECT_EQ(zero.value().revalidateEvery, std::chrono::seconds(0));
  // 4.5 is below the configured minimum (10 s by default) and two years above the cap.
  for (const auto* value : {"f94480", "1a03c26700"}) {
    SCOPED_TRACE(value);
    auto rejected = verifyRaw(token(value));
    ASSERT_TRUE(rejected.hasError());
    EXPECT_EQ(rejected.error(), AuthError::UnsupportedClaim);
  }
  // Negative, NaN, infinity and a simple value are not intervals.
  for (const auto* value : {"fbbff0000000000000", "f97e00", "f97c00", "20", "f5"}) {
    SCOPED_TRACE(value);
    EXPECT_TRUE(verifyRaw(token(value)).hasError());
  }
}

TEST(AuthTest, RejectsEveryTruncatedTokenAndOversizedOnes) {
  const auto token = makeRawCwt("a2" + std::string(kFarExp) + "3a00010000a10081818101");
  ASSERT_TRUE(verifyRaw(token).hasValue());
  for (size_t size = 1; size < token.tokenValue.size(); ++size) {
    SCOPED_TRACE(size);
    auto truncated = token;
    truncated.tokenValue.resize(size);
    EXPECT_TRUE(verifyRaw(truncated).hasError());
  }
  auto huge = token;
  huge.tokenValue = std::string(65537, '\0');
  auto rejected = verifyRaw(huge);
  ASSERT_TRUE(rejected.hasError());
  EXPECT_EQ(rejected.error(), AuthError::Malformed);
}

TEST(AuthTest, FinalNilPinsTheNamespaceLength) {
  Grants exact;
  exact.scopes.addScope(makeScope(
      {Action::Subscribe, Action::SubscribeNamespace},
      {MoqtBinaryMatch::exact("a"), MoqtBinaryMatch::prefix("b")},
      std::nullopt,
      true
  ));
  auto verified = AuthTokenVerifier(makeConfig()).verify(makeToken(exact));
  ASSERT_TRUE(verified.hasValue());
  const auto& grants = verified.value();
  EXPECT_TRUE(allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"a", "bee"}}, "t"}));
  EXPECT_FALSE(
      allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"a", "bee", "c"}}, "t"})
  );
  EXPECT_FALSE(allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"abee"}}, "t"}));
  // A prefix subscription reaches longer namespaces, so a pinned length never grants one.
  EXPECT_FALSE(allows(grants, Action::SubscribeNamespace, TrackNamespace{{"a", "b"}}));

  // Without the nil, longer namespaces are included.
  const auto open = makeGrants({Action::Subscribe}, {MoqtBinaryMatch::exact("a")});
  EXPECT_TRUE(allows(open, Action::Subscribe, FullTrackName{TrackNamespace{{"a", "child"}}, "t"}));
  EXPECT_FALSE(allows(open, Action::Subscribe, FullTrackName{TrackNamespace{{"ab"}}, "t"}));
}

TEST(AuthTest, MatchesBinaryFieldsAndTellsAnEmptyTrackFromNone) {
  const std::string field("a\0b", 3);
  const auto grants =
      makeGrants({Action::Subscribe}, {MoqtBinaryMatch::exact(field)}, MoqtBinaryMatch::exact(""));
  auto verified = AuthTokenVerifier(makeConfig()).verify(makeToken(grants));
  ASSERT_TRUE(verified.hasValue());
  EXPECT_TRUE(
      allows(verified.value(), Action::Subscribe, FullTrackName{TrackNamespace{{field}}, ""})
  );
  EXPECT_FALSE(allows(verified.value(), Action::Subscribe, TrackNamespace{{field}}));
  EXPECT_FALSE(allows(verified.value(), Action::Subscribe, FullTrackName{TrackNamespace{{"a"}}, ""})
  );
}

TEST(AuthTest, TrackActionsNeedATrack) {
  // catapult fails closed when a track action is checked without its track.
  const auto grants = makeGrants({Action::Subscribe, Action::Publish});
  EXPECT_FALSE(allows(grants, Action::Subscribe, TrackNamespace{{"live"}}));
  EXPECT_TRUE(allows(grants, Action::Subscribe, FullTrackName{TrackNamespace{{"live"}}, "v"}));
}

TEST(AuthTest, TrackRestrictedScopesGrantNoNamespaceActions) {
  // A namespace action reaches every track in the namespace, so a scope limited to some tracks
  // grants only the track actions. (draft-02 Appendix A.5 grants PUBLISH_NAMESPACE here.)
  const std::vector<Action> namespaceActions{
      Action::PublishNamespace,
      Action::SubscribeNamespace,
      Action::SubscribeTracks
  };
  std::vector<Action> actions = namespaceActions;
  actions.push_back(Action::Publish);
  const TrackNamespace ns{{"example.com", "alice"}};
  const auto restricted = makeGrants(
      actions,
      {MoqtBinaryMatch::exact("example.com"), MoqtBinaryMatch::exact("alice")},
      MoqtBinaryMatch::prefix("video-")
  );
  const auto unrestricted =
      makeGrants(actions, {MoqtBinaryMatch::exact("example.com"), MoqtBinaryMatch::exact("alice")});
  for (const auto action : namespaceActions) {
    SCOPED_TRACE(static_cast<int>(action));
    EXPECT_FALSE(allows(restricted, action, ns));
    EXPECT_TRUE(allows(unrestricted, action, ns));
  }
  EXPECT_TRUE(allows(restricted, Action::Publish, FullTrackName{ns, "video-hd"}));
  EXPECT_FALSE(allows(restricted, Action::Publish, FullTrackName{ns, "audio-main"}));
}

TEST(AuthTest, SetupScopesNeedOnlyTheAction) {
  // SETUP addresses no namespace, so a namespace restriction in its scope does not apply.
  const auto grants = makeGrants({Action::ClientSetup}, {MoqtBinaryMatch::exact("live")});
  EXPECT_TRUE(allows(grants, Action::ClientSetup, TrackNamespace{}));
}
