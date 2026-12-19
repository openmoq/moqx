/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/Expected.h>
#include <folly/io/IOBuf.h>
#include <moxygen/MoQTypes.h>

#include <compare>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// Encodings from draft-frindell-moq-mosh (docs/mosh). Every integer is a MoQ varint.
namespace openmoq::moqx::mosh {

// Provisional code points, until IANA assigns them.
constexpr uint64_t kNodeIdOption = 0x30D51;
constexpr uint64_t kSourceParam = 0x30D53;

constexpr size_t kMaxHops = 32;
constexpr uint64_t kMaxCost = (uint64_t(1) << 62) - 1;

// One run of a node.
struct NodeRef {
  uint64_t nodeId{0};
  uint64_t bootId{0};
  auto operator<=>(const NodeRef&) const = default;
};

// The NODE_ID setup option.
struct NodeIdOption {
  uint64_t nodeId{0};
  uint64_t bootId{0};
  uint64_t linkCost{1};
  bool operator==(const NodeIdOption&) const = default;
};
std::string encodeNodeIdOption(const NodeIdOption& option);
// Unset for a Node ID of 0, a Link Cost of 0, or a malformed value.
std::optional<NodeIdOption> decodeNodeIdOption(std::string_view value);

// The MOSH_SOURCE request parameter: the Source Node and the Scope of the requested name.
struct SourceParam {
  NodeRef node;
  uint64_t scopeId{0};
  bool operator==(const SourceParam&) const = default;
};
std::string encodeSourceParam(const SourceParam& source);
std::optional<SourceParam> decodeSourceParam(std::string_view value);

struct Hop {
  uint64_t nodeId{0};
  uint64_t bootId{0};
  uint64_t linkGeneration{0};
  auto operator<=>(const Hop&) const = default;
};

// path runs from the destination to the sender.
struct Route {
  std::vector<Hop> path;
  uint64_t cost{0};
  bool draining{false};
  bool operator==(const Route&) const = default;
  NodeRef destination() const { return {path.front().nodeId, path.front().bootId}; }
};

struct RouteDone {
  uint64_t nodeId{0};
  bool operator==(const RouteDone&) const = default;
};

struct TopologyEntry {
  enum class Status : uint64_t { LinkDown = 0, Draining = 1 };
  Status status{Status::LinkDown};
  uint64_t nodeId{0};
  uint64_t bootId{0};
  uint64_t linkGeneration{0}; // LinkDown only
  bool operator==(const TopologyEntry&) const = default;
};

struct TopologyChange {
  std::vector<TopologyEntry> entries;
  bool operator==(const TopologyChange&) const = default;
};

enum class AnnounceKind : uint8_t { Namespace = 0, Track = 1 };

// An Announcement within one Scope. The Scope is the Subgroup that carries it.
struct AnnouncementKey {
  AnnounceKind kind{AnnounceKind::Namespace};
  moxygen::TrackNamespace trackNamespace;
  std::string trackName; // Track kind only
  bool operator==(const AnnouncementKey&) const = default;
  struct Hash {
    size_t operator()(const AnnouncementKey& key) const;
  };
};

struct Announce {
  AnnouncementKey key;
  uint64_t sourceCost{0};
  bool operator==(const Announce&) const = default;
};

struct AnnounceDone {
  AnnouncementKey key;
  bool operator==(const AnnounceDone&) const = default;
};

using Message = std::variant<Route, RouteDone, TopologyChange, Announce, AnnounceDone>;

// One Object of a MOSH track, as a subscriber received it.
struct ReceivedObject {
  // Reset: a stream or a fill of the track was reset, so Objects may be missing. It does not carry
  // a payload.
  enum class Kind { Snapshot, Change, Reset };
  Kind kind{Kind::Change};
  uint64_t group{0};
  uint64_t subgroup{0};
  uint64_t object{0};
  std::unique_ptr<folly::IOBuf> payload;
};

// An Object payload holds its messages back to back. Null for an Object without messages.
std::unique_ptr<folly::IOBuf> encodeObject(const std::vector<Message>& messages);
// A null payload is an Object without messages. The error names what was malformed.
folly::Expected<std::vector<Message>, std::string> decodeObject(const folly::IOBuf* payload);

// The session-level Routes track: (".session", "mosh") and "routes".
moxygen::FullTrackName routesTrack();

// A node's Announcements track: (".mosh", Node ID, Boot ID) and "announcements".
moxygen::FullTrackName announcementsTrack(const NodeRef& node);
bool isMoshNamespace(const moxygen::TrackNamespace& ns);
// A namespace whose first field starts with ".", such as ".mosh" or ".session".
bool isReservedNamespace(const moxygen::TrackNamespace& ns);
// The node that a `.mosh` namespace names, if it names one with both fields.
std::optional<NodeRef> parseAnnouncementsNamespace(const moxygen::TrackNamespace& ns);

// A track from one Source Node, as the node's own relay names it: (".mosh", "source", Node ID,
// Boot ID, Scope ID) followed by the track's namespace. These names do not leave the node.
moxygen::TrackNamespace sourceNamespace(const NodeRef& node);
moxygen::FullTrackName sourceTrack(const SourceParam& source, const moxygen::FullTrackName& ftn);
struct SourceTrack {
  SourceParam source;
  moxygen::FullTrackName ftn;
};
std::optional<SourceTrack> parseSourceTrack(const moxygen::FullTrackName& name);

// A Node ID or Boot ID as a namespace field: 8 bytes in network byte order.
std::string idField(uint64_t value);
std::optional<uint64_t> parseIdField(std::string_view field);

} // namespace openmoq::moqx::mosh
