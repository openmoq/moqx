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

} // namespace

} // namespace openmoq::moqx::admin
