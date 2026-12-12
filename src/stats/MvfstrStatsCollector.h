/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>

#include <folly/Executor.h>
#include <folly/Function.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/io/async/AsyncTimeout.h>
#include <folly/io/async/EventBase.h>

#include "moqx_mvfstr.h"
#include "stats/BoundedHistogram.h"
#include "stats/StatsRegistry.h"

namespace openmoq::moqx::stats {

/**
 * Transport statistics of the mvfstr workers on one IO EventBase, filling the same STATS_QUIC_*
 * fields as the other QUIC stacks' collectors, plus mvfstr's own counters, exported as
 * moqx_mvfstr_*.
 *
 * Bytes, packets and losses come from each worker's counter block, harvested once a second;
 * RTT, bytes in flight and congestion window samples from the live connections' snapshots read
 * at that harvest; connections, streams and resets from each pump's staged ops and events. The
 * waiting Initial queue's peaks are gauges over the window each worker's last harvest closed: the
 * worker resets them right after each periodic harvest.
 *
 * The relay server makes one per IO EventBase, schedules each worker's harvest (the worker's block
 * from moqx_mvfstr_worker_counters, then sampleConnection for each session still holding its
 * moqx_mvfstr_conn_shared), calls onPump right after every moqx_mvfstr_pump returns and hostFailed
 * when the EventBase's host fails, and removes each worker before freeing it.
 *
 * Threading: every method runs on the EventBase given at construction, outside pumps, and the
 * collector is destroyed there too (or after that EventBase's loop has ended).
 */
class MvfstrStatsCollector : public StatsCollectorBase {
public:
  static constexpr std::chrono::milliseconds kHarvestPeriod{1000};

  // Registers the collector with `registry`. Scheduled harvests run every `harvestPeriod`.
  static std::shared_ptr<MvfstrStatsCollector> create(
      std::shared_ptr<StatsRegistry> registry,
      folly::EventBase* evb,
      std::chrono::milliseconds harvestPeriod = kHarvestPeriod
  );

  ~MvfstrStatsCollector() override;

  // StatsCollectorBase
  StatsSnapshot snapshot() const override;
  folly::Executor* owningExecutor() const override;

  // One harvest of a worker's counter block. `worker` names the worker for this collector's
  // life (unique across the listeners of the EventBase). Counts what grew since that worker's
  // previous harvest; a worker's first harvest counts from zero. A block whose size is below
  // sizeof(moqx_mvfstr_counters) (a library older than this header) is not read.
  void harvest(uint64_t worker, const moqx_mvfstr_counters& counters);

  // Calls `fn` every harvest period until removeWorker(worker): it harvests the worker's block
  // and samples its live connections. Replaces any function scheduled for that worker. `fn` must
  // not throw, nor call scheduleHarvest or removeWorker.
  using HarvestFn = folly::Function<void(MvfstrStatsCollector&)>;
  void scheduleHarvest(uint64_t worker, HarvestFn fn);

  // As scheduleHarvest(worker, fn), and right after each periodic run of `fn` calls
  // `resetWaitingPeaks`, which starts the worker's next window of waiting peaks (the crate's
  // reset_waiting_peaks), so each harvest reads the peaks of the period it closes. It must not
  // throw, nor call into the collector.
  using ResetFn = folly::Function<void()>;
  void scheduleHarvest(uint64_t worker, HarvestFn fn, ResetFn resetWaitingPeaks);

  // The worker is going away: a harvest scheduled for it runs a last time, so its counts since
  // the last period are kept, and is dropped. What the worker counted stays counted. Call it
  // while the worker's block can still be read.
  void removeWorker(uint64_t worker);

  // One live connection's snapshot, read at a harvest: its smoothed RTT in whole milliseconds
  // (once the connection has one) and its bytes in flight when above 0, as mvfst samples them,
  // and its congestion window into moqx_mvfstr_cwnd_bytes. quicCwndHintBytesSample
  // stays empty, as on mvfst without resumption: there it is a resumption token's hint.
  void sampleConnection(const moqx_mvfstr_conn_shared& shared);

  // Connections, streams and stream resets, counted from one pump's staged ops, then its events,
  // as mvfst counts them: a connection from NEW_CONN until CONN_CLOSED (or, when it never saw
  // one, the RELEASE_CONN of a forced release); a stream from the peer's STREAM_OPENED or the
  // worker's OPEN until STREAM_CLOSED or its connection's close; a reset for each RESET op and
  // STREAM_RESET event. One difference from mvfst: mvfstr sends NEW_CONN at Connected, after the
  // handshake, while mvfst counts a connection at its first Initial, so a handshake that never
  // completes is not counted here.
  //
  // Call it right after moqx_mvfstr_pump returns, with the same `in` and `out`: in.ops points
  // into the staging batch, so it must run before the events are dispatched (which stages new
  // ops) and before that batch is cleared or reused.
  void onPump(const moqx_mvfstr_pump_in& in, const moqx_mvfstr_pump_out& out);

  // The EventBase's host failed (a pump returned -1): every connection of its workers has ended
  // without a CONN_CLOSED or RELEASE_CONN that a pump could show. Each connection still counted
  // as open closes here, with its open streams, as connectionClosed closes one; a connection is
  // never closed twice, since a closed one is no longer tracked.
  void hostFailed();

private:
  explicit MvfstrStatsCollector(folly::EventBase* evb, std::chrono::milliseconds harvestPeriod);

  // A connection as ops and events name it.
  struct ConnId {
    uint8_t worker;
    uint32_t index;
    uint32_t gen;
    bool operator==(const ConnId& o) const {
      return worker == o.worker && index == o.index && gen == o.gen;
    }
  };
  struct ConnIdHash {
    size_t operator()(const ConnId& id) const;
  };
  using StreamSet = folly::F14FastSet<uint64_t>;

  void streamOpened(const ConnId& id, uint64_t stream);
  void streamReset(const ConnId& id);
  void connectionClosed(const ConnId& id);
  void onHarvestTimer();

  folly::EventBase* evb_;
  std::chrono::milliseconds harvestPeriod_;

  // A scheduled harvest, and the reset of the worker's waiting peaks that follows each periodic
  // run of it (none when scheduled without one).
  struct Harvest {
    HarvestFn fn;
    ResetFn resetWaitingPeaks;
  };

  // Each live worker's block at its last harvest.
  folly::F14FastMap<uint64_t, moqx_mvfstr_counters> lastBlocks_;
  std::map<uint64_t, Harvest> harvests_;
  std::unique_ptr<folly::AsyncTimeout> harvestTimer_;

  // Open connections and their open streams.
  folly::F14FastMap<ConnId, StreamSet, ConnIdHash> conns_;

  // Counters and gauges — all writes on evb_, no sync needed.
#define DEFINE_FIELD(type, name) type name##_{0};
  STATS_QUIC_COUNTER_FIELDS(DEFINE_FIELD)
  STATS_QUIC_GAUGE_FIELDS(DEFINE_FIELD)
#undef DEFINE_FIELD

#define DEFINE_HISTOGRAM(name, bounds, unit) BoundedHistogram<bounds.size()> name##_{bounds};
  STATS_QUIC_HISTOGRAM_FIELDS(DEFINE_HISTOGRAM)
#undef DEFINE_HISTOGRAM

  // mvfstr's counters summed over harvests; workers, txtimeWorkers and the cwnd histogram are
  // filled at snapshot.
  MvfstrSnapshot mvfstr_;
  BoundedHistogram<kInflightBytesBuckets.size()> cwnd_{kInflightBytesBuckets};
};

} // namespace openmoq::moqx::stats
