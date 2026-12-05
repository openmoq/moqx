/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "config/Config.h"
#include "tls/ReloadableCertManager.h"

#include <fizz/server/FizzServerContext.h>

#include <memory>
#include <string>
#include <vector>

namespace openmoq::moqx::tls {

struct FizzContextBundle {
  std::shared_ptr<const fizz::server::FizzServerContext> context;
  // Null for the built-in development certificate (insecure mode).
  std::shared_ptr<ReloadableCertManager> certificateManager;
};

// The context and its ticket cipher share the returned manager, which serves only on the calling
// thread until ReloadableCertManager::serveOn(). PEM files and PKCS#12 material load the same way.
FizzContextBundle buildReloadableFizzServerContext(
    const config::TlsMode& tlsMode,
    const std::vector<std::string>& alpns
);

} // namespace openmoq::moqx::tls
