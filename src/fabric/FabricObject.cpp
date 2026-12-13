/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricObject.h"

#include <folly/io/Cursor.h>
#include <folly/io/IOBufQueue.h>

#include <algorithm>

namespace openmoq::moqx {
namespace {

constexpr size_t kMaxFrameBytes = kMaxFabricPayload + 4096;
// moxygen's parser rejects anything larger; its writer does not check.
constexpr size_t kMaxExtensionBytes = 1024;
constexpr size_t kMaxExtensionBlockBytes = 64 * 1024;

bool validStatus(uint8_t status) {
  return status == static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL) ||
         status == static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_GROUP) ||
         status == static_cast<uint8_t>(moxygen::ObjectStatus::END_OF_TRACK);
}

size_t extensionBytes(
    const moxygen::MoQFrameWriter& writer,
    const moxygen::Extensions& extensions,
    bool& error
) {
  folly::IOBufQueue scratch{folly::IOBufQueue::cacheChainLength()};
  size_t size = 0;
  writer.writeExtensions(scratch, extensions, size, error, false);
  return size;
}

// Whether the encoding of this object is one the reader accepts.
bool encodable(const moxygen::MoQFrameWriter& writer, const FabricObject& object) {
  if (object.payload.size() > kMaxFabricPayload || !validStatus(object.status)) {
    return false;
  }
  if (object.extensions.empty()) {
    return true;
  }
  if (object.status != static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL)) {
    return false;
  }
  for (const auto& ext : object.extensions.getMutableExtensions()) {
    if (ext.type == moxygen::kImmutableExtensionType ||
        (ext.isOddType() && ext.arrayValue &&
         ext.arrayValue->computeChainDataLength() > kMaxExtensionBytes)) {
      return false;
    }
  }
  const auto& immutable = object.extensions.getImmutableExtensions();
  // The parser reads this type as the immutable container, which cannot nest.
  for (const auto& ext : immutable) {
    if (ext.type == moxygen::kImmutableExtensionType) {
      return false;
    }
  }
  bool error = false;
  // The immutable extensions travel as the value of one extension.
  if (!immutable.empty() &&
      extensionBytes(writer, moxygen::Extensions(immutable, {}), error) > kMaxExtensionBytes) {
    return false;
  }
  return extensionBytes(writer, object.extensions, error) <= kMaxExtensionBlockBytes && !error;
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

// The codec keeps a partial frame across calls, so the IOBuf owns a reference.
std::unique_ptr<folly::IOBuf> wrapChunk(std::shared_ptr<const std::vector<uint8_t>> data) {
  using Holder = std::shared_ptr<const std::vector<uint8_t>>;
  auto* holder = new Holder(std::move(data));
  auto buf = folly::IOBuf::takeOwnership(
      const_cast<uint8_t*>((*holder)->data()),
      (*holder)->size(),
      [](void*, void* user) { delete static_cast<Holder*>(user); },
      holder
  );
  buf->markExternallyShared();
  return buf;
}

// A chunk can hold many objects. Slicing it bounds what the codec takes per call.
bool feedCodec(
    moxygen::MoQObjectStreamCodec& codec,
    std::unique_ptr<folly::IOBuf> buf,
    bool endOfStream
) {
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  queue.append(std::move(buf));
  do {
    const size_t sliceBytes = std::min(queue.chainLength(), kMaxFrameBytes);
    auto slice = sliceBytes == 0 ? std::make_unique<folly::IOBuf>() : queue.split(sliceBytes);
    if (codec.onIngress(std::move(slice), endOfStream && queue.empty()) ==
        moxygen::MoQCodec::ParseResult::ERROR_TERMINATE) {
      return false;
    }
  } while (!queue.empty());
  return true;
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
      false
  );
}

} // namespace

FabricSubgroupWriter::FabricSubgroupWriter(uint64_t trackAlias, uint64_t version)
    : alias_(trackAlias), version_(version), writer_(version) {}

std::optional<std::vector<uint8_t>>
FabricSubgroupWriter::write(const FabricObject& object, bool start) {
  if (start) {
    writer_ = moxygen::MoQFrameWriter{version_};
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
  if (!encodable(writer_, object)) {
    return std::nullopt;
  }
  // Only the subgroup header carries these, so a later object must match it.
  if (started_ &&
      (object.group != group_ || object.subgroup != subgroup_ || object.priority != priority_)) {
    return std::nullopt;
  }
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  auto header = headerFrom(object);
  if (!started_) {
    moxygen::SubgroupOptions options;
    options.hasExtensions = true;
    options.subgroupIDFormat = moxygen::SubgroupIDFormat::Present;
    options.hasEndOfGroup = false;
    // A stream can start mid-subgroup, and the writer does not know where the
    // original publisher began it.
    options.beginsWithFirstObject = false;
    options.priorityPresent = header.priority.has_value();
    streamType_ = subgroupStreamType(version_, header);
    if (!writer_.writeSubgroupHeader(queue, moxygen::TrackAlias(alias_), header, options)) {
      return std::nullopt;
    }
    group_ = object.group;
    subgroup_ = object.subgroup;
    priority_ = object.priority;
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
  moxygen::MoQFrameWriter writer(version);
  if (!encodable(writer, object)) {
    return std::nullopt;
  }
  // An empty object goes out as a status datagram, which has no END_OF_GROUP bit.
  if (object.lastInGroup && object.payload.empty() &&
      object.status == static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL)) {
    return std::nullopt;
  }
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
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

FabricStreamReader::FabricStreamReader(uint64_t version) : codec_(version, this) {}

bool FabricStreamReader::ingest(const uint8_t* data, size_t size, bool endOfStream) {
  if (size > 0 && data == nullptr) {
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
  return ingest(wrapChunk(std::move(data)), endOfStream);
}

bool FabricStreamReader::ingest(std::unique_ptr<folly::IOBuf> buf, bool endOfStream) {
  if (failed_) {
    return false;
  }
  if (!feedCodec(codec_, std::move(buf), endOfStream) || failed_) {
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
  if (!validStatus(static_cast<uint8_t>(status))) {
    failed_ = true;
    return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
  }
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
  if (pendingActive_) {
    failed_ = true;
    return;
  }
  Event event;
  event.kind = Event::Kind::End;
  event.fin = true;
  event.object.group = group_;
  event.object.subgroup = subgroup_;
  event.object.priority = priority_;
  event.object.lastInGroup = options_.hasEndOfGroup;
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
  moxygen::MoQFrameParser parser(version);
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

FabricFetchWriter::FabricFetchWriter(
    uint64_t requestID,
    moxygen::GroupOrder order,
    uint64_t version
)
    : requestID_(requestID), writer_(version) {
  // Group ids are delta-encoded in the fetch's group order.
  writer_.setFetchGroupOrder(order);
}

std::optional<std::vector<uint8_t>> FabricFetchWriter::write(const FabricObject& object) {
  if (object.status != static_cast<uint8_t>(moxygen::ObjectStatus::NORMAL) ||
      !encodable(writer_, object)) {
    return std::nullopt;
  }
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  if (!std::exchange(started_, true) &&
      !writer_.writeFetchHeader(queue, moxygen::RequestID(requestID_))) {
    return std::nullopt;
  }
  moxygen::Payload payload;
  if (!object.payload.empty()) {
    payload = borrowPayload(object);
  }
  if (!writer_.writeStreamObject(
          queue,
          moxygen::StreamType::FETCH_HEADER,
          headerFrom(object),
          std::move(payload),
          object.datagram
      )) {
    return std::nullopt;
  }
  return takeBytes(queue);
}

FabricFetchReader::FabricFetchReader(
    uint64_t version,
    moxygen::GroupOrder order,
    std::shared_ptr<moxygen::FetchConsumer> consumer
)
    : codec_(version, this), order_(order), consumer_(std::move(consumer)) {}

bool FabricFetchReader::ingest(std::shared_ptr<const std::vector<uint8_t>> data, bool endOfStream) {
  if (failed_ || finished_) {
    failed_ = true;
  } else if (data && !data->empty()) {
    sawBytes_ = true;
    failed_ = !feedCodec(codec_, wrapChunk(std::move(data)), endOfStream) || failed_;
  } else if (sawBytes_) {
    failed_ = !feedCodec(codec_, std::make_unique<folly::IOBuf>(), endOfStream) || failed_;
  } else if (endOfStream) {
    // The codec rejects a stream that ends before its header.
    end();
  }
  return !failed_;
}

moxygen::MoQCodec::ParseResult
FabricFetchReader::result(folly::Expected<folly::Unit, moxygen::MoQPublishError> sent) {
  // moq-fabric does not pause a fetch stream, so a blocked write is taken as written.
  if (sent.hasError() && sent.error().code != moxygen::MoQPublishError::BLOCKED) {
    failed_ = true;
    return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
  }
  return moxygen::MoQCodec::ParseResult::CONTINUE;
}

void FabricFetchReader::end() {
  finished_ = true;
  result(consumer_->endOfFetch());
}

moxygen::MoQCodec::ParseResult FabricFetchReader::onFetchHeader(moxygen::RequestID) {
  // The parser resets the order when it reads the header, so it is set here, as a session does.
  codec_.setFetchGroupOrder(order_);
  return moxygen::MoQCodec::ParseResult::CONTINUE;
}

moxygen::MoQCodec::ParseResult FabricFetchReader::
    onSubgroup(moxygen::TrackAlias, uint64_t, uint64_t, std::optional<uint8_t>, const moxygen::SubgroupOptions&) {
  failed_ = true;
  return moxygen::MoQCodec::ParseResult::ERROR_TERMINATE;
}

moxygen::MoQCodec::ParseResult FabricFetchReader::onObjectBegin(
    uint64_t group,
    uint64_t subgroup,
    uint64_t objectID,
    moxygen::Extensions extensions,
    uint64_t length,
    moxygen::Payload initialPayload,
    bool objectComplete,
    bool,
    bool forwardingPreferenceIsDatagram
) {
  if (objectComplete) {
    return result(consumer_->object(
        group,
        subgroup,
        objectID,
        std::move(initialPayload),
        std::move(extensions),
        false,
        forwardingPreferenceIsDatagram
    ));
  } else {
    return result(consumer_->beginObject(
        group,
        subgroup,
        objectID,
        length,
        std::move(initialPayload),
        std::move(extensions)
    ));
  }
}

moxygen::MoQCodec::ParseResult FabricFetchReader::onObjectStatus(
    uint64_t group,
    uint64_t subgroup,
    uint64_t objectID,
    std::optional<uint8_t>,
    moxygen::ObjectStatus status
) {
  switch (status) {
  case moxygen::ObjectStatus::NORMAL:
    return result(consumer_->object(group, subgroup, objectID, nullptr));
  case moxygen::ObjectStatus::END_OF_GROUP:
    return result(consumer_->endOfGroup(group, subgroup, objectID));
  case moxygen::ObjectStatus::END_OF_TRACK:
    // This also ends the fetch.
    finished_ = true;
    return result(consumer_->endOfTrackAndGroup(group, subgroup, objectID));
  default:
    // The object does not exist, which the fetch shows by leaving it out.
    return moxygen::MoQCodec::ParseResult::CONTINUE;
  }
}

moxygen::MoQCodec::ParseResult
FabricFetchReader::onObjectPayload(moxygen::Payload payload, bool /*objectComplete*/) {
  auto sent = consumer_->objectPayload(std::move(payload), false);
  if (sent.hasError()) {
    return result(folly::makeUnexpected(sent.error()));
  } else {
    return moxygen::MoQCodec::ParseResult::CONTINUE;
  }
}

moxygen::MoQCodec::ParseResult
FabricFetchReader::onEndOfRange(uint64_t groupId, uint64_t objectId, bool isUnknownOrNonexistent) {
  // The objects of a nonexistent range are left out.
  if (isUnknownOrNonexistent) {
    return result(consumer_->endOfUnknownRange(groupId, objectId));
  } else {
    return moxygen::MoQCodec::ParseResult::CONTINUE;
  }
}

void FabricFetchReader::onEndOfStream() {
  if (!finished_) {
    end();
  }
}

void FabricFetchReader::onConnectionError(moxygen::ErrorCode) {
  failed_ = true;
}

bool appendPayload(std::vector<uint8_t>& out, const moxygen::Payload& payload, size_t limit) {
  if (!payload) {
    return true;
  }
  if (out.size() + payload->computeChainDataLength() > limit) {
    return false;
  }
  for (const auto range : *payload) {
    out.insert(out.end(), range.begin(), range.end());
  }
  return true;
}

std::optional<std::vector<uint8_t>> copyPayload(const moxygen::Payload& payload) {
  std::vector<uint8_t> out;
  if (!appendPayload(out, payload, kMaxFabricPayload)) {
    return std::nullopt;
  }
  return out;
}

bool PartialObject::begin(
    uint64_t objectId,
    uint64_t length,
    const moxygen::Payload& initial,
    moxygen::Extensions extensions
) {
  *this = {};
  if (length > kMaxFabricPayload) {
    return false;
  }
  expected = length;
  object.objectId = objectId;
  object.extensions = std::move(extensions);
  object.payload.reserve(length);
  active = appendPayload(object.payload, initial, length);
  return active;
}

bool PartialObject::append(const moxygen::Payload& payload) {
  return appendPayload(object.payload, payload, expected);
}

FabricObject PartialObject::take() {
  auto out = std::move(object);
  *this = {};
  return out;
}

} // namespace openmoq::moqx
