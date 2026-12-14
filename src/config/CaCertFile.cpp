/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/CaCertFile.h"

#include <folly/FileUtil.h>
#include <folly/ssl/OpenSSLCertUtils.h>

namespace openmoq::moqx::config {

folly::Expected<std::vector<folly::ssl::X509UniquePtr>, std::string>
loadCaCertFile(const std::string& path) {
  std::string pem;
  if (path.empty() || !folly::readFile(path.c_str(), pem)) {
    return folly::makeUnexpected("failed to read '" + path + "'");
  }
  std::vector<folly::ssl::X509UniquePtr> certs;
  try {
    certs = folly::ssl::OpenSSLCertUtils::readCertsFromBuffer(folly::StringPiece(pem));
  } catch (const std::exception&) {
    return folly::makeUnexpected("'" + path + "' holds a malformed certificate");
  }
  if (certs.empty()) {
    return folly::makeUnexpected("'" + path + "' holds no PEM certificate");
  }
  return certs;
}

} // namespace openmoq::moqx::config
