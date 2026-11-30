/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "stats/StatsRegistry.h"

#include "stats/EventBaseStatsCollector.h"

#include <algorithm>
#include <folly/Conv.h>
#include <folly/io/Cursor.h>
#include <folly/io/IOBuf.h>
#include <folly/io/IOBufQueue.h>

#include <folly/coro/Collect.h>
#include <folly/coro/Task.h>
#include <folly/logging/xlog.h>

namespace openmoq::moqx::stats {

MvfstrSnapshot& MvfstrSnapshot::operator+=(const MvfstrSnapshot& o) {
  collectors += o.collectors;
  workers += o.workers;
  txtimeWorkers += o.txtimeWorkers;
  if (o.datagramRoomMin > 0 && (datagramRoomMin == 0 || o.datagramRoomMin < datagramRoomMin)) {
    datagramRoomMin = o.datagramRoomMin;
  }
#define ADD_FIELD(name, help) name += o.name;
  STATS_MVFSTR_COUNTER_FIELDS(ADD_FIELD)
#undef ADD_FIELD
  for (size_t i = 0; i < pumpDuration.size(); ++i) {
    pumpDuration[i] += o.pumpDuration[i];
  }
  for (size_t i = 0; i < releaseLateness.size(); ++i) {
    releaseLateness[i] += o.releaseLateness[i];
    messagesPerCall[i] += o.messagesPerCall[i];
  }
  waitingPeakBytes = std::max(waitingPeakBytes, o.waitingPeakBytes);
  waitingPeakDatagrams = std::max(waitingPeakDatagrams, o.waitingPeakDatagrams);
  waitingLongestUs = std::max(waitingLongestUs, o.waitingLongestUs);
  for (size_t i = 0; i < cwndBuckets.size(); ++i) {
    cwndBuckets[i] += o.cwndBuckets[i];
  }
  cwndSum += o.cwndSum;
  cwndCount += o.cwndCount;
  return *this;
}

StatsSnapshot& StatsSnapshot::operator+=(const StatsSnapshot& o) {
#define ADD_FIELD(type, name) name += o.name;
  STATS_COUNTER_FIELDS(ADD_FIELD)
  STATS_GAUGE_FIELDS(ADD_FIELD)
#undef ADD_FIELD

#define ADD_HISTOGRAM(name, bounds, unit)                                                          \
  for (size_t i = 0; i < name##Buckets.size(); ++i) {                                              \
    name##Buckets[i] += o.name##Buckets[i];                                                        \
  }                                                                                                \
  name##Sum += o.name##Sum;                                                                        \
  name##Count += o.name##Count;
  STATS_HISTOGRAM_FIELDS(ADD_HISTOGRAM)
#undef ADD_HISTOGRAM

#define ADD_ERROR_ARRAY(name)                                                                      \
  for (size_t i = 0; i < kRequestErrorCodeCount; ++i) {                                            \
    name##ByCodes[i] += o.name##ByCodes[i];                                                        \
  }
  STATS_ERROR_COUNTER_FIELDS(ADD_ERROR_ARRAY)
#undef ADD_ERROR_ARRAY

#define ADD_RESET_ARRAY(name)                                                                      \
  for (size_t i = 0; i < kResetStreamErrorCodeCount; ++i) {                                        \
    name##ByResetCodes[i] += o.name##ByResetCodes[i];                                              \
  }
  STATS_RESET_COUNTER_FIELDS(ADD_RESET_ARRAY)
#undef ADD_RESET_ARRAY

  mvfstr += o.mvfstr;
  return *this;
}

// StatsSnapshot::formatPrometheus
//
// Prometheus exposition format v0.0.4:
//   https://prometheus.io/docs/instrumenting/exposition_formats/
//
// Counters  → _total suffix, TYPE counter
// Gauges    → no suffix,     TYPE gauge
// Histograms → _bucket{le=...}/_sum/_count, TYPE histogram

/* static */
std::unique_ptr<folly::IOBuf>
StatsSnapshot::formatPrometheus(const StatsSnapshot& snap, bool omitMetadata) {
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  folly::io::QueueAppender appender{&queue, 8192};

  auto app = [&appender](std::string_view s) {
    appender.push(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  };
  auto appNum = [&app](auto v) { app(folly::to<std::string>(v)); };
  auto meta = [&app, omitMetadata](std::string_view s) {
    if (!omitMetadata) {
      app(s);
    }
  };

  // --- Counters ---
#define EMIT_COUNTER(type, name)                                                                   \
  meta("# HELP moqx_" #name "_total\n"                                                             \
       "# TYPE moqx_" #name "_total counter\n");                                                   \
  app("moqx_" #name "_total ");                                                                    \
  appNum(snap.name);                                                                               \
  app("\n\n");
  STATS_COUNTER_FIELDS(EMIT_COUNTER)
#undef EMIT_COUNTER

  // --- Gauges ---
#define EMIT_GAUGE(type, name)                                                                     \
  meta("# HELP moqx_" #name "\n"                                                                   \
       "# TYPE moqx_" #name " gauge\n");                                                           \
  app("moqx_" #name " ");                                                                          \
  appNum(snap.name);                                                                               \
  app("\n\n");
  STATS_GAUGE_FIELDS(EMIT_GAUGE)
#undef EMIT_GAUGE

  // --- Histograms ---
#define EMIT_HISTOGRAM(name, bounds, unit)                                                         \
  meta("# HELP moqx_" #name "_" unit "\n"                                                          \
       "# TYPE moqx_" #name "_" unit " histogram\n");                                              \
  {                                                                                                \
    const auto& bvals = (bounds);                                                                  \
    const auto& bcounts = snap.name##Buckets;                                                      \
    for (size_t i = 0; i < bvals.size(); ++i) {                                                    \
      app("moqx_" #name "_" unit "_bucket{le=\"");                                                 \
      appNum(bvals[i]);                                                                            \
      app("\"} ");                                                                                 \
      appNum(bcounts[i]);                                                                          \
      app("\n");                                                                                   \
    }                                                                                              \
    app("moqx_" #name "_" unit "_bucket{le=\"+Inf\"} ");                                           \
    appNum(bcounts.back());                                                                        \
    app("\n");                                                                                     \
  }                                                                                                \
  app("moqx_" #name "_" unit "_sum ");                                                             \
  appNum(snap.name##Sum);                                                                          \
  app("\n"                                                                                         \
      "moqx_" #name "_" unit "_count ");                                                           \
  appNum(snap.name##Count);                                                                        \
  app("\n\n");
  STATS_HISTOGRAM_FIELDS(EMIT_HISTOGRAM)
#undef EMIT_HISTOGRAM

  // --- Per-RequestErrorCode breakdowns ---
  // Each field emits one labelled counter series:
  //   moqx_<name>_by_code_total{code="<label>"}
#define EMIT_ERROR_COUNTER(name)                                                                   \
  meta("# HELP moqx_" #name "_by_code_total"                                                       \
       " Error count broken down by RequestErrorCode\n"                                            \
       "# TYPE moqx_" #name "_by_code_total counter\n");                                           \
  for (size_t i = 0; i < kRequestErrorCodeCount; ++i) {                                            \
    app("moqx_" #name "_by_code_total{code=\"");                                                   \
    app(kRequestErrorCodeLabels[i]);                                                               \
    app("\"} ");                                                                                   \
    appNum(snap.name##ByCodes[i]);                                                                 \
    app("\n");                                                                                     \
  }                                                                                                \
  app("\n");
  STATS_ERROR_COUNTER_FIELDS(EMIT_ERROR_COUNTER)
#undef EMIT_ERROR_COUNTER

  // --- Per-ResetStreamErrorCode breakdowns ---
  // Each field emits one labelled counter series:
  //   moqx_<name>_total{code="<label>"}
#define EMIT_RESET_COUNTER(name)                                                                   \
  meta("# HELP moqx_" #name "_total"                                                               \
       " Subgroup resets broken down by ResetStreamErrorCode\n"                                    \
       "# TYPE moqx_" #name "_total counter\n");                                                   \
  for (size_t i = 0; i < kResetStreamErrorCodeCount; ++i) {                                        \
    app("moqx_" #name "_total{code=\"");                                                           \
    app(kResetStreamErrorCodeLabels[i]);                                                           \
    app("\"} ");                                                                                   \
    appNum(snap.name##ByResetCodes[i]);                                                            \
    app("\n");                                                                                     \
  }                                                                                                \
  app("\n");
  STATS_RESET_COUNTER_FIELDS(EMIT_RESET_COUNTER)
#undef EMIT_RESET_COUNTER

  // --- The mvfstr stack, only from a snapshot an mvfstr collector added to ---
  const auto& stack = snap.mvfstr;
  if (stack.collectors > 0) {
#define EMIT_MVFSTR_COUNTER(name, help)                                                            \
  meta("# HELP moqx_mvfstr_" #name "_total " help "\n"                                             \
       "# TYPE moqx_mvfstr_" #name "_total counter\n");                                            \
  app("moqx_mvfstr_" #name "_total ");                                                             \
  appNum(stack.name);                                                                              \
  app("\n\n");
    STATS_MVFSTR_COUNTER_FIELDS(EMIT_MVFSTR_COUNTER)
#undef EMIT_MVFSTR_COUNTER

    meta("# HELP moqx_mvfstr_workers mvfstr listener workers harvested\n"
         "# TYPE moqx_mvfstr_workers gauge\n");
    app("moqx_mvfstr_workers ");
    appNum(stack.workers);
    app("\n\n");
    meta("# HELP moqx_mvfstr_txtime_enabled 1 when every mvfstr listener worker runs kernel "
         "release\n"
         "# TYPE moqx_mvfstr_txtime_enabled gauge\n");
    app("moqx_mvfstr_txtime_enabled ");
    appNum(stack.workers > 0 && stack.txtimeWorkers == stack.workers ? 1 : 0);
    app("\n\n");
    // Before the first connection there is no room to report, and a 0 would read as the minimum.
    if (stack.datagramRoomMin > 0) {
      meta("# HELP moqx_mvfstr_datagram_room_min smallest DATAGRAM room of an mvfstr connection\n"
           "# TYPE moqx_mvfstr_datagram_room_min gauge\n");
      app("moqx_mvfstr_datagram_room_min ");
      appNum(stack.datagramRoomMin);
      app("\n\n");
    }

    meta("# HELP moqx_mvfstr_cwnd_bytes congestion window of each live mvfstr connection, sampled "
         "at each harvest\n"
         "# TYPE moqx_mvfstr_cwnd_bytes histogram\n");
    for (size_t i = 0; i < kInflightBytesBuckets.size(); ++i) {
      app("moqx_mvfstr_cwnd_bytes_bucket{le=\"");
      appNum(kInflightBytesBuckets[i]);
      app("\"} ");
      appNum(stack.cwndBuckets[i]);
      app("\n");
    }
    app("moqx_mvfstr_cwnd_bytes_bucket{le=\"+Inf\"} ");
    appNum(stack.cwndBuckets.back());
    app("\nmoqx_mvfstr_cwnd_bytes_sum ");
    appNum(stack.cwndSum);
    app("\nmoqx_mvfstr_cwnd_bytes_count ");
    appNum(stack.cwndCount);
    app("\n\n");

    // Bucket i holds the pumps of [2^i, 2^(i+1)) ns, so its inclusive bound is 2^(i+1) - 1 ns; the
    // last bucket is +Inf. The counter block carries no duration sum, so there is no _sum line.
    meta("# HELP moqx_mvfstr_pump_duration_nanoseconds mvfstr stack pump duration "
         "(buckets and count; no _sum, the mvfstr stack records no duration sum)\n"
         "# TYPE moqx_mvfstr_pump_duration_nanoseconds histogram\n");
    uint64_t pumps = 0;
    for (size_t i = 0; i + 1 < stack.pumpDuration.size(); ++i) {
      pumps += stack.pumpDuration[i];
      app("moqx_mvfstr_pump_duration_nanoseconds_bucket{le=\"");
      appNum((uint64_t{2} << i) - 1);
      app("\"} ");
      appNum(pumps);
      app("\n");
    }
    pumps += stack.pumpDuration.back();
    app("moqx_mvfstr_pump_duration_nanoseconds_bucket{le=\"+Inf\"} ");
    appNum(pumps);
    app("\nmoqx_mvfstr_pump_duration_nanoseconds_count ");
    appNum(pumps);
    app("\n\n");

    // mvfstr's transmit histograms, with its bucket edges; the counter block carries no sum of
    // either, so there is no _sum line.
    auto txHistogram = [&](std::string_view name,
                           std::string_view help,
                           const std::array<uint64_t, kMvfstrTxHistBuckets - 1>& edges,
                           const std::array<uint64_t, kMvfstrTxHistBuckets>& buckets) {
      meta(folly::to<std::string>("# HELP ", name, " ", help, "\n# TYPE ", name, " histogram\n"));
      uint64_t count = 0;
      for (size_t i = 0; i < edges.size(); ++i) {
        count += buckets[i];
        app(name);
        app("_bucket{le=\"");
        appNum(edges[i]);
        app("\"} ");
        appNum(count);
        app("\n");
      }
      count += buckets.back();
      app(name);
      app("_bucket{le=\"+Inf\"} ");
      appNum(count);
      app("\n");
      app(name);
      app("_count ");
      appNum(count);
      app("\n\n");
    };
    txHistogram(
        "moqx_mvfstr_release_lateness_microseconds",
        "mvfstr listener messages with a release time, by how late they reached the kernel "
        "(buckets and count; no _sum)",
        kMvfstrReleaseLatenessEdgesUs,
        stack.releaseLateness
    );
    txHistogram(
        "moqx_mvfstr_messages_per_call",
        "mvfstr listener sendmmsg calls by the messages the kernel accepted (buckets and count; "
        "no _sum)",
        kMvfstrMessagesPerCallEdges,
        stack.messagesPerCall
    );

    // The waiting queue's peaks: the largest over the live workers of the window each one's last
    // harvest closed.
    meta("# HELP moqx_mvfstr_waiting_peak_bytes most bytes the waiting Initial queue of an mvfstr "
         "listener worker held at once in its last window\n"
         "# TYPE moqx_mvfstr_waiting_peak_bytes gauge\n");
    app("moqx_mvfstr_waiting_peak_bytes ");
    appNum(stack.waitingPeakBytes);
    app("\n\n");
    meta("# HELP moqx_mvfstr_waiting_peak_datagrams most datagrams the waiting Initial queue of an "
         "mvfstr listener worker held at once in its last window\n"
         "# TYPE moqx_mvfstr_waiting_peak_datagrams gauge\n");
    app("moqx_mvfstr_waiting_peak_datagrams ");
    appNum(stack.waitingPeakDatagrams);
    app("\n\n");
    meta(
        "# HELP moqx_mvfstr_waiting_longest_microseconds longest wait of a datagram in the waiting "
        "Initial queue of an mvfstr listener worker in its last window\n"
        "# TYPE moqx_mvfstr_waiting_longest_microseconds gauge\n"
    );
    app("moqx_mvfstr_waiting_longest_microseconds ");
    appNum(stack.waitingLongestUs);
    app("\n\n");
  }

  return queue.move();
}

void StatsRegistry::registerEvbCollector(
    folly::EventBase* evb,
    std::shared_ptr<EventBaseStatsCollector> collector
) {
  registerCollector(collector);
  evb->runImmediatelyOrRunInEventBaseThread(
      [this, evb, weak = std::weak_ptr<EventBaseStatsCollector>(collector)]() mutable {
        evbCollectors_.emplace(*evb, std::move(weak));
      }
  );
}

std::weak_ptr<EventBaseStatsCollector> StatsRegistry::findEvbCollector(folly::EventBase* evb
) const {
  if (auto* ptr = evbCollectors_.get(*evb)) {
    return *ptr;
  }
  return {};
}

void StatsRegistry::registerCollector(std::shared_ptr<StatsCollectorBase> collector) {
  collectors_.emplace_back(collector);
  XLOG(DBG1) << "StatsRegistry: registered collector (total=" << collectors_.size() << ")";
}

folly::coro::Task<StatsSnapshot> StatsRegistry::aggregateAsync() {
  static auto snapshotTask = [](std::shared_ptr<StatsCollectorBase> c
                             ) -> folly::coro::Task<StatsSnapshot> { co_return c->snapshot(); };

  // Lock-free read: collectors_ is fully registered before admin serves, and never compacted.
  std::vector<std::shared_ptr<StatsCollectorBase>> live;
  live.reserve(collectors_.size());
  for (const auto& weak : collectors_) {
    if (auto s = weak.lock()) {
      live.push_back(std::move(s));
    }
  }

  std::vector<folly::coro::TaskWithExecutor<StatsSnapshot>> tasks;
  tasks.reserve(live.size());
  for (const auto& c : live) {
    auto* exec = c->owningExecutor();
    if (!exec) {
      continue; // executor not yet bound; skip until next poll
    }
    tasks.push_back(folly::coro::co_withExecutor(exec, snapshotTask(c)));
  }
  auto results = co_await folly::coro::collectAllRange(std::move(tasks));
  StatsSnapshot combined;
  for (auto& snap : results) {
    combined += snap;
  }
  co_return combined;
}

} // namespace openmoq::moqx::stats
