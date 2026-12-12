/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "MoqxRelayContext.h"
#include "admin/ChunkedJsonWriter.h"
#include "admin/JsonWriter.h"

namespace openmoq::moqx::admin {

// RelayStateVisitor that writes JSON as the walk proceeds, handing off a chunk
// whenever the writer crosses its threshold. Section begin/end callbacks map
// directly to JSON array/object open/close, so no state tracking or deferred
// finalization is needed here.
class JsonRelayStateVisitor : public RelayStateVisitor {
public:
  explicit JsonRelayStateVisitor(ChunkedJsonWriter& c, bool includeHopDetails = true)
      : c_(c), w_(c.json()), includeHopDetails_(includeHopDetails) {}

  void onPeersBegin() override {
    w_.key("downstream_peers");
    w_.beginArray();
  }
  void onPeer(
      std::string_view address,
      std::string_view authority,
      std::string_view relayID,
      std::string_view listener
  ) override {
    w_.beginObject();
    w_.field("address", address);
    w_.field("authority", authority);
    if (!relayID.empty()) {
      w_.field("relay_id", relayID);
    }
    if (!listener.empty()) {
      w_.field("listener", listener);
    }
    w_.endObject();
    c_.maybeFlush();
  }
  void onPeersEnd() override { w_.endArray(); }

  void onSubscriptionsBegin() override {
    w_.key("subscriptions");
    w_.beginArray();
  }
  void onSubscription(const SubscriptionInfo& info) override {
    w_.beginObject();
    w_.key("namespace");
    w_.beginArray();
    for (const auto& t : info.ftn.trackNamespace.trackNamespace) {
      w_.strVal(t);
    }
    w_.endArray();
    w_.field("track_name", info.ftn.trackName);
    w_.field("is_publish", info.isPublish);
    w_.field("active", info.active);
    w_.field("total_groups_received", info.totalGroupsReceived);
    w_.field("total_objects_received", info.totalObjectsReceived);
    w_.field("source_address", info.sourceAddress);
    if (info.largest) {
      w_.key("largest");
      w_.beginObject();
      w_.field("group", info.largest->group);
      w_.field("object", info.largest->object);
      w_.endObject();
    }
    w_.endObject();
    c_.maybeFlush();
  }
  void onSubscriptionsEnd() override { w_.endArray(); }

  void onNamespaceTreeBegin() override {
    w_.key("namespace_tree");
    // The root beginNamespaceNode call immediately follows and opens the object.
  }
  void beginNamespaceNode(
      std::string_view childKey,
      const moxygen::TrackNamespace& ns,
      size_t sessionCount,
      const std::vector<NamespaceRouteInfo>& routes
  ) override {
    if (!childKey.empty()) {
      w_.key(childKey);
    }
    w_.beginObject();
    w_.key("full_namespace");
    w_.beginArray();
    for (const auto& t : ns.trackNamespace) {
      w_.strVal(t);
    }
    w_.endArray();
    w_.key("namespace_subscribers");
    w_.uintVal(static_cast<uint64_t>(sessionCount));
    // publisher and peer_id name the best route.
    if (!routes.empty()) {
      w_.field("publisher", routes.front().address);
      if (!routes.front().peerID.empty()) {
        w_.field("peer_id", routes.front().peerID);
      }
      w_.key("routes");
      w_.beginArray();
      for (const auto& route : routes) {
        w_.beginObject();
        w_.field("address", route.address);
        if (!route.peerID.empty()) {
          w_.field("peer_id", route.peerID);
        }
        if (includeHopDetails_) {
          w_.key("hop_path");
          w_.beginArray();
          for (auto hop : route.path) {
            w_.uintVal(hop);
          }
          w_.endArray();
          w_.field("cost", route.cost);
          w_.field("from_peering", route.fromPeering);
        }
        w_.endObject();
      }
      w_.endArray();
    }
    w_.key("children");
    w_.beginObject();
  }
  void endNamespaceNode() override {
    w_.endObject(); // children
    w_.endObject(); // node
    c_.maybeFlush();
  }
  void onNamespaceTreeEnd() override {}

  void onCacheBegin(size_t totalBytes, MoqxCache::TimePoint now) override {
    now_ = now;
    w_.key("cache");
    w_.beginObject();
    w_.key("total_bytes");
    w_.uintVal(static_cast<uint64_t>(totalBytes));
    w_.key("tracks");
    w_.beginArray();
  }
  bool onCacheTrack(const MoqxCache::TrackStatsView& t) override {
    w_.beginObject();
    w_.key("namespace");
    w_.beginArray();
    for (const auto& s : t.name.trackNamespace.trackNamespace) {
      w_.strVal(s);
    }
    w_.endArray();
    w_.field("track_name", t.name.trackName);
    w_.field("end_of_track", t.endOfTrack);
    w_.key("last_write_ms_ago");
    if (t.lastWrite == MoqxCache::TimePoint::min()) {
      w_.nullVal();
    } else {
      auto msAgo =
          std::chrono::duration_cast<std::chrono::milliseconds>(now_ - t.lastWrite).count();
      w_.intVal(static_cast<int64_t>(msAgo));
    }
    w_.key("groups");
    w_.beginArray();
    for (const auto& g : t.groups) {
      w_.beginObject();
      w_.field("group_id", g.groupId);
      w_.key("objects");
      w_.uintVal(static_cast<uint64_t>(g.objects));
      w_.endObject();
    }
    w_.endArray();
    w_.endObject();
    return c_.maybeFlush();
  }
  void onCacheEnd() override {
    w_.endArray();
    w_.endObject();
  }

  bool alive() const override { return c_.alive(); }

private:
  ChunkedJsonWriter& c_;
  JsonWriter& w_;
  MoqxCache::TimePoint now_{};
  bool includeHopDetails_{true};
};

// Builds the top-level envelope around the per-service walks. Shares one
// ChunkedJsonWriter with the relay visitor so comma state stays consistent
// across the two layers and a chunk can be cut anywhere.
class JsonRelayContextVisitor : public RelayContextVisitor {
public:
  explicit JsonRelayContextVisitor(ChunkedJsonWriter& c, bool includeHopDetails = true)
      : c_(c), w_(c.json()), relayVisitor_(c, includeHopDetails) {}

  void onRelayBegin(std::string_view relayID, int64_t activeSessions) override {
    w_.beginObject();
    w_.field("relay_id", relayID);
    w_.field("active_sessions", activeSessions);
  }

  void onServicesBegin() override {
    w_.key("services");
    w_.beginObject();
  }

  void onClusterPeering(bool enabled, std::optional<uint64_t> hopID) override {
    w_.key("peering");
    w_.beginObject();
    w_.field("method", std::string_view("cluster"));
    w_.field("enabled", enabled);
    if (hopID) {
      writeUint("hop_id", *hopID);
    }
    w_.endObject();
  }

  void onFabric(const std::optional<fabric::FabricStatus>& maybeStatus) override {
    w_.key("peering");
    w_.beginObject();
    w_.field("method", std::string_view("fabric"));
    if (!maybeStatus) {
      w_.endObject();
      return;
    }
    const auto& status = *maybeStatus;
    w_.field("node_id", status.nodeId);
    w_.field("contact", status.contact);
    w_.field("node_type", status.nodeType);
    writeUint("node_metric", status.nodeMetric);
    w_.field("listen_port", static_cast<uint64_t>(status.listenPort));
    w_.key("peers");
    w_.beginArray();
    for (const auto& peer : status.peers) {
      w_.beginObject();
      writeUint("session_id", peer.sessionId);
      w_.field("origin", peer.origin);
      w_.field("status", peer.status);
      w_.field("host", peer.host);
      w_.field("port", static_cast<uint64_t>(peer.port));
      w_.field("identified", peer.identified);
      w_.field("node_id", peer.nodeId);
      w_.field("contact", peer.contact);
      w_.field("node_type", peer.nodeType);
      writeUint("srtt_us", peer.srttUs);
      writeUint("metric", peer.metric);
      writeUint("node_metric", peer.nodeMetric);
      writeUint("connect_time_us", peer.connectTimeUs);
      writeUint("subscribe_tracks", peer.subscribeTracks);
      writeUint("publishes", peer.publishes);
      writeUint("active_streams", peer.activeStreams);
      w_.endObject();
      c_.maybeFlush();
    }
    w_.endArray();
    w_.key("services");
    w_.beginArray();
    for (const auto& service : status.services) {
      w_.beginObject();
      w_.field("service", service.service);
      if (service.scopeId) {
        writeUint("scope_id", *service.scopeId);
      } else {
        w_.key("scope_id");
        w_.nullVal();
      }
      w_.endObject();
    }
    w_.endArray();
    w_.endObject();
  }

  RelayStateVisitor& onServiceBegin(std::string_view name) override {
    w_.key(name);
    w_.beginObject();
    return relayVisitor_;
  }

  void onServiceUpstream(std::string_view url, std::string_view state) override {
    w_.key("upstream");
    w_.beginObject();
    w_.field("url", url);
    w_.field("state", state);
    w_.endObject();
  }

  void onServiceUpstreams(const std::vector<UpstreamState>& upstreams) override {
    w_.key("upstreams");
    w_.beginArray();
    for (const auto& upstream : upstreams) {
      w_.beginObject();
      w_.field("url", upstream.url);
      w_.field("state", upstream.state);
      w_.endObject();
    }
    w_.endArray();
  }

  void onServiceEnd() override {
    w_.endObject();
    c_.maybeFlush();
  }

  void onRelayEnd() override {
    w_.endObject(); // services
    w_.endObject(); // relay
    c_.raw("\n");
  }

  bool alive() const override { return c_.alive(); }

private:
  void writeUint(std::string_view key, uint64_t value) {
    w_.key(key);
    if (value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      w_.uintVal(value);
    } else {
      w_.strVal(std::to_string(value));
    }
  }

  ChunkedJsonWriter& c_;
  JsonWriter& w_;
  JsonRelayStateVisitor relayVisitor_;
};

} // namespace openmoq::moqx::admin
