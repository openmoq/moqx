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

config::ListenerConfig listener(std::string name, config::TlsMode mode) {
  config::ListenerConfig out;
  out.name = std::move(name);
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
    result.listeners = {listener("first", mode), listener("second", mode)};
    return result;
  }

  std::vector<ListenerCertificateResult>
  reload(CertificateReloader& reloader, const config::Config& candidate) {
    return folly::coro::blockingWait(reloader.reload(candidate));
  }
};

TEST_F(CertificateReloaderTest, ARejectedListenerKeepsItsCertificateAndOthersStillApply) {
  CertificateReloader reloader({{"first", first_}, {"second", second_}});
  const auto original = second_->metadata();
  auto candidate = config(b_);
  std::get<config::TlsConfig>(candidate.listeners[1].tlsMode).material->keyPem =
      std::get<config::TlsConfig>(a_).material->keyPem;

  const auto results = reload(reloader, candidate);

  ASSERT_EQ(results.size(), 2);
  EXPECT_EQ(results[0].status, CertificateStatus::Applied);
  EXPECT_TRUE(results[0].error.empty());
  EXPECT_EQ(results[0].serving, first_->metadata());
  EXPECT_NE(first_->metadata(), original);
  EXPECT_EQ(results[1].status, CertificateStatus::Rejected);
  EXPECT_FALSE(results[1].error.empty());
  EXPECT_EQ(results[1].serving, original);
  EXPECT_EQ(second_->metadata(), original);

  auto running = config(a_);
  reloader.applyConfig(running, candidate, results);
  EXPECT_EQ(running.listeners[0].tlsMode, b_);
  EXPECT_EQ(running.listeners[1].tlsMode, a_);
}

TEST_F(CertificateReloaderTest, AnUnsupportedListenerIsReportedWhileOthersApply) {
  CertificateReloader reloader({{"first", first_}, {"second", nullptr}});

  const auto results = reload(reloader, config(b_));

  ASSERT_EQ(results.size(), 2);
  EXPECT_EQ(results[0].status, CertificateStatus::Applied);
  EXPECT_EQ(results[1].status, CertificateStatus::Unsupported);
  EXPECT_FALSE(results[1].error.empty());
  EXPECT_FALSE(results[1].serving.has_value());
}

TEST_F(CertificateReloaderTest, AListenerWithNoCertificateInTheNewConfigIsRejected) {
  CertificateReloader reloader({{"first", first_}, {"second", second_}});
  const auto original = first_->metadata();
  auto candidate = config(b_);
  candidate.listeners[0].tlsMode = config::Insecure{};
  candidate.listeners.pop_back();

  const auto results = reload(reloader, candidate);

  ASSERT_EQ(results.size(), 2);
  for (const auto& r : results) {
    EXPECT_EQ(r.status, CertificateStatus::Rejected);
    EXPECT_EQ(r.serving, original);
  }
  EXPECT_EQ(first_->metadata(), original);
  EXPECT_EQ(second_->metadata(), original);
}

} // namespace
} // namespace openmoq::moqx::reload::test
