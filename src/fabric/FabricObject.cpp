/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricObject.h"

#include <folly/io/Cursor.h>
#include <folly/io/IOBufQueue.h>

namespace openmoq::moqx {
namespace {

constexpr size_t kMaxFrameBytes = kMaxFabricPayload + 4096;

bool validStatus(uint8_t status) {
  return status == static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL) ||
         status == static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_GROUP) ||
         status == static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_TRACK);
}

moxygen::ObjectHeader headerFrom(const FabricObject& object) {
  moxygen::ObjectHeader header;
  header.group = object.group;
  header.subgroup = object.subgroup;
  header.id = object.objectId;
  header.priority = object.priority;
  header.status = static_cast<moxygen::ObjectStatus>(object.status);
  header.extensions = object.extensions;
  const bool hasPayload = header.status == moxygen::ObjectStatus::NORMAL && !object.payload.empty();
  header.length = hasPayload ? object.payload.size() : 0;
  return header;
}

void appendChain(std::vector<uint8_t>& out, const folly::IOBuf& chain) {
  for (const auto range : chain) {
    out.insert(out.end(), range.begin(), range.end());
  }
}

std::optional<std::vector<uint8_t>> takeBytes(folly::IOBufQueue& queue) {
  auto buf = queue.move();
  if (!buf) {
    return std::vector<uint8_t>{};
  }
  const size_t length = buf->computeChainDataLength();
  if (length > kMaxFrameBytes) {
    return std::nullopt;
  }
  std::vector<uint8_t> out;
  out.reserve(length);
  appendChain(out, *buf);
  return out;
}

// Does not copy. The writer has consumed it before the caller's object goes away.
moxygen::Payload borrowPayload(const FabricObject& object) {
  return folly::IOBuf::wrapBuffer(object.payload.data(), object.payload.size());
}

moxygen::StreamType subgroupStreamType(uint64_t version, const moxygen::ObjectHeader& header) {
  const auto format =
      header.subgroup == 0 ? moxygen::SubgroupIDFormat::Zero : moxygen::SubgroupIDFormat::Present;
  return moxygen::getSubgroupStreamType(
      version,
      format,
      true,
      false,
      header.priority.has_value(),
      true
  );
}

} // namespace

FabricSubgroupWriter::FabricSubgroupWriter(uint64_t trackAlias, uint64_t version)
    : alias_(trackAlias), version_(version) {
  writer_.initializeVersion(version_);
}

std::optional<std::vector<uint8_t>>
FabricSubgroupWriter::write(const FabricObject& object, bool start) {
  if (start) {
    writer_ = moxygen::MoQFrameWriter{};
    writer_.initializeVersion(version_);
    started_ = false;
  }
  if (!started_ && !start) {
    return std::nullopt;
  }
  auto bytes = encode(object);
  if (!bytes) {
    // The writer may already hold this object's id as the base for the next
    // delta, and the reader never saw it.
    started_ = false;
  }
  return bytes;
}

std::optional<std::vector<uint8_t>> FabricSubgroupWriter::encode(const FabricObject& object) {
  if (object.payload.size() > kMaxFabricPayload || !validStatus(object.status)) {
    return std::nullopt;
  }
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  auto header = headerFrom(object);
  if (!started_) {
    moxygen::SubgroupOptions options;
    options.hasExtensions = true;
    options.subgroupIDFormat = moxygen::SubgroupIDFormat::Present;
    options.hasEndOfGroup = false;
    options.beginsWithFirstObject = true;
    options.priorityPresent = header.priority.has_value();
    streamType_ = subgroupStreamType(version_, header);
    if (!writer_.writeSubgroupHeader(queue, moxygen::TrackAlias(alias_), header, options)) {
      return std::nullopt;
    }
    started_ = true;
  }

  moxygen::Payload payload;
  if (header.status == moxygen::ObjectStatus::NORMAL && !object.payload.empty()) {
    payload = borrowPayload(object);
  }
  if (!writer_.writeStreamObject(queue, streamType_, header, std::move(payload), false)) {
    return std::nullopt;
  }
  return takeBytes(queue);
}

std::optional<std::vector<uint8_t>>
encodeFabricDatagram(uint64_t trackAlias, const FabricObject& object, uint64_t version) {
  if (object.payload.size() > kMaxFabricPayload || !validStatus(object.status)) {
    return std::nullopt;
  }
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  moxygen::MoQFrameWriter writer;
  writer.initializeVersion(version);
  auto header = headerFrom(object);
  moxygen::Payload payload;
  if (header.status == moxygen::ObjectStatus::NORMAL && !object.payload.empty()) {
    payload = borrowPayload(object);
  }
  if (!writer.writeDatagramObject(
          queue,
          moxygen::TrackAlias(trackAlias),
          header,
          std::move(payload),
          object.lastInGroup
      )) {
    return std::nullopt;
  }
  return takeBytes(queue);
}

FabricStreamReader::FabricStreamReader(uint64_t version) : codec_(this) {
  codec_.initializeVersion(version);
}

bool FabricStreamReader::ingest(const uint8_t* data, size_t size, bool endOfStream) {
  if (size > kMaxFrameBytes || (size > 0 && data == nullptr)) {
    failed_ = true;
    return false;
  }
  return ingest(
      size == 0 ? std::make_unique<folly::IOBuf>() : folly::IOBuf::copyBuffer(data, size),
      endOfStream
  );
}

bool FabricStreamReader::ingest(
    std::shared_ptr<const std::vector<uint8_t>> data,
    bool endOfStream
) {
  if (!data) {
    failed_ = true;
    return false;
  }
  // The codec keeps a partial frame across calls, so the IOBuf owns a reference.
  using Holder = std::shared_ptr<const std::vector<uint8_t>>;
  auto* holder = new Holder(std::move(data));
  auto buf = folly::IOBuf::takeOwnership(
      const_cast<uint8_t*>((*holder)->data()),
      (*holder)->size(),
      [](void*, void* user) { delete static_cast<Holder*>(user); },
      holder
  );
  buf->markExternallyShared();
  return ingest(std::move(buf), endOfStream);
}

bool FabricStreamReader::ingest(std::unique_ptr<folly::IOBuf> buf, bool endOfStream) {
  if (failed_ || buf->computeChainDataLength() > kMaxFrameBytes) {
    failed_ = true;
    return false;
  }
  auto result = codec_.onIngress(std::move(buf), endOfStream);
  if (result == moxygen::MoQCodec::ParseResult::ERROR_TERMINATE || failed_) {
    failed_ = true;
    return false;
  }
  return true;
}

std::vector<FabricStreamReader::Event> FabricStreamReader::take() {
  return std::move(events_);
}

moxygen::MoQCodec::ParseResult FabricStreamReader::onFetchHeader(moxygen::RequestID) {
  failed_ = true;
  return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
}

moxygen::MoQCodec::ParseResult FabricStreamReader::onSubgroup(
    moxygen::TrackAlias,
    uint64_t group,
    uint64_t subgroup,
    std::optional<uint8_t> priority,
    const moxygen::SubgroupOptions& options
) {
  group_ = group;
  subgroup_ = subgroup;
  priority_ = priority.value_or(moxygen::kDefaultPriority);
  options_ = options;
  Event event;
  event.kind = Event::Kind::Subgroup;
  event.object.group = group;
  event.object.subgroup = subgroup;
  event.object.priority = priority_;
  event.options = options;
  events_.push_back(std::move(event));
  return moxygen::MoQCodec::ParseResult::CONTINUE;
}

bool FabricStreamReader::appendPayload(const moxygen::Payload& payload) {
  if (!payload) {
    return true;
  }
  if (pending_.payload.size() + payload->computeChainDataLength() > kMaxFabricPayload) {
    failed_ = true;
    return false;
  }
  appendChain(pending_.payload, *payload);
  return true;
}

void FabricStreamReader::finishObject(bool fin) {
  pending_.datagram = false;
  pending_.lastInGroup = fin && options_.hasEndOfGroup;
  pending_.group = group_;
  pending_.subgroup = subgroup_;
  pending_.priority = priority_;
  Event event;
  event.kind = Event::Kind::Object;
  event.fin = fin;
  event.object = std::move(pending_);
  pending_ = {};
  pendingActive_ = false;
  events_.push_back(std::move(event));
}

moxygen::MoQCodec::ParseResult FabricStreamReader::onObjectBegin(
    uint64_t,
    uint64_t,
    uint64_t objectID,
    moxygen::Extensions extensions,
    uint64_t length,
    moxygen::Payload initialPayload,
    bool objectComplete,
    bool subgroupComplete,
    bool
) {
  if (length > kMaxFabricPayload) {
    failed_ = true;
    return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
  }
  pending_ = {};
  pending_.objectId = objectID;
  pending_.status = static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL);
  pending_.extensions = std::move(extensions);
  pending_.payload.reserve(static_cast<size_t>(length));
  pendingActive_ = true;
  if (!appendPayload(initialPayload)) {
    return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
  }
  if (objectComplete) {
    finishObject(subgroupComplete);
  }
  return moxygen::MoQCodec::ParseResult::CONTINUE;
}

moxygen::MoQCodec::ParseResult FabricStreamReader::onObjectStatus(
    uint64_t,
    uint64_t,
    uint64_t objectID,
    std::optional<uint8_t> priority,
    moxygen::ObjectStatus status
) {
  const bool fin = status == moxygen::ObjectStatus::END_OF_GROUP ||
                   status == moxygen::ObjectStatus::END_OF_TRACK;
  Event event;
  event.kind = Event::Kind::Object;
  event.fin = fin;
  event.object.group = group_;
  event.object.subgroup = subgroup_;
  event.object.objectId = objectID;
  event.object.priority = priority.value_or(priority_);
  event.object.status = static_cast<uint8_t>(status);
  event.object.lastInGroup = fin;
  events_.push_back(std::move(event));
  return moxygen::MoQCodec::ParseResult::CONTINUE;
}

moxygen::MoQCodec::ParseResult
FabricStreamReader::onObjectPayload(moxygen::Payload payload, bool objectComplete) {
  if (!pendingActive_ || !appendPayload(payload)) {
    failed_ = true;
    return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
  }
  if (objectComplete) {
    finishObject(false);
  }
  return moxygen::MoQCodec::ParseResult::CONTINUE;
}

moxygen::MoQCodec::ParseResult FabricStreamReader::onEndOfRange(uint64_t, uint64_t, bool) {
  failed_ = true;
  return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
}

void FabricStreamReader::onEndOfStream() {
  Event event;
  event.kind = Event::Kind::End;
  event.fin = true;
  events_.push_back(std::move(event));
}

void FabricStreamReader::onConnectionError(moxygen::ErrorCode) {
  failed_ = true;
}

std::optional<FabricObject>
decodeFabricDatagram(const uint8_t* data, size_t size, uint64_t version) {
  if (data == nullptr || size == 0 || size > kMaxFrameBytes) {
    return std::nullopt;
  }
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  // Parsed before return; the payload is pulled into the object.
  queue.append(folly::IOBuf::wrapBuffer(data, size));
  size_t remaining = queue.chainLength();
  folly::io::Cursor cursor(queue.front());
  moxygen::MoQFrameParser parser;
  parser.initializeVersion(version);
  auto type = parser.decodeVarint(cursor);
  if (!type || !moxygen::isValidDatagramType(version, type->first)) {
    return std::nullopt;
  }
  remaining -= type->second;
  auto parsed = parser.parseDatagramObjectHeader(
      cursor,
      static_cast<moxygen::DatagramType>(type->first),
      remaining
  );
  if (!parsed || !parsed->objectHeader.length || *parsed->objectHeader.length != remaining ||
      remaining > kMaxFabricPayload) {
    return std::nullopt;
  }
  FabricObject object;
  object.datagram = true;
  object.lastInGroup = parsed->endOfGroup;
  object.group = parsed->objectHeader.group;
  object.subgroup = parsed->objectHeader.subgroup;
  object.objectId = parsed->objectHeader.id;
  object.priority = parsed->objectHeader.priority.value_or(moxygen::kDefaultPriority);
  object.status = static_cast<uint8_t>(parsed->objectHeader.status);
  object.extensions = std::move(parsed->objectHeader.extensions);
  if (remaining > 0) {
    if (!cursor.canAdvance(remaining)) {
      return std::nullopt;
    }
    object.payload.resize(remaining);
    cursor.pull(object.payload.data(), remaining);
  }
  if (!validStatus(object.status)) {
    return std::nullopt;
  }
  return object;
}

} // namespace openmoq::moqx
