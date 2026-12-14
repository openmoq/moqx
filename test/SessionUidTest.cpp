/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "SessionUidExtension.h"

#include "MoqxRelayContext.h"
#include "MoqxRelaySession.h"
#include "logging/access/AccessLog.h"
#include "logging/access/AccessLogSessionContext.h"

#include <optional>

#include <folly/coro/BlockingWait.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GTest.h>
#include <moxygen/MoQRelaySession.h>
#include <moxygen/MoQVersions.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <proxygen/lib/http/webtransport/test/FakeSharedWebTransport.h>

using namespace moxygen;
using namespace openmoq::moqx;

namespace {

constexpr std::string_view kListener = "main";

// Accepts every client and records whether its SETUP carried SESSION_UID.
class RecordingSetupCallback : public MoQSession::ServerSetupCallback {
public:
  folly::Try<Setup> onClientSetup(Setup clientSetup, const std::shared_ptr<MoQSession>&) override {
    clientSentUid = clientSetup.params.hasParam(SessionUidExtension::kSessionUidOption);
    return folly::Try<Setup>(Setup{});
  }
  folly::Expected<folly::Unit, SessionCloseErrorCode>
  validateAuthority(const Setup&, uint64_t, std::shared_ptr<MoQSession>) override {
    return folly::unit;
  }

  std::optional<bool> clientSentUid;
};

// Takes every record.
class CapturingAccessLog : public logging::AccessLog {
public:
  logging::AccessLogSessionGate
  gateSession(std::string_view, std::string_view, std::string_view) const override {
    return {.matched = 1, .sampled = true};
  }
  logging::AccessLogSinkMask
  eventMask(const logging::AccessLogSessionGate&, logging::AccessLogEvent, bool) const override {
    return 1;
  }
  void
  submit(std::unique_ptr<logging::AccessLogRecord> record, logging::AccessLogSinkMask) override {
    records.push_back(std::move(record));
  }

  std::vector<std::unique_ptr<logging::AccessLogRecord>> records;
};

// A moxygen client and a moqx server session over an in-memory WebTransport. The server goes
// through MoqxRelayContext::onNewSession before SETUP, as a moqx listener's sessions do.
class SessionPair {
public:
  // With fixedUid, the server gets a SessionUidExtension with that ID instead of onNewSession().
  SessionPair(
      folly::EventBase& evb,
      uint64_t version,
      MoqxRelayContext& context,
      std::optional<uint64_t> fixedUid = std::nullopt
  )
      : evb_(evb), exec_(std::make_shared<MoQFollyExecutorImpl>(&evb)) {
    std::tie(clientWt_, serverWt_) =
        proxygen::test::FakeSharedWebTransport::makeSharedWebTransport();
    clientWt_->setDeliveryExecutor(&evb);
    serverWt_->setDeliveryExecutor(&evb);
    client = std::make_shared<MoQRelaySession>(
        folly::MaybeManagedPtr<proxygen::WebTransport>(clientWt_.get()),
        version,
        exec_
    );
    serverWt_->setPeerHandler(client.get());
    server = std::make_shared<MoqxRelaySession>(
        std::string(kListener),
        folly::MaybeManagedPtr<proxygen::WebTransport>(serverWt_.get()),
        version,
        callback,
        exec_
    );
    clientWt_->setPeerHandler(server.get());
    if (fixedUid) {
      server->addExtension(std::make_shared<SessionUidExtension>(*fixedUid));
    } else {
      context.onNewSession(context.listenerMatcher(kListener), server);
    }
  }

  ~SessionPair() {
    client->close(SessionCloseErrorCode::NO_ERROR);
    server->close(SessionCloseErrorCode::NO_ERROR);
    evb_.loopOnce(EVLOOP_NONBLOCK);
  }

  // Runs the SETUP exchange and returns the server's SETUP as the client parsed it.
  Setup handshake(Setup clientSetup = {}) {
    client->start();
    server->start();
    if (useUniControlStreams(client->getNegotiatedVersion())) {
      // As MoQServerBase::handleClientSession does.
      EXPECT_TRUE(server->sendSetup(Setup{}).hasValue());
    }
    return folly::coro::blockingWait(client->setup(std::move(clientSetup)), &evb_);
  }

  RecordingSetupCallback callback;
  std::shared_ptr<MoQRelaySession> client;
  std::shared_ptr<MoqxRelaySession> server;

private:
  folly::EventBase& evb_;
  std::shared_ptr<MoQExecutor> exec_;
  std::unique_ptr<proxygen::test::FakeSharedWebTransport> clientWt_;
  std::unique_ptr<proxygen::test::FakeSharedWebTransport> serverWt_;
};

class SessionUidTest : public ::testing::TestWithParam<uint64_t> {
protected:
  SessionUidTest()
      : context_(
            {{"svc",
              config::ServiceConfig{
                  .match = {config::ServiceConfig::MatchEntry{
                      .authority = config::ServiceConfig::MatchEntry::AnyAuthority{},
                      .path = config::ServiceConfig::MatchEntry::PrefixPath{"/"},
                  }},
                  .listeners = {std::string(kListener)},
                  .cache = {100, 3},
              }}},
            "test-relay"
        ) {}

  folly::EventBase evb_;
  MoqxRelayContext context_;
};

std::optional<uint64_t> uidOf(const Setup& setup) {
  const auto* param = setup.params.getFirstParam(SessionUidExtension::kSessionUidOption);
  return param ? std::optional<uint64_t>(param->asUint64) : std::nullopt;
}

bool sendsUid(uint64_t version) {
  return getDraftMajorVersion(version) >= 18;
}

TEST(SessionUidEncodingTest, TheOptionIsTheIdAsAnIntegerOnDraft18AndLater) {
  const uint64_t uid = 0xfedcba9876543210ULL;
  EXPECT_EQ(sessionUidText(uid), "fedcba9876543210");
  EXPECT_EQ(sessionUidText(0x1f), "000000000000001f");

  SessionUidExtension extension(uid);
  EXPECT_TRUE(extension.getSetupOptions(kVersionDraft16).empty());
  for (auto version : {kVersionDraft18, kVersionDraft22}) {
    auto options = extension.getSetupOptions(version);
    ASSERT_EQ(options.size(), 1u);
    EXPECT_EQ(options[0].key, SessionUidExtension::kSessionUidOption);
    EXPECT_EQ(options[0].asUint64, uid);
  }
}

// The client is moxygen's, which does not know the option and still completes SETUP.
TEST_P(SessionUidTest, TheServerSetupCarriesTheSessionsMlogId) {
  SessionPair pair(evb_, GetParam(), context_);
  auto serverSetup = pair.handshake();
  if (sendsUid(GetParam())) {
    EXPECT_EQ(uidOf(serverSetup), std::optional<uint64_t>(pair.server->mlogSessionId()));
  } else {
    EXPECT_EQ(uidOf(serverSetup), std::nullopt);
  }
}

// An ID that needs all 64 bits, which a 62-bit QUIC varint could not carry.
TEST_P(SessionUidTest, AnIdThatNeedsAll64BitsArrivesWhole) {
  if (!sendsUid(GetParam())) {
    GTEST_SKIP() << "draft 16 gets no SESSION_UID";
  }
  const uint64_t uid = 0xfedcba9876543210ULL;
  SessionPair pair(evb_, GetParam(), context_, uid);
  EXPECT_EQ(uidOf(pair.handshake()), std::optional<uint64_t>(uid));
}

TEST_P(SessionUidTest, EachSessionHasItsOwnId) {
  SessionPair first(evb_, GetParam(), context_);
  SessionPair second(evb_, GetParam(), context_);
  auto firstUid = uidOf(first.handshake());
  auto secondUid = uidOf(second.handshake());
  EXPECT_NE(first.server->mlogSessionId(), second.server->mlogSessionId());
  if (sendsUid(GetParam())) {
    ASSERT_TRUE(firstUid && secondUid);
    EXPECT_NE(*firstUid, *secondUid);
  }
}

TEST_P(SessionUidTest, AClientsSessionUidIsIgnored) {
  SessionPair pair(evb_, GetParam(), context_);
  moxygen::Setup clientSetup;
  ASSERT_TRUE(clientSetup.params
                  .insertParam(SetupParameter(SessionUidExtension::kSessionUidOption, uint64_t(7)))
                  .hasValue());
  auto serverSetup = pair.handshake(std::move(clientSetup));
  EXPECT_EQ(pair.callback.clientSentUid, std::optional<bool>(true));
  if (sendsUid(GetParam())) {
    EXPECT_EQ(uidOf(serverSetup), std::optional<uint64_t>(pair.server->mlogSessionId()));
  }
  EXPECT_FALSE(pair.server->isClosed());
}

TEST_P(SessionUidTest, TheAccessLogCarriesTheSameId) {
  auto accessLog = std::make_shared<CapturingAccessLog>();
  context_.setAccessLog(accessLog);
  SessionPair pair(evb_, GetParam(), context_);
  auto serverSetup = pair.handshake();
  auto accessLogContext = MoqxRelaySession::accessLogContextOf(*pair.server);
  ASSERT_NE(accessLogContext, nullptr);
  accessLogContext->write(logging::AccessLogEvent::SETUP, false, [](logging::AccessLogRecord&) {});
  ASSERT_EQ(accessLog->records.size(), 1u);
  const auto& uid = accessLog->records[0]->session->sessionUid;
  EXPECT_EQ(uid, sessionUidText(pair.server->mlogSessionId()));
  if (sendsUid(GetParam())) {
    ASSERT_TRUE(uidOf(serverSetup).has_value());
    EXPECT_EQ(uid, sessionUidText(*uidOf(serverSetup)));
  }
}

INSTANTIATE_TEST_SUITE_P(
    Drafts,
    SessionUidTest,
    ::testing::Values(kVersionDraft16, kVersionDraft18, kVersionDraft22),
    [](const auto& info) { return "d" + std::to_string(getDraftMajorVersion(info.param)); }
);

} // namespace
