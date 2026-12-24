/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "analytics/ClientReportCollection.h"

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

  RecordingSink sink_;
  std::shared_ptr<ClientReportCollection> collection_{
      std::make_shared<ClientReportCollection>(sink_, 42, 0x1f)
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

} // namespace
} // namespace openmoq::moqx::analytics
