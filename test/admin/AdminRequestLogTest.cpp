/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <folly/Conv.h>
#include <folly/io/IOBuf.h>
#include <proxygen/httpserver/Mocks.h>
#include <proxygen/lib/http/HTTPMessage.h>

#include "admin/AdminRequestLog.h"
#include "logging/access/LineSink.h"
#include "logging/access/MoqxAccessLog.h"
#include "logging/access/TemplateEncoder.h"

namespace openmoq::moqx::admin {

namespace {

using ::testing::HasSubstr;
using ::testing::NiceMock;
using ::testing::StartsWith;

class CapturingLog : public AdminRequestLog {
public:
  void write(const AdminRequestRecord& record) override { records.push_back(record); }

  std::vector<AdminRequestRecord> records;
};

class AdminRequestLogTest : public ::testing::Test {
protected:
  // Starts a request through the filter. The filter deletes itself when the request ends.
  void start(proxygen::HTTPMethod method, const std::string& url) {
    proxygen::HTTPMessage msg;
    msg.setMethod(method);
    msg.setURL(url);
    msg.setClientAddress(folly::SocketAddress("::1", 4321));
    AdminRequestLogFilterFactory factory(log_);
    filter_ = factory.onRequest(&upstream_, &msg);
    filter_->setResponseHandler(&downstream_);
    filter_->onRequest(std::make_unique<proxygen::HTTPMessage>(msg));
    response_ = dynamic_cast<proxygen::ResponseHandler*>(filter_);
  }

  void sendHeaders(uint16_t status) {
    proxygen::HTTPMessage msg;
    msg.setStatusCode(status);
    response_->sendHeaders(msg);
  }

  std::shared_ptr<CapturingLog> log_{std::make_shared<CapturingLog>()};
  NiceMock<proxygen::MockRequestHandler> upstream_;
  NiceMock<proxygen::MockResponseHandler> downstream_{&upstream_};
  proxygen::RequestHandler* filter_{nullptr};
  proxygen::ResponseHandler* response_{nullptr};
};

TEST_F(AdminRequestLogTest, ACompleteRequestRecordsItsStatusAndBytes) {
  start(proxygen::HTTPMethod::POST, "/cache/purge?ns=a");
  filter_->onBody(folly::IOBuf::copyBuffer("abc"));
  filter_->onEOM();
  sendHeaders(200);
  response_->sendBody(folly::IOBuf::copyBuffer("hello"));
  response_->sendEOM();
  filter_->requestComplete();

  ASSERT_EQ(log_->records.size(), 1);
  const auto& record = log_->records[0];
  EXPECT_EQ(record.method, "POST");
  EXPECT_EQ(record.path, "/cache/purge");
  EXPECT_EQ(record.status, 200);
  EXPECT_EQ(record.bytesIn, 3);
  EXPECT_EQ(record.bytesOut, 5);
  EXPECT_FALSE(record.error);
  auto line = formatAdminRequest(record);
  EXPECT_THAT(line, StartsWith("admin POST /cache/purge status=200 peer=[::1]:4321 ms="));
  EXPECT_THAT(line, HasSubstr(" bytes_in=3 bytes_out=5"));
  EXPECT_THAT(line, ::testing::Not(HasSubstr("error=")));
}

TEST_F(AdminRequestLogTest, AReadErrorBeforeTheResponseRecordsProxygensBadRequest) {
  start(proxygen::HTTPMethod::POST, "/cache/purge");
  filter_->onError(proxygen::kErrorRead);

  ASSERT_EQ(log_->records.size(), 1);
  EXPECT_EQ(log_->records[0].status, 400);
  EXPECT_EQ(log_->records[0].error, proxygen::kErrorRead);
  EXPECT_THAT(
      formatAdminRequest(log_->records[0]),
      HasSubstr(folly::to<std::string>(" error=", proxygen::getErrorString(proxygen::kErrorRead)))
  );
}

TEST_F(AdminRequestLogTest, AnErrorAfterTheResponseStartedKeepsItsStatus) {
  start(proxygen::HTTPMethod::GET, "/metrics");
  filter_->onEOM();
  sendHeaders(200);
  filter_->onError(proxygen::kErrorWrite);

  ASSERT_EQ(log_->records.size(), 1);
  EXPECT_EQ(log_->records[0].status, 200);
  EXPECT_EQ(log_->records[0].error, proxygen::kErrorWrite);
}

TEST_F(AdminRequestLogTest, AnAbortAfterTheHeadersLogsTheStatusAndTheError) {
  start(proxygen::HTTPMethod::GET, "/state");
  filter_->onEOM();
  sendHeaders(200);
  response_->sendAbort(folly::none);
  filter_->requestComplete();

  ASSERT_EQ(log_->records.size(), 1);
  EXPECT_EQ(log_->records[0].status, 200);
  EXPECT_EQ(log_->records[0].error, proxygen::kErrorStreamAbort);
  EXPECT_THAT(formatAdminRequest(log_->records[0]), HasSubstr("status=200 "));
}

class CapturingTransport : public logging::AccessLogTransport {
public:
  explicit CapturingTransport(std::shared_ptr<std::string> out) : out_(std::move(out)) {}

  folly::coro::Task<logging::AccessLogWriteResult>
  write(const folly::IOBuf& data, std::span<const size_t>) override {
    out_->append(data.to<std::string>());
    co_return logging::AccessLogWriteResult{};
  }
  folly::coro::Task<void> close() override { co_return; }

private:
  std::shared_ptr<std::string> out_;
};

std::shared_ptr<logging::MoqxAccessLog>
adminAccessLog(std::shared_ptr<std::string> out, bool selectAdmin) {
  auto relayInfo = std::make_shared<const logging::AccessLogRelayInfo>();
  auto encoder = logging::makeTemplateEncoder(
      {{"admin", "$event $peer $method $path $http_status $status $bytes_in $bytes_out $error_class"
       },
       {"session", "$event"},
       {"request", "$event"}},
      {},
      {}
  );
  CHECK(encoder.hasValue()) << encoder.error();
  std::vector<std::unique_ptr<logging::AccessLogSink>> sinks;
  sinks.push_back(std::make_unique<logging::LineSink>(
      logging::AccessLogSinkOptions{.name = "main", .batchRecords = 1},
      relayInfo,
      std::move(*encoder),
      std::make_unique<CapturingTransport>(std::move(out))
  ));
  logging::AccessLogServices services;
  if (selectAdmin) {
    logging::AccessLogSinkSelection selection;
    selection.events[size_t(logging::AccessLogEvent::ADMIN)] = true;
    services.admin.sinks.push_back(selection);
  }
  return std::make_shared<logging::MoqxAccessLog>(
      relayInfo,
      std::move(sinks),
      std::move(services),
      1024
  );
}

TEST_F(AdminRequestLogTest, TheAccessLogWritesAdminRequestsWhenASinkSelectsThem) {
  auto out = std::make_shared<std::string>();
  auto accessLog = adminAccessLog(out, true);
  accessLog->start();
  auto requestLog = makeAdminRequestLog(accessLog);
  ASSERT_TRUE(std::dynamic_pointer_cast<AccessLogAdminRequestLog>(requestLog));
  EXPECT_TRUE(std::dynamic_pointer_cast<XlogAdminRequestLog>(requestLog));

  AdminRequestRecord ok{
      .method = "GET",
      .path = "/info",
      .peer = folly::SocketAddress("::1", 4321),
      .status = 200,
      .bytesOut = 100,
  };
  requestLog->write(ok);
  AdminRequestRecord failed{
      .method = "POST",
      .path = "/cache/purge",
      .peer = folly::SocketAddress("::1", 4322),
      .status = 400,
      .bytesIn = 2,
      .error = proxygen::kErrorRead,
  };
  requestLog->write(failed);
  accessLog->stop(std::chrono::steady_clock::now() + std::chrono::seconds(5));

  EXPECT_EQ(
      *out,
      folly::to<std::string>(
          "ADMIN [::1]:4321 GET /info 200 ok 0 100 -\n",
          "ADMIN [::1]:4322 POST /cache/purge 400 error 2 0 ",
          proxygen::getErrorString(proxygen::kErrorRead),
          "\n"
      )
  );
}

TEST_F(AdminRequestLogTest, WithoutAnAdminSinkOnlyTheRelayLogTakesAdminRequests) {
  auto accessLog = adminAccessLog(std::make_shared<std::string>(), false);
  EXPECT_FALSE(std::dynamic_pointer_cast<AccessLogAdminRequestLog>(makeAdminRequestLog(accessLog)));
  EXPECT_FALSE(std::dynamic_pointer_cast<AccessLogAdminRequestLog>(makeAdminRequestLog(nullptr)));
}

} // namespace

} // namespace openmoq::moqx::admin
