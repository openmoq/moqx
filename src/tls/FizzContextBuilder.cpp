/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "tls/FizzContextBuilder.h"

#include <fizz/server/AeadTicketCipher.h>
#include <fizz/server/ReplayCache.h>
#include <fizz/server/TicketCodec.h>
#include <folly/Random.h>
#include <proxygen/httpserver/samples/hq/FizzContext.h>

#include <array>
#include <chrono>
#include <stdexcept>
#include <variant>

namespace openmoq::moqx::tls {

namespace {

// Both the handshake path and ticket decoding use this stable manager. Replacing
// only its snapshot leaves the context, ticket cipher and ticket keys intact.
std::shared_ptr<const fizz::server::FizzServerContext> buildFizzContextWithManager(
    const std::vector<std::string>& alpns,
    fizz::server::ClientAuthMode clientAuth,
    std::shared_ptr<ReloadableCertManager> certManager
) {
  auto ctx = std::make_shared<fizz::server::FizzServerContext>();
  ctx->setCertManager(certManager);
  auto ticketCipher = std::make_shared<fizz::server::Aead128GCMTicketCipher<
      fizz::server::TicketCodec<fizz::server::CertificateStorage::X509>>>(
      ctx->getFactoryPtr(),
      std::move(certManager)
  );
  std::array<uint8_t, 32> ticketSeed;
  folly::Random::secureRandom(ticketSeed.data(), ticketSeed.size());
  ticketCipher->setTicketSecrets({{folly::range(ticketSeed)}});
  ctx->setTicketCipher(ticketCipher);
  ctx->setClientAuthMode(clientAuth);
  ctx->setSupportedAlpns(alpns);
  ctx->setAlpnMode(fizz::server::AlpnMode::Required);
  ctx->setSendNewSessionTicket(true);
  ctx->setEarlyDataFbOnly(false);
  ctx->setVersionFallbackEnabled(false);

  fizz::server::ClockSkewTolerance tolerance;
  tolerance.before = std::chrono::minutes(-5);
  tolerance.after = std::chrono::minutes(5);
  std::shared_ptr<fizz::server::ReplayCache> replayCache =
      std::make_shared<fizz::server::AllowAllReplayReplayCache>();
  ctx->setEarlyDataSettings(true, tolerance, std::move(replayCache));
  return ctx;
}

} // namespace

FizzContextBundle buildReloadableFizzServerContext(
    const config::TlsMode& tlsMode,
    const std::vector<std::string>& alpns
) {
  if (std::holds_alternative<config::Insecure>(tlsMode)) {
    return {
        quic::samples::createFizzServerContextWithInsecureDefault(
            alpns,
            fizz::server::ClientAuthMode::None,
            "",
            ""
        ),
        nullptr,
    };
  }
  std::shared_ptr<ReloadableCertManager> manager;
  try {
    manager = std::make_shared<ReloadableCertManager>(tlsMode);
  } catch (const std::exception& error) {
    const auto& tlsConfig = std::get<config::TlsConfig>(tlsMode);
    if (!tlsConfig.material) {
      // Keep startup diagnostics actionable. Runtime prepare() returns only a
      // sanitized reason and does not expose configured paths to status APIs.
      throw std::runtime_error(
          "failed to load TLS certificate/key (cert='" + tlsConfig.certFile + "', key='" +
          tlsConfig.keyFile + "'): " + error.what() +
          " - check the paths exist and are readable by this process"
      );
    }
    throw;
  }
  auto context =
      buildFizzContextWithManager(alpns, fizz::server::ClientAuthMode::Optional, manager);
  return {std::move(context), std::move(manager)};
}

std::shared_ptr<const fizz::server::FizzServerContext>
buildFizzServerContext(const config::TlsMode& tlsMode, const std::vector<std::string>& alpns) {
  return buildReloadableFizzServerContext(tlsMode, alpns).context;
}

} // namespace openmoq::moqx::tls
