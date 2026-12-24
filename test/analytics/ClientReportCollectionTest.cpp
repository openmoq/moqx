/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/ClientReportCollection.h"
#include "analytics/ReportRequest.h"

#include <string>
#include <vector>

#include <folly/portability/GTest.h>

namespace openmoq::moqx::analytics {
namespace {

using moxygen::ObjectHeader;
using moxygen::ObjectPublishStatus;
using moxygen::ObjectStatus;

class RecordingSink : public AnalyticsSink {
public:
  void clientReport(ClientReport report) override { reports.push_back(std::move(report)); }

  std::vector<ClientReport> reports;
};

class RecordingHandle : public moxygen::SubscriptionHandle {
public:
  void unsubscribe(moxygen::ResetStreamErrorCode) override { unsubscribed = true; }
  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    moxygen::RequestOk ok;
    ok.requestID = update.requestID;
    co_return ok;
  }

  bool unsubscribed{false};
};

moxygen::Payload payload(std::string_view text) {
  return folly::IOBuf::copyBuffer(text);
}

class ClientReportCollectionTest : public ::testing::Test {
protected:
  std::shared_ptr<moxygen::SubgroupConsumer> subgroup() {
    auto subgroup = collection_->beginSubgroup(1, 0, moxygen::kDefaultPriority, {});
    EXPECT_TRUE(subgroup.hasValue());
    return *subgroup;
  }

  // As a client's PUBLISH would.
  void publish() {
    moxygen::PublishRequest pub;
    pub.requestID = moxygen::RequestID(4);
    EXPECT_TRUE(collection_->published(pub, std::make_shared<RecordingHandle>()).hasValue());
  }

  RecordingSink sink_;
  ClientReportSettings settings_{
      .mode = ClientReportSettings::Mode::Publish,
      .interval = std::chrono::milliseconds(2000),
      .sets = {"session", "playback"},
  };
  std::shared_ptr<ClientReportCollection> collection_{
      std::make_shared<ClientReportCollection>(sink_, settings_, 42, 0x1f)
  };
};

TEST_F(ClientReportCollectionTest, EachObjectOfAStreamIsOneReport) {
  auto stream = subgroup();
  EXPECT_TRUE(stream->object(0, payload("{\"sequence\":0}"), {}, false).hasValue());
  EXPECT_TRUE(stream->object(1, payload("{\"sequence\":1}"), {}, false).hasValue());

  ASSERT_EQ(sink_.reports.size(), 2u);
  EXPECT_EQ(sink_.reports[0].body, "{\"sequence\":0}");
  EXPECT_EQ(sink_.reports[1].body, "{\"sequence\":1}");
  EXPECT_EQ(sink_.reports[0].sessionId, 42u);
  EXPECT_EQ(sink_.reports[0].sessionUid, 0x1fu);
  EXPECT_NE(sink_.reports[0].arrival, std::chrono::system_clock::time_point());
}

TEST_F(ClientReportCollectionTest, AnObjectThatArrivesInPartsIsOneReport) {
  auto stream = subgroup();
  EXPECT_TRUE(stream->beginObject(0, 6, payload("abc"), {}).hasValue());
  EXPECT_TRUE(sink_.reports.empty());
  auto status = stream->objectPayload(payload("def"), false);
  ASSERT_TRUE(status.hasValue());
  EXPECT_EQ(*status, ObjectPublishStatus::DONE);

  ASSERT_EQ(sink_.reports.size(), 1u);
  EXPECT_EQ(sink_.reports[0].body, "abcdef");
}

TEST_F(ClientReportCollectionTest, AnObjectWithoutAPayloadIsSkipped) {
  auto stream = subgroup();
  EXPECT_TRUE(stream->object(0, nullptr, {}, false).hasValue());
  EXPECT_TRUE(stream->endOfGroup(1).hasValue());
  EXPECT_TRUE(collection_
                  ->objectStream(
                      ObjectHeader(2, 0, 0, moxygen::kDefaultPriority, ObjectStatus::END_OF_GROUP),
                      nullptr,
                      true
                  )
                  .hasValue());

  EXPECT_TRUE(sink_.reports.empty());
  EXPECT_EQ(collection_->dropped(), 0u);
}

TEST_F(ClientReportCollectionTest, ASingleObjectStreamAndADatagramAreReports) {
  EXPECT_TRUE(collection_
                  ->objectStream(
                      ObjectHeader(1, 0, 0, moxygen::kDefaultPriority, uint64_t{2}),
                      payload("{}"),
                      true
                  )
                  .hasValue());
  EXPECT_TRUE(collection_
                  ->datagram(
                      ObjectHeader(2, 0, 0, moxygen::kDefaultPriority, uint64_t{2}),
                      payload("[]"),
                      true
                  )
                  .hasValue());

  ASSERT_EQ(sink_.reports.size(), 2u);
  EXPECT_EQ(sink_.reports[0].body, "{}");
  EXPECT_EQ(sink_.reports[1].body, "[]");
}

TEST_F(ClientReportCollectionTest, AnObjectOverTheSizeCapIsDroppedAndCounted) {
  const std::string big(ClientReportCollection::kMaxReportBytes + 1, 'x');
  auto stream = subgroup();
  EXPECT_TRUE(stream->object(0, payload(big), {}, false).hasValue());
  // Declared too long: its parts are not kept.
  EXPECT_TRUE(stream->beginObject(1, big.size(), payload("xxx"), {}).hasValue());
  auto status = stream->objectPayload(payload(big.substr(3)), false);
  ASSERT_TRUE(status.hasValue());
  EXPECT_EQ(*status, ObjectPublishStatus::DONE);
  EXPECT_TRUE(sink_.reports.empty());
  EXPECT_EQ(collection_->dropped(), 2u);

  // An object at the cap is kept, and so is the next one on the stream.
  const std::string atCap(ClientReportCollection::kMaxReportBytes, 'y');
  EXPECT_TRUE(stream->object(2, payload(atCap), {}, false).hasValue());
  ASSERT_EQ(sink_.reports.size(), 1u);
  EXPECT_EQ(sink_.reports[0].body.size(), atCap.size());
}

TEST_F(ClientReportCollectionTest, UnfinishedObjectsShareOneBudgetAcrossStreams) {
  const size_t part = ClientReportCollection::kMaxReportBytes - 1;
  const std::string most(part, 'x');
  std::vector<std::shared_ptr<moxygen::SubgroupConsumer>> streams;
  // Each stream holds an object that lacks its last byte.
  for (size_t held = 0; held + part <= ClientReportCollection::kMaxPartialBytes; held += part) {
    streams.push_back(subgroup());
    EXPECT_TRUE(streams.back()->beginObject(0, part + 1, payload(most), {}).hasValue());
  }
  EXPECT_EQ(collection_->dropped(), 0u);

  // One more is over the budget: dropped, and its stream goes on.
  auto extra = subgroup();
  EXPECT_TRUE(extra->beginObject(0, part + 1, payload(most), {}).hasValue());
  EXPECT_EQ(collection_->dropped(), 1u);
  auto status = extra->objectPayload(payload("x"), false);
  ASSERT_TRUE(status.hasValue());
  EXPECT_EQ(*status, ObjectPublishStatus::DONE);
  EXPECT_TRUE(sink_.reports.empty());

  // A stream that ends gives its share back.
  streams.back()->reset(moxygen::ResetStreamErrorCode::CANCELLED);
  EXPECT_TRUE(extra->beginObject(1, part + 1, payload(most), {}).hasValue());
  EXPECT_TRUE(extra->objectPayload(payload("x"), false).hasValue());
  EXPECT_EQ(collection_->dropped(), 1u);
  ASSERT_EQ(sink_.reports.size(), 1u);
  EXPECT_EQ(sink_.reports[0].body.size(), part + 1);

  // So does one whose object completes.
  EXPECT_TRUE(streams.front()->objectPayload(payload("x"), false).hasValue());
  EXPECT_EQ(sink_.reports.size(), 2u);
}

TEST_F(ClientReportCollectionTest, AResetStreamLosesOnlyItsUnfinishedObject) {
  auto stream = subgroup();
  EXPECT_TRUE(stream->beginObject(0, 6, payload("abc"), {}).hasValue());
  stream->reset(moxygen::ResetStreamErrorCode::CANCELLED);
  auto next = subgroup();
  EXPECT_TRUE(next->object(0, payload("{}"), {}, false).hasValue());

  ASSERT_EQ(sink_.reports.size(), 1u);
  EXPECT_EQ(sink_.reports[0].body, "{}");
}

TEST_F(ClientReportCollectionTest, APublishIsTakenOnceAtATime) {
  moxygen::PublishRequest pub;
  pub.requestID = moxygen::RequestID(4);
  auto handle = std::make_shared<RecordingHandle>();
  auto first = collection_->published(pub, handle);
  ASSERT_TRUE(first.hasValue());
  EXPECT_EQ(first->consumer, collection_);

  pub.requestID = moxygen::RequestID(6);
  auto second = collection_->published(pub, std::make_shared<RecordingHandle>());
  ASSERT_TRUE(second.hasError());
  EXPECT_EQ(second.error().errorCode, moxygen::PublishErrorCode::DUPLICATE_SUBSCRIPTION);

  // After the client ends it, it may PUBLISH again.
  moxygen::PublishDone done;
  done.requestID = moxygen::RequestID(4);
  EXPECT_TRUE(collection_->publishDone(done).hasValue());
  EXPECT_TRUE(collection_->published(pub, std::make_shared<RecordingHandle>()).hasValue());

  collection_->stop();
  EXPECT_FALSE(handle->unsubscribed);
}

TEST_F(ClientReportCollectionTest, InSubscribeModeAPublishIsRefused) {
  settings_.mode = ClientReportSettings::Mode::Subscribe;
  moxygen::PublishRequest pub;
  auto refused = collection_->published(pub, std::make_shared<RecordingHandle>());
  ASSERT_TRUE(refused.hasError());
  EXPECT_EQ(refused.error().errorCode, moxygen::PublishErrorCode::UNINTERESTED);
}

TEST_F(ClientReportCollectionTest, APublishIsRateCappedAfterABurst) {
  publish();
  auto stream = subgroup();
  for (uint64_t i = 0; i < 6; ++i) {
    EXPECT_TRUE(stream->object(i, payload("{}"), {}, false).hasValue());
  }

  EXPECT_EQ(sink_.reports.size(), 4u);
  EXPECT_EQ(collection_->rateDropped(), 2u);
  EXPECT_EQ(collection_->dropped(), 0u);
}

TEST_F(ClientReportCollectionTest, ADroppedReportsRequestStillApplies) {
  publish();
  auto stream = subgroup();
  for (uint64_t i = 0; i < 4; ++i) {
    EXPECT_TRUE(stream->object(i, payload("{}"), {}, false).hasValue());
  }
  EXPECT_FALSE(collection_->clientInterval().has_value());
  EXPECT_TRUE(
      stream
          ->object(4, payload(R"({"sets":[],"reportRequest":{"reportInterval":5000}})"), {}, false)
          .hasValue()
  );

  EXPECT_EQ(collection_->rateDropped(), 1u);
  EXPECT_EQ(collection_->clientInterval(), std::chrono::milliseconds(5000));
}

TEST_F(ClientReportCollectionTest, TheClientsRequestStaysUntilWithdrawn) {
  auto stream = subgroup();
  EXPECT_TRUE(stream->object(0, payload(R"({"reportRequest":{"reportInterval":5000}})"), {}, false)
                  .hasValue());
  EXPECT_EQ(collection_->clientInterval(), std::chrono::milliseconds(5000));
  // A report without one keeps it, and so does a value that is not a map.
  EXPECT_TRUE(stream->object(1, payload(R"({"sets":[]})"), {}, false).hasValue());
  EXPECT_TRUE(stream->object(2, payload(R"({"reportRequest":7})"), {}, false).hasValue());
  EXPECT_EQ(collection_->clientInterval(), std::chrono::milliseconds(5000));

  EXPECT_TRUE(stream->object(3, payload(R"({"reportRequest":{}})"), {}, false).hasValue());
  EXPECT_FALSE(collection_->clientInterval().has_value());
}

TEST_F(ClientReportCollectionTest, TheRelaysRequestNamesTheSetsAndTheInterval) {
  EXPECT_EQ(
      publishRequestJson(settings_),
      R"({"metricSets":["session","playback"],"reportInterval":2000})"
  );
}

TEST(ReportRequestTest, OnlyTheRequestIsDecoded) {
  using Kind = ReportRequest::Kind;
  EXPECT_EQ(findReportRequest(R"({"sets":[{"type":"session"}]})").kind, Kind::Absent);
  EXPECT_EQ(findReportRequest("not json at all").kind, Kind::Absent);
  EXPECT_EQ(findReportRequest(R"({"reportRequest" : {} })").kind, Kind::Withdrawn);
  EXPECT_EQ(findReportRequest(R"({"reportRequest":[1]})").kind, Kind::Invalid);
  EXPECT_EQ(findReportRequest(R"({"reportRequest":null})").kind, Kind::Invalid);
  EXPECT_EQ(findReportRequest(R"({"reportRequest":{"metricSets":["a")").kind, Kind::Invalid);

  // The rest of the report need not parse.
  auto request = findReportRequest(
      R"({"sets":[broken,"reportRequest":{"metricSets":["session","}"],"reportInterval":3000},)"
  );
  EXPECT_EQ(request.kind, Kind::Present);
  EXPECT_EQ(request.interval, std::chrono::milliseconds(3000));

  request = findReportRequest(R"({"reportRequest":{"metricSets":["session"]}})");
  EXPECT_EQ(request.kind, Kind::Present);
  EXPECT_FALSE(request.interval.has_value());

  request = findReportRequest(R"({"reportRequest":{"reportInterval":"soon"}})");
  EXPECT_EQ(request.kind, Kind::Present);
  EXPECT_FALSE(request.interval.has_value());
}

} // namespace
} // namespace openmoq::moqx::analytics
