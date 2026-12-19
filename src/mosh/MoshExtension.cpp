/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/MoshExtension.h"

#include <moxygen/MoQSession.h>
#include <moxygen/MoQVersions.h>

#include <algorithm>

using namespace moxygen;

namespace openmoq::moqx::mosh {

namespace {

constexpr uint64_t kMinMoshDraft = 22;

bool moshApplies(uint64_t version) {
  return getDraftMajorVersion(version) >= kMinMoshDraft;
}

size_t countParams(const SetupParameters& params, uint64_t key) {
  return std::count_if(params.begin(), params.end(), [key](const Parameter& param) {
    return param.key == key;
  });
}

} // namespace

std::vector<SetupParameter> MoshExtension::getSetupOptions(uint64_t version) const {
  if (!moshApplies(version)) {
    return {};
  }
  return {SetupParameter(kNodeIdOption, encodeNodeIdOption(self_))};
}

folly::Expected<MessageParameterExtensions, SessionCloseErrorCode> MoshExtension::negotiate(
    uint64_t version,
    const SetupParameters& localParams,
    const SetupParameters& peerParams
) const {
  if (!moshApplies(version)) {
    return MessageParameterExtensions{};
  }
  if (countParams(peerParams, kNodeIdOption) > 1) {
    return folly::makeUnexpected(SessionCloseErrorCode::PROTOCOL_VIOLATION);
  }
  const auto* peerOption = peerParams.getFirstParam(kNodeIdOption);
  if (!localParams.hasParam(kNodeIdOption) || !peerOption) {
    return MessageParameterExtensions{};
  }
  auto peer = decodeNodeIdOption(peerOption->asString);
  if (!peer || peer->nodeId == self_.nodeId) {
    return folly::makeUnexpected(SessionCloseErrorCode::PROTOCOL_VIOLATION);
  }
  MessageParameterExtensions rules;
  rules.emplace(
      kSourceParam,
      MessageParameterExtension{
          .encoding = ParameterValueEncoding::LengthPrefixed,
          .allowedFrames = {FrameType::SUBSCRIBE, FrameType::FETCH, FrameType::TRACK_STATUS},
          .repeatable = false,
          .validate = [](uint64_t, const Parameter& param, ParameterDirection
                      ) { return decodeSourceParam(param.asString).has_value(); }
      }
  );
  return rules;
}

std::optional<NodeIdOption> MoshExtension::peerNodeId(const MoQSession& session) {
  if (session.getMessageParameterExtensions().count(kSourceParam) == 0) {
    return std::nullopt;
  }
  const auto& peerParams = session.getPeerSetupParams();
  const auto* option = peerParams ? peerParams->getFirstParam(kNodeIdOption) : nullptr;
  return option ? decodeNodeIdOption(option->asString) : std::nullopt;
}

} // namespace openmoq::moqx::mosh
