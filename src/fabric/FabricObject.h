/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <moxygen/MoQCodec.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/MoQFramer.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace openmoq::moqx {

// One MoQT object carried on a moq-fabric session. The bytes on the wire are
// the subgroup header and object encoding a client session writes, or a MoQT
// datagram. The payload cap is 1MiB.

inline constexpr size_t kMaxFabricPayload = 1u << 20;
// The byte limit on objects queued for moq-fabric's calls, and on a fetch's data held for
// FETCH_OK.
inline constexpr size_t kMaxQueuedFabricBytes = 8u << 20;

// Fabric's track hash is 64 bits. Draft-16 writes a Track Alias as a QUIC
// varint, and a value at or above 2^62 cannot be encoded. Draft-18 and later
// use a MoQ varint that holds the full hash. The alias does not select the
// track: fabric routes on the full hash, and the reader ignores this field.
inline uint64_t moqtTrackAlias(uint64_t fabricHash, uint64_t version) {
  if (moxygen::getDraftMajorVersion(version) >= 17) {
    return fabricHash;
  }
  return fabricHash & moxygen::kEightByteLimit;
}

struct FabricObject {
  bool datagram{false};
  bool lastInGroup{false};
  uint8_t status{0};
  uint8_t priority{0};
  uint64_t group{0};
  uint64_t subgroup{0};
  uint64_t objectId{0};
  moxygen::Extensions extensions;
  std::vector<uint8_t> payload;
};

// Appends payload to out unless out would exceed limit.
bool appendPayload(std::vector<uint8_t>& out, const moxygen::Payload& payload, size_t limit);
// nullopt when the payload is larger than the cap.
std::optional<std::vector<uint8_t>> copyPayload(const moxygen::Payload& payload);

// An object that arrives through beginObject and objectPayload, up to the payload cap.
struct PartialObject {
  bool active{false};
  uint64_t expected{0};
  FabricObject object;

  // False when the object is larger than the cap or its initial payload overruns it.
  bool begin(
      uint64_t objectId,
      uint64_t length,
      const moxygen::Payload& initial,
      moxygen::Extensions extensions
  );
  // False when the payload runs past the object's length.
  bool append(const moxygen::Payload& payload);
  bool complete() const { return object.payload.size() == expected; }
  FabricObject take();
};

// Writes one subgroup stream the way MoQFrameWriter writes it for a client.
// The first write emits the subgroup header and the first object. Later writes
// emit only the next object, with the object id delta the client session uses.
// Later objects must keep the first one's group, subgroup and priority. A
// failed write ends the subgroup: later writes fail until one passes start.
class FabricSubgroupWriter {
public:
  FabricSubgroupWriter(uint64_t trackAlias, uint64_t version);

  std::optional<std::vector<uint8_t>> write(const FabricObject& object, bool start);

private:
  std::optional<std::vector<uint8_t>> encode(const FabricObject& object);

  uint64_t alias_;
  uint64_t version_;
  moxygen::MoQFrameWriter writer_;
  moxygen::StreamType streamType_{moxygen::StreamType::SUBGROUP_HEADER_SG};
  uint64_t group_{0};
  uint64_t subgroup_{0};
  uint8_t priority_{0};
  bool started_{false};
};

std::optional<std::vector<uint8_t>>
encodeFabricDatagram(uint64_t trackAlias, const FabricObject& object, uint64_t version);

// Parses one peering subgroup stream with the client session's object codec.
// The End event's object.lastInGroup says the stream's last object ended its
// group. An Object event knows this only when the FIN arrived with it.
class FabricStreamReader : public moxygen::MoQObjectStreamCodec::ObjectCallback {
public:
  struct Event {
    enum class Kind { Subgroup, Object, End } kind{Kind::Object};
    FabricObject object;
    moxygen::SubgroupOptions options{};
    bool fin{false};
  };

  explicit FabricStreamReader(uint64_t version);

  // Copies data.
  bool ingest(const uint8_t* data, size_t size, bool endOfStream);
  // Keeps data instead of copying it.
  bool ingest(std::shared_ptr<const std::vector<uint8_t>> data, bool endOfStream);
  std::vector<Event> take();
  bool failed() const { return failed_; }

  moxygen::MoQCodec::ParseResult onFetchHeader(moxygen::RequestID) override;
  moxygen::MoQCodec::ParseResult onSubgroup(
      moxygen::TrackAlias alias,
      uint64_t group,
      uint64_t subgroup,
      std::optional<uint8_t> priority,
      const moxygen::SubgroupOptions& options
  ) override;
  moxygen::MoQCodec::ParseResult onObjectBegin(
      uint64_t group,
      uint64_t subgroup,
      uint64_t objectID,
      moxygen::Extensions extensions,
      uint64_t length,
      moxygen::Payload initialPayload,
      bool objectComplete,
      bool subgroupComplete,
      bool forwardingPreferenceIsDatagram
  ) override;
  moxygen::MoQCodec::ParseResult onObjectStatus(
      uint64_t group,
      uint64_t subgroup,
      uint64_t objectID,
      std::optional<uint8_t> priority,
      moxygen::ObjectStatus status
  ) override;
  moxygen::MoQCodec::ParseResult
  onObjectPayload(moxygen::Payload payload, bool objectComplete) override;
  moxygen::MoQCodec::ParseResult
  onEndOfRange(uint64_t groupId, uint64_t objectId, bool isUnknownOrNonexistent) override;
  void onEndOfStream() override;
  void onConnectionError(moxygen::ErrorCode error) override;

private:
  bool ingest(std::unique_ptr<folly::IOBuf> buf, bool endOfStream);
  bool appendPayload(const moxygen::Payload& payload);
  void finishObject(bool fin);

  moxygen::MoQObjectStreamCodec codec_;
  std::vector<Event> events_;
  uint64_t group_{0};
  uint64_t subgroup_{0};
  uint8_t priority_{0};
  moxygen::SubgroupOptions options_{};
  FabricObject pending_{};
  bool pendingActive_{false};
  bool failed_{false};
};

std::optional<FabricObject>
decodeFabricDatagram(const uint8_t* data, size_t size, uint64_t version);

// Writes one fetch stream as a client session does. Only NORMAL objects have a
// fetch encoding. A failed write leaves the stream unusable.
class FabricFetchWriter {
public:
  FabricFetchWriter(uint64_t requestID, moxygen::GroupOrder order, uint64_t version);

  // The first call also writes the fetch header.
  std::optional<std::vector<uint8_t>> write(const FabricObject& object);

private:
  uint64_t requestID_;
  moxygen::MoQFrameWriter writer_;
  bool started_{false};
};

// Parses one fetch stream as a client session does and passes what it carries to consumer.
// A stream without bytes is an empty fetch.
class FabricFetchReader : public moxygen::MoQObjectStreamCodec::ObjectCallback {
public:
  FabricFetchReader(
      uint64_t version,
      moxygen::GroupOrder order,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  );

  // Keeps data instead of copying it. False when the stream cannot be parsed or the consumer
  // stopped taking it.
  bool ingest(std::shared_ptr<const std::vector<uint8_t>> data, bool endOfStream);
  // The consumer has seen the end of the fetch.
  bool finished() const { return finished_; }

  moxygen::MoQCodec::ParseResult onFetchHeader(moxygen::RequestID) override;
  moxygen::MoQCodec::ParseResult onSubgroup(
      moxygen::TrackAlias alias,
      uint64_t group,
      uint64_t subgroup,
      std::optional<uint8_t> priority,
      const moxygen::SubgroupOptions& options
  ) override;
  moxygen::MoQCodec::ParseResult onObjectBegin(
      uint64_t group,
      uint64_t subgroup,
      uint64_t objectID,
      moxygen::Extensions extensions,
      uint64_t length,
      moxygen::Payload initialPayload,
      bool objectComplete,
      bool subgroupComplete,
      bool forwardingPreferenceIsDatagram
  ) override;
  moxygen::MoQCodec::ParseResult onObjectStatus(
      uint64_t group,
      uint64_t subgroup,
      uint64_t objectID,
      std::optional<uint8_t> priority,
      moxygen::ObjectStatus status
  ) override;
  moxygen::MoQCodec::ParseResult
  onObjectPayload(moxygen::Payload payload, bool objectComplete) override;
  moxygen::MoQCodec::ParseResult
  onEndOfRange(uint64_t groupId, uint64_t objectId, bool isUnknownOrNonexistent) override;
  void onEndOfStream() override;
  void onConnectionError(moxygen::ErrorCode error) override;

private:
  moxygen::MoQCodec::ParseResult result(folly::Expected<folly::Unit, moxygen::MoQPublishError> sent
  );
  void end();

  moxygen::MoQObjectStreamCodec codec_;
  moxygen::GroupOrder order_;
  std::shared_ptr<moxygen::FetchConsumer> consumer_;
  bool sawBytes_{false};
  bool finished_{false};
  bool failed_{false};
};

} // namespace openmoq::moqx
