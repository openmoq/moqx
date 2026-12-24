/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <moxygen/MoQCodec.h>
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

// The group of a stream that carries only an END_OF_TRACK status. The fabric has no message
// from a publisher to its subscribers, so a node sends this when a track it subscribed through
// its relay ends, and each subscribing node ends its subscribers' tracks with PUBLISH_DONE.
// Peering reserves the group: a publisher's object in it is not carried.
inline constexpr uint64_t kFabricTrackEndGroup = moxygen::kEightByteLimit;

struct FabricObject {
  bool datagram{false};
  bool lastInGroup{false};
  // The subgroup header flags, read from the object that starts a stream. A stream that
  // starts mid-subgroup must not claim beginsWithFirstObject.
  bool subgroupEndsGroup{false};
  bool beginsWithFirstObject{false};
  uint8_t status{0};
  uint8_t priority{0};
  uint64_t group{0};
  uint64_t subgroup{0};
  uint64_t objectId{0};
  moxygen::Extensions extensions;
  std::vector<uint8_t> payload;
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
      std::optional<uint8_t> priority,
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

} // namespace openmoq::moqx
