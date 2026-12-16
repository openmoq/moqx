/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <moxygen/MoQConsumers.h>
#include <moxygen/Publisher.h>

namespace openmoq::moqx {

// Tracks multi-part object byte delivery so objectPayload() can return the
// correct ObjectPublishStatus without depending on finSubgroup.
//
// Usage:
//   Call beginObject(length) from beginObject().
//   Call consume(payload) from objectPayload() before moving the payload;
//   the returned status is the value to return to the caller.
struct ObjectPayloadByteTracker {
  void beginObject(uint64_t length, const moxygen::Payload& initialPayload = nullptr) {
    beginObjectBytes(length, initialPayload ? initialPayload->computeChainDataLength() : 0);
  }

  moxygen::ObjectPublishStatus consume(const moxygen::Payload& payload) {
    return consumeBytes(payload ? payload->computeChainDataLength() : 0);
  }

  // For a caller that already has the payload length.
  void beginObjectBytes(uint64_t length, uint64_t initialLength) {
    remaining_ = length - std::min(length, initialLength);
  }

  moxygen::ObjectPublishStatus consumeBytes(uint64_t length) {
    remaining_ -= std::min(remaining_, length);
    return remaining_ == 0 ? moxygen::ObjectPublishStatus::DONE
                           : moxygen::ObjectPublishStatus::IN_PROGRESS;
  }

private:
  uint64_t remaining_{0};
};

} // namespace openmoq::moqx
