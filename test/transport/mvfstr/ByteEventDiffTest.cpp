/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// Byte-event traces of a scripted MoQ-shaped workload on both backends: 2 connections with 2 uni
// streams each, 60 objects per stream (objects over 4,000 bytes go out as 3 writes, the callback on
// the last), one stream reset at a quiescent point. Each stream's (offset, kind) trace must match
// across backends; the order between streams is not compared. A second workload resets mid-flight
// and checks per-stream invariants on each backend.

#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "WtContractHarness.h"

namespace openmoq::moqx::mvfstr::test {
namespace {

constexpr int kConnections = 2;
constexpr int kStreams = 2;
constexpr int kObjects = 60;
constexpr int kResetAfterObject = 40; // stream (0, 1) is reset once objects 0..40 are delivered
constexpr uint32_t kResetCode = 3;

struct ScriptWrite {
  size_t len;
  bool fin;
  bool track;
};

size_t objectSize(int conn, int stream, int object) {
  if (object == 0) {
    return 26516;
  }
  return 200 + (static_cast<size_t>(object) * 7919 + conn * 104729 + stream * 1299709) % 9000;
}

std::vector<ScriptWrite> objectWrites(size_t size) {
  if (size <= 4000) {
    return {{size, false, true}};
  }
  const size_t part = size / 3;
  return {{part, false, false}, {part, false, false}, {size - 2 * part, false, true}};
}

// Writes of stream (conn, stream) before the quiescent point (all of them for the other streams).
std::vector<ScriptWrite> mainWrites(int conn, int stream) {
  std::vector<ScriptWrite> out;
  const bool resetStream = conn == 0 && stream == 1;
  const int objects = resetStream ? kResetAfterObject + 1 : kObjects;
  for (int i = 0; i < objects; ++i) {
    for (const auto& w : objectWrites(objectSize(conn, stream, i))) {
      out.push_back(w);
    }
  }
  if (conn == 0 && stream == 0) {
    out.back().fin = true; // data+FIN ending
  } else if (conn == 1 && stream == 1) {
    out.push_back({0, true, true}); // FIN-only ending
  } else if (conn == 1 && stream == 0) {
    out.back().fin = true;
  }
  return out;
}

// The 3 callback-bearing writes issued at the quiescent point, then resetStream.
std::vector<ScriptWrite> resetWrites() {
  return {{100, false, true}, {200, false, true}, {300, false, true}};
}

using Key = std::pair<int, int>; // (connection, stream index): stream IDs normalized
using StreamTrace = std::vector<std::pair<uint64_t, Kind>>;
using Trace = std::map<Key, StreamTrace>;

std::string describe(const StreamTrace& t) {
  std::string s;
  for (const auto& [off, kind] : t) {
    s += std::to_string(off) + (kind == Kind::Delivered ? "d " : "c ");
  }
  return s;
}

// The trace mvfst's offset convention predicts for the script.
Trace expectedTrace() {
  Trace t;
  for (int c = 0; c < kConnections; ++c) {
    for (int s = 0; s < kStreams; ++s) {
      uint64_t off = 0;
      auto& st = t[{c, s}];
      for (const auto& w : mainWrites(c, s)) {
        if (w.track) {
          st.emplace_back(mvfstOffset(off, w.len, w.fin), Kind::Delivered);
        }
        off += w.len;
      }
      if (c == 0 && s == 1) {
        for (const auto& w : resetWrites()) {
          st.emplace_back(mvfstOffset(off, w.len, w.fin), Kind::Canceled);
          off += w.len;
        }
      }
    }
  }
  return t;
}

class Runner : public BackendFixture {
public:
  ~Runner() { teardown(); }

  Trace runQuiescentReset(Backend backend) {
    startServer(backend);
    std::map<Key, WT::StreamWriteHandle*> handles;
    std::map<Key, uint64_t> ids;
    std::map<Key, uint64_t> offsets;
    std::map<Key, size_t> tracked;
    for (int c = 0; c < kConnections; ++c) {
      connect();
      for (int s = 0; s < kStreams; ++s) {
        auto h = server_->session(c).createUniStream();
        if (h.hasError()) {
          throw std::runtime_error("createUniStream refused");
        }
        handles[{c, s}] = *h;
        ids[{c, s}] = (*h)->getID();
      }
    }
    auto write = [&](Key k, const ScriptWrite& w) {
      auto data = w.len ? pattern(offsets[k], w.len) : nullptr;
      auto res = handles[k]->writeStreamData(
          std::move(data),
          w.fin,
          w.track ? &perConn_[k.first] : nullptr
      );
      if (res.hasError()) {
        throw std::runtime_error("writeStreamData failed");
      }
      offsets[k] += w.len;
      tracked[k] += w.track ? 1 : 0;
    };
    auto eventsOn = [&](Key k) { return perConn_[k.first].forStream(ids[k]).size(); };

    for (int c = 0; c < kConnections; ++c) {
      for (int s = 0; s < kStreams; ++s) {
        for (const auto& w : mainWrites(c, s)) {
          write({c, s}, w);
        }
      }
    }
    // Quiescent point: every issued write on the stream has its onByteEvent.
    const Key resetKey{0, 1};
    if (!loop_.until([&] { return eventsOn(resetKey) == tracked[resetKey]; })) {
      throw std::runtime_error("stream (0, 1) never went quiescent");
    }
    for (const auto& w : resetWrites()) {
      write(resetKey, w);
    }
    if (handles[resetKey]->resetStream(kResetCode).hasError()) {
      throw std::runtime_error("resetStream failed");
    }

    auto allDone = [&] {
      for (const auto& [k, n] : tracked) {
        if (eventsOn(k) < n) {
          return false;
        }
      }
      return true;
    };
    if (!loop_.until(allDone, 10s)) {
      throw std::runtime_error("not every tracked write got its event");
    }
    loop_.runFor(200ms);

    Trace out;
    for (const auto& [k, id] : ids) {
      for (const auto& e : perConn_[k.first].forStream(id)) {
        out[k].emplace_back(e.offset, e.kind);
      }
    }
    return out;
  }

  struct MidFlight {
    std::vector<uint64_t> expected; // mvfst offsets of the tracked writes, in write order
    StreamTrace trace;              // events in arrival order
  };

  // One stream, 60 objects written in one burst against a paused peer's 64 KiB window, reset
  // once at least 3 writes are delivered.
  MidFlight runMidFlightReset(Backend backend) {
    startServer(backend);
    connect({.uniWindow = 64 * 1024, .readIncoming = false});
    auto h = server_->session(0).createUniStream();
    if (h.hasError()) {
      throw std::runtime_error("createUniStream refused");
    }
    auto* w = *h;
    const auto id = w->getID();
    MidFlight out;
    uint64_t off = 0;
    for (int i = 0; i < kObjects; ++i) {
      for (const auto& sw : objectWrites(objectSize(0, 0, i))) {
        // Writes past the window are buffered; BLOCKED is expected and ignored here.
        auto res = w->writeStreamData(pattern(off, sw.len), false, sw.track ? &events_ : nullptr);
        if (res.hasError()) {
          throw std::runtime_error("writeStreamData failed");
        }
        if (sw.track) {
          out.expected.push_back(mvfstOffset(off, sw.len, false));
        }
        off += sw.len;
      }
    }
    if (!loop_.until([&] { return events_.count(Kind::Delivered) >= 3; })) {
      throw std::runtime_error("fewer than 3 deliveries");
    }
    loop_.runFor(200ms);
    if (w->resetStream(kResetCode).hasError()) {
      throw std::runtime_error("resetStream failed");
    }
    loop_.runFor(200ms);
    for (const auto& e : events_.forStream(id)) {
      out.trace.emplace_back(e.offset, e.kind);
    }
    return out;
  }

private:
  // One recorder per connection, so equal stream IDs on two connections stay apart.
  std::vector<ByteEvents> perConn_ = std::vector<ByteEvents>(kConnections);
};

void expectEqualTraces(const Trace& got, const Trace& want, const char* what) {
  for (int c = 0; c < kConnections; ++c) {
    for (int s = 0; s < kStreams; ++s) {
      const Key k{c, s};
      const auto g = got.count(k) ? got.at(k) : StreamTrace{};
      const auto w = want.count(k) ? want.at(k) : StreamTrace{};
      EXPECT_EQ(g, w) << what << ", stream (" << c << ", " << s << ")\n  got:  " << describe(g)
                      << "\n  want: " << describe(w);
    }
  }
}

// Validates the script and the harness on the reference arm.
TEST(ByteEventDiffTest, OracleTraceMatchesMvfstOffsets) {
  Runner oracle;
  expectEqualTraces(oracle.runQuiescentReset(Backend::Oracle), expectedTrace(), "oracle vs script");
}

TEST(ByteEventDiffTest, MvfstrTraceMatchesOracle) {
  Trace oracleTrace;
  {
    Runner oracle;
    oracleTrace = oracle.runQuiescentReset(Backend::Oracle);
  }
  Runner mvfstr;
  expectEqualTraces(mvfstr.runQuiescentReset(Backend::Mvfstr), oracleTrace, "mvfstr vs oracle");
}

class ByteEventMidFlightTest : public ::testing::TestWithParam<Backend> {};

TEST_P(ByteEventMidFlightTest, ResetMidFlightKeepsPerStreamInvariants) {
  Runner runner;
  const auto r = runner.runMidFlightReset(GetParam());
  ASSERT_FALSE(r.expected.empty());

  // Each callback write gets exactly one event.
  ASSERT_EQ(r.trace.size(), r.expected.size()) << describe(r.trace);
  std::vector<uint64_t> delivered;
  std::vector<uint64_t> canceled;
  for (const auto& [off, kind] : r.trace) {
    (kind == Kind::Delivered ? delivered : canceled).push_back(off);
  }
  // The delivered writes are a prefix in offset order, at mvfst offsets.
  ASSERT_GE(delivered.size(), 3u);
  ASSERT_LE(delivered.size(), r.expected.size());
  EXPECT_EQ(
      delivered,
      std::vector<uint64_t>(r.expected.begin(), r.expected.begin() + delivered.size())
  );
  // Every later write is cancelled.
  std::sort(canceled.begin(), canceled.end());
  EXPECT_EQ(
      canceled,
      std::vector<uint64_t>(r.expected.begin() + delivered.size(), r.expected.end())
  );
  EXPECT_FALSE(canceled.empty()
  ) << "the reset came after every write was delivered: nothing tested";
}

INSTANTIATE_TEST_SUITE_P(
    Backends,
    ByteEventMidFlightTest,
    ::testing::Values(Backend::Oracle, Backend::Mvfstr),
    backendName
);

} // namespace
} // namespace openmoq::moqx::mvfstr::test
