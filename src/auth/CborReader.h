/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace openmoq::moqx::auth {

// CBOR (RFC 8949 §3) initial-byte encoding. The high 3 bits select the major
// type; the low 5 bits ("additional information") either hold the argument
// directly (< 24) or name how many big-endian bytes follow (24..27 => 1/2/4/8).
namespace cbor {
constexpr unsigned kMajorShift = 5;
constexpr uint8_t kAddlInfoMask = 0x1f;

constexpr uint8_t kMajorUnsigned = 0;   // unsigned integer
constexpr uint8_t kMajorNegative = 1;   // negative integer
constexpr uint8_t kMajorByteString = 2; // byte string
constexpr uint8_t kMajorTextString = 3; // text string
constexpr uint8_t kMajorArray = 4;      // array
constexpr uint8_t kMajorMap = 5;        // map
constexpr uint8_t kMajorTag = 6;        // tag
constexpr uint8_t kMajorSimple = 7;     // simple value or float

constexpr uint8_t kAddlInfoDirectMax = 24; // additional info < this is the value itself
constexpr uint8_t kAddlInfo1Byte = 24;
constexpr uint8_t kAddlInfo2Byte = 25;
constexpr uint8_t kAddlInfo4Byte = 26;
constexpr uint8_t kAddlInfo8Byte = 27;

// Under kMajorSimple, these select the float widths.
constexpr uint8_t kAddlInfoHalf = kAddlInfo2Byte;
constexpr uint8_t kAddlInfoSingle = kAddlInfo4Byte;
constexpr uint8_t kAddlInfoDouble = kAddlInfo8Byte;

constexpr uint64_t kSimpleFalse = 20;
constexpr uint64_t kSimpleTrue = 21;
constexpr char kNull = '\xf6';
constexpr char kEmptyMap = '\xa0';
} // namespace cbor

// Minimal CBOR (RFC 8949) decoder used to parse CAT token claims.
// Internal to the auth subsystem.
class CborReader {
public:
  explicit CborReader(std::string_view data) : data_(data) {}

  bool eof() const { return pos_ == data_.size(); }
  size_t remaining() const { return data_.size() - pos_; }
  uint8_t peekMajor() const {
    return eof() ? 0xff : static_cast<uint8_t>(data_[pos_]) >> cbor::kMajorShift;
  }
  bool readNull() {
    if (eof() || static_cast<uint8_t>(data_[pos_]) != 0xf6) {
      return false;
    }
    ++pos_;
    return true;
  }
  bool readTag(uint64_t& tag) {
    uint8_t major = 0;
    return readType(major, tag) && major == cbor::kMajorTag;
  }
  bool readByteString(std::string_view& out) { return readString(cbor::kMajorByteString, out); }
  bool readTextString(std::string_view& out) { return readString(cbor::kMajorTextString, out); }

  bool readUInt(uint64_t& out) {
    uint8_t major = 0;
    uint64_t value = 0;
    if (!readType(major, value) || major != cbor::kMajorUnsigned) {
      return false;
    }
    out = value;
    return true;
  }

  bool readInt(int64_t& out) {
    uint8_t major = 0;
    uint64_t value = 0;
    if (!readType(major, value)) {
      return false;
    }
    if (major == cbor::kMajorUnsigned) {
      if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return false;
      }
      out = static_cast<int64_t>(value);
      return true;
    }
    if (major == cbor::kMajorNegative) {
      if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return false;
      }
      out = -1 - static_cast<int64_t>(value);
      return true;
    }
    return false;
  }

  // Reads an integer or a float of any width.
  bool readNumber(double& out) {
    if (pos_ >= data_.size()) {
      return false;
    }
    const auto addl = static_cast<unsigned char>(data_[pos_]) & cbor::kAddlInfoMask;
    uint8_t major = 0;
    uint64_t value = 0;
    if (!readType(major, value)) {
      return false;
    }
    if (major == cbor::kMajorUnsigned) {
      out = static_cast<double>(value);
      return true;
    }
    if (major == cbor::kMajorNegative) {
      out = -1.0 - static_cast<double>(value);
      return true;
    }
    if (major != cbor::kMajorSimple) {
      return false;
    }
    switch (addl) {
    case cbor::kAddlInfoHalf:
      out = decodeHalf(static_cast<uint16_t>(value));
      return true;
    case cbor::kAddlInfoSingle:
      out = std::bit_cast<float>(static_cast<uint32_t>(value));
      return true;
    case cbor::kAddlInfoDouble:
      out = std::bit_cast<double>(value);
      return true;
    default:
      return false;
    }
  }

  bool readBool(bool& out) {
    uint8_t major = 0;
    uint64_t value = 0;
    if (!readType(major, value) || major != cbor::kMajorSimple ||
        (value != cbor::kSimpleFalse && value != cbor::kSimpleTrue)) {
      return false;
    }
    out = value == cbor::kSimpleTrue;
    return true;
  }

  bool readBytes(std::string_view& out) {
    uint8_t major = 0;
    uint64_t len = 0;
    if (!readType(major, len) ||
        (major != cbor::kMajorByteString && major != cbor::kMajorTextString) ||
        len > data_.size() - pos_) {
      return false;
    }
    out = data_.substr(pos_, static_cast<size_t>(len));
    pos_ += static_cast<size_t>(len);
    return true;
  }

  bool readArrayLen(uint64_t& len) {
    uint8_t major = 0;
    return readType(major, len) && major == cbor::kMajorArray;
  }

  bool readMapLen(uint64_t& len) {
    uint8_t major = 0;
    return readType(major, len) && major == cbor::kMajorMap;
  }

  bool skip(size_t depth = 0) {
    if (depth > 32) {
      return false;
    }
    uint8_t major = 0;
    uint64_t value = 0;
    if (!readType(major, value)) {
      return false;
    }
    switch (major) {
    case cbor::kMajorUnsigned:
    case cbor::kMajorNegative:
      return true;
    case cbor::kMajorByteString:
    case cbor::kMajorTextString:
      if (value > data_.size() - pos_) {
        return false;
      }
      pos_ += static_cast<size_t>(value);
      return true;
    case cbor::kMajorArray:
      if (value > remaining()) {
        return false;
      }
      for (uint64_t i = 0; i < value; ++i) {
        if (!skip(depth + 1)) {
          return false;
        }
      }
      return true;
    case cbor::kMajorMap:
      if (value > remaining() / 2) {
        return false;
      }
      for (uint64_t i = 0; i < value; ++i) {
        if (!skip(depth + 1) || !skip(depth + 1)) {
          return false;
        }
      }
      return true;
    case cbor::kMajorTag:
      return skip(depth + 1);
    case cbor::kMajorSimple:
      return true;
    default:
      return false;
    }
  }

private:
  // IEEE 754 binary16: 1 sign, 5 exponent and 10 mantissa bits.
  static double decodeHalf(uint16_t bits) {
    const int exponent = (bits >> 10) & 0x1f;
    const int mantissa = bits & 0x3ff;
    double value = 0;
    if (exponent == 0) {
      value = std::ldexp(mantissa, -24);
    } else if (exponent != 0x1f) {
      value = std::ldexp(mantissa + 1024, exponent - 25);
    } else {
      value = mantissa == 0 ? std::numeric_limits<double>::infinity()
                            : std::numeric_limits<double>::quiet_NaN();
    }
    return (bits & 0x8000) ? -value : value;
  }

  bool readString(uint8_t expectedMajor, std::string_view& out) {
    uint8_t major = 0;
    uint64_t len = 0;
    if (!readType(major, len) || major != expectedMajor || len > remaining()) {
      return false;
    }
    out = data_.substr(pos_, static_cast<size_t>(len));
    pos_ += static_cast<size_t>(len);
    return true;
  }

  bool readType(uint8_t& major, uint64_t& value) {
    if (pos_ >= data_.size()) {
      return false;
    }
    const auto first = static_cast<unsigned char>(data_[pos_++]);
    major = first >> cbor::kMajorShift;
    const auto addl = first & cbor::kAddlInfoMask;
    if (addl < cbor::kAddlInfoDirectMax) {
      value = addl;
      return true;
    }
    size_t bytes = 0;
    if (addl == cbor::kAddlInfo1Byte) {
      bytes = 1;
    } else if (addl == cbor::kAddlInfo2Byte) {
      bytes = 2;
    } else if (addl == cbor::kAddlInfo4Byte) {
      bytes = 4;
    } else if (addl == cbor::kAddlInfo8Byte) {
      bytes = 8;
    } else {
      return false;
    }
    if (bytes > data_.size() - pos_) {
      return false;
    }
    value = 0;
    for (size_t i = 0; i < bytes; ++i) {
      value = (value << 8) | static_cast<unsigned char>(data_[pos_++]);
    }
    // Simple values below 32 must use the one-byte form (RFC 8949).
    if (major == cbor::kMajorSimple && addl == cbor::kAddlInfo1Byte && value < 32) {
      return false;
    }
    return true;
  }

  std::string_view data_;
  size_t pos_{0};
};

} // namespace openmoq::moqx::auth
