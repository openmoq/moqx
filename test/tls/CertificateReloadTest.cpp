/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelayServer.h"
#include "config/Pkcs12.h"
#include "config/Pkcs12TestUtils.h"
#include "tls/FizzContextBuilder.h"
#include "tls/ReloadableCertManager.h"

#include <fizz/server/TicketCipher.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Sleep.h>
#include <folly/futures/Future.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <folly/portability/GTest.h>
#include <moxygen/util/InsecureVerifierDangerousDoNotUseInProduction.h>
#include <moxygen/util/QuicConnector.h>
#include <openssl/pem.h>
#include <proxygen/httpserver/samples/hq/FizzContext.h>
#include <quic/client/QuicClientTransport.h>
#include <quic/fizz/client/handshake/QuicPskCache.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>

namespace openmoq::moqx::tls::test {
namespace {

constexpr const char* kIdentity = "moqx-test";
const std::vector<std::string> kAlpns{"h3"};

config::TlsMaterial makeMaterial() {
  auto material = config::transcodePkcs12(config::test::makeSelfSignedPkcs12Der("pw"), "pw");
  if (material.hasError()) {
    throw std::runtime_error(material.error());
  }
  return std::move(*material);
}

config::TlsMode mode(const config::TlsMaterial& material) {
  return config::TlsConfig{.material = material};
}

// Read the fixture independently of Fizz: metadata and peer identity must
// describe the certificate actually served, not just a successful config read.
std::string leafDer(const config::TlsMaterial& material) {
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
      BIO_new_mem_buf(material.certChainPem.data(), static_cast<int>(material.certChainPem.size())),
      &BIO_free
  );
  std::unique_ptr<X509, decltype(&X509_free)> cert(
      PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr),
      &X509_free
  );
  if (!cert) {
    throw std::runtime_error("invalid test certificate");
  }
  auto size = i2d_X509(cert.get(), nullptr);
  std::string der(static_cast<size_t>(size), '\0');
  auto* out = reinterpret_cast<unsigned char*>(der.data());
  if (i2d_X509(cert.get(), &out) != size) {
    throw std::runtime_error("cannot encode test certificate");
  }
  return der;
}

// Encrypts the PEM key with a password, as `openssl pkey -aes256` would.
std::string encryptedKeyPem(const std::string& keyPem) {
  std::unique_ptr<BIO, decltype(&BIO_free)> in(
      BIO_new_mem_buf(keyPem.data(), static_cast<int>(keyPem.size())),
      &BIO_free
  );
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
      PEM_read_bio_PrivateKey(in.get(), nullptr, nullptr, nullptr),
      &EVP_PKEY_free
  );
  std::unique_ptr<BIO, decltype(&BIO_free)> out(BIO_new(BIO_s_mem()), &BIO_free);
  char password[] = "secret";
  if (!key || PEM_write_bio_PrivateKey(
                  out.get(),
                  key.get(),
                  EVP_aes_256_cbc(),
                  nullptr,
                  0,
                  nullptr,
                  password
              ) != 1) {
    throw std::runtime_error("cannot encrypt test key");
  }
  char* data = nullptr;
  const auto size = BIO_get_mem_data(out.get(), &data);
  return std::string(data, static_cast<size_t>(size));
}

CertificateInstallResult
install(ReloadableCertManager& manager, PreparedCertificateUpdate prepared) {
  return folly::coro::blockingWait(manager.install(std::move(prepared)));
}

CertificateInstallResult install(ReloadableCertManager& manager, const config::TlsMode& tlsMode) {
  return install(manager, manager.prepare(tlsMode));
}

std::optional<std::string> derOn(folly::EventBase* evb, const ReloadableCertManager& manager) {
  return folly::via(
             evb,
             [&]() -> std::optional<std::string> {
               auto cert = manager.getCert(kIdentity);
               return cert ? cert->getDER() : std::nullopt;
             }
  ).get();
}

std::string fingerprint(const std::string& der) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  if (EVP_Digest(der.data(), der.size(), digest, &size, EVP_sha256(), nullptr) != 1) {
    throw std::runtime_error("cannot fingerprint test certificate");
  }
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (unsigned int i = 0; i < size; ++i) {
    out << std::setw(2) << static_cast<unsigned int>(digest[i]);
  }
  return out.str();
}

TEST(CertificateReload, PreparationDoesNotPublishAndOldCertificateRemainsUsable) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  ReloadableCertManager manager(mode(a));
  const auto original = manager.metadata();
  const auto held = manager.getCert(kIdentity);
  ASSERT_NE(held, nullptr);
  EXPECT_EQ(original.generation, 1);
  EXPECT_EQ(original.fingerprintSha256, fingerprint(leafDer(a)));
  EXPECT_EQ(original.expiresAt.size(), 20);
  EXPECT_EQ(original.expiresAt.back(), 'Z');

  auto prepared = manager.prepare(mode(b));
  EXPECT_EQ(manager.metadata(), original);
  EXPECT_EQ(manager.getCert(kIdentity)->getDER(), leafDer(a));
  EXPECT_EQ(prepared.metadata().generation, 2);
  EXPECT_EQ(install(manager, prepared), CertificateInstallResult::Applied);
  EXPECT_EQ(manager.getCert(kIdentity)->getDER(), leafDer(b));
  EXPECT_EQ(manager.metadata().fingerprintSha256, fingerprint(leafDer(b)));
  EXPECT_EQ(held->getDER(), leafDer(a));

  // A certificate retained by an in-flight handshake can still sign after
  // publication of the replacement; its key has not been mutated or destroyed.
  fizz::Buf signature;
  fizz::Error error;
  const std::string transcript = "in-flight handshake";
  EXPECT_EQ(
      held->sign(
          signature,
          error,
          held->getSigSchemes().front(),
          fizz::CertificateVerifyContext::Server,
          folly::ByteRange(reinterpret_cast<const uint8_t*>(transcript.data()), transcript.size())
      ),
      fizz::Status::Success
  );
  ASSERT_NE(signature, nullptr);
  EXPECT_FALSE(signature->empty());
}

TEST(CertificateReload, PemFilesAreRereadAndEquivalentPkcs12MaterialIsUnchanged) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  config::test::TempFile cert(a.certChainPem, ".pem");
  config::test::TempFile key(a.keyPem, ".key");
  config::TlsMode files = config::TlsConfig{.certFile = cert.path(), .keyFile = key.path()};
  ReloadableCertManager manager(files);
  EXPECT_EQ(install(manager, mode(a)), CertificateInstallResult::Unchanged);
  EXPECT_EQ(manager.metadata().generation, 1);

  std::ofstream(cert.path()) << b.certChainPem;
  std::ofstream(key.path()) << b.keyPem;
  EXPECT_EQ(install(manager, files), CertificateInstallResult::Applied);
  EXPECT_EQ(manager.getCert(kIdentity)->getDER(), leafDer(b));
  EXPECT_EQ(manager.metadata().generation, 2);
  EXPECT_EQ(install(manager, mode(b)), CertificateInstallResult::Unchanged);
  EXPECT_EQ(manager.metadata().generation, 2);
}

TEST(CertificateReload, SecurePemStartupPreservesExistingFizzPolicy) {
  const auto a = makeMaterial();
  config::test::TempFile cert(a.certChainPem, ".pem");
  config::test::TempFile key(a.keyPem, ".key");
  auto existing = quic::samples::createFizzServerContext(
      kAlpns,
      fizz::server::ClientAuthMode::Optional,
      cert.path(),
      key.path()
  );
  auto reloadable = buildReloadableFizzServerContext(
      config::TlsConfig{.certFile = cert.path(), .keyFile = key.path()},
      kAlpns
  );
  const auto& actual = reloadable.context;
  EXPECT_EQ(actual->getClientAuthMode(), existing->getClientAuthMode());
  EXPECT_EQ(actual->getSupportedAlpns(), existing->getSupportedAlpns());
  EXPECT_EQ(actual->getAlpnMode(), existing->getAlpnMode());
  EXPECT_EQ(actual->getSupportedVersions(), existing->getSupportedVersions());
  EXPECT_EQ(actual->getSupportedCiphers(), existing->getSupportedCiphers());
  EXPECT_EQ(actual->getSupportedSigSchemes(), existing->getSupportedSigSchemes());
  EXPECT_EQ(actual->getSupportedGroups(), existing->getSupportedGroups());
  EXPECT_EQ(actual->getSendNewSessionTicket(), existing->getSendNewSessionTicket());
  EXPECT_EQ(actual->getVersionFallbackEnabled(), existing->getVersionFallbackEnabled());
  EXPECT_EQ(
      actual->getAcceptEarlyData(fizz::ProtocolVersion::tls_1_3),
      existing->getAcceptEarlyData(fizz::ProtocolVersion::tls_1_3)
  );
  EXPECT_EQ(actual->getMaxEarlyDataSize(), existing->getMaxEarlyDataSize());
  EXPECT_EQ(actual->getClockSkewTolerance().before, existing->getClockSkewTolerance().before);
  EXPECT_EQ(actual->getClockSkewTolerance().after, existing->getClockSkewTolerance().after);
}

TEST(CertificateReload, InvalidOrMismatchedMaterialRetainsLastGoodState) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  ReloadableCertManager manager(mode(a));
  ASSERT_EQ(install(manager, mode(b)), CertificateInstallResult::Applied);
  const auto lastGood = manager.metadata();
  auto mismatch = b;
  mismatch.keyPem = a.keyPem;
  EXPECT_THROW(manager.prepare(mode(mismatch)), std::runtime_error);
  auto invalid = b;
  invalid.keyPem = "private-key-sentinel-must-not-appear-in-results";
  try {
    manager.prepare(mode(invalid));
    FAIL() << "invalid private key was accepted";
  } catch (const std::runtime_error& error) {
    EXPECT_EQ(std::string(error.what()).find(invalid.keyPem), std::string::npos);
  }
  EXPECT_THROW(manager.prepare(config::Insecure{}), std::runtime_error);
  EXPECT_EQ(manager.metadata(), lastGood);
  EXPECT_EQ(manager.getCert(kIdentity)->getDER(), leafDer(b));
}

TEST(CertificateReload, StalePreparationCannotRollbackANewerCertificate) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  const auto c = makeMaterial();
  ReloadableCertManager manager(mode(a));
  auto stale = manager.prepare(mode(b));
  auto latest = manager.prepare(mode(c));
  EXPECT_EQ(install(manager, latest), CertificateInstallResult::Applied);
  EXPECT_EQ(install(manager, stale), CertificateInstallResult::Stale);
  EXPECT_EQ(manager.getCert(kIdentity)->getDER(), leafDer(c));
  EXPECT_EQ(manager.metadata().generation, 2);
}

TEST(CertificateReload, ServingThreadsReadCompleteCertificatesDuringInstalls) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  const auto derA = leafDer(a);
  const auto derB = leafDer(b);
  ReloadableCertManager manager(mode(a));
  std::vector<std::unique_ptr<folly::ScopedEventBaseThread>> serving;
  std::vector<folly::EventBase*> evbs;
  for (int i = 0; i < 4; ++i) {
    serving.push_back(std::make_unique<folly::ScopedEventBaseThread>());
    evbs.push_back(serving.back()->getEventBase());
  }
  manager.serveOn(evbs);

  // Reads queue on the serving threads between the installs' swaps.
  std::atomic<bool> stop{false};
  std::atomic<size_t> reads{0};
  std::atomic<size_t> badReads{0};
  std::vector<std::thread> readers;
  for (auto* evb : evbs) {
    readers.emplace_back([&, evb] {
      while (!stop.load()) {
        auto der = derOn(evb, manager);
        if (!der || (*der != derA && *der != derB)) {
          ++badReads;
        }
        ++reads;
      }
    });
  }
  for (int i = 0; i < 40; ++i) {
    EXPECT_EQ(install(manager, mode(i % 2 == 0 ? b : a)), CertificateInstallResult::Applied);
  }
  stop.store(true);
  for (auto& reader : readers) {
    reader.join();
  }
  EXPECT_GT(reads.load(), 0);
  EXPECT_EQ(badReads.load(), 0);
  EXPECT_EQ(manager.metadata().generation, 41);
  for (auto* evb : evbs) {
    EXPECT_EQ(derOn(evb, manager), derA);
  }
}

TEST(CertificateReload, InstallCompletesOnceEveryServingThreadHasTheReplacement) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  folly::ScopedEventBaseThread first;
  folly::ScopedEventBaseThread second;
  folly::ScopedEventBaseThread other;
  ReloadableCertManager manager(mode(a));
  manager.serveOn({first.getEventBase(), second.getEventBase()});
  EXPECT_EQ(derOn(first.getEventBase(), manager), leafDer(a));
  EXPECT_EQ(derOn(second.getEventBase(), manager), leafDer(a));

  ASSERT_EQ(install(manager, mode(b)), CertificateInstallResult::Applied);

  EXPECT_EQ(derOn(first.getEventBase(), manager), leafDer(b));
  EXPECT_EQ(derOn(second.getEventBase(), manager), leafDer(b));
  // A thread outside the listener finds no certificate.
  EXPECT_FALSE(derOn(other.getEventBase(), manager).has_value());
}

TEST(CertificateReload, AnEncryptedKeyIsRejected) {
  const auto a = makeMaterial();
  auto encrypted = a;
  encrypted.keyPem = encryptedKeyPem(a.keyPem);
  // Loaded with an empty password, so OpenSSL fails instead of prompting on a terminal.
  EXPECT_THROW(ReloadableCertManager{mode(encrypted)}, std::runtime_error);
  ReloadableCertManager manager(mode(a));
  EXPECT_THROW(manager.prepare(mode(encrypted)), std::runtime_error);
  EXPECT_EQ(manager.metadata().generation, 1);
}

TEST(CertificateReload, ExistingTicketCipherResolvesSameIdentityAfterRotation) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  auto bundle = buildReloadableFizzServerContext(mode(a), kAlpns);
  auto* cipher = bundle.context->getTicketCipher();
  ASSERT_NE(cipher, nullptr);
  fizz::server::ResumptionState state;
  state.version = fizz::ProtocolVersion::tls_1_3;
  state.cipher = fizz::CipherSuite::TLS_AES_128_GCM_SHA256;
  state.resumptionSecret = folly::IOBuf::copyBuffer(std::string(32, 's'));
  state.serverCert = bundle.certificateManager->getCert(kIdentity);
  state.alpn = "h3";
  state.ticketAgeAdd = 7;
  state.ticketIssueTime = std::chrono::system_clock::now();
  state.handshakeTime = state.ticketIssueTime;
  auto encrypted = cipher->encrypt(std::move(state)).get();
  ASSERT_TRUE(encrypted.has_value());

  ASSERT_EQ(install(*bundle.certificateManager, mode(b)), CertificateInstallResult::Applied);
  EXPECT_EQ(bundle.context->getTicketCipher(), cipher);
  auto decrypted = cipher->decrypt(std::move(encrypted->first)).get();
  EXPECT_EQ(decrypted.first, fizz::PskType::Resumption);
  ASSERT_TRUE(decrypted.second.has_value());
  ASSERT_NE(decrypted.second->serverCert, nullptr);
  EXPECT_EQ(decrypted.second->serverCert->getDER(), leafDer(b));
  EXPECT_EQ(decrypted.second->resumptionSecret->to<std::string>(), std::string(32, 's'));
}

class CertificateReloadHandshake : public ::testing::Test {
protected:
  void start(const config::TlsMaterial& material) {
    config::ListenerConfig listener;
    listener.name = "main";
    listener.address = folly::SocketAddress("::1", 0);
    listener.tlsMode = mode(material);
    listener.moqtVersions = "18";
    context_ = std::make_shared<MoqxRelayContext>(
        folly::F14FastMap<std::string, config::ServiceConfig>{
            {"default",
             config::ServiceConfig{
                 .match = {{
                     .authority = config::ServiceConfig::MatchEntry::AnyAuthority{},
                     .path = config::ServiceConfig::MatchEntry::PrefixPath{"/"},
                 }},
                 .listeners = {"main"},
             }},
        },
        "certificate-reload-test"
    );
    context_->installServiceViews(ioExecutor_.getAllEventBases());
    server_ = std::make_unique<MoqxRelayServer>(listener, context_, &ioExecutor_);
    server_->start();
  }

  std::shared_ptr<quic::QuicClientTransport>
  connect(std::shared_ptr<quic::QuicPskCache> cache = nullptr) {
    auto client = folly::coro::blockingWait(
        moxygen::QuicConnector::connectQuic(
            &clientEvb_,
            server_->getAddress(),
            std::chrono::seconds(5),
            std::make_shared<moxygen::test::InsecureVerifierDangerousDoNotUseInProduction>(),
            kAlpns,
            quic::TransportSettings(),
            std::move(cache),
            kIdentity
        ),
        &clientEvb_
    );
    clients_.push_back(client);
    return client;
  }

  void tick() {
    folly::coro::blockingWait(folly::coro::sleep(std::chrono::milliseconds(20)), &clientEvb_);
  }

  void TearDown() override {
    for (auto& client : clients_) {
      client->closeNow({});
    }
    clients_.clear();
    if (server_) {
      server_->stop();
      context_->drainExecs(ioExecutor_.getAllEventBases());
      server_.reset();
      context_.reset();
    }
    clientEvb_.loop();
  }

  folly::EventBase clientEvb_;
  folly::IOThreadPoolExecutor ioExecutor_{2};
  std::shared_ptr<MoqxRelayContext> context_;
  std::unique_ptr<MoqxRelayServer> server_;
  std::vector<std::shared_ptr<quic::QuicClientTransport>> clients_;
};

TEST_F(CertificateReloadHandshake, NewConnectionsUseReplacementAndInvalidUpdateRetainsIt) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  start(a);
  auto first = connect();
  ASSERT_NE(first->getPeerCertificate(), nullptr);
  EXPECT_EQ(first->getPeerCertificate()->getDER(), leafDer(a));
  auto manager = server_->getCertificateManager();
  ASSERT_NE(manager, nullptr);
  ASSERT_EQ(install(*manager, mode(b)), CertificateInstallResult::Applied);
  auto second = connect();
  ASSERT_NE(second->getPeerCertificate(), nullptr);
  EXPECT_EQ(second->getPeerCertificate()->getDER(), leafDer(b));

  auto invalid = b;
  invalid.keyPem = a.keyPem;
  EXPECT_THROW(manager->prepare(mode(invalid)), std::runtime_error);
  auto third = connect();
  ASSERT_NE(third->getPeerCertificate(), nullptr);
  EXPECT_EQ(third->getPeerCertificate()->getDER(), leafDer(b));

  // Send on the original established connection after both reload attempts.
  // This reserved HTTP/3 stream type must be ignored without ending the session.
  auto stream = first->createUnidirectionalStream();
  ASSERT_TRUE(stream.has_value());
  ASSERT_TRUE(first->writeChain(*stream, folly::IOBuf::copyBuffer("\x21still-connected"), true));
  for (int i = 0; i < 5; ++i) {
    tick();
  }
  EXPECT_TRUE(first->good());
  EXPECT_TRUE(second->good());
  EXPECT_EQ(first->getPeerCertificate()->getDER(), leafDer(a));
}

TEST_F(CertificateReloadHandshake, SameIdentityRotationPreservesRealClientResumption) {
  const auto a = makeMaterial();
  const auto b = makeMaterial();
  start(a);
  auto cache = std::make_shared<quic::BasicQuicPskCache>();
  auto original = connect(cache);
  ASSERT_FALSE(original->isTLSResumed());
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!cache->getPsk(kIdentity) && std::chrono::steady_clock::now() < deadline) {
    tick();
  }
  ASSERT_TRUE(cache->getPsk(kIdentity).has_value()) << "server did not issue a resumption ticket";
  auto manager = server_->getCertificateManager();
  ASSERT_EQ(install(*manager, mode(b)), CertificateInstallResult::Applied);
  auto resumed = connect(cache);
  EXPECT_TRUE(resumed->isTLSResumed());
  EXPECT_TRUE(resumed->good());

  // A resumed client may retain A in its cached identity. A separate full
  // handshake proves that B, rather than that cache entry, is now served.
  auto fresh = connect();
  ASSERT_FALSE(fresh->isTLSResumed());
  ASSERT_NE(fresh->getPeerCertificate(), nullptr);
  EXPECT_EQ(fresh->getPeerCertificate()->getDER(), leafDer(b));
}

} // namespace
} // namespace openmoq::moqx::tls::test
