/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// MvfstrStatsCollector: the mvfstr stack's transport statistics in the STATS_QUIC_* fields the
// other stacks fill, and its own counters as moqx_mvfstr_* series. The collector is fed as the
// relay server feeds it: counter blocks at harvests, live connections' snapshots, and each pump's
// staged ops and events. Built only when MOQX_WITH_MVFSTR is on.

#include "stats/MvfstrStatsCollector.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include <folly/io/async/EventBase.h>
#include <gtest/gtest.h>
#include <moqx_mvfstr.h>

#include "stats/PicoQuicStatsCollector.h"
#include "stats/StatsRegistry.h"

namespace openmoq::moqx::stats {
namespace {

std::string prometheusText(const StatsSnapshot& snap) {
  auto out = StatsSnapshot::formatPrometheus(snap);
  out->coalesce();
  return std::string(reinterpret_cast<const char*>(out->data()), out->length());
}

// The values of every sample line of series `name` (its full name), with or without labels.
std::vector<uint64_t> seriesValues(const std::string& text, const std::string& name) {
  std::vector<uint64_t> values;
  const std::regex line("^" + name + "(\\{[^}]*\\})? ([0-9]+)$");
  std::istringstream in(text);
  std::string l;
  while (std::getline(in, l)) {
    std::smatch m;
    if (std::regex_match(l, m, line)) {
      values.push_back(std::stoull(m[2].str()));
    }
  }
  return values;
}

uint64_t seriesSum(const std::string& text, const std::string& name) {
  uint64_t sum = 0;
  for (auto v : seriesValues(text, name)) {
    sum += v;
  }
  return sum;
}

// Sample lines (not # comments) whose name starts with `prefix`.
size_t linesWithPrefix(const std::string& text, const std::string& prefix) {
  size_t n = 0;
  std::istringstream in(text);
  std::string l;
  while (std::getline(in, l)) {
    if (l.rfind(prefix, 0) == 0) {
      ++n;
    }
  }
  return n;
}

// A counter block as the crate writes it.
moqx_mvfstr_counters block() {
  moqx_mvfstr_counters c{};
  c.size = sizeof(moqx_mvfstr_counters);
  return c;
}

moqx_mvfstr_event
event(uint8_t kind, uint32_t conn, uint64_t stream = 0, uint32_t gen = 0, uint8_t worker = 0) {
  moqx_mvfstr_event e{};
  e.kind = kind;
  e.worker = worker;
  e.conn_index = conn;
  e.conn_gen = gen;
  e.stream = stream;
  return e;
}

moqx_mvfstr_op
op(uint8_t kind, uint32_t conn, uint64_t stream = 0, uint8_t flags = 0, uint32_t gen = 0) {
  moqx_mvfstr_op o{};
  o.kind = kind;
  o.flags = flags;
  o.conn_index = conn;
  o.conn_gen = gen;
  o.stream = stream;
  return o;
}

class MvfstrStatsCollectorTest : public ::testing::Test {
protected:
  void SetUp() override {
    registry_ = std::make_shared<StatsRegistry>();
    collector_ = MvfstrStatsCollector::create(registry_, &evb_);
  }

  // One pump with these staged ops and these events, in that order.
  void pump(std::vector<moqx_mvfstr_op> ops, std::vector<moqx_mvfstr_event> events) {
    moqx_mvfstr_pump_in in{};
    in.ops = ops.data();
    in.n_ops = ops.size();
    moqx_mvfstr_pump_out out{};
    out.events = events.data();
    out.n_events = events.size();
    collector_->onPump(in, out);
  }

  // Not driven; the collector's owner thread is the test thread.
  folly::EventBase evb_;
  std::shared_ptr<StatsRegistry> registry_;
  std::shared_ptr<MvfstrStatsCollector> collector_;
};

// Known deltas produce the expected counter values: each harvest adds what grew in a worker's
// counter block since that worker's previous harvest (bytes written and read, packets sent and
// received, packets lost), a worker's first harvest counts from zero, a repeated block adds
// nothing, and a worker that goes away keeps what it counted.
TEST_F(MvfstrStatsCollectorTest, KnownDeltasProduceTheExpectedCounterValues) {
  auto w0 = block();
  w0.bytes_sent = 10'000;
  w0.bytes_received = 2'000;
  w0.packets_sent = 9;
  w0.packets_received = 4;
  w0.packets_lost = 1;
  collector_->harvest(0, w0);
  {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicBytesWritten, 10'000);
    EXPECT_EQ(snap.quicBytesRead, 2'000);
    EXPECT_EQ(snap.quicPacketsSent, 9);
    EXPECT_EQ(snap.quicPacketsReceived, 4);
    EXPECT_EQ(snap.quicPacketLoss, 1);
  }

  auto w1 = block();
  w1.bytes_sent = 5'000;
  w1.bytes_received = 1'500;
  w1.packets_sent = 4;
  w1.packets_received = 3;
  w1.packets_lost = 0;
  collector_->harvest(1, w1);

  // Worker 0, a second later: +3,500 bytes written, +600 read, +3 and +2 packets, no new loss.
  w0.bytes_sent = 13'500;
  w0.bytes_received = 2'600;
  w0.packets_sent = 12;
  w0.packets_received = 6;
  collector_->harvest(0, w0);
  {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicBytesWritten, 13'500 + 5'000);
    EXPECT_EQ(snap.quicBytesRead, 2'600 + 1'500);
    EXPECT_EQ(snap.quicPacketsSent, 12 + 4);
    EXPECT_EQ(snap.quicPacketsReceived, 6 + 3);
    EXPECT_EQ(snap.quicPacketLoss, 1 + 0);
  }

  // The same block harvested again (an idle second) adds nothing.
  collector_->harvest(0, w0);
  EXPECT_EQ(collector_->snapshot().quicBytesWritten, 13'500 + 5'000);

  // Worker 0 is freed after its last harvest: its counts stay.
  collector_->removeWorker(0);
  {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicBytesWritten, 13'500 + 5'000);
    EXPECT_EQ(snap.quicPacketsSent, 12 + 4);
    EXPECT_EQ(snap.quicPacketLoss, 1);
  }

  // Worker 1 grows by 2,000 bytes and loses 2 packets.
  w1.bytes_sent = 7'000;
  w1.packets_sent = 6;
  w1.packets_lost = 2;
  collector_->harvest(1, w1);
  // A new worker under the freed key starts from zero: its first block counts in full.
  auto w0b = block();
  w0b.bytes_sent = 700;
  w0b.packets_sent = 1;
  collector_->harvest(0, w0b);
  {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicBytesWritten, 13'500 + 7'000 + 700);
    EXPECT_EQ(snap.quicBytesRead, 2'600 + 1'500);
    EXPECT_EQ(snap.quicPacketsSent, 12 + 6 + 1);
    EXPECT_EQ(snap.quicPacketsReceived, 6 + 3);
    EXPECT_EQ(snap.quicPacketLoss, 1 + 2);
  }
}

// Known snapshots give the expected samples: one RTT sample per live connection per harvest, the
// smoothed RTT in whole milliseconds; one bytes-in-flight sample per connection with bytes in
// flight (mvfst skips zero, QuicServerTransport::logTimeBasedStats); one congestion window
// sample per connection, in the moqx_mvfstr_cwnd_bytes histogram. quicCwndHintBytesSample
// stays empty: on mvfst it holds the hint of a resumption token
// (maybeUpdateTransportFromAppToken), never the live window.
TEST_F(MvfstrStatsCollectorTest, ConnectionSnapshotsGiveRttInflightAndCwndSamples) {
  moqx_mvfstr_conn_shared a{};
  a.srtt_us = 12'400;
  a.latest_rtt_us = 30'000;
  a.rttvar_us = 2'000;
  a.bytes_in_flight = 70'000;
  a.cwnd_bytes = 300'000;
  moqx_mvfstr_conn_shared b{};
  b.srtt_us = 3'200;
  b.latest_rtt_us = 9'000;
  b.bytes_in_flight = 0;
  b.cwnd_bytes = 20'000;
  collector_->sampleConnection(a);
  collector_->sampleConnection(b);

  auto snap = collector_->snapshot();
  EXPECT_EQ(snap.quicRttSampleCount, 2);
  EXPECT_EQ(snap.quicRttSampleSum, 12 + 3);
  // kRttBucketsMs = {1, 5, 10, 25, ...}: 3 ms in le=5, 12 ms in le=25 (cumulative).
  EXPECT_EQ(snap.quicRttSampleBuckets[0], 0);
  EXPECT_EQ(snap.quicRttSampleBuckets[1], 1);
  EXPECT_EQ(snap.quicRttSampleBuckets[2], 1);
  EXPECT_EQ(snap.quicRttSampleBuckets[3], 2);

  EXPECT_EQ(snap.quicInflightBytesSampleCount, 1);
  EXPECT_EQ(snap.quicInflightBytesSampleSum, 70'000);

  EXPECT_EQ(snap.quicCwndHintBytesSampleCount, 0);
  EXPECT_EQ(snap.quicCwndHintBytesSampleSum, 0);

  const auto text = prometheusText(snap);
  EXPECT_NE(text.find("# TYPE moqx_mvfstr_cwnd_bytes histogram\n"), std::string::npos);
  EXPECT_EQ(seriesValues(text, "moqx_mvfstr_cwnd_bytes_count"), std::vector<uint64_t>{2});
  EXPECT_EQ(seriesValues(text, "moqx_mvfstr_cwnd_bytes_sum"), std::vector<uint64_t>{320'000});
  // kInflightBytesBuckets = {4096, 65536, 262144, 1048576, ...}, then +Inf: 20,000 in le=65536,
  // 300,000 in le=1048576 (cumulative).
  EXPECT_EQ(
      seriesValues(text, "moqx_mvfstr_cwnd_bytes_bucket"),
      (std::vector<uint64_t>{0, 1, 1, 2, 2, 2, 2, 2})
  );
}

// mvfstr's counters are exported as moqx_mvfstr_* series: counters as moqx_mvfstr_<name>_total,
// summed over workers and EventBases from what each harvest added; txtime_enabled and
// datagram_room_min as gauges, the room's minimum over the workers that have had a connection;
// the pump-duration buckets and the live congestion windows as histograms. A snapshot without
// mvfstr has no such line.
TEST_F(MvfstrStatsCollectorTest, MvfstrCountersAreExportedAsMoqxMvfstrSeries) {
  folly::EventBase evb2;
  auto collector2 = MvfstrStatsCollector::create(registry_, &evb2);

  auto w0 = block();
  w0.sendmmsg_calls = 100;
  w0.sendmmsg_messages = 900;
  w0.multi_connection_calls = 80;
  w0.dropped_initials = 1;
  w0.steered_in = 3;
  w0.steered_out = 5;
  w0.txtime_enabled = 1;
  w0.tx_enobufs = 2;
  w0.tx_partial = 1;
  w0.datagram_size_short = 0;
  w0.datagram_room_min = 1'405;
  w0.id_mismatch = 0;
  w0.pumps = 1'000;
  w0.ops = 5'000;
  w0.payload_parts = 4'000;
  w0.payloads = 50;
  w0.write_ops = 4'500;
  w0.malformed_ops = 0;
  w0.pump_duration_hist[10] = 600;
  w0.pump_duration_hist[12] = 400;
  collector_->harvest(0, w0);

  w0.sendmmsg_calls = 150;
  w0.sendmmsg_messages = 1'300;
  w0.multi_connection_calls = 120;
  w0.steered_in = 4;
  w0.tx_enobufs = 3;
  w0.datagram_size_short = 2;
  w0.id_mismatch = 1;
  w0.pumps = 1'600;
  w0.ops = 8'000;
  w0.payload_parts = 6'500;
  w0.payloads = 80;
  w0.write_ops = 7'000;
  w0.malformed_ops = 1;
  w0.pump_duration_hist[10] = 900;
  w0.pump_duration_hist[12] = 700;
  collector_->harvest(0, w0);

  // A worker on another EventBase, before its first connection (room 0: none yet).
  auto w7 = block();
  w7.sendmmsg_calls = 40;
  w7.sendmmsg_messages = 200;
  w7.multi_connection_calls = 10;
  w7.steered_out = 2;
  w7.txtime_enabled = 1;
  w7.datagram_room_min = 0;
  w7.pumps = 300;
  w7.ops = 100;
  w7.payload_parts = 60;
  w7.payloads = 6;
  w7.write_ops = 90;
  w7.pump_duration_hist[11] = 300;
  collector2->harvest(7, w7);

  // One live connection on each EventBase.
  moqx_mvfstr_conn_shared c0{};
  c0.cwnd_bytes = 50'000;
  collector_->sampleConnection(c0);
  moqx_mvfstr_conn_shared c7{};
  c7.cwnd_bytes = 2'000'000;
  collector2->sampleConnection(c7);

  auto combined = collector_->snapshot();
  combined += collector2->snapshot();
  const auto text = prometheusText(combined);

  const std::map<std::string, uint64_t> counters = {
      {"sendmmsg_calls", 150 + 40},
      {"sendmmsg_messages", 1'300 + 200},
      {"multi_connection_calls", 120 + 10},
      {"dropped_initials", 1 + 0},
      {"steered_in", 4 + 0},
      {"steered_out", 5 + 2},
      {"tx_enobufs", 3 + 0},
      {"tx_partial", 1 + 0},
      {"datagram_size_short", 2 + 0},
      {"id_mismatch", 1 + 0},
      {"pumps", 1'600 + 300},
      {"ops", 8'000 + 100},
      {"payload_parts", 6'500 + 60},
      {"payloads", 80 + 6},
      {"write_ops", 7'000 + 90},
      {"malformed_ops", 1 + 0},
  };
  for (const auto& [name, want] : counters) {
    const auto series = "moqx_mvfstr_" + name + "_total";
    EXPECT_FALSE(seriesValues(text, series).empty()) << series << " is exported";
    EXPECT_EQ(seriesSum(text, series), want) << series;
  }

  const auto txtime = seriesValues(text, "moqx_mvfstr_txtime_enabled");
  ASSERT_FALSE(txtime.empty()) << "moqx_mvfstr_txtime_enabled is exported";
  for (auto v : txtime) {
    EXPECT_EQ(v, 1) << "every worker runs kernel release";
  }
  const auto room = seriesValues(text, "moqx_mvfstr_datagram_room_min");
  ASSERT_FALSE(room.empty()) << "moqx_mvfstr_datagram_room_min is exported";
  EXPECT_EQ(*std::min_element(room.begin(), room.end()), 1'405)
      << "a worker with no connection yet does not lower the minimum";

  // The pump-duration histogram: 1,600 + 300 pumps, whatever its unit suffix.
  uint64_t pumpCount = 0;
  uint64_t pumpInf = 0;
  {
    const std::regex count("^moqx_mvfstr_pump_duration_[a-z]+_count(\\{[^}]*\\})? ([0-9]+)$");
    const std::regex inf(
        "^moqx_mvfstr_pump_duration_[a-z]+_bucket\\{([^}]*,)?le=\"\\+Inf\"\\} ([0-9]+)$"
    );
    std::istringstream in(text);
    std::string l;
    while (std::getline(in, l)) {
      std::smatch m;
      if (std::regex_match(l, m, count)) {
        pumpCount += std::stoull(m[2].str());
      } else if (std::regex_match(l, m, inf)) {
        pumpInf += std::stoull(m[2].str());
      }
    }
  }
  EXPECT_EQ(pumpCount, 1'900);
  EXPECT_EQ(pumpInf, 1'900);

  // The congestion windows of both EventBases: 50,000 in le=65536, 2,000,000 in le=4194304.
  EXPECT_EQ(seriesValues(text, "moqx_mvfstr_cwnd_bytes_count"), std::vector<uint64_t>{2});
  EXPECT_EQ(seriesValues(text, "moqx_mvfstr_cwnd_bytes_sum"), std::vector<uint64_t>{2'050'000});
  EXPECT_EQ(
      seriesValues(text, "moqx_mvfstr_cwnd_bytes_bucket"),
      (std::vector<uint64_t>{0, 1, 1, 1, 2, 2, 2, 2})
  );
  EXPECT_EQ(
      seriesValues(text, "moqx_quicCwndHintBytesSample_bytes_count"),
      std::vector<uint64_t>{0}
  );

  // Worker 0 is freed after its last harvest: its counts stay exported.
  collector_->removeWorker(0);
  EXPECT_EQ(
      seriesSum(prometheusText(collector_->snapshot()), "moqx_mvfstr_sendmmsg_calls_total"),
      150
  );

  // The other stacks export no moqx_mvfstr_ line, so the other stacks' /metrics output is
  // unchanged.
  folly::EventBase evb3;
  auto pico = PicoQuicStatsCollector::create(registry_, &evb3);
  pico->onConnectionCreated();
  pico->onPacketsSent(10);
  EXPECT_EQ(linesWithPrefix(prometheusText(pico->snapshot()), "moqx_mvfstr_"), 0);
  EXPECT_EQ(linesWithPrefix(prometheusText(StatsSnapshot{}), "moqx_mvfstr_"), 0);
}

// A scripted 100 MB transfer: the crate's worker blocks carry the sum of their connections'
// ConnStats::sent_bytes (each connection's deltas, a drained connection's final value included),
// harvested once a second over 120 seconds with connections joining and draining at different
// times and both workers freed after their last harvest. quicBytesWritten equals the sum of the
// connections' final ConnStats::sent_bytes exactly, and after every harvest it equals the sum of
// what the workers' blocks held at their last harvest.
TEST_F(MvfstrStatsCollectorTest, HundredMegabyteTransferWritesEverySentByte) {
  struct Conn {
    uint64_t worker;
    int start;          // first second it sends
    int end;            // last second it sends; it drains after it
    uint64_t perSecond; // payload bytes per second, before packet overhead
    uint64_t sentBytes{0};
  };
  // 100 MB of payload over four connections on two workers.
  std::vector<Conn> conns = {
      {0, 1, 100, 400'000}, // A: 40 MB
      {0, 1, 50, 500'000},  // B: 25 MB, drains at second 51
      {1, 1, 120, 125'000}, // C: 15 MB
      {1, 21, 120, 200'000} // D: joins late, 20 MB
  };
  uint64_t payload = 0;
  for (const auto& c : conns) {
    payload += c.perSecond * static_cast<uint64_t>(c.end - c.start + 1);
  }
  ASSERT_EQ(payload, 100'000'000);

  uint64_t lcg = 0x9e3779b97f4a7c15ULL;
  auto jitter = [&lcg]() {
    lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL;
    return (lcg >> 33) % 1'500;
  };

  std::map<uint64_t, uint64_t> lastHarvested; // worker -> bytes_sent of its last harvested block
  for (int second = 1; second <= 120; ++second) {
    for (auto& c : conns) {
      if (second >= c.start && second <= c.end) {
        // The payload in 1,400-byte packets with 52 bytes of header, frames and tag each, plus
        // the ACK-only and control packets of the second.
        const uint64_t packets = (c.perSecond + 1'399) / 1'400;
        c.sentBytes += c.perSecond + packets * 52 + jitter();
      } else if (second == c.end + 1) {
        c.sentBytes += 67; // the CONNECTION_CLOSE that ends it
      }
    }
    for (uint64_t worker : {uint64_t{0}, uint64_t{1}}) {
      // Worker 0's harvest timer slips past second 70: its deltas then cover two seconds.
      if (worker == 0 && second == 70) {
        continue;
      }
      auto b = block();
      for (const auto& c : conns) {
        if (c.worker == worker) {
          b.bytes_sent += c.sentBytes;
        }
      }
      collector_->harvest(worker, b);
      lastHarvested[worker] = b.bytes_sent;
      for (const auto& c : conns) {
        if (c.worker == worker && second >= c.start && second <= c.end) {
          moqx_mvfstr_conn_shared shared{};
          shared.srtt_us = 1'000;
          shared.bytes_sent = c.sentBytes;
          shared.cwnd_bytes = 100'000;
          collector_->sampleConnection(shared);
        }
      }
    }
    ASSERT_EQ(collector_->snapshot().quicBytesWritten, lastHarvested[0] + lastHarvested[1])
        << "after second " << second;
  }
  collector_->removeWorker(0);
  collector_->removeWorker(1);

  uint64_t sentBytes = 0;
  for (const auto& c : conns) {
    sentBytes += c.sentBytes;
  }
  ASSERT_GT(sentBytes, payload);
  EXPECT_EQ(collector_->snapshot().quicBytesWritten, sentBytes);
}

// Connection, stream and reset counters match a scripted session, counted as mvfst counts them: a
// connection when it is announced (NEW_CONN) and closed (CONN_CLOSED); a stream when the peer
// opens it (STREAM_OPENED) or the worker opens it (OPEN), closed at STREAM_CLOSED or, for the
// streams still open, when its connection closes (mvfst's clearOpenStreams); a reset for a local
// RESET op and for a peer's STREAM_RESET, without closing the stream. Connections are named by
// (worker, index, generation).
TEST_F(MvfstrStatsCollectorTest, ScriptedSessionCountsConnectionsStreamsAndResets) {
  auto expect = [this](
                    uint64_t connsCreated,
                    uint64_t connsClosed,
                    int64_t connsActive,
                    uint64_t streamsCreated,
                    uint64_t streamsClosed,
                    int64_t streamsActive,
                    uint64_t resets,
                    const char* after
                ) {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicConnectionsCreated, connsCreated) << after;
    EXPECT_EQ(snap.quicConnectionsClosed, connsClosed) << after;
    EXPECT_EQ(snap.quicActiveConnections, connsActive) << after;
    EXPECT_EQ(snap.quicStreamsCreated, streamsCreated) << after;
    EXPECT_EQ(snap.quicStreamsClosed, streamsClosed) << after;
    EXPECT_EQ(snap.quicActiveStreams, streamsActive) << after;
    EXPECT_EQ(snap.quicStreamsReset, resets) << after;
  };
  constexpr uint8_t kBidi = MOQX_MVFSTR_OP_FLAG_BIDI;

  // Two connections are announced; each client opens its bidirectional control stream 0.
  pump({}, {event(MOQX_MVFSTR_EVENT_NEW_CONN, 1), event(MOQX_MVFSTR_EVENT_NEW_CONN, 2)});
  pump(
      {},
      {event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 1, 0), event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 2, 0)}
  );
  expect(2, 0, 2, 2, 0, 2, 0, "two connections and their control streams");

  // The worker opens three unidirectional streams and one bidirectional stream on connection 1,
  // one unidirectional stream on connection 2, and writes to them.
  pump(
      {op(MOQX_MVFSTR_OP_OPEN, 1, 3),
       op(MOQX_MVFSTR_OP_OPEN, 1, 7),
       op(MOQX_MVFSTR_OP_OPEN, 1, 11),
       op(MOQX_MVFSTR_OP_OPEN, 1, 1, kBidi),
       op(MOQX_MVFSTR_OP_OPEN, 2, 3),
       op(MOQX_MVFSTR_OP_WRITE, 1, 3),
       op(MOQX_MVFSTR_OP_WRITE, 2, 3)},
      {}
  );
  expect(2, 0, 2, 7, 0, 7, 0, "five local streams");

  // The worker resets stream 7 of connection 1; stream 3 of connection 1 finishes and is reaped.
  pump(
      {op(MOQX_MVFSTR_OP_RESET, 1, 7)},
      {event(MOQX_MVFSTR_EVENT_BYTES_ACKED, 1, 3), event(MOQX_MVFSTR_EVENT_STREAM_CLOSED, 1, 3)}
  );
  expect(2, 0, 2, 7, 1, 6, 1, "a local reset and a stream closed");

  // Client 1 opens a unidirectional stream and resets it; client 2 stops stream 3; the reset
  // stream 7 of connection 1 is reaped.
  pump(
      {},
      {event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 1, 2),
       event(MOQX_MVFSTR_EVENT_STREAM_DATA, 1, 2),
       event(MOQX_MVFSTR_EVENT_STREAM_RESET, 1, 2),
       event(MOQX_MVFSTR_EVENT_STREAM_CLOSED, 1, 2),
       event(MOQX_MVFSTR_EVENT_STREAM_STOPPED, 2, 3),
       event(MOQX_MVFSTR_EVENT_STREAM_CLOSED, 1, 7)}
  );
  expect(2, 0, 2, 8, 3, 5, 2, "a peer reset, a STOP_SENDING, two streams closed");

  // The stream manager answers the STOP_SENDING with a reset; the stream is reaped.
  pump({op(MOQX_MVFSTR_OP_RESET, 2, 3)}, {event(MOQX_MVFSTR_EVENT_STREAM_CLOSED, 2, 3)});
  expect(2, 0, 2, 8, 4, 4, 3, "the reset that answers STOP_SENDING");

  // Connection 1 closes with streams 0, 11 and 1 still open: they close with it.
  pump({}, {event(MOQX_MVFSTR_EVENT_CONN_CLOSED, 1)});
  expect(2, 1, 1, 8, 7, 1, 3, "connection 1 closed with three open streams");

  // It drains and C++ releases it: nothing more is counted.
  pump({op(MOQX_MVFSTR_OP_RELEASE_CONN, 1)}, {event(MOQX_MVFSTR_EVENT_CONN_DRAINED, 1)});
  expect(2, 1, 1, 8, 7, 1, 3, "connection 1 drained and released");

  // Slot 1 of worker 0 is reused (generation 1), and worker 1 announces its own connection 1:
  // three distinct connections now.
  pump(
      {},
      {event(MOQX_MVFSTR_EVENT_NEW_CONN, 1, 0, 1),
       event(MOQX_MVFSTR_EVENT_NEW_CONN, 1, 0, 0, 1),
       event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 1, 0, 1),
       event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 1, 0, 0, 1),
       event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 1, 4, 0, 1)}
  );
  expect(4, 1, 3, 11, 7, 4, 3, "a reused slot and another worker's connection 1");

  // In one pump the worker opens stream 7 on connection 2, which then closes (for example after a
  // stream ID mismatch), and worker 1's connection 1 closes: their open streams close with them.
  pump(
      {op(MOQX_MVFSTR_OP_OPEN, 2, 7)},
      {event(MOQX_MVFSTR_EVENT_CONN_CLOSED, 2), event(MOQX_MVFSTR_EVENT_CONN_CLOSED, 1, 0, 0, 1)}
  );
  expect(4, 3, 1, 12, 11, 1, 3, "connection 2 and worker 1's connection 1 closed");
}

// A connection C++ releases without a CONN_CLOSED (the forced release at worker shutdown) closes
// at its RELEASE_CONN, with the streams still open; a connection that closed first counts nothing
// more at its drain and release.
TEST_F(MvfstrStatsCollectorTest, ForcedReleaseClosesAConnectionThatNeverSawConnClosed) {
  pump(
      {},
      {event(MOQX_MVFSTR_EVENT_NEW_CONN, 1),
       event(MOQX_MVFSTR_EVENT_NEW_CONN, 2),
       event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 1, 0),
       event(MOQX_MVFSTR_EVENT_STREAM_OPENED, 2, 0)}
  );
  pump({op(MOQX_MVFSTR_OP_OPEN, 1, 3)}, {});
  {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicActiveConnections, 2);
    EXPECT_EQ(snap.quicActiveStreams, 3);
  }

  // Worker shutdown: connection 1 never closed and is released.
  pump({op(MOQX_MVFSTR_OP_RELEASE_CONN, 1)}, {});
  {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicConnectionsCreated, 2);
    EXPECT_EQ(snap.quicConnectionsClosed, 1);
    EXPECT_EQ(snap.quicActiveConnections, 1);
    EXPECT_EQ(snap.quicStreamsClosed, 2);
    EXPECT_EQ(snap.quicActiveStreams, 1);
  }

  // Connection 2 closes, drains and is released: it closes once.
  pump({}, {event(MOQX_MVFSTR_EVENT_CONN_CLOSED, 2)});
  pump({op(MOQX_MVFSTR_OP_RELEASE_CONN, 2)}, {event(MOQX_MVFSTR_EVENT_CONN_DRAINED, 2)});
  {
    auto snap = collector_->snapshot();
    EXPECT_EQ(snap.quicConnectionsCreated, 2);
    EXPECT_EQ(snap.quicConnectionsClosed, 2);
    EXPECT_EQ(snap.quicActiveConnections, 0);
    EXPECT_EQ(snap.quicStreamsCreated, 3);
    EXPECT_EQ(snap.quicStreamsClosed, 3);
    EXPECT_EQ(snap.quicActiveStreams, 0);
  }
}

// The per-worker harvest runs once a period on the owner EventBase: never before the first period
// ends, at least a period apart, until the worker is removed, which runs it a last time so the
// counts since the last period are kept.
TEST_F(MvfstrStatsCollectorTest, ScheduledHarvestRunsEveryPeriodUntilTheWorkerIsRemoved) {
  using Clock = std::chrono::steady_clock;
  constexpr std::chrono::milliseconds kPeriod{20};
  // A timer firing on its millisecond tick may read up to 1 ms short of the period here.
  constexpr std::chrono::milliseconds kSlack{1};
  folly::EventBase evb;
  auto collector = MvfstrStatsCollector::create(registry_, &evb, kPeriod);

  std::vector<Clock::time_point> calls;
  uint64_t sent = 0;
  // Read before the timer is armed, so a pause of this thread cannot shorten the first interval.
  const auto scheduled = Clock::now();
  collector->scheduleHarvest(3, [&](MvfstrStatsCollector& c) {
    calls.push_back(Clock::now());
    sent += 1'000;
    auto b = block();
    b.bytes_sent = sent;
    c.harvest(3, b);
    moqx_mvfstr_conn_shared shared{};
    shared.srtt_us = 5'000;
    shared.cwnd_bytes = 10'000;
    c.sampleConnection(shared);
    if (calls.size() == 3) {
      evb.terminateLoopSoon();
    }
  });
  EXPECT_TRUE(calls.empty()) << "nothing runs before the first period";

  evb.runAfterDelay([&evb] { evb.terminateLoopSoon(); }, 5'000);
  evb.loopForever();
  ASSERT_EQ(calls.size(), 3) << "three periods within 5 s";
  EXPECT_GE(calls[0] - scheduled, kPeriod - kSlack);
  for (size_t i = 1; i < calls.size(); ++i) {
    EXPECT_GE(calls[i] - calls[i - 1], kPeriod - kSlack) << "harvest " << i;
  }
  {
    auto snap = collector->snapshot();
    EXPECT_EQ(snap.quicBytesWritten, 3'000);
    EXPECT_EQ(snap.quicRttSampleCount, 3);
    EXPECT_EQ(snap.mvfstr.workers, 1);
  }

  collector->removeWorker(3);
  EXPECT_EQ(calls.size(), 4) << "the removal's last harvest";
  EXPECT_EQ(collector->snapshot().quicBytesWritten, 4'000);

  evb.runAfterDelay([&evb] { evb.terminateLoopSoon(); }, 5 * kPeriod.count());
  evb.loopForever();
  EXPECT_EQ(calls.size(), 4) << "no harvest after the removal";
  auto snap = collector->snapshot();
  EXPECT_EQ(snap.quicBytesWritten, 4'000);
  EXPECT_EQ(snap.mvfstr.workers, 0);
}

// Harvests of one worker count every round: 50 rounds of its counter block and of 600 live
// connections' snapshots, more than a worker holds when 2,096 connections are spread over 4
// workers (524), give the block's last totals and one RTT sample per connection per round.
TEST_F(MvfstrStatsCollectorTest, HarvestOfAWorkerAndItsConnectionsCountsEveryRound) {
  constexpr size_t kConns = 600;
  constexpr size_t kRounds = 50;
  std::vector<moqx_mvfstr_conn_shared> conns(kConns);
  for (size_t i = 0; i < kConns; ++i) {
    conns[i].srtt_us = 1'000 + 97 * i;
    conns[i].bytes_in_flight = (i % 3) * 20'000;
    conns[i].cwnd_bytes = 40'000 + 1'000 * i;
  }
  auto b = block();
  b.txtime_enabled = 1;
  b.datagram_room_min = 1'405;
  for (size_t r = 0; r < kRounds; ++r) {
    b.bytes_sent += 1'000'000;
    b.packets_sent += 700;
    b.pumps += 1'000;
    b.write_ops += 15'000;
    b.pump_duration_hist[12] += 1'000;
    collector_->harvest(0, b);
    for (const auto& c : conns) {
      collector_->sampleConnection(c);
    }
  }
  auto snap = collector_->snapshot();
  EXPECT_EQ(snap.quicBytesWritten, kRounds * 1'000'000);
  EXPECT_EQ(snap.quicRttSampleCount, kRounds * kConns);
}

// mvfstr's gauges and histogram bounds as exported: workers counts the workers harvested and
// not removed; txtime_enabled is 1 only when every one of them runs kernel release; no
// datagram_room_min line before a connection reports a room; the pump-duration bucket of block
// bucket i is bounded by 2^(i+1) - 1 ns, and the histogram has no _sum line (the counter block
// carries no duration sum), which its HELP text says.
TEST_F(MvfstrStatsCollectorTest, MvfstrGaugesFollowTheLiveWorkers) {
  {
    const auto text = prometheusText(collector_->snapshot());
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_workers"), std::vector<uint64_t>{0});
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_txtime_enabled"), std::vector<uint64_t>{0});
    EXPECT_TRUE(seriesValues(text, "moqx_mvfstr_datagram_room_min").empty());
    EXPECT_EQ(seriesSum(text, "moqx_mvfstr_pumps_total"), 0);
  }

  auto on = block();
  on.txtime_enabled = 1;
  on.pumps = 5;
  on.pump_duration_hist[10] = 5;
  auto off = block();
  off.txtime_enabled = 0;
  off.datagram_room_min = 1'200;
  collector_->harvest(0, on);
  collector_->harvest(1, off);
  {
    const auto text = prometheusText(collector_->snapshot());
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_workers"), std::vector<uint64_t>{2});
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_txtime_enabled"), std::vector<uint64_t>{0});
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_datagram_room_min"), std::vector<uint64_t>{1'200});
    EXPECT_NE(
        text.find("moqx_mvfstr_pump_duration_nanoseconds_bucket{le=\"1023\"} 0\n"),
        std::string::npos
    );
    EXPECT_NE(
        text.find("moqx_mvfstr_pump_duration_nanoseconds_bucket{le=\"2047\"} 5\n"),
        std::string::npos
    );
    EXPECT_EQ(text.find("moqx_mvfstr_pump_duration_nanoseconds_sum"), std::string::npos);
    const std::string help = "# HELP moqx_mvfstr_pump_duration_nanoseconds ";
    const auto helpAt = text.find(help);
    ASSERT_NE(helpAt, std::string::npos);
    const auto helpLine = text.substr(helpAt, text.find('\n', helpAt) - helpAt);
    EXPECT_NE(helpLine.find("no _sum"), std::string::npos) << helpLine;
  }

  // The worker without kernel release goes away; its room stays the minimum seen.
  collector_->removeWorker(1);
  {
    const auto text = prometheusText(collector_->snapshot());
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_workers"), std::vector<uint64_t>{1});
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_txtime_enabled"), std::vector<uint64_t>{1});
    EXPECT_EQ(seriesValues(text, "moqx_mvfstr_datagram_room_min"), std::vector<uint64_t>{1'200});
  }
}

// --- The release hold's counters, the hand-off lateness and messages-per-call buckets, and the
// waiting peaks ---

// The release hold's block counters, exported as moqx_mvfstr_<name>_total like the others.
const std::vector<std::string> kHoldCounters = {
    "hold_flushes_age",
    "hold_flushes_stamp",
    "hold_stop_flushes",
    "hold_late",
    "hold_blocked",
    "hold_carried_flushes",
};

// Every counter series that shows send batching: the sendmmsg counts and the hold's.
std::vector<std::string> batchingCounterSeries() {
  std::vector<std::string> series{
      "moqx_mvfstr_sendmmsg_calls_total",
      "moqx_mvfstr_sendmmsg_messages_total",
  };
  for (const auto& name : kHoldCounters) {
    series.push_back("moqx_mvfstr_" + name + "_total");
  }
  return series;
}

// A block whose hold counters are `hold` (in kHoldCounters order) and whose sendmmsg counts,
// hand-off lateness and messages-per-call buckets are as given.
moqx_mvfstr_counters holdBlock(
    uint64_t calls,
    uint64_t messages,
    const std::array<uint64_t, 6>& hold,
    const std::array<uint64_t, MOQX_MVFSTR_TX_HIST_BUCKETS>& lateness,
    const std::array<uint64_t, MOQX_MVFSTR_TX_HIST_BUCKETS>& perCall
) {
  auto b = block();
  b.sendmmsg_calls = calls;
  b.sendmmsg_messages = messages;
  b.hold_flushes_age = hold[0];
  b.hold_flushes_stamp = hold[1];
  b.hold_stop_flushes = hold[2];
  b.hold_late = hold[3];
  b.hold_blocked = hold[4];
  b.hold_carried_flushes = hold[5];
  for (size_t i = 0; i < MOQX_MVFSTR_TX_HIST_BUCKETS; ++i) {
    b.release_lateness[i] = lateness[i];
    b.messages_per_call[i] = perCall[i];
  }
  return b;
}

// The sample line `name{le="le"} value` is in `text`.
bool hasBucket(
    const std::string& text,
    const std::string& name,
    const std::string& le,
    uint64_t v
) {
  return text.find(name + "_bucket{le=\"" + le + "\"} " + std::to_string(v) + "\n") !=
         std::string::npos;
}

// The release hold's counters are exported as moqx_mvfstr_<name>_total under their EndpointStats
// names, summed over workers and EventBases from what each harvest added, like the other counters.
// The hand-off lateness and messages-per-call buckets are histograms with mvfstr's bucket edges,
// cumulative, with a _count and no _sum (the block carries none):
// moqx_mvfstr_release_lateness_microseconds (le 0, 10, 25, 50, 100, 250, 1000, +Inf) and
// moqx_mvfstr_messages_per_call (le 1, 3, 7, 15, 31, 63, 127, +Inf). Every one of these series
// is monotonic: it never goes down from one snapshot to the next, when a worker is removed, or
// when a new worker's block starts again from zero under a removed worker's key.
TEST_F(MvfstrStatsCollectorTest, HoldCountersAndHandOffBucketsAreMonotonicMoqxMvfstrSeries) {
  folly::EventBase evb2;
  auto collector2 = MvfstrStatsCollector::create(registry_, &evb2);
  const std::string lateness = "moqx_mvfstr_release_lateness_microseconds";
  const std::string perCall = "moqx_mvfstr_messages_per_call";

  collector_->harvest(
      0,
      holdBlock(
          100,
          400,
          {10, 4, 20, 1, 0, 3},
          {5, 7, 3, 2, 1, 0, 0, 0},
          {50, 20, 10, 5, 0, 0, 0, 0}
      )
  );
  const auto first = prometheusText(collector_->snapshot());
  {
    const std::map<std::string, uint64_t> want = {
        {"hold_flushes_age", 10},
        {"hold_flushes_stamp", 4},
        {"hold_stop_flushes", 20},
        {"hold_late", 1},
        {"hold_blocked", 0},
        {"hold_carried_flushes", 3},
    };
    for (const auto& [name, value] : want) {
      const auto series = "moqx_mvfstr_" + name + "_total";
      EXPECT_EQ(seriesValues(first, series), std::vector<uint64_t>{value}) << series;
    }
    EXPECT_EQ(
        seriesValues(first, lateness + "_bucket"),
        (std::vector<uint64_t>{5, 12, 15, 17, 18, 18, 18, 18})
    );
    EXPECT_EQ(seriesValues(first, lateness + "_count"), std::vector<uint64_t>{18});
    EXPECT_EQ(
        seriesValues(first, perCall + "_bucket"),
        (std::vector<uint64_t>{50, 70, 80, 85, 85, 85, 85, 85})
    );
    EXPECT_EQ(seriesValues(first, perCall + "_count"), std::vector<uint64_t>{85});
    const std::vector<std::pair<std::string, uint64_t>> latenessEdges = {
        {"0", 5},
        {"10", 12},
        {"25", 15},
        {"50", 17},
        {"100", 18},
        {"250", 18},
        {"1000", 18},
        {"+Inf", 18},
    };
    for (const auto& [le, v] : latenessEdges) {
      EXPECT_TRUE(hasBucket(first, lateness, le, v)) << lateness << " le=" << le;
    }
    const std::vector<std::pair<std::string, uint64_t>> perCallEdges = {
        {"1", 50},
        {"3", 70},
        {"7", 80},
        {"15", 85},
        {"31", 85},
        {"63", 85},
        {"127", 85},
        {"+Inf", 85},
    };
    for (const auto& [le, v] : perCallEdges) {
      EXPECT_TRUE(hasBucket(first, perCall, le, v)) << perCall << " le=" << le;
    }
    EXPECT_EQ(first.find(lateness + "_sum"), std::string::npos);
    EXPECT_EQ(first.find(perCall + "_sum"), std::string::npos);
    EXPECT_NE(first.find("# TYPE " + lateness + " histogram\n"), std::string::npos);
    EXPECT_NE(first.find("# TYPE " + perCall + " histogram\n"), std::string::npos);
  }

  // Worker 0 again, and worker 7 on the other EventBase.
  collector_->harvest(
      0,
      holdBlock(
          150,
          700,
          {15, 6, 30, 2, 1, 5},
          {8, 9, 4, 2, 1, 1, 0, 1},
          {70, 25, 12, 6, 1, 0, 0, 0}
      )
  );
  collector2->harvest(
      7,
      holdBlock(40, 90, {2, 0, 4, 0, 0, 1}, {1, 1, 0, 0, 0, 0, 0, 0}, {3, 1, 0, 0, 0, 0, 0, 0})
  );
  auto combinedText = [&] {
    auto combined = collector_->snapshot();
    combined += collector2->snapshot();
    return prometheusText(combined);
  };
  const auto second = combinedText();
  {
    const std::map<std::string, uint64_t> want = {
        {"sendmmsg_calls", 150 + 40},
        {"sendmmsg_messages", 700 + 90},
        {"hold_flushes_age", 15 + 2},
        {"hold_flushes_stamp", 6 + 0},
        {"hold_stop_flushes", 30 + 4},
        {"hold_late", 2 + 0},
        {"hold_blocked", 1 + 0},
        {"hold_carried_flushes", 5 + 1},
    };
    for (const auto& [name, value] : want) {
      const auto series = "moqx_mvfstr_" + name + "_total";
      EXPECT_EQ(seriesSum(second, series), value) << series;
    }
    EXPECT_EQ(
        seriesValues(second, lateness + "_bucket"),
        (std::vector<uint64_t>{9, 19, 23, 25, 26, 27, 27, 28})
    );
    EXPECT_EQ(seriesValues(second, lateness + "_count"), std::vector<uint64_t>{28});
    EXPECT_EQ(
        seriesValues(second, perCall + "_bucket"),
        (std::vector<uint64_t>{73, 99, 111, 117, 118, 118, 118, 118})
    );
    EXPECT_EQ(seriesValues(second, perCall + "_count"), std::vector<uint64_t>{118});
  }

  // Worker 0 is freed; a new worker 0 starts its block from zero.
  collector_->removeWorker(0);
  const auto third = combinedText();
  collector_->harvest(
      0,
      holdBlock(3, 9, {1, 0, 1, 0, 0, 0}, {0, 1, 0, 0, 0, 0, 0, 0}, {1, 0, 1, 0, 0, 0, 0, 0})
  );
  const auto fourth = combinedText();
  EXPECT_EQ(seriesSum(fourth, "moqx_mvfstr_hold_flushes_age_total"), 17 + 1);
  EXPECT_EQ(seriesValues(fourth, lateness + "_count"), std::vector<uint64_t>{29});
  EXPECT_EQ(seriesValues(fourth, perCall + "_count"), std::vector<uint64_t>{120});

  auto series = batchingCounterSeries();
  series.push_back(lateness + "_bucket");
  series.push_back(lateness + "_count");
  series.push_back(perCall + "_bucket");
  series.push_back(perCall + "_count");
  const std::vector<std::string> texts = {first, second, third, fourth};
  for (const auto& name : series) {
    std::vector<uint64_t> previous;
    for (size_t t = 0; t < texts.size(); ++t) {
      const auto values = seriesValues(texts[t], name);
      ASSERT_FALSE(values.empty()) << name << " is exported in snapshot " << t;
      if (!previous.empty()) {
        ASSERT_EQ(values.size(), previous.size()) << name;
        for (size_t i = 0; i < values.size(); ++i) {
          EXPECT_GE(values[i], previous[i])
              << name << " sample " << i << " went down in snapshot " << t;
        }
      }
      previous = values;
    }
  }
}

// The waiting queue's peaks are gauges: moqx_mvfstr_waiting_peak_bytes,
// moqx_mvfstr_waiting_peak_datagrams and moqx_mvfstr_waiting_longest_microseconds, each the
// largest over the live workers (of every EventBase) of what their last harvested block holds,
// which is the peak of the window that harvest closed. A worker's next window replaces its last
// one, so the gauges are not a running maximum, and a removed worker no longer counts. With no
// worker each gauge is 0.
TEST_F(MvfstrStatsCollectorTest, WaitingPeaksAreTheLargestOfTheWorkersLatestWindows) {
  folly::EventBase evb2;
  auto collector2 = MvfstrStatsCollector::create(registry_, &evb2);
  const std::vector<std::string> gauges = {
      "moqx_mvfstr_waiting_peak_bytes",
      "moqx_mvfstr_waiting_peak_datagrams",
      "moqx_mvfstr_waiting_longest_microseconds",
  };
  auto peaksOf = [&](const std::string& text) {
    std::vector<std::vector<uint64_t>> out;
    for (const auto& g : gauges) {
      out.push_back(seriesValues(text, g));
    }
    return out;
  };
  using Peaks = std::vector<std::vector<uint64_t>>;
  auto peakBlock = [](uint64_t bytes, uint64_t datagrams, uint64_t longestUs) {
    auto b = block();
    b.waiting_peak_bytes = bytes;
    b.waiting_peak_datagrams = datagrams;
    b.waiting_longest_us = longestUs;
    return b;
  };

  EXPECT_EQ(peaksOf(prometheusText(collector_->snapshot())), (Peaks{{0}, {0}, {0}}));
  {
    const auto text = prometheusText(collector_->snapshot());
    for (const auto& g : gauges) {
      EXPECT_NE(text.find("# TYPE " + g + " gauge\n"), std::string::npos) << g;
    }
  }

  // Each field's largest over the workers, whichever worker holds it.
  collector_->harvest(0, peakBlock(36'000, 30, 1'500));
  collector_->harvest(1, peakBlock(12'000, 10, 4'000));
  EXPECT_EQ(peaksOf(prometheusText(collector_->snapshot())), (Peaks{{36'000}, {30}, {4'000}}));

  // Over EventBases too: the combined snapshot has one line per gauge, the largest, not a sum.
  collector2->harvest(7, peakBlock(50'000, 40, 900));
  {
    auto combined = collector_->snapshot();
    combined += collector2->snapshot();
    EXPECT_EQ(peaksOf(prometheusText(combined)), (Peaks{{50'000}, {40}, {4'000}}));
  }

  // The next window: nothing waited on worker 0, a little on worker 1.
  collector_->harvest(0, peakBlock(0, 0, 0));
  collector_->harvest(1, peakBlock(2'400, 2, 300));
  EXPECT_EQ(peaksOf(prometheusText(collector_->snapshot())), (Peaks{{2'400}, {2}, {300}}));

  collector_->removeWorker(1);
  EXPECT_EQ(peaksOf(prometheusText(collector_->snapshot())), (Peaks{{0}, {0}, {0}}));
}

// Each periodic harvest of a worker scheduled with a reset closes a window of waiting peaks: the
// collector calls the worker's reset right after that harvest, so the next harvest reads only what
// waited since. Here the worker's peaks rise with bursts in periods 1 and 3 and are kept until a
// reset, as mvfstr keeps them: the gauge reads each period's own peak (24,000 bytes, then 0, then
// 6,000), where without the resets it would still read period 1's.
TEST_F(MvfstrStatsCollectorTest, ScheduledHarvestResetsTheWaitingPeaksAfterEachPeriod) {
  constexpr std::chrono::milliseconds kPeriod{20};
  folly::EventBase evb;
  auto collector = MvfstrStatsCollector::create(registry_, &evb, kPeriod);

  // What the worker's endpoint holds: its peaks since the last reset.
  struct Peaks {
    uint64_t bytes{0};
    uint64_t datagrams{0};
    uint64_t longestUs{0};
  } held;
  // The burst that waits during each period, from period 1.
  const std::vector<Peaks> bursts = {{24'000, 20, 700}, {0, 0, 0}, {6'000, 5, 200}};
  size_t period = 0;
  std::string calls;
  std::vector<std::vector<uint64_t>> gauge;
  collector->scheduleHarvest(
      5,
      [&](MvfstrStatsCollector& c) {
        if (period < bursts.size()) {
          const auto& burst = bursts[period];
          held.bytes = std::max(held.bytes, burst.bytes);
          held.datagrams = std::max(held.datagrams, burst.datagrams);
          held.longestUs = std::max(held.longestUs, burst.longestUs);
        }
        ++period;
        calls += 'h';
        auto b = block();
        b.pumps = period;
        b.waiting_peak_bytes = held.bytes;
        b.waiting_peak_datagrams = held.datagrams;
        b.waiting_longest_us = held.longestUs;
        c.harvest(5, b);
        gauge.push_back(seriesValues(prometheusText(c.snapshot()), "moqx_mvfstr_waiting_peak_bytes")
        );
        if (period == bursts.size()) {
          evb.terminateLoopSoon();
        }
      },
      [&] {
        calls += 'r';
        held = Peaks{};
      }
  );

  evb.runAfterDelay([&evb] { evb.terminateLoopSoon(); }, 5'000);
  evb.loopForever();
  ASSERT_EQ(period, bursts.size()) << "three periods within 5 s";
  EXPECT_EQ(calls, "hrhrhr") << "a reset right after each periodic harvest";
  EXPECT_EQ(gauge, (std::vector<std::vector<uint64_t>>{{24'000}, {0}, {6'000}}))
      << "each period's own peak";
  EXPECT_EQ(seriesSum(prometheusText(collector->snapshot()), "moqx_mvfstr_pumps_total"), 3)
      << "the counters stay cumulative";
  collector->removeWorker(5);
}

} // namespace
} // namespace openmoq::moqx::stats
