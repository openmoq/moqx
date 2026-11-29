/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "stats/MvfstrStatsCollector.h"

#include <algorithm>

#include <folly/hash/Hash.h>
#include <folly/logging/xlog.h>

namespace openmoq::moqx::stats {

static_assert(
    MOQX_MVFSTR_PUMP_HIST_BUCKETS == kMvfstrPumpDurationBuckets,
    "the snapshot's pump-duration buckets are the counter block's"
);
static_assert(
    MOQX_MVFSTR_TX_HIST_BUCKETS == kMvfstrTxHistBuckets,
    "the snapshot's hand-off lateness and messages-per-call buckets are the counter block's"
);

namespace {

// What a counter grew by since the last block; a counter below its last value belongs to a new
// block under the same worker key and counts in full.
uint64_t grew(uint64_t now, uint64_t before) {
  return now >= before ? now - before : now;
}

} // namespace

size_t MvfstrStatsCollector::ConnIdHash::operator()(const ConnId& id) const {
  return folly::hash::hash_combine(id.worker, id.index, id.gen);
}

/* static */
std::shared_ptr<MvfstrStatsCollector> MvfstrStatsCollector::create(
    std::shared_ptr<StatsRegistry> registry,
    folly::EventBase* evb,
    std::chrono::milliseconds harvestPeriod
) {
  auto collector =
      std::shared_ptr<MvfstrStatsCollector>(new MvfstrStatsCollector(evb, harvestPeriod));
  registry->registerCollector(collector);
  return collector;
}

MvfstrStatsCollector::MvfstrStatsCollector(
    folly::EventBase* evb,
    std::chrono::milliseconds harvestPeriod
)
    : evb_(evb), harvestPeriod_(harvestPeriod) {}

MvfstrStatsCollector::~MvfstrStatsCollector() = default;

void MvfstrStatsCollector::harvest(uint64_t worker, const moqx_mvfstr_counters& c) {
  if (c.size < sizeof(moqx_mvfstr_counters)) {
    XLOG_EVERY_MS(ERR, 60'000) << "MvfstrStatsCollector: worker " << worker << " counter block of "
                               << c.size << " bytes, want at least " << sizeof(moqx_mvfstr_counters)
                               << "; not read";
    return;
  }
  auto& last = lastBlocks_[worker];
  quicBytesWritten_ += grew(c.bytes_sent, last.bytes_sent);
  quicBytesRead_ += grew(c.bytes_received, last.bytes_received);
  quicPacketsSent_ += grew(c.packets_sent, last.packets_sent);
  quicPacketsReceived_ += grew(c.packets_received, last.packets_received);
  quicPacketLoss_ += grew(c.packets_lost, last.packets_lost);
#define ADD_FIELD(name, help) mvfstr_.name += grew(c.name, last.name);
  STATS_MVFSTR_COUNTER_FIELDS(ADD_FIELD)
#undef ADD_FIELD
  for (size_t i = 0; i < mvfstr_.pumpDuration.size(); ++i) {
    mvfstr_.pumpDuration[i] += grew(c.pump_duration_hist[i], last.pump_duration_hist[i]);
  }
  for (size_t i = 0; i < mvfstr_.releaseLateness.size(); ++i) {
    mvfstr_.releaseLateness[i] += grew(c.release_lateness[i], last.release_lateness[i]);
    mvfstr_.messagesPerCall[i] += grew(c.messages_per_call[i], last.messages_per_call[i]);
  }
  if (c.datagram_room_min > 0 &&
      (mvfstr_.datagramRoomMin == 0 || c.datagram_room_min < mvfstr_.datagramRoomMin)) {
    mvfstr_.datagramRoomMin = c.datagram_room_min;
  }
  last = c;
}

void MvfstrStatsCollector::scheduleHarvest(uint64_t worker, HarvestFn fn) {
  scheduleHarvest(worker, std::move(fn), nullptr);
}

void MvfstrStatsCollector::scheduleHarvest(
    uint64_t worker,
    HarvestFn fn,
    ResetFn resetWaitingPeaks
) {
  harvests_.insert_or_assign(worker, Harvest{std::move(fn), std::move(resetWaitingPeaks)});
  if (!harvestTimer_) {
    harvestTimer_ = folly::AsyncTimeout::make(*evb_, [this]() noexcept { onHarvestTimer(); });
  }
  if (!harvestTimer_->isScheduled()) {
    harvestTimer_->scheduleTimeout(harvestPeriod_);
  }
}

void MvfstrStatsCollector::removeWorker(uint64_t worker) {
  if (auto it = harvests_.find(worker); it != harvests_.end()) {
    auto fn = std::move(it->second.fn);
    harvests_.erase(it);
    fn(*this);
  }
  lastBlocks_.erase(worker);
  if (harvests_.empty() && harvestTimer_) {
    harvestTimer_->cancelTimeout();
  }
}

void MvfstrStatsCollector::onHarvestTimer() {
  for (auto& [worker, harvest] : harvests_) {
    harvest.fn(*this);
    if (harvest.resetWaitingPeaks) {
      harvest.resetWaitingPeaks();
    }
  }
  if (!harvests_.empty()) {
    harvestTimer_->scheduleTimeout(harvestPeriod_);
  }
}

void MvfstrStatsCollector::sampleConnection(const moqx_mvfstr_conn_shared& shared) {
  if (shared.srtt_us > 0) {
    quicRttSample_.addValue(shared.srtt_us / 1000);
  }
  if (shared.bytes_in_flight > 0) {
    quicInflightBytesSample_.addValue(shared.bytes_in_flight);
  }
  if (shared.cwnd_bytes > 0) {
    cwnd_.addValue(shared.cwnd_bytes);
  }
}

void MvfstrStatsCollector::streamOpened(const ConnId& id, uint64_t stream) {
  auto conn = conns_.find(id);
  if (conn != conns_.end() && conn->second.insert(stream).second) {
    ++quicStreamsCreated_;
    ++quicActiveStreams_;
  }
}

void MvfstrStatsCollector::streamReset(const ConnId& id) {
  if (conns_.contains(id)) {
    ++quicStreamsReset_;
  }
}

void MvfstrStatsCollector::connectionClosed(const ConnId& id) {
  auto conn = conns_.find(id);
  if (conn == conns_.end()) {
    return;
  }
  // The streams still open close with it, as mvfst's clearOpenStreams closes them.
  const auto open = conn->second.size();
  quicStreamsClosed_ += open;
  quicActiveStreams_ -= static_cast<int64_t>(open);
  ++quicConnectionsClosed_;
  --quicActiveConnections_;
  conns_.erase(conn);
}

void MvfstrStatsCollector::onPump(const moqx_mvfstr_pump_in& in, const moqx_mvfstr_pump_out& out) {
  for (size_t i = 0; i < in.n_ops; ++i) {
    const auto& op = in.ops[i];
    const ConnId id{op.worker, op.conn_index, op.conn_gen};
    switch (op.kind) {
    case MOQX_MVFSTR_OP_OPEN:
      streamOpened(id, op.stream);
      break;
    case MOQX_MVFSTR_OP_RESET:
      streamReset(id);
      break;
    case MOQX_MVFSTR_OP_RELEASE_CONN:
      // Only a forced release finds the connection open: it never saw CONN_CLOSED.
      connectionClosed(id);
      break;
    default:
      break;
    }
  }
  for (size_t i = 0; i < out.n_events; ++i) {
    const auto& ev = out.events[i];
    const ConnId id{ev.worker, ev.conn_index, ev.conn_gen};
    switch (ev.kind) {
    case MOQX_MVFSTR_EVENT_NEW_CONN:
      if (conns_.try_emplace(id).second) {
        ++quicConnectionsCreated_;
        ++quicActiveConnections_;
      }
      break;
    case MOQX_MVFSTR_EVENT_STREAM_OPENED:
      streamOpened(id, ev.stream);
      break;
    case MOQX_MVFSTR_EVENT_STREAM_RESET:
      streamReset(id);
      break;
    case MOQX_MVFSTR_EVENT_STREAM_CLOSED: {
      auto conn = conns_.find(id);
      if (conn != conns_.end() && conn->second.erase(ev.stream) > 0) {
        ++quicStreamsClosed_;
        --quicActiveStreams_;
      }
      break;
    }
    case MOQX_MVFSTR_EVENT_CONN_CLOSED:
      connectionClosed(id);
      break;
    default:
      break;
    }
  }
}

void MvfstrStatsCollector::hostFailed() {
  for (const auto& [id, streams] : conns_) {
    quicStreamsClosed_ += streams.size();
    quicActiveStreams_ -= static_cast<int64_t>(streams.size());
    ++quicConnectionsClosed_;
    --quicActiveConnections_;
  }
  conns_.clear();
}

StatsSnapshot MvfstrStatsCollector::snapshot() const {
  StatsSnapshot snap;

#define COPY_FIELD(type, name) snap.name = name##_;
  STATS_QUIC_COUNTER_FIELDS(COPY_FIELD)
  STATS_QUIC_GAUGE_FIELDS(COPY_FIELD)
#undef COPY_FIELD

#define COPY_HISTOGRAM(name, bounds, unit)                                                         \
  name##_.fillCumulative(snap.name##Buckets);                                                      \
  snap.name##Sum = name##_.sum;                                                                    \
  snap.name##Count = name##_.count;
  STATS_QUIC_HISTOGRAM_FIELDS(COPY_HISTOGRAM)
#undef COPY_HISTOGRAM

  snap.mvfstr = mvfstr_;
  snap.mvfstr.collectors = 1;
  cwnd_.fillCumulative(snap.mvfstr.cwndBuckets);
  snap.mvfstr.cwndSum = cwnd_.sum;
  snap.mvfstr.cwndCount = cwnd_.count;
  snap.mvfstr.workers = lastBlocks_.size();
  for (const auto& [worker, block] : lastBlocks_) {
    if (block.txtime_enabled != 0) {
      ++snap.mvfstr.txtimeWorkers;
    }
    snap.mvfstr.waitingPeakBytes = std::max(snap.mvfstr.waitingPeakBytes, block.waiting_peak_bytes);
    snap.mvfstr.waitingPeakDatagrams =
        std::max(snap.mvfstr.waitingPeakDatagrams, block.waiting_peak_datagrams);
    snap.mvfstr.waitingLongestUs = std::max(snap.mvfstr.waitingLongestUs, block.waiting_longest_us);
  }
  return snap;
}

folly::Executor* MvfstrStatsCollector::owningExecutor() const {
  return evb_;
}

} // namespace openmoq::moqx::stats
