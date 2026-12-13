/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricObject.h"

#include <gtest/gtest.h>

#include <memory>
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

// One object on a subgroup stream, written with moxygen's writer for header
// bits and statuses FabricSubgroupWriter never sends.
std::vector<uint8_t>
rawSubgroup(bool endOfGroup, moxygen::ObjectStatus status, const std::string& payload) {
  moxygen::MoQFrameWriter raw(moxygen::kVersionDraft18);
  moxygen::ObjectHeader header;
  header.group = 9;
  header.subgroup = 2;
  header.id = 4;
  header.priority = 6;
  header.status = status;
  header.length = payload.size();
  moxygen::SubgroupOptions options;
  options.hasExtensions = true;
  options.subgroupIDFormat = moxygen::SubgroupIDFormat::Present;
  options.hasEndOfGroup = endOfGroup;
  const auto streamType = moxygen::getSubgroupStreamType(
      moxygen::kVersionDraft18,
      moxygen::SubgroupIDFormat::Present,
      true,
      endOfGroup,
      true,
      false
  );
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  EXPECT_TRUE(raw.writeSubgroupHeader(queue, moxygen::TrackAlias(42), header, options));
  moxygen::Payload body = payload.empty() ? nullptr : folly::IOBuf::copyBuffer(payload);
  EXPECT_TRUE(raw.writeStreamObject(queue, streamType, header, std::move(body), false));
  auto buf = queue.move();
  auto bytes = buf->coalesce();
  return {bytes.begin(), bytes.end()};
}

bool feed(FabricStreamReader& reader, const std::vector<uint8_t>& bytes, bool endOfStream) {
  return reader.ingest(bytes.data(), bytes.size(), endOfStream);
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
  EXPECT_FALSE(events[0].options.beginsWithFirstObject);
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
  for (uint64_t type = 1; type <= 15; type += 2) {
    oversized.extensions.insertMutableExtension(
        moxygen::Extension(type, folly::IOBuf::copyBuffer(std::string(1000, 'x')))
    );
  }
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
  EXPECT_FALSE(events.back().object.lastInGroup);

  auto endOfGroup = rawSubgroup(true, moxygen::ObjectStatus::NORMAL, "hi");
  FabricStreamReader endReader(moxygen::kVersionDraft18);
  ASSERT_TRUE(feed(endReader, endOfGroup, true));
  events = endReader.take();
  ASSERT_GE(events.size(), 2u);
  EXPECT_TRUE(events[0].options.hasEndOfGroup);
  EXPECT_TRUE(events[1].fin);
  EXPECT_TRUE(events[1].object.lastInGroup);
}

TEST(FabricObjectTest, EndOfGroupSurvivesSplitDelivery) {
  const auto bytes = rawSubgroup(true, moxygen::ObjectStatus::NORMAL, "hi");
  const std::vector<uint8_t> head(bytes.begin(), bytes.end() - 1);
  const std::vector<uint8_t> tail(bytes.end() - 1, bytes.end());

  // The last payload byte arrives with the FIN, then separately before an empty FIN.
  for (const bool separateFin : {false, true}) {
    FabricStreamReader reader(moxygen::kVersionDraft18);
    ASSERT_TRUE(feed(reader, head, false));
    ASSERT_TRUE(feed(reader, tail, !separateFin));
    if (separateFin) {
      ASSERT_TRUE(reader.ingest(nullptr, 0, true));
    }
    auto events = reader.take();
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[1].object.payload, (std::vector<uint8_t>{'h', 'i'}));
    EXPECT_EQ(events[2].kind, FabricStreamReader::Event::Kind::End);
    EXPECT_TRUE(events[2].object.lastInGroup);
  }

  FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
  auto plain = writer.write(sampleObject(), true);
  ASSERT_TRUE(plain.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(feed(reader, *plain, false));
  ASSERT_TRUE(reader.ingest(nullptr, 0, true));
  auto events = reader.take();
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[2].kind, FabricStreamReader::Event::Kind::End);
  EXPECT_FALSE(events[2].object.lastInGroup);
}

TEST(FabricObjectTest, RejectsFinInsideObject) {
  FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
  auto bytes = writer.write(sampleObject(), true);
  ASSERT_TRUE(bytes.has_value());
  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(bytes->data(), bytes->size() - 1, false));
  EXPECT_FALSE(reader.ingest(nullptr, 0, true));
  EXPECT_TRUE(reader.failed());

  FabricStreamReader complete(moxygen::kVersionDraft18);
  ASSERT_TRUE(feed(complete, *bytes, false));
  EXPECT_TRUE(complete.ingest(nullptr, 0, true));
}

TEST(FabricObjectTest, RejectsReservedStreamStatus) {
  FabricStreamReader reader(moxygen::kVersionDraft18);
  EXPECT_FALSE(feed(reader, rawSubgroup(false, moxygen::ObjectStatus{1}, ""), false));

  FabricStreamReader endOfGroup(moxygen::kVersionDraft18);
  EXPECT_TRUE(feed(endOfGroup, rawSubgroup(false, moxygen::ObjectStatus::END_OF_GROUP, ""), false));
}

TEST(FabricObjectTest, ReadsChunksLargerThanOneFrame) {
  FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
  auto first = sampleObject();
  first.payload.assign(600 * 1024, std::uint8_t{1});
  auto second = first;
  second.objectId = 5;
  second.payload.assign(600 * 1024, std::uint8_t{2});
  auto firstBytes = writer.write(first, true);
  auto secondBytes = writer.write(second, false);
  ASSERT_TRUE(firstBytes.has_value());
  ASSERT_TRUE(secondBytes.has_value());
  auto chunk = std::make_shared<std::vector<uint8_t>>(*firstBytes);
  chunk->insert(chunk->end(), secondBytes->begin(), secondBytes->end());

  FabricStreamReader reader(moxygen::kVersionDraft18);
  ASSERT_TRUE(reader.ingest(chunk, true));
  auto events = reader.take();
  ASSERT_EQ(events.size(), 4u);
  EXPECT_EQ(events[1].object.payload, first.payload);
  EXPECT_EQ(events[2].object.payload, second.payload);
  EXPECT_EQ(events[3].kind, FabricStreamReader::Event::Kind::End);

  FabricStreamReader copied(moxygen::kVersionDraft18);
  ASSERT_TRUE(feed(copied, *chunk, true));
  EXPECT_EQ(copied.take().size(), 4u);
}

TEST(FabricObjectTest, ContinuationMustMatchSubgroup) {
  FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
  ASSERT_TRUE(writer.write(sampleObject(), true).has_value());
  auto same = sampleObject();
  same.objectId = 5;
  EXPECT_TRUE(writer.write(same, false).has_value());

  auto otherGroup = sampleObject();
  otherGroup.objectId = 6;
  otherGroup.group = 10;
  EXPECT_FALSE(writer.write(otherGroup, false).has_value());

  ASSERT_TRUE(writer.write(sampleObject(), true).has_value());
  auto otherPriority = sampleObject();
  otherPriority.objectId = 6;
  otherPriority.priority = 9;
  EXPECT_FALSE(writer.write(otherPriority, false).has_value());
  EXPECT_TRUE(writer.write(otherPriority, true).has_value());
}

TEST(FabricObjectTest, EncodesOnlyWhatTheParserAccepts) {
  auto endOfGroup = sampleObject();
  endOfGroup.status = static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_GROUP);
  endOfGroup.payload.clear();
  FabricSubgroupWriter bare(42, moxygen::kVersionDraft18);
  EXPECT_TRUE(bare.write(endOfGroup, true).has_value());
  EXPECT_TRUE(encodeFabricDatagram(42, endOfGroup, moxygen::kVersionDraft18).has_value());

  endOfGroup.extensions.insertMutableExtension(moxygen::Extension(2, 7));
  FabricSubgroupWriter withProperty(42, moxygen::kVersionDraft18);
  EXPECT_FALSE(withProperty.write(endOfGroup, true).has_value());
  EXPECT_FALSE(encodeFabricDatagram(42, endOfGroup, moxygen::kVersionDraft18).has_value());

  for (const size_t size : {size_t{1024}, size_t{1025}}) {
    auto object = sampleObject();
    object.extensions.insertMutableExtension(
        moxygen::Extension(1, folly::IOBuf::copyBuffer(std::string(size, 'x')))
    );
    FabricSubgroupWriter writer(42, moxygen::kVersionDraft18);
    auto stream = writer.write(object, true);
    auto datagram = encodeFabricDatagram(42, object, moxygen::kVersionDraft18);
    EXPECT_EQ(stream.has_value(), size == 1024);
    EXPECT_EQ(datagram.has_value(), size == 1024);
    if (datagram) {
      auto decoded =
          decodeFabricDatagram(datagram->data(), datagram->size(), moxygen::kVersionDraft18);
      ASSERT_TRUE(decoded.has_value());
      EXPECT_EQ(decoded->extensions.size(), 1u);
    }
  }

  auto immutable = sampleObject();
  immutable.extensions = moxygen::Extensions(
      {},
      {moxygen::Extension(1, folly::IOBuf::copyBuffer(std::string(1024, 'x')))}
  );
  EXPECT_FALSE(encodeFabricDatagram(42, immutable, moxygen::kVersionDraft18).has_value());

  auto ordinaryImmutable = sampleObject();
  ordinaryImmutable.extensions =
      moxygen::Extensions({}, {moxygen::Extension(1, folly::IOBuf::copyBuffer("ok"))});
  FabricSubgroupWriter ordinaryWriter(42, moxygen::kVersionDraft18);
  auto ordinaryStream = ordinaryWriter.write(ordinaryImmutable, true);
  ASSERT_TRUE(ordinaryStream.has_value());
  FabricStreamReader ordinaryReader(moxygen::kVersionDraft18);
  ASSERT_TRUE(feed(ordinaryReader, *ordinaryStream, false));
  auto ordinaryEvents = ordinaryReader.take();
  ASSERT_EQ(ordinaryEvents.size(), 2u);
  EXPECT_EQ(ordinaryEvents[1].object.extensions.getImmutableExtensions().size(), 1u);
  auto ordinaryDatagram = encodeFabricDatagram(42, ordinaryImmutable, moxygen::kVersionDraft18);
  ASSERT_TRUE(ordinaryDatagram.has_value());
  auto decoded = decodeFabricDatagram(
      ordinaryDatagram->data(),
      ordinaryDatagram->size(),
      moxygen::kVersionDraft18
  );
  EXPECT_TRUE(decoded.has_value());

  // Type 11 is the immutable container itself.
  for (const bool nested : {true, false}) {
    auto container = sampleObject();
    std::vector<moxygen::Extension> exts;
    exts.emplace_back(moxygen::kImmutableExtensionType, folly::IOBuf::create(0));
    container.extensions = nested ? moxygen::Extensions({}, exts) : moxygen::Extensions(exts, {});
    FabricSubgroupWriter containerWriter(42, moxygen::kVersionDraft18);
    EXPECT_FALSE(containerWriter.write(container, true).has_value());
    EXPECT_FALSE(encodeFabricDatagram(42, container, moxygen::kVersionDraft18).has_value());
  }

  auto empty = sampleObject();
  empty.payload.clear();
  EXPECT_TRUE(encodeFabricDatagram(42, empty, moxygen::kVersionDraft18).has_value());
  empty.lastInGroup = true;
  EXPECT_FALSE(encodeFabricDatagram(42, empty, moxygen::kVersionDraft18).has_value());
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

namespace {

std::shared_ptr<const std::vector<uint8_t>> chunk(std::vector<uint8_t> bytes) {
  return std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
}

std::vector<FabricObject> fetchObjects() {
  std::vector<FabricObject> objects;
  for (uint64_t group : {3, 4}) {
    for (uint64_t id : {0, 2}) {
      auto object = sampleObject();
      object.group = group;
      object.subgroup = 0;
      object.objectId = id;
      object.payload.push_back(static_cast<uint8_t>(group * 10 + id));
      objects.push_back(std::move(object));
    }
  }
  objects[1].extensions.insertMutableExtension(moxygen::Extension{0x10, 7});
  return objects;
}

std::vector<uint8_t> bytesOf(const moxygen::Payload& payload) {
  std::vector<uint8_t> out;
  EXPECT_TRUE(appendPayload(out, payload, kMaxFabricPayload));
  return out;
}

// Records the objects a fetch stream delivers.
class RecordingFetchConsumer : public moxygen::FetchConsumer {
public:
  using Result = folly::Expected<folly::Unit, moxygen::MoQPublishError>;

  Result object(
      uint64_t group,
      uint64_t,
      uint64_t objectId,
      moxygen::Payload payload,
      moxygen::Extensions extensions,
      bool,
      bool
  ) override {
    return beginObject(group, 0, objectId, 0, std::move(payload), std::move(extensions));
  }
  Result beginObject(
      uint64_t group,
      uint64_t,
      uint64_t objectId,
      uint64_t,
      moxygen::Payload initial,
      moxygen::Extensions extensions
  ) override {
    FabricObject object;
    object.group = group;
    object.objectId = objectId;
    object.extensions = std::move(extensions);
    object.payload = bytesOf(initial);
    objects.push_back(std::move(object));
    return folly::unit;
  }
  folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError>
  objectPayload(moxygen::Payload payload, bool) override {
    auto more = bytesOf(payload);
    objects.back().payload.insert(objects.back().payload.end(), more.begin(), more.end());
    return moxygen::ObjectPublishStatus::IN_PROGRESS;
  }
  Result endOfGroup(uint64_t, uint64_t, uint64_t, bool) override { return folly::unit; }
  Result endOfTrackAndGroup(uint64_t, uint64_t, uint64_t) override { return endOfFetch(); }
  Result endOfFetch() override {
    ended = true;
    return folly::unit;
  }
  void reset(moxygen::ResetStreamErrorCode) override {}
  folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError>
  awaitReadyToConsume() override {
    return folly::makeSemiFuture<uint64_t>(0);
  }

  std::vector<FabricObject> objects;
  bool ended{false};
};

std::shared_ptr<RecordingFetchConsumer> readFetch(
    moxygen::GroupOrder order,
    const std::vector<std::shared_ptr<const std::vector<uint8_t>>>& chunks
) {
  auto consumer = std::make_shared<RecordingFetchConsumer>();
  FabricFetchReader reader(moxygen::kVersionDraft18, order, consumer);
  for (const auto& data : chunks) {
    EXPECT_TRUE(reader.ingest(data, false));
  }
  EXPECT_TRUE(reader.ingest(nullptr, true));
  EXPECT_TRUE(reader.finished());
  return consumer;
}

std::vector<std::shared_ptr<const std::vector<uint8_t>>>
writeFetch(moxygen::GroupOrder order, const std::vector<FabricObject>& objects) {
  FabricFetchWriter writer(77, order, moxygen::kVersionDraft18);
  std::vector<std::shared_ptr<const std::vector<uint8_t>>> chunks;
  for (const auto& object : objects) {
    auto bytes = writer.write(object);
    EXPECT_TRUE(bytes);
    chunks.push_back(chunk(bytes ? std::move(*bytes) : std::vector<uint8_t>{}));
  }
  return chunks;
}

} // namespace

TEST(FabricObjectTest, FetchRoundTrip) {
  for (auto order : {moxygen::GroupOrder::OldestFirst, moxygen::GroupOrder::NewestFirst}) {
    auto objects = fetchObjects();
    if (order == moxygen::GroupOrder::NewestFirst) {
      std::swap(objects[0], objects[2]);
      std::swap(objects[1], objects[3]);
    }
    auto consumer = readFetch(order, writeFetch(order, objects));
    ASSERT_EQ(consumer->objects.size(), objects.size());
    for (size_t i = 0; i < objects.size(); ++i) {
      EXPECT_EQ(consumer->objects[i].group, objects[i].group);
      EXPECT_EQ(consumer->objects[i].objectId, objects[i].objectId);
      EXPECT_EQ(consumer->objects[i].payload, objects[i].payload);
      EXPECT_EQ(
          consumer->objects[i].extensions.getMutableExtensions().size(),
          objects[i].extensions.getMutableExtensions().size()
      );
    }
    EXPECT_TRUE(consumer->ended);
  }
}

// moq-fabric splits a fetch stream without regard to object boundaries.
TEST(FabricObjectTest, FetchSplitAnywhere) {
  const auto objects = fetchObjects();
  std::vector<std::shared_ptr<const std::vector<uint8_t>>> chunks;
  for (const auto& data : writeFetch(moxygen::GroupOrder::OldestFirst, objects)) {
    for (uint8_t byte : *data) {
      chunks.push_back(chunk({byte}));
    }
  }
  auto consumer = readFetch(moxygen::GroupOrder::OldestFirst, chunks);
  ASSERT_EQ(consumer->objects.size(), objects.size());
  EXPECT_EQ(consumer->objects[3].payload, objects[3].payload);
  EXPECT_TRUE(consumer->ended);
}

TEST(FabricObjectTest, EmptyFetchStreamEnds) {
  auto consumer = readFetch(moxygen::GroupOrder::OldestFirst, {});
  EXPECT_TRUE(consumer->objects.empty());
  EXPECT_TRUE(consumer->ended);
}

TEST(FabricObjectTest, FetchRejectsSubgroupStream) {
  auto consumer = std::make_shared<RecordingFetchConsumer>();
  FabricFetchReader reader(moxygen::kVersionDraft18, moxygen::GroupOrder::OldestFirst, consumer);
  EXPECT_FALSE(reader.ingest(chunk(rawSubgroup(false, moxygen::ObjectStatus::NORMAL, "hi")), false)
  );
}

TEST(FabricObjectTest, FetchWritesOnlyNormalObjects) {
  FabricFetchWriter writer(1, moxygen::GroupOrder::OldestFirst, moxygen::kVersionDraft18);
  auto object = sampleObject();
  object.status = static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_GROUP);
  object.payload.clear();
  EXPECT_FALSE(writer.write(object));
}
