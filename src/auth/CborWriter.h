/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "auth/CborReader.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace openmoq::moqx::auth::cbor {

// Writes a data item head (RFC 8949): the major type, then the argument in its shortest
// big-endian form.
inline void appendHead(std::string& out, uint8_t major, uint64_t value) {
  const auto prefix = static_cast<uint8_t>(major << kMajorShift);
  if (value < kAddlInfoDirectMax) {
    out.push_back(static_cast<char>(prefix | value));
    return;
  }
  const unsigned width = value <= 0xff ? 1 : value <= 0xffff ? 2 : value <= 0xffffffff ? 4 : 8;
  const unsigned additional = width == 1   ? kAddlInfo1Byte
                              : width == 2 ? kAddlInfo2Byte
                              : width == 4 ? kAddlInfo4Byte
                                           : kAddlInfo8Byte;
  out.push_back(static_cast<char>(prefix | additional));
  for (unsigned i = width; i > 0; --i) {
    out.push_back(static_cast<char>(value >> ((i - 1) * 8)));
  }
}

inline void appendInt(std::string& out, int64_t value) {
  appendHead(
      out,
      value < 0 ? kMajorNegative : kMajorUnsigned,
      value < 0 ? static_cast<uint64_t>(-(value + 1)) : static_cast<uint64_t>(value)
  );
}

// A byte string, or with kMajorTextString a text string.
inline void
appendBytes(std::string& out, std::string_view bytes, uint8_t major = kMajorByteString) {
  appendHead(out, major, bytes.size());
  out.append(bytes);
}

} // namespace openmoq::moqx::auth::cbor
