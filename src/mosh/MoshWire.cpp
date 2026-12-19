/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mosh/MoshWire.h"

#include <folly/hash/Hash.h>
#include <folly/io/Cursor.h>
#include <folly/io/IOBufQueue.h>
#include <moxygen/MoQVarint.h>

namespace openmoq::moqx::mosh {

namespace {

constexpr uint64_t kRouteType = 0x1;
constexpr uint64_t kRouteDoneType = 0x2;
constexpr uint64_t kTopologyChangeType = 0x3;
constexpr uint64_t kAnnounceType = 0x10;
constexpr uint64_t kAnnounceDoneType = 0x11;

constexpr uint8_t kDrainingFlag = 0x1;
constexpr std::string_view kSessionField = ".session";
constexpr std::string_view kMoshField = ".mosh";
constexpr std::string_view kAnnouncementsTrackName = "announcements";
// Not 8 bytes, so it cannot be an Announcements namespace's Node ID.
constexpr std::string_view kSourceField = "source";

class Writer {
public:
  void varint(uint64_t value) { (void)moxygen::encodeMoQVarint(value, appender_); }
  void byte(uint8_t value) { appender_.writeBE<uint8_t>(value); }
  void bytes(std::string_view value) {
    varint(value.size());
    appender_.push(reinterpret_cast<const uint8_t*>(value.data()), value.size());
  }
  void trackNamespace(const moxygen::TrackNamespace& ns) {
    varint(ns.size());
    for (const auto& field : ns.trackNamespace) {
      bytes(field);
    }
  }
  std::unique_ptr<folly::IOBuf> move() { return queue_.move(); }
  std::string moveToString() {
    auto buf = queue_.move();
    return buf ? buf->moveToFbString().toStdString() : std::string();
  }

private:
  folly::IOBufQueue queue_{folly::IOBufQueue::cacheChainLength()};
  folly::io::QueueAppender appender_{&queue_, 64};
};

class Reader {
public:
  Reader(const folly::IOBuf* buf, size_t length) : cursor_(buf), remaining_(length) {}

  std::optional<uint64_t> varint() {
    auto decoded = moxygen::decodeMoQVarint(cursor_, remaining_);
    if (!decoded) {
      return std::nullopt;
    }
    remaining_ -= decoded->second;
    return decoded->first;
  }
  std::optional<uint8_t> byte() {
    if (remaining_ < 1) {
      return std::nullopt;
    }
    remaining_ -= 1;
    return cursor_.read<uint8_t>();
  }
  std::optional<std::string> bytes() {
    auto length = varint();
    if (!length || *length > remaining_) {
      return std::nullopt;
    }
    remaining_ -= *length;
    return cursor_.readFixedString(*length);
  }
  std::optional<moxygen::TrackNamespace> trackNamespace() {
    auto count = varint();
    if (!count || *count > remaining_) {
      return std::nullopt;
    }
    moxygen::TrackNamespace ns;
    for (uint64_t i = 0; i < *count; ++i) {
      auto field = bytes();
      if (!field || field->empty()) {
        return std::nullopt;
      }
      ns.append(std::move(*field));
    }
    return ns;
  }
  size_t remaining() const { return remaining_; }

private:
  folly::io::Cursor cursor_;
  size_t remaining_;
};

void writeKey(Writer& w, const AnnouncementKey& key) {
  w.byte(static_cast<uint8_t>(key.kind));
  w.trackNamespace(key.trackNamespace);
  if (key.kind == AnnounceKind::Track) {
    w.bytes(key.trackName);
  }
}

std::optional<AnnouncementKey> readKey(Reader& r) {
  AnnouncementKey key;
  auto kind = r.byte();
  if (!kind || *kind > static_cast<uint8_t>(AnnounceKind::Track)) {
    return std::nullopt;
  }
  key.kind = static_cast<AnnounceKind>(*kind);
  auto ns = r.trackNamespace();
  if (!ns) {
    return std::nullopt;
  }
  key.trackNamespace = std::move(*ns);
  if (key.kind == AnnounceKind::Track) {
    auto name = r.bytes();
    if (!name) {
      return std::nullopt;
    }
    key.trackName = std::move(*name);
  }
  return key;
}

void writeBody(Writer& w, const Message& message) {
  std::visit(
      [&](const auto& m) {
        using T = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<T, Route>) {
          w.varint(m.path.size());
          for (const auto& hop : m.path) {
            w.varint(hop.nodeId);
            w.varint(hop.bootId);
            w.varint(hop.linkGeneration);
          }
          w.varint(m.cost);
          w.byte(m.draining ? kDrainingFlag : 0);
        } else if constexpr (std::is_same_v<T, RouteDone>) {
          w.varint(m.nodeId);
        } else if constexpr (std::is_same_v<T, TopologyChange>) {
          w.varint(m.entries.size());
          for (const auto& entry : m.entries) {
            w.varint(static_cast<uint64_t>(entry.status));
            w.varint(entry.nodeId);
            w.varint(entry.bootId);
            if (entry.status == TopologyEntry::Status::LinkDown) {
              w.varint(entry.linkGeneration);
            }
          }
        } else if constexpr (std::is_same_v<T, Announce>) {
          writeKey(w, m.key);
          w.varint(m.sourceCost);
        } else if constexpr (std::is_same_v<T, AnnounceDone>) {
          writeKey(w, m.key);
        }
      },
      message
  );
}

uint64_t typeOf(const Message& message) {
  static constexpr uint64_t kTypes[] = {
      kRouteType,
      kRouteDoneType,
      kTopologyChangeType,
      kAnnounceType,
      kAnnounceDoneType,
  };
  return kTypes[message.index()];
}

folly::Expected<Message, std::string> readBody(uint64_t type, Reader& r) {
  auto fail = [](std::string what) { return folly::makeUnexpected(std::move(what)); };
  switch (type) {
  case kRouteType: {
    auto count = r.varint();
    if (!count || *count == 0 || *count > kMaxHops) {
      return fail("ROUTE hop count");
    }
    Route route;
    for (uint64_t i = 0; i < *count; ++i) {
      auto node = r.varint();
      auto boot = r.varint();
      auto generation = r.varint();
      if (!node || !boot || !generation) {
        return fail("ROUTE hop");
      }
      route.path.push_back({*node, *boot, *generation});
    }
    auto cost = r.varint();
    auto flags = r.byte();
    if (!cost || !flags || (*flags & ~kDrainingFlag) != 0) {
      return fail("ROUTE cost or flags");
    }
    route.cost = *cost;
    route.draining = (*flags & kDrainingFlag) != 0;
    return route;
  }
  case kRouteDoneType: {
    auto node = r.varint();
    if (!node) {
      return fail("ROUTE_DONE");
    }
    return RouteDone{*node};
  }
  case kTopologyChangeType: {
    auto count = r.varint();
    if (!count || *count > r.remaining()) {
      return fail("TOPOLOGY_CHANGE entry count");
    }
    TopologyChange change;
    for (uint64_t i = 0; i < *count; ++i) {
      auto status = r.varint();
      auto node = r.varint();
      auto boot = r.varint();
      if (!status || !node || !boot ||
          *status > static_cast<uint64_t>(TopologyEntry::Status::Draining)) {
        return fail("TOPOLOGY_CHANGE entry");
      }
      TopologyEntry entry{static_cast<TopologyEntry::Status>(*status), *node, *boot, 0};
      if (entry.status == TopologyEntry::Status::LinkDown) {
        auto generation = r.varint();
        if (!generation) {
          return fail("TOPOLOGY_CHANGE link generation");
        }
        entry.linkGeneration = *generation;
      }
      change.entries.push_back(entry);
    }
    return change;
  }
  case kAnnounceType: {
    auto key = readKey(r);
    auto cost = key ? r.varint() : std::nullopt;
    if (!cost) {
      return fail("ANNOUNCE");
    }
    return Announce{std::move(*key), *cost};
  }
  case kAnnounceDoneType: {
    auto key = readKey(r);
    if (!key) {
      return fail("ANNOUNCE_DONE");
    }
    return AnnounceDone{std::move(*key)};
  }
  default:
    return fail("unknown message type " + std::to_string(type));
  }
}

std::optional<std::vector<uint64_t>> readVarints(std::string_view value, size_t count) {
  auto buf = folly::IOBuf::wrapBuffer(value.data(), value.size());
  Reader r(buf.get(), value.size());
  std::vector<uint64_t> out;
  for (size_t i = 0; i < count; ++i) {
    auto v = r.varint();
    if (!v) {
      return std::nullopt;
    }
    out.push_back(*v);
  }
  if (r.remaining() != 0) {
    return std::nullopt;
  }
  return out;
}

} // namespace

size_t AnnouncementKey::Hash::operator()(const AnnouncementKey& key) const {
  return folly::hash::hash_combine(
      static_cast<uint8_t>(key.kind),
      moxygen::TrackNamespace::hash()(key.trackNamespace),
      key.trackName
  );
}

std::string encodeNodeIdOption(const NodeIdOption& option) {
  Writer w;
  w.varint(option.nodeId);
  w.varint(option.bootId);
  w.varint(option.linkCost);
  return w.moveToString();
}

std::optional<NodeIdOption> decodeNodeIdOption(std::string_view value) {
  auto fields = readVarints(value, 3);
  if (!fields || (*fields)[0] == 0 || (*fields)[2] == 0) {
    return std::nullopt;
  }
  return NodeIdOption{(*fields)[0], (*fields)[1], (*fields)[2]};
}

std::string encodeSourceParam(const SourceParam& source) {
  Writer w;
  w.varint(source.node.nodeId);
  w.varint(source.node.bootId);
  w.varint(source.scopeId);
  return w.moveToString();
}

std::optional<SourceParam> decodeSourceParam(std::string_view value) {
  auto fields = readVarints(value, 3);
  if (!fields || (*fields)[0] == 0) {
    return std::nullopt;
  }
  return SourceParam{{(*fields)[0], (*fields)[1]}, (*fields)[2]};
}

std::unique_ptr<folly::IOBuf> encodeObject(const std::vector<Message>& messages) {
  Writer w;
  for (const auto& message : messages) {
    w.varint(typeOf(message));
    writeBody(w, message);
  }
  return w.move();
}

folly::Expected<std::vector<Message>, std::string> decodeObject(const folly::IOBuf* payload) {
  std::vector<Message> messages;
  if (!payload) {
    return messages;
  }
  Reader r(payload, payload->computeChainDataLength());
  while (r.remaining() > 0) {
    auto type = r.varint();
    if (!type) {
      return folly::makeUnexpected(std::string("truncated message type"));
    }
    auto message = readBody(*type, r);
    if (message.hasError()) {
      return folly::makeUnexpected(std::move(message.error()));
    }
    messages.push_back(std::move(message.value()));
  }
  return messages;
}

moxygen::FullTrackName routesTrack() {
  return {moxygen::TrackNamespace({std::string(kSessionField), "mosh"}), "routes"};
}

moxygen::FullTrackName announcementsTrack(const NodeRef& node) {
  return {
      moxygen::TrackNamespace({std::string(kMoshField), idField(node.nodeId), idField(node.bootId)}
      ),
      std::string(kAnnouncementsTrackName)
  };
}

moxygen::TrackNamespace sourceNamespace(const NodeRef& node) {
  return moxygen::TrackNamespace(
      {std::string(kMoshField),
       std::string(kSourceField),
       idField(node.nodeId),
       idField(node.bootId)}
  );
}

moxygen::FullTrackName sourceTrack(const SourceParam& source, const moxygen::FullTrackName& ftn) {
  auto fields = sourceNamespace(source.node).trackNamespace;
  fields.push_back(idField(source.scopeId));
  fields.insert(
      fields.end(),
      ftn.trackNamespace.trackNamespace.begin(),
      ftn.trackNamespace.trackNamespace.end()
  );
  return {moxygen::TrackNamespace(std::move(fields)), ftn.trackName};
}

std::optional<SourceTrack> parseSourceTrack(const moxygen::FullTrackName& name) {
  const auto& ns = name.trackNamespace;
  constexpr size_t kPrefix = 5;
  if (ns.size() < kPrefix || ns[0] != kMoshField || ns[1] != kSourceField) {
    return std::nullopt;
  }
  auto node = parseIdField(ns[2]);
  auto boot = parseIdField(ns[3]);
  auto scope = parseIdField(ns[4]);
  if (!node || *node == 0 || !boot || !scope) {
    return std::nullopt;
  }
  return SourceTrack{
      .source = {.node = {*node, *boot}, .scopeId = *scope},
      .ftn =
          {moxygen::TrackNamespace(std::vector<std::string>(
               ns.trackNamespace.begin() + kPrefix,
               ns.trackNamespace.end()
           )),
           name.trackName},
  };
}

bool isMoshNamespace(const moxygen::TrackNamespace& ns) {
  return !ns.empty() && ns[0] == kMoshField;
}

bool isReservedNamespace(const moxygen::TrackNamespace& ns) {
  return !ns.empty() && !ns[0].empty() && ns[0][0] == '.';
}

std::optional<NodeRef> parseAnnouncementsNamespace(const moxygen::TrackNamespace& ns) {
  if (ns.size() != 3 || ns[0] != kMoshField) {
    return std::nullopt;
  }
  auto node = parseIdField(ns[1]);
  auto boot = parseIdField(ns[2]);
  if (!node || *node == 0 || !boot) {
    return std::nullopt;
  }
  return NodeRef{*node, *boot};
}

std::string idField(uint64_t value) {
  std::string field(sizeof(value), '\0');
  for (auto it = field.rbegin(); it != field.rend(); ++it, value >>= 8) {
    *it = static_cast<char>(value & 0xff);
  }
  return field;
}

std::optional<uint64_t> parseIdField(std::string_view field) {
  if (field.size() != sizeof(uint64_t)) {
    return std::nullopt;
  }
  uint64_t value = 0;
  for (char byte : field) {
    value = (value << 8) | static_cast<uint8_t>(byte);
  }
  return value;
}

} // namespace openmoq::moqx::mosh
