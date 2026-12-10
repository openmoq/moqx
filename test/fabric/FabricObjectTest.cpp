/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricObject.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace openmoq::moqx;

namespace {

FabricObject sampleObject() {
  FabricObject object;
  object.priority = 6;
  object.group = 9;
  object.subgroup = 2;
  object.objectId = 4;
  object.payload = {'h', 'i'};
  return object;
}

} // namespace

TEST(FabricObjectTest, SubgroupRoundTrip) {
  FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
  auto firstObject = sampleObject();
  auto secondObject = firstObject;
  secondObject.objectId = 7;
  secondObject.payload = {'!'};

  auto first = writer.write(firstObject, true);
  ASSERT_TRUE(first.has_value());
  auto second = writer.write(secondObject, false);
  ASSERT_TRUE(second.has_value());

  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(first->data(), first->size(), false));
  auto events = reader.take();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].kind, FabricStreamReader::Event::Kind::Subgroup);
  EXPECT_EQ(events[0].object.group, 9u);
  EXPECT_EQ(events[0].object.subgroup, 2u);
  EXPECT_EQ(events[0].object.priority, 6);
  EXPECT_TRUE(events[0].options.hasExtensions);
  EXPECT_TRUE(events[0].options.beginsWithFirstObject);
  EXPECT_EQ(events[1].kind, FabricStreamReader::Event::Kind::Object);
  EXPECT_EQ(events[1].object.objectId, 4u);
  EXPECT_EQ(events[1].object.payload, firstObject.payload);
  EXPECT_EQ(events[1].object.status, 0);

  ASSERT_TRUE(reader.ingest(second->data(), second->size(), false));
  events = reader.take();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].object.objectId, 7u);
  EXPECT_EQ(events[0].object.payload, secondObject.payload);

  FabricSubgroupWriter zeroWriter(1, moxygen::kVersionDraft18);
  auto zero = sampleObject();
  zero.subgroup = 0;
  zero.objectId = 1;
  auto zeroBytes = zeroWriter.write(zero, true);
  ASSERT_TRUE(zeroBytes.has_value());
  FabricStreamReader zeroReader(moxygen::kVersionDraft18);
  ASSERT_TRUE(zeroReader.ingest(zeroBytes->data(), zeroBytes->size(), false));
  events = zeroReader.take();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].object.subgroup, 0u);
  EXPECT_EQ(events[0].options.subgroupIDFormat, moxygen::SubgroupIDFormat::Zero);
  EXPECT_EQ(events[1].object.objectId, 1u);
}

TEST(FabricObjectTest, RejectedWriteEndsSubgroup) {
  FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
  auto first = sampleObject();
  auto firstBytes = writer.write(first, true);
  ASSERT_TRUE(firstBytes.has_value());

  // The payload fits the cap, but the extensions push the frame past it.
  auto oversized = sampleObject();
  oversized.objectId = 7;
  oversized.payload.assign(kMaxFabricPayload, std::uint8_t{1});
  oversized.extensions.insertMutableExtension(
      moxygen::Extension(1, folly::IOBuf::copyBuffer(std::string(8192, 'x')))
  );
  EXPECT_FALSE(writer.write(oversized, false).has_value());

  auto next = sampleObject();
  next.objectId = 10;
  EXPECT_FALSE(writer.write(next, false).has_value());

  auto restart = writer.write(next, true);
  ASSERT_TRUE(restart.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(restart->data(), restart->size(), false));
  auto events = reader.take();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[1].object.objectId, 10u);

  // A rejected start leaves no subgroup to continue.
  auto badStart = sampleObject();
  badStart.status = 1;
  EXPECT_FALSE(writer.write(badStart, true).has_value());
  EXPECT_FALSE(writer.write(next, false).has_value());
}

TEST(FabricObjectTest, SubgroupFinIsNotEndOfGroup) {
  FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
  auto bytes = writer.write(sampleObject(), true);
  ASSERT_TRUE(bytes.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(bytes->data(), bytes->size(), true));
  auto events = reader.take();
  ASSERT_GE(events.size(), 2u);
  EXPECT_FALSE(events[0].options.hasEndOfGroup);
  EXPECT_TRUE(events[1].fin);
  EXPECT_FALSE(events[1].object.lastInGroup);

  moxygen::MoQFrameWriter raw;
  raw.initializeVersion(moxygen::kVersionDraft18);
  moxygen::ObjectHeader header;
  header.group = 9;
  header.subgroup = 2;
  header.id = 4;
  header.priority = 6;
  header.length = 2;
  moxygen::SubgroupOptions options;
  options.hasExtensions = true;
  options.subgroupIDFormat = moxygen::SubgroupIDFormat::Present;
  options.hasEndOfGroup = true;
  options.beginsWithFirstObject = true;
  const auto streamType = moxygen::getSubgroupStreamType(
      moxygen::kVersionDraft18,
      moxygen::SubgroupIDFormat::Present,
      true,
      true,
      true,
      true
  );
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  ASSERT_TRUE(raw.writeSubgroupHeader(queue, moxygen::TrackAlias(42), header, options));
  auto payload = folly::IOBuf::copyBuffer("hi");
  ASSERT_TRUE(raw.writeStreamObject(queue, streamType, header, std::move(payload), false));
  auto endOfGroupBuf = queue.move();
  auto endOfGroup = endOfGroupBuf->coalesce();
  FabricStreamReader endReader(moxygen::kVersionDraft18);
  ASSERT_TRUE(endReader.ingest(endOfGroup.data(), endOfGroup.size(), true));
  events = endReader.take();
  ASSERT_GE(events.size(), 2u);
  EXPECT_TRUE(events[0].options.hasEndOfGroup);
  EXPECT_TRUE(events[1].fin);
  EXPECT_TRUE(events[1].object.lastInGroup);
}

TEST(FabricObjectTest, DatagramRoundTrip) {
  FabricObject object = sampleObject();
  object.datagram = true;
  object.lastInGroup = true;
  object.priority = 9;
  object.group = 0x0102030405060708ull;
  object.subgroup = 3;
  object.objectId = 11;
  object.payload = {1, 2, 3, 4};

  auto encoded = encodeFabricDatagram(7, object, moxygen::kVersionDraft18);
  ASSERT_TRUE(encoded.has_value());
  auto decoded = decodeFabricDatagram(encoded->data(), encoded->size(), moxygen::kVersionDraft18);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_TRUE(decoded->datagram);
  EXPECT_TRUE(decoded->lastInGroup);
  EXPECT_EQ(decoded->status, 0);
  EXPECT_EQ(decoded->priority, 9);
  EXPECT_EQ(decoded->group, object.group);
  // A MoQT datagram has no subgroup id. The parser leaves it at zero.
  EXPECT_EQ(decoded->subgroup, 0u);
  EXPECT_EQ(decoded->objectId, object.objectId);
  EXPECT_EQ(decoded->payload, object.payload);
}

TEST(FabricObjectTest, Draft16FoldedHashFitsTrackAlias) {
  constexpr uint64_t kHash = (uint64_t{1} << 63) | 0x11;
  EXPECT_GT(kHash, moxygen::kEightByteLimit);
  EXPECT_EQ(moqtTrackAlias(kHash, moxygen::kVersionDraft18), kHash);
  EXPECT_EQ(moqtTrackAlias(kHash, moxygen::kVersionDraft16), uint64_t{0x11});

  FabricObject object = sampleObject();
  object.datagram = true;
  EXPECT_FALSE(encodeFabricDatagram(kHash, object, moxygen::kVersionDraft16).has_value());
  auto encoded = encodeFabricDatagram(
      moqtTrackAlias(kHash, moxygen::kVersionDraft16),
      object,
      moxygen::kVersionDraft16
  );
  ASSERT_TRUE(encoded.has_value());
  auto decoded = decodeFabricDatagram(encoded->data(), encoded->size(), moxygen::kVersionDraft16);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->objectId, object.objectId);
  EXPECT_EQ(decoded->payload, object.payload);

  FabricSubgroupWriter raw(kHash, moxygen::kVersionDraft16);
  EXPECT_FALSE(raw.write(object, true).has_value());
  FabricSubgroupWriter folded(
      moqtTrackAlias(kHash, moxygen::kVersionDraft16),
      moxygen::kVersionDraft16
  );
  auto bytes = folded.write(object, true);
  ASSERT_TRUE(bytes.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft16);
  ASSERT_TRUE(reader.ingest(bytes->data(), bytes->size(), false));
  auto events = reader.take();
  ASSERT_GE(events.size(), 2u);
  EXPECT_EQ(events[1].object.objectId, object.objectId);
  EXPECT_EQ(events[1].object.payload, object.payload);

  auto draft18 = encodeFabricDatagram(kHash, object, moxygen::kVersionDraft18);
  ASSERT_TRUE(draft18.has_value());
}

TEST(FabricObjectTest, RejectsMalformed) {
  FabricObject object = sampleObject();
  object.status = 1;
  FabricSubgroupWriter writer(1, moxygen::kVersionDraft18);
  EXPECT_FALSE(writer.write(object, true).has_value());
  EXPECT_FALSE(encodeFabricDatagram(1, object, moxygen::kVersionDraft18).has_value());

  object.status = 0;
  object.payload.assign(kMaxFabricPayload + 1, std::uint8_t{1});
  EXPECT_FALSE(writer.write(object, true).has_value());
  EXPECT_FALSE(encodeFabricDatagram(1, object, moxygen::kVersionDraft18).has_value());

  object.payload = {'a'};
  auto encoded = encodeFabricDatagram(1, object, moxygen::kVersionDraft18);
  ASSERT_TRUE(encoded.has_value());
  EXPECT_FALSE(decodeFabricDatagram(nullptr, encoded->size(), moxygen::kVersionDraft18).has_value()
  );
  EXPECT_FALSE(decodeFabricDatagram(encoded->data(), 0, moxygen::kVersionDraft18).has_value());
  auto badType = *encoded;
  badType[0] = 0xff;
  EXPECT_FALSE(
      decodeFabricDatagram(badType.data(), badType.size(), moxygen::kVersionDraft18).has_value()
  );

  std::vector<uint8_t> garbage{0x00, 0x01, 0x02};
  EXPECT_FALSE(
      decodeFabricDatagram(garbage.data(), garbage.size(), moxygen::kVersionDraft18).has_value()
  );
}
