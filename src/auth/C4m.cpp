/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "auth/C4m.h"

#include "auth/CborReader.h"

#include <catapult/crypto.hpp>
#include <catapult/error.hpp>
#include <openssl/ecdsa.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <unordered_set>

namespace openmoq::moqx::auth {
namespace {

constexpr size_t kMaxTokenBytes = 65536;
constexpr uint64_t kMaxAudiences = 16;
constexpr uint64_t kMaxScopes = 1024;
constexpr uint64_t kMaxNamespaceMatches = 32;
constexpr int64_t kMinActionId = 1;
constexpr int64_t kMaxActionId = 9;

// CWT claim keys.
constexpr int64_t kClaimIss = 1;
constexpr int64_t kClaimSub = 2;
constexpr int64_t kClaimAud = 3;
constexpr int64_t kClaimExp = 4;
constexpr int64_t kClaimNbf = 5;
constexpr int64_t kClaimIat = 6;
constexpr int64_t kClaimCti = 7;
constexpr int64_t kClaimCatReplay = 308;
constexpr int64_t kClaimCatVersion = 310;
constexpr uint64_t kSupportedCatVersion = 1;
constexpr int64_t kMoqtScopesKey = 0; // the only entry of the moqt claim map

// COSE tags, header labels and algorithms.
constexpr uint64_t kTagMac0 = 17;
constexpr uint64_t kTagSign1 = 18;
constexpr uint64_t kTagCwt = 61;
constexpr int64_t kHeaderAlg = 1;
constexpr int64_t kHeaderCrit = 2;
constexpr int64_t kHeaderKid = 4;
constexpr int64_t kHeaderType = 16;
constexpr int64_t kAlgHmac256 = 5;
constexpr int64_t kAlgEs256 = -7;
constexpr uint64_t kEnvelopeElements = 4; // protected, unprotected, payload, tag

constexpr size_t kMinHmacKeyBytes = 32;
constexpr size_t kMaxHmacKeyBytes = 64;
constexpr size_t kHmac256TagBytes = 32;
constexpr size_t kP256ScalarBytes = 32;
constexpr size_t kEs256SignatureBytes = 2 * kP256ScalarBytes; // R || S

constexpr size_t signatureBytes(int64_t algorithm) {
  return algorithm == kAlgHmac256 ? kHmac256TagBytes : kEs256SignatureBytes;
}

constexpr uint64_t coseTag(int64_t algorithm) {
  return algorithm == kAlgHmac256 ? kTagMac0 : kTagSign1;
}

[[noreturn]] void malformed() {
  throw C4mError(AuthError::Malformed, "malformed C4M token");
}

[[noreturn]] void unsupported() {
  throw C4mError(AuthError::UnsupportedClaim, "unsupported C4M restriction");
}

void require(bool condition) {
  if (!condition) {
    malformed();
  }
}

// Writes a CBOR data item head (RFC 8949 section 3): the major type, then the argument in its
// shortest big-endian form.
void appendHead(std::string& out, uint8_t major, uint64_t value) {
  const auto prefix = static_cast<uint8_t>(major << cbor::kMajorShift);
  if (value < cbor::kAddlInfoDirectMax) {
    out.push_back(static_cast<char>(prefix | value));
    return;
  }
  const unsigned width = value <= 0xff ? 1 : value <= 0xffff ? 2 : value <= 0xffffffff ? 4 : 8;
  const unsigned additional = width == 1   ? cbor::kAddlInfo1Byte
                              : width == 2 ? cbor::kAddlInfo2Byte
                              : width == 4 ? cbor::kAddlInfo4Byte
                                           : cbor::kAddlInfo8Byte;
  out.push_back(static_cast<char>(prefix | additional));
  for (unsigned i = width; i > 0; --i) {
    out.push_back(static_cast<char>(value >> ((i - 1) * 8)));
  }
}

void appendInt(std::string& out, int64_t value) {
  appendHead(
      out,
      value < 0 ? cbor::kMajorNegative : cbor::kMajorUnsigned,
      value < 0 ? static_cast<uint64_t>(-(value + 1)) : static_cast<uint64_t>(value)
  );
}

void appendBytes(std::string& out, std::string_view bytes, uint8_t major = cbor::kMajorByteString) {
  appendHead(out, major, bytes.size());
  out.append(bytes);
}

std::string cryptoInput(int64_t algorithm, std::string_view header, std::string_view payload) {
  // RFC 9052: Mac0 and Sign1 use different authenticated context strings.
  std::string out;
  appendHead(out, cbor::kMajorArray, 4); // context, protected, external_aad, payload
  appendBytes(out, algorithm == kAlgHmac256 ? "MAC0" : "Signature1", cbor::kMajorTextString);
  appendBytes(out, header);
  appendBytes(out, {}); // external_aad
  appendBytes(out, payload);
  return out;
}

std::span<const uint8_t> asBytes(std::string_view value) {
  return {reinterpret_cast<const uint8_t*>(value.data()), value.size()};
}

catapult::HmacSha256Algorithm hmacAlgorithm(std::span<const uint8_t> key) {
  if (key.size() < kMinHmacKeyBytes || key.size() > kMaxHmacKeyBytes) {
    throw std::invalid_argument("C4M HMAC-SHA256 requires 32 to 64 key bytes");
  }
  return catapult::HmacSha256Algorithm(std::vector<uint8_t>(key.begin(), key.end()));
}

std::vector<uint8_t> signatureToDer(std::string_view raw) {
  require(raw.size() == kEs256SignatureBytes);
  using BnPtr = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
  const auto* bytes = reinterpret_cast<const unsigned char*>(raw.data());
  BnPtr r(BN_bin2bn(bytes, kP256ScalarBytes, nullptr), BN_free);
  BnPtr s(BN_bin2bn(bytes + kP256ScalarBytes, kP256ScalarBytes, nullptr), BN_free);
  std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)> signature(ECDSA_SIG_new(), ECDSA_SIG_free);
  if (!r || !s || !signature || ECDSA_SIG_set0(signature.get(), r.get(), s.get()) != 1) {
    throw std::runtime_error("cannot construct ES256 signature");
  }
  r.release();
  s.release();
  const int length = i2d_ECDSA_SIG(signature.get(), nullptr);
  require(length > 0);
  std::vector<uint8_t> der(static_cast<size_t>(length));
  auto* output = der.data();
  require(i2d_ECDSA_SIG(signature.get(), &output) == length);
  return der;
}

std::vector<uint8_t> signatureToCose(std::span<const uint8_t> der) {
  const auto* input = der.data();
  std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)> signature(
      d2i_ECDSA_SIG(nullptr, &input, static_cast<long>(der.size())),
      ECDSA_SIG_free
  );
  require(signature && input == der.data() + der.size());
  const BIGNUM* r = nullptr;
  const BIGNUM* s = nullptr;
  ECDSA_SIG_get0(signature.get(), &r, &s);
  std::vector<uint8_t> raw(kEs256SignatureBytes);
  constexpr int width = kP256ScalarBytes;
  require(
      BN_bn2binpad(r, raw.data(), width) == width &&
      BN_bn2binpad(s, raw.data() + width, width) == width
  );
  return raw;
}

struct Envelope : C4mHeader {
  std::string_view protectedHeader;
  std::string_view payload;
  std::string_view tag;
};

void readHeaders(CborReader& reader, bool protectedMap, Envelope& envelope) {
  uint64_t count = 0;
  require(reader.readMapLen(count) && count <= reader.remaining() / 2);
  std::unordered_set<int64_t> seen;
  bool hasAlgorithm = false;
  for (uint64_t i = 0; i < count; ++i) {
    int64_t label = 0;
    require(reader.readInt(label) && seen.insert(label).second);
    if (label == kHeaderAlg) {
      int64_t algorithm = 0;
      require(
          protectedMap && reader.readInt(algorithm) &&
          (algorithm == kAlgHmac256 || algorithm == kAlgEs256)
      );
      envelope.algorithm = algorithm;
      hasAlgorithm = true;
    } else if (label == kHeaderCrit) {
      // No critical extensions are implemented in the bearer profile.
      unsupported();
    } else if (label == kHeaderKid) {
      std::string_view id;
      require(!envelope.keyId && reader.readByteString(id));
      envelope.keyId = std::string(id);
    } else if (label == kHeaderType) {
      std::string_view type;
      require(protectedMap && reader.readTextString(type) && type == "CAT");
    } else {
      require(reader.skip());
    }
  }
  require(!protectedMap || hasAlgorithm);
}

Envelope readEnvelope(std::string_view token) {
  require(!token.empty() && token.size() <= kMaxTokenBytes);
  CborReader reader(token);
  uint64_t tag = 0;
  require(reader.readTag(tag));
  if (tag == kTagCwt) { // Optional outer CWT tag (RFC 8392).
    require(reader.readTag(tag));
  }
  require(tag == kTagMac0 || tag == kTagSign1);
  uint64_t length = 0;
  Envelope envelope;
  require(
      reader.readArrayLen(length) && length == kEnvelopeElements &&
      reader.readByteString(envelope.protectedHeader)
  );
  CborReader header(envelope.protectedHeader);
  readHeaders(header, true, envelope);
  require(header.eof() && tag == coseTag(envelope.algorithm));
  readHeaders(reader, false, envelope);
  require(
      reader.readByteString(envelope.payload) && reader.readByteString(envelope.tag) &&
      envelope.tag.size() == signatureBytes(envelope.algorithm) && reader.eof()
  );
  return envelope;
}

uint64_t arrayLength(CborReader& reader, uint64_t min, uint64_t max) {
  uint64_t length = 0;
  require(
      reader.readArrayLen(length) && length >= min && length <= max && length <= reader.remaining()
  );
  return length;
}

MatchRule readMatch(CborReader& reader) {
  MatchRule match;
  if (reader.peekMajor() == cbor::kMajorArray) {
    (void)arrayLength(reader, 2, 2);
    uint64_t type = 0;
    require(reader.readUInt(type) && (type == 1 || type == 2));
    match.type = static_cast<MatchRule::Type>(type);
  }
  std::string_view value;
  require(reader.readByteString(value));
  match.value = std::string(value);
  return match;
}

Scope readScope(CborReader& reader) {
  const auto length = arrayLength(reader, 1, 3);
  Scope scope;
  const auto actions = arrayLength(reader, 1, kMaxTokenBytes);
  for (uint64_t i = 0; i < actions; ++i) {
    int64_t action = 0;
    require(reader.readInt(action));
    // Unrecognized actions never grant a known operation.
    if (action >= kMinActionId && action <= kMaxActionId) {
      scope.actions.push_back(static_cast<Action>(action));
    }
  }
  if (length >= 2) {
    const auto fields = arrayLength(reader, 1, kMaxNamespaceMatches + 1); // + null
    for (uint64_t i = 0; i < fields; ++i) {
      if (reader.readNull()) {
        require(i + 1 == fields);
        scope.exactNamespace = true;
      } else {
        require(scope.namespaceMatches.size() < kMaxNamespaceMatches);
        scope.namespaceMatches.push_back(readMatch(reader));
      }
    }
  }
  if (length == 3) {
    scope.trackMatches.push_back(readMatch(reader));
  }
  return scope;
}

std::vector<Scope> readMoqt(CborReader& reader) {
  uint64_t count = 0;
  require(reader.readMapLen(count) && count >= 1 && count <= reader.remaining() / 2);
  if (count != 1) {
    unsupported();
  }
  int64_t key = 0;
  require(reader.readInt(key));
  if (key != kMoqtScopesKey) {
    unsupported();
  }
  const auto length = arrayLength(reader, 1, kMaxScopes);
  std::vector<Scope> scopes;
  scopes.reserve(static_cast<size_t>(length));
  for (uint64_t i = 0; i < length; ++i) {
    scopes.push_back(readScope(reader));
  }
  return scopes;
}

std::chrono::system_clock::time_point readTime(CborReader& reader) {
  int64_t seconds = 0;
  require(reader.readInt(seconds));
  using Clock = std::chrono::system_clock;
  using Seconds = std::chrono::seconds;
  require(
      seconds >= std::chrono::duration_cast<Seconds>(Clock::duration::min()).count() &&
      seconds <= std::chrono::duration_cast<Seconds>(Clock::duration::max()).count()
  );
  return Clock::time_point(Seconds(seconds));
}

Grants readClaims(
    std::string_view payload,
    std::chrono::system_clock::time_point now,
    const ClaimPolicy& policy
) {
  CborReader reader(payload);
  uint64_t count = 0;
  require(reader.readMapLen(count) && count <= reader.remaining() / 2);
  std::unordered_set<int64_t> seen;
  Grants grants;
  std::optional<std::chrono::system_clock::time_point> notBefore;
  bool hasInformationalClaims = false;
  std::optional<DpopBinding> dpopBinding;
  std::chrono::seconds dpopWindow = kDefaultDpopWindow;
  bool dpopReplay = true; // catdpop jti absent: detect replay (the safer reading)
  bool hasCatDpop = false;
  bool hasCti = false;
  for (uint64_t i = 0; i < count; ++i) {
    int64_t key = 0;
    if (reader.peekMajor() == cbor::kMajorTextString) {
      unsupported(); // Includes the appendix's provisional composite claim labels.
    }
    require(reader.readInt(key) && seen.insert(key).second);
    if (key == kClaimExp) {
      grants.expiresAt = readTime(reader);
    } else if (key == kClaimNbf) {
      notBefore = readTime(reader);
    } else if (key == kC4mMoqtClaim) {
      grants.scopes = readMoqt(reader);
    } else if (key == kClaimCatReplay) {
      uint64_t value = 0;
      if (!reader.readUInt(value) || value > 1) {
        unsupported(); // catreplay 2 is implementation-defined; fail closed.
      }
      grants.replayProtected = value == 1;
    } else if (key == kC4mRevalidationClaim) {
      double value = 0;
      require(reader.readNumber(value) && value >= 0); // also refuses NaN
      if (value != 0) {
        // Shorter than the relay can honor, or revalidation disabled.
        if (policy.minRevalidation.count() <= 0 ||
            value < static_cast<double>(policy.minRevalidation.count()) ||
            value > static_cast<double>(kMaxRevalidationInterval.count())) {
          unsupported();
        }
        grants.revalidateEvery = std::chrono::seconds(static_cast<int64_t>(value));
      }
    } else if (key == 8) {
      uint64_t entries = 0;
      require(reader.readMapLen(entries) && entries == 1);
      int64_t method = 0;
      std::string_view thumbprint;
      require(reader.readInt(method) && reader.readByteString(thumbprint));
      require(thumbprint.size() == 32);
      if (method != 5 && method != 323) {
        unsupported(); // Only ckt (5) and jkt (323) confirmation methods.
      }
      dpopBinding = DpopBinding{
          method == 5 ? DpopBinding::Kind::Ckt : DpopBinding::Kind::Jkt,
          std::string(thumbprint)
      };
    } else if (key == 321) {
      uint64_t entries = 0;
      require(reader.readMapLen(entries) && entries <= 2);
      std::unordered_set<int64_t> dpopSeen;
      for (uint64_t j = 0; j < entries; ++j) {
        int64_t field = 0;
        uint64_t value = 0;
        require(reader.readInt(field) && dpopSeen.insert(field).second && reader.readUInt(value));
        if (field == 0) {
          require(value >= 1 && value <= 86400);
          dpopWindow = std::chrono::seconds(value);
        } else if (field == 1) {
          require(value <= 1);
          dpopReplay = value == 1;
        } else {
          unsupported();
        }
      }
      hasCatDpop = true;
    } else if (key == kClaimCatVersion) {
      uint64_t version = 0;
      require(reader.readUInt(version));
      if (version != kSupportedCatVersion) {
        unsupported();
      }
    } else if (key == kClaimIss) {
      std::string_view value;
      require(reader.readTextString(value));
      grants.issuer = std::string(value);
    } else if (key == kClaimAud) {
      // RFC 8392: aud is a single StringOrURI or an array of them.
      std::string_view value;
      if (reader.peekMajor() == cbor::kMajorTextString) {
        require(reader.readTextString(value));
        grants.audiences.emplace_back(value);
      } else {
        uint64_t n = 0;
        require(reader.readArrayLen(n) && n >= 1 && n <= kMaxAudiences && n <= reader.remaining());
        for (uint64_t j = 0; j < n; ++j) {
          require(reader.readTextString(value));
          grants.audiences.emplace_back(value);
        }
      }
    } else if (key == kClaimSub) {
      std::string_view value;
      require(reader.readTextString(value));
      hasInformationalClaims = true;
    } else if (key == kClaimIat) {
      (void)readTime(reader);
      hasInformationalClaims = true;
    } else if (key == kClaimCti) {
      std::string_view value;
      require(reader.readByteString(value));
      grants.cti = std::string(value);
      hasCti = true;
    } else {
      // In particular: cnf, catdpop, replay restrictions, and old moqt labels.
      // Skipping an unknown restriction can turn a scoped token into a broader grant.
      unsupported();
    }
  }
  require(reader.eof());
  if (grants.expiresAt <= now) {
    throw C4mError(AuthError::Expired, "expired C4M token");
  }
  if (notBefore && *notBefore > now) {
    throw C4mError(AuthError::NotYetValid, "C4M token not yet valid");
  }
  if (hasCatDpop && !dpopBinding) {
    unsupported(); // catdpop without cnf has no key to bind.
  }
  if (dpopBinding) {
    grants.dpop = DpopRequirement{*dpopBinding, dpopWindow, dpopReplay};
  }
  if (grants.replayProtected &&
      (!grants.cti.has_value() || grants.expiresAt == std::chrono::system_clock::time_point::max()
      )) {
    throw C4mError(AuthError::Malformed, "catreplay token requires cti and exp");
  }
  if (policy.audiences.empty()) {
    if (!grants.audiences.empty()) {
      unsupported(); // No local audience to compare against; do not ignore the restriction.
    }
  } else if (std::none_of(
                 grants.audiences.begin(),
                 grants.audiences.end(),
                 [&](const std::string& aud) {
                   return std::find(policy.audiences.begin(), policy.audiences.end(), aud) !=
                          policy.audiences.end();
                 }
             )) {
    throw C4mError(AuthError::Forbidden, "C4M token audience not accepted");
  }
  if (!policy.issuers.empty()) {
    if (!grants.issuer.has_value() ||
        std::find(policy.issuers.begin(), policy.issuers.end(), *grants.issuer) ==
            policy.issuers.end()) {
      throw C4mError(AuthError::Forbidden, "C4M token issuer not accepted");
    }
  } else if (grants.issuer.has_value()) {
    hasInformationalClaims = true;
  }
  // cti is required and enforced by catreplay 1; otherwise it is informational.
  if (hasCti && !grants.replayProtected) {
    hasInformationalClaims = true;
  }
  if (policy.strict && hasInformationalClaims) {
    unsupported();
  }
  return grants;
}

void appendMatch(std::string& out, const MatchRule& match) {
  if (match.type == MatchRule::Type::Prefix || match.type == MatchRule::Type::Suffix) {
    appendHead(out, cbor::kMajorArray, 2);
    appendHead(out, cbor::kMajorUnsigned, static_cast<uint64_t>(match.type));
  } else if (match.type != MatchRule::Type::Exact) {
    throw std::invalid_argument("C4M supports only exact, prefix, and suffix matches");
  }
  appendBytes(out, match.value);
}

std::string encodeClaims(const Grants& grants) {
  const bool expires = grants.expiresAt != std::chrono::system_clock::time_point::max();
  std::string out;
  appendHead(
      out,
      cbor::kMajorMap,
      static_cast<unsigned>(expires) + static_cast<unsigned>(!grants.scopes.empty()) +
          static_cast<unsigned>(grants.issuer.has_value()) +
          static_cast<unsigned>(!grants.audiences.empty()) +
          static_cast<unsigned>(grants.revalidateEvery.count() > 0) +
          static_cast<unsigned>(grants.cti.has_value()) +
          static_cast<unsigned>(grants.replayProtected) +
          2 * static_cast<unsigned>(grants.dpop.has_value())
  );
  if (grants.dpop) {
    appendInt(out, 8);
    appendHead(out, 5, 1);
    appendInt(out, grants.dpop->binding.kind == DpopBinding::Kind::Ckt ? 5 : 323);
    appendBytes(out, grants.dpop->binding.thumbprint);
    appendInt(out, 321);
    appendHead(out, 5, 2);
    appendInt(out, 0);
    appendInt(out, grants.dpop->window.count());
    appendInt(out, 1);
    appendInt(out, grants.dpop->detectReplay ? 1 : 0);
  }
  if (grants.revalidateEvery.count() > 0) {
    appendInt(out, kC4mRevalidationClaim);
    appendInt(out, grants.revalidateEvery.count());
  }
  if (grants.cti) {
    appendInt(out, 7);
    appendHead(out, 2, grants.cti->size());
    out += *grants.cti;
  }
  if (grants.replayProtected) {
    if (!grants.cti || grants.cti->empty() ||
        grants.expiresAt == std::chrono::system_clock::time_point::max()) {
      throw std::invalid_argument("catreplay requires cti and an expiry");
    }
    appendInt(out, 308);
    appendInt(out, 1);
  }
  if (grants.issuer) {
    appendInt(out, kClaimIss);
    appendHead(out, cbor::kMajorTextString, grants.issuer->size());
    out += *grants.issuer;
  }
  if (!grants.audiences.empty()) {
    if (grants.audiences.size() > kMaxAudiences) {
      throw std::invalid_argument("too many C4M audiences");
    }
    appendInt(out, kClaimAud);
    appendHead(out, cbor::kMajorArray, grants.audiences.size());
    for (const auto& aud : grants.audiences) {
      appendHead(out, cbor::kMajorTextString, aud.size());
      out += aud;
    }
  }
  if (expires) {
    appendInt(out, kClaimExp);
    appendInt(
        out,
        std::chrono::duration_cast<std::chrono::seconds>(grants.expiresAt.time_since_epoch())
            .count()
    );
  }
  if (grants.scopes.empty()) {
    return out; // No moqt claim conveys no grants.
  }
  if (grants.scopes.size() > kMaxScopes) {
    throw std::invalid_argument("too many C4M scopes");
  }
  appendInt(out, kC4mMoqtClaim);
  appendHead(out, cbor::kMajorMap, 1);
  appendInt(out, kMoqtScopesKey);
  appendHead(out, cbor::kMajorArray, grants.scopes.size());
  for (const auto& scope : grants.scopes) {
    const bool hasNamespace = !scope.namespaceMatches.empty() || scope.exactNamespace;
    if (scope.actions.empty() || scope.namespaceMatches.size() > kMaxNamespaceMatches ||
        scope.trackMatches.size() > 1 || (!scope.trackMatches.empty() && !hasNamespace)) {
      throw std::invalid_argument("scope cannot be represented by the C4M CDDL");
    }
    appendHead(out, cbor::kMajorArray, !scope.trackMatches.empty() ? 3 : hasNamespace ? 2 : 1);
    appendHead(out, cbor::kMajorArray, scope.actions.size());
    for (auto action : scope.actions) {
      const auto id = static_cast<int64_t>(action);
      if (id < kMinActionId || id > kMaxActionId) {
        throw std::invalid_argument("unknown C4M action");
      }
      appendInt(out, id);
    }
    if (hasNamespace) {
      appendHead(
          out,
          cbor::kMajorArray,
          scope.namespaceMatches.size() + static_cast<unsigned>(scope.exactNamespace)
      );
      for (const auto& match : scope.namespaceMatches) {
        appendMatch(out, match);
      }
      if (scope.exactNamespace) {
        out.push_back(cbor::kNull);
      }
    }
    if (!scope.trackMatches.empty()) {
      appendMatch(out, scope.trackMatches.front());
    }
  }
  return out;
}

bool matches(std::string_view actual, const MatchRule& rule) {
  switch (rule.type) {
  case MatchRule::Type::Exact:
    return actual == rule.value;
  case MatchRule::Type::Prefix:
    return actual.starts_with(rule.value);
  case MatchRule::Type::Suffix:
    return actual.ends_with(rule.value);
  case MatchRule::Type::Contains:
    return false;
  }
  return false;
}

} // namespace

C4mHeader c4mHeader(std::string_view token) {
  auto envelope = readEnvelope(token);
  return C4mHeader{.algorithm = envelope.algorithm, .keyId = std::move(envelope.keyId)};
}

std::optional<std::string> c4mKeyId(std::string_view token) {
  return c4mHeader(token).keyId;
}

Grants verifyC4mToken(
    std::string_view token,
    const catapult::CryptographicAlgorithm& algorithm,
    std::chrono::system_clock::time_point now,
    const ClaimPolicy& policy
) {
  const auto envelope = readEnvelope(token);
  if (envelope.algorithm != algorithm.algorithmId()) {
    throw C4mError(AuthError::BadSignature, "C4M key algorithm does not match protected alg");
  }
  const auto input = cryptoInput(envelope.algorithm, envelope.protectedHeader, envelope.payload);
  bool verified = false;
  try {
    if (envelope.algorithm == kAlgEs256) {
      const auto signature = signatureToDer(envelope.tag);
      verified = algorithm.verify(asBytes(input), signature);
    } else {
      verified = algorithm.verify(asBytes(input), asBytes(envelope.tag));
    }
  } catch (const catapult::CatError&) {
    throw C4mError(AuthError::BadSignature, "invalid C4M signature/MAC");
  }
  if (!verified) {
    throw C4mError(AuthError::BadSignature, "invalid C4M signature/MAC");
  }
  return readClaims(envelope.payload, now, policy);
}

Grants verifyC4mToken(
    std::string_view token,
    std::span<const uint8_t> key,
    std::chrono::system_clock::time_point now,
    const ClaimPolicy& policy
) {
  const auto algorithm = hmacAlgorithm(key);
  return verifyC4mToken(token, algorithm, now, policy);
}

std::string signC4mToken(
    std::string_view keyId,
    const catapult::CryptographicAlgorithm& algorithm,
    const Grants& grants
) {
  const auto algorithmId = algorithm.algorithmId();
  if (algorithmId != kAlgHmac256 && algorithmId != kAlgEs256) {
    throw std::invalid_argument("unsupported C4M signing algorithm");
  }
  std::string header;
  appendHead(header, cbor::kMajorMap, keyId.empty() ? 2 : 3);
  appendInt(header, kHeaderAlg);
  appendInt(header, algorithmId);
  if (!keyId.empty()) {
    appendInt(header, kHeaderKid);
    appendBytes(header, keyId);
  }
  appendInt(header, kHeaderType);
  appendBytes(header, "CAT", cbor::kMajorTextString);
  const auto payload = encodeClaims(grants);
  const auto input = cryptoInput(algorithmId, header, payload);
  auto signature = algorithm.sign(asBytes(input));
  if (algorithmId == kAlgEs256) {
    // Catapult v1.0.0 uses DER internally; COSE ES256 requires fixed-width R || S.
    signature = signatureToCose(signature);
  }
  require(signature.size() == signatureBytes(algorithmId));
  std::string token;
  appendHead(token, cbor::kMajorTag, coseTag(algorithmId));
  appendHead(token, cbor::kMajorArray, kEnvelopeElements);
  appendBytes(token, header);
  token.push_back(cbor::kEmptyMap); // no unprotected headers
  appendBytes(token, payload);
  appendBytes(
      token,
      std::string_view(reinterpret_cast<const char*>(signature.data()), signature.size())
  );
  if (token.size() > kMaxTokenBytes) {
    throw std::invalid_argument("C4M token exceeds 64 KiB");
  }
  return token;
}

std::string
signC4mToken(std::string_view keyId, std::span<const uint8_t> key, const Grants& grants) {
  const auto algorithm = hmacAlgorithm(key);
  return signC4mToken(keyId, algorithm, grants);
}

bool matchesC4mScope(
    const Scope& scope,
    Action action,
    std::span<const std::string> trackNamespace,
    std::optional<std::string_view> trackName
) {
  if (std::find(scope.actions.begin(), scope.actions.end(), action) == scope.actions.end() ||
      trackNamespace.size() < scope.namespaceMatches.size() ||
      (scope.exactNamespace && trackNamespace.size() != scope.namespaceMatches.size())) {
    return false;
  }
  for (size_t i = 0; i < scope.namespaceMatches.size(); ++i) {
    if (!matches(trackNamespace[i], scope.namespaceMatches[i])) {
      return false;
    }
  }
  if (scope.trackMatches.empty()) {
    return true;
  }
  return scope.trackMatches.size() == 1 && trackName &&
         matches(*trackName, scope.trackMatches.front());
}

} // namespace openmoq::moqx::auth
