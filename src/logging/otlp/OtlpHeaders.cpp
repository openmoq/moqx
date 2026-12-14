/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/otlp/OtlpHeaders.h"

#include <algorithm>
#include <set>
#include <string_view>

#include <folly/String.h>
#include <proxygen/lib/http/HTTPCommonHeaders.h>
#include <proxygen/lib/http/codec/CodecUtil.h>

namespace openmoq::moqx::logging {

std::vector<std::string> otlpHeaderErrors(const OtlpHeaders& headers) {
  // The HTTP client sets these, and a second copy would break the request.
  constexpr std::string_view kReserved[] =
      {"connection", "content-length", "content-type", "host", "transfer-encoding"};
  // The HTTP/2 encoder drops these without an error.
  const auto& connectionHeaders = proxygen::CodecUtil::disallowedModernHTTPFields();
  std::vector<std::string> errors;
  std::set<std::string> seen;
  for (const auto& [name, value] : headers) {
    std::string lower = name;
    folly::toLowerAscii(lower);
    // The strict mode takes a lowercase token, as HTTP/2 sends it.
    if (!proxygen::CodecUtil::validateHeaderName(
            folly::ByteRange(folly::StringPiece(lower)),
            proxygen::CodecUtil::HEADER_NAME_STRICT
        )) {
      std::string shown;
      for (unsigned char c : name) {
        shown.push_back(c > 0x20 && c < 0x7f ? char(c) : '?');
      }
      errors.push_back("invalid header name '" + shown + "'");
      continue;
    }
    if (std::find(std::begin(kReserved), std::end(kReserved), lower) != std::end(kReserved)) {
      errors.push_back("'" + name + "' is set by the relay");
    } else if (connectionHeaders[proxygen::HTTPCommonHeaders::hash(lower)]) {
      errors.push_back("'" + name + "' is a connection header, which HTTP/2 does not send");
    } else if (!seen.insert(lower).second) {
      errors.push_back("'" + name + "' is set more than once");
    }
    // Stricter than CodecUtil::validateHeaderValue, which allows CRLF line folding.
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) {
          return (c < 0x20 && c != '\t') || c == 0x7f;
        })) {
      errors.push_back("the value of '" + name + "' contains CR, LF or another control byte");
    }
  }
  return errors;
}

} // namespace openmoq::moqx::logging
