/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace openmoq::moqx::logging {

using OtlpHeaders = std::map<std::string, std::string>;

// One message per header that cannot be sent. A message names the header but never quotes its
// value, which can be a credential.
inline std::vector<std::string> otlpHeaderErrors(const OtlpHeaders& headers) {
  // The HTTP client sets these, and a second copy would break the request.
  constexpr std::string_view kReserved[] =
      {"connection", "content-length", "content-type", "host", "transfer-encoding"};
  constexpr std::string_view kTokenPunctuation = "!#$%&'*+-.^_`|~";
  std::vector<std::string> errors;
  std::set<std::string> seen;
  for (const auto& [name, value] : headers) {
    std::string lower;
    bool token = !name.empty();
    for (char c : name) {
      if (c >= 'A' && c <= 'Z') {
        c = char(c - 'A' + 'a');
      }
      token = token && ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        kTokenPunctuation.find(c) != std::string_view::npos);
      lower.push_back(c);
    }
    if (!token) {
      std::string shown;
      for (unsigned char c : name) {
        shown.push_back(c > 0x20 && c < 0x7f ? char(c) : '?');
      }
      errors.push_back("invalid header name '" + shown + "'");
      continue;
    }
    if (std::find(std::begin(kReserved), std::end(kReserved), lower) != std::end(kReserved)) {
      errors.push_back("'" + name + "' is set by the relay");
    } else if (!seen.insert(lower).second) {
      errors.push_back("'" + name + "' is set more than once");
    }
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) {
          return (c < 0x20 && c != '\t') || c == 0x7f;
        })) {
      errors.push_back("the value of '" + name + "' contains CR, LF or another control byte");
    }
  }
  return errors;
}

} // namespace openmoq::moqx::logging
