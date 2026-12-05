/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "reload/CertificateReloader.h"

#include "config/Pkcs12.h"
#include "config/Pkcs12TestUtils.h"
#include <folly/coro/BlockingWait.h>
#include <folly/portability/GTest.h>

namespace openmoq::moqx::reload::test {
namespace {

config::TlsMode makeMode() {
  auto material = config::transcodePkcs12(config::test::makeSelfSignedPkcs12Der("pw"), "pw");
  if (material.hasError()) {
    throw std::runtime_error(material.error());
  }
  return config::TlsConfig{.material = std::move(*material)};
}

config::ListenerConfig listener(std::string name, config::QuicStack backend, config::TlsMode mode) {
  config::ListenerConfig out;
  out.name = std::move(name);
  out.quicStack = backend;
  out.tlsMode = std::move(mode);
  out.address = folly::SocketAddress("127.0.0.1", 4433);
  return out;
}

class CertificateReloaderTest : public ::testing::Test {
protected:
  config::TlsMode a_{makeMode()};
  config::TlsMode b_{makeMode()};
  std::shared_ptr<tls::ReloadableCertManager> first_{std::make_shared<tls::ReloadableCertManager>(a_
  )};
  std::shared_ptr<tls::ReloadableCertManager> second_{
      std::make_shared<tls::ReloadableCertManager>(a_)
  };

  config::Config config(const config::TlsMode& mode) {
    config::Config result;
    result.listeners = {
        listener("first", config::QuicStack::Mvfst, mode),
        listener("second", config::QuicStack::ProxygenQmux, mode),
    };
    return result;
  }

  CertificateReloader reloader() {
    return CertificateReloader({
        {"first", config::QuicStack::Mvfst, true, first_},
        {"second", config::QuicStack::ProxygenQmux, true, second_},
    });
  }
};

TEST_F(CertificateReloaderTest, FailedPreparationRetainsBothServingCertificates) {
  auto controller = reloader();
  auto candidate = config(b_);
  std::get<config::TlsConfig>(candidate.listeners[1].tlsMode).material->keyPem =
      std::get<config::TlsConfig>(a_).material->keyPem;
  const auto original = first_->metadata();
  const auto result = folly::coro::blockingWait(controller.reload(candidate));
  EXPECT_EQ(result.status, "rejected");
  ASSERT_EQ(result.listeners.size(), 2);
  EXPECT_EQ(result.listeners[0].status, "not_applied");
  EXPECT_EQ(result.listeners[0].error, "batch_preparation_failed");
  EXPECT_EQ(result.listeners[1].status, "rejected");
  EXPECT_EQ(result.listeners[1].error, "invalid_certificate");
  EXPECT_EQ(result.listeners[0].applied, original);
  EXPECT_EQ(result.listeners[1].applied, original);
  EXPECT_EQ(first_->metadata(), original);
  EXPECT_EQ(second_->metadata(), original);

  // Restoring the file/material is enough to retry; a failed preparation does
  // not consume a generation or poison a listener's next installation.
  const auto retry = folly::coro::blockingWait(controller.reload(config(b_)));
  EXPECT_EQ(retry.status, "applied");
  EXPECT_EQ(retry.attempt, result.attempt + 1);
  EXPECT_EQ(first_->metadata().generation, 2);
  EXPECT_EQ(second_->metadata(), first_->metadata());
}

TEST_F(CertificateReloaderTest, UnsupportedBackendIsExplicitWhileSupportedListenerApplies) {
  CertificateReloader controller({
      {"first", config::QuicStack::Mvfst, true, first_},
      {"second", config::QuicStack::Picoquic, true, nullptr},
  });
  auto candidate = config(b_);
  candidate.listeners[1].quicStack = config::QuicStack::Picoquic;
  const auto result = folly::coro::blockingWait(controller.reload(candidate));
  EXPECT_EQ(result.status, "partial");
  ASSERT_EQ(result.listeners.size(), 2);
  EXPECT_EQ(result.listeners[0].status, "applied");
  EXPECT_EQ(result.listeners[0].applied, first_->metadata());
  EXPECT_EQ(result.listeners[0].applied->generation, 2);
  EXPECT_EQ(result.listeners[1].backend, "picoquic");
  EXPECT_EQ(result.listeners[1].status, "unsupported");
  EXPECT_EQ(result.listeners[1].error, "backend_reload_unavailable");
  EXPECT_FALSE(result.listeners[1].applied.has_value());

  auto running = config(a_);
  running.listeners[1].quicStack = config::QuicStack::Picoquic;
  controller.applyConfig(running, candidate, result);
  EXPECT_EQ(running.listeners[0].tlsMode, b_);
  EXPECT_EQ(running.listeners[1].tlsMode, a_);
}

TEST_F(CertificateReloaderTest, UnchangedAttemptPreservesGenerationAndReportsBothBackends) {
  auto controller = reloader();
  const auto original = first_->metadata();
  auto result = folly::coro::blockingWait(controller.reload(config(a_)));
  EXPECT_EQ(result.status, "unchanged");
  EXPECT_EQ(result.attempt, 1);
  ASSERT_EQ(result.listeners.size(), 2);
  EXPECT_EQ(result.listeners[0].backend, "mvfst");
  EXPECT_EQ(result.listeners[1].backend, "qmux");
  for (const auto& row : result.listeners) {
    EXPECT_EQ(row.status, "unchanged");
    EXPECT_TRUE(row.error.empty());
    EXPECT_EQ(row.applied, original);
  }
  result = folly::coro::blockingWait(controller.reload(config(a_)));
  EXPECT_EQ(result.attempt, 2);
  EXPECT_EQ(first_->metadata().generation, 1);
}

TEST_F(CertificateReloaderTest, ListenerTopologyChangesDoNotInstallCertificates) {
  auto controller = reloader();
  const auto original = first_->metadata();
  auto candidate = config(b_);
  candidate.listeners.pop_back();
  const auto removed = folly::coro::blockingWait(controller.reload(candidate));
  EXPECT_EQ(removed.status, "rejected");
  EXPECT_EQ(removed.listeners[0].error, "listener_change_requires_restart");
  EXPECT_EQ(first_->metadata(), original);
  EXPECT_EQ(second_->metadata(), original);

  candidate = config(b_);
  candidate.listeners[0].quicStack = config::QuicStack::Picoquic;
  EXPECT_EQ(folly::coro::blockingWait(controller.reload(candidate)).status, "rejected");
  EXPECT_EQ(first_->metadata(), original);

  candidate = config(b_);
  candidate.listeners[1].tlsMode = config::Insecure{};
  EXPECT_EQ(folly::coro::blockingWait(controller.reload(candidate)).status, "rejected");
  EXPECT_EQ(first_->metadata(), original);
  EXPECT_EQ(second_->metadata(), original);
}

TEST_F(CertificateReloaderTest, ATopologyChangeLeavesAnInsecureListenerNotApplicable) {
  CertificateReloader controller({
      {"first", config::QuicStack::Mvfst, true, first_},
      {"second", config::QuicStack::ProxygenQmux, false, nullptr},
  });
  auto candidate = config(b_);
  candidate.listeners[1].tlsMode = config::Insecure{};
  candidate.listeners.push_back(listener("third", config::QuicStack::Mvfst, b_));
  const auto result = folly::coro::blockingWait(controller.reload(candidate));
  EXPECT_EQ(result.status, "rejected");
  ASSERT_EQ(result.listeners.size(), 2);
  EXPECT_EQ(result.listeners[0].status, "not_applied");
  EXPECT_EQ(result.listeners[0].error, "listener_change_requires_restart");
  EXPECT_EQ(result.listeners[1].status, "not_applicable");
  EXPECT_TRUE(result.listeners[1].error.empty());
  EXPECT_FALSE(result.listeners[1].applied.has_value());
  EXPECT_EQ(first_->metadata().generation, 1);
}

TEST_F(CertificateReloaderTest, LoadFailureReportsAppliedIdentityAndRetainsRunningConfig) {
  auto controller = reloader();
  auto running = config(a_);
  auto candidate = config(b_);
  candidate.listeners[0].address = folly::SocketAddress("127.0.0.1", 7443);
  const auto applied = folly::coro::blockingWait(controller.reload(candidate));
  controller.applyConfig(running, candidate, applied);
  EXPECT_EQ(running.listeners[0].tlsMode, b_);
  EXPECT_EQ(running.listeners[1].tlsMode, b_);
  EXPECT_EQ(running.listeners[0].address.getPort(), 4433);

  const auto actual = first_->metadata();
  const auto failed = controller.loadFailed();
  EXPECT_EQ(failed.status, "rejected");
  EXPECT_EQ(failed.attempt, applied.attempt + 1);
  for (const auto& row : failed.listeners) {
    EXPECT_EQ(row.status, "not_applied");
    EXPECT_EQ(row.error, "configuration_load_failed");
    EXPECT_EQ(row.applied, actual);
  }
  controller.applyConfig(running, config(a_), failed);
  EXPECT_EQ(running.listeners[0].tlsMode, b_);
  EXPECT_EQ(running.listeners[1].tlsMode, b_);
  EXPECT_EQ(first_->metadata(), actual);
}

TEST(CertificateReloader, InsecureListenerDoesNotClaimInstalledCertificateMetadata) {
  CertificateReloader controller({{"test", config::QuicStack::Mvfst, false, nullptr}});
  config::Config candidate;
  candidate.listeners.push_back(listener("test", config::QuicStack::Mvfst, config::Insecure{}));
  const auto result = folly::coro::blockingWait(controller.reload(candidate));
  EXPECT_EQ(result.status, "not_applicable");
  ASSERT_EQ(result.listeners.size(), 1);
  EXPECT_EQ(result.listeners[0].status, "not_applicable");
  EXPECT_FALSE(result.listeners[0].applied.has_value());
}

} // namespace
} // namespace openmoq::moqx::reload::test
