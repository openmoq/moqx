/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>

// CWT claim keys and COSE tags and labels shared by the token and proof codecs.
namespace openmoq::moqx::auth {

// CWT claim keys.
constexpr int64_t kClaimIss = 1;
constexpr int64_t kClaimSub = 2;
constexpr int64_t kClaimAud = 3;
constexpr int64_t kClaimExp = 4;
constexpr int64_t kClaimNbf = 5;
constexpr int64_t kClaimIat = 6;
constexpr int64_t kClaimCti = 7;
constexpr int64_t kClaimCnf = 8;
constexpr int64_t kClaimCatReplay = 308;
constexpr int64_t kClaimCatVersion = 310;
constexpr int64_t kClaimCatDpop = 321;

// cnf members: a full key, or its thumbprint as ckt or jkt.
constexpr int64_t kCnfCoseKey = 1;
constexpr int64_t kCnfCkt = 5;
constexpr int64_t kCnfJkt = 323;

// catdpop members.
constexpr int64_t kCatDpopWindow = 0;
constexpr int64_t kCatDpopJti = 1;

// COSE tags, header labels and algorithms.
constexpr uint64_t kTagMac0 = 17;
constexpr uint64_t kTagSign1 = 18;
constexpr uint64_t kTagCwt = 61;
constexpr int64_t kHeaderAlg = 1;
constexpr int64_t kHeaderCrit = 2;
constexpr int64_t kHeaderKid = 4;
constexpr int64_t kHeaderKccs = 14;
constexpr int64_t kHeaderType = 16;
constexpr int64_t kAlgHmac256 = 5;
constexpr int64_t kAlgEs256 = -7;
constexpr uint64_t kEnvelopeElements = 4; // protected, unprotected, payload, tag

// COSE_Key labels.
constexpr int64_t kKeyType = 1;
constexpr int64_t kKeyId = 2;
constexpr int64_t kKeyAlg = 3;
constexpr int64_t kKeyOps = 4;
constexpr int64_t kKeyOpVerify = 2;
constexpr int64_t kKeyCurve = -1;
constexpr int64_t kKeyX = -2;
constexpr int64_t kKeyY = -3;

} // namespace openmoq::moqx::auth
