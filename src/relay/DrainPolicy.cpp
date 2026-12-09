/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/DrainPolicy.h"

#include "config/DrainDestination.h"

namespace openmoq::moqx {

std::optional<std::string> newSessionUri(
    std::string_view destination,
    std::string_view sessionPath,
    bool webTransport,
    uint64_t draftMajorVersion
) {
  if (config::drainDestinationError(destination)) {
    return std::nullopt;
  }
  const auto rest = destination.substr(config::kDrainDestinationScheme.size());
  std::string uri(
      webTransport && draftMajorVersion < 18 ? "https://" : config::kDrainDestinationScheme
  );
  uri.append(rest);
  const bool hasPath = rest.find_first_of("/?") != std::string_view::npos;
  if (!hasPath && (sessionPath.starts_with('/') || sessionPath.starts_with('?'))) {
    uri.append(sessionPath);
  }
  if (uri.size() > config::kMaxNewSessionUriLength) {
    return std::nullopt;
  }
  return uri;
}

} // namespace openmoq::moqx
