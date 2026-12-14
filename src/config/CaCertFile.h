/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <string>
#include <vector>

#include <folly/Expected.h>
#include <folly/ssl/OpenSSLPtrTypes.h>

namespace openmoq::moqx::config {

// The certificates in a PEM CA bundle, or why the file cannot be used.
folly::Expected<std::vector<folly::ssl::X509UniquePtr>, std::string>
loadCaCertFile(const std::string& path);

} // namespace openmoq::moqx::config
