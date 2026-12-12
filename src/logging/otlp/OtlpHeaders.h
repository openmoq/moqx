/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <map>
#include <string>
#include <vector>

namespace openmoq::moqx::logging {

using OtlpHeaders = std::map<std::string, std::string>;

// One message per header that cannot be sent. A message names the header but never quotes its
// value, which can be a credential.
std::vector<std::string> otlpHeaderErrors(const OtlpHeaders& headers);

} // namespace openmoq::moqx::logging
