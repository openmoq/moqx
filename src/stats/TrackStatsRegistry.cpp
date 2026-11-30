/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "stats/TrackStatsRegistry.h"
#include "util/ForEachExec.h"

#include <algorithm>

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Collect.h>
#include <folly/logging/xlog.h>

namespace openmoq::moqx::stats {

void TrackStatsRegistry::bindAll(const std::vector<folly::Executor*>& execs) {
  folly::coro::blockingWait(bindAllAsync(execs));
}

folly::coro::Task<void> TrackStatsRegistry::bindAllAsync(std::vector<folly::Executor*> execs) {
  XCHECK(collectors_.empty()) << "bindAllAsync must be called before any collectors are bound";
  std::vector<folly::Executor::KeepAlive<>> keepalives;
  keepalives.reserve(execs.size());
  for (auto* exec : execs) {
    XCHECK(exec) << "TrackStatsRegistry::bindAllAsync: null executor";
    keepalives.push_back(folly::getKeepAliveToken(exec));
  }
  auto bound = co_await openmoq::moqx::forEachExec<BoundCollector>(
      std::move(keepalives),
      std::move(execs),
      [this](folly::Executor* exec) { return bind(exec); }
  );
  // Appended here, after the barrier, so only this thread ever writes the list.
  collectors_.insert(collectors_.end(), bound.begin(), bound.end());
}

folly::coro::Task<TrackStatsRegistry::BoundCollector> TrackStatsRegistry::bind(folly::Executor* exec
) {
  XCHECK(!*tlCollector_) << "track stats already bound on this thread";
  auto collector = std::make_shared<TrackStatsCollector>();
  collector->bindToCurrentThread(exec);
  *tlCollector_ = collector;
  co_return {exec, collector};
}

folly::coro::Task<TrackCountersMap>
TrackStatsRegistry::aggregateAsync(std::vector<moxygen::FullTrackName> keys) const {
  auto snapshotOne = [](std::shared_ptr<TrackStatsCollector> collector,
                        const std::vector<moxygen::FullTrackName>& keys
                     ) -> folly::coro::Task<TrackCountersMap> {
    TrackCountersMap partial;
    for (const auto& ftn : keys) {
      if (auto stats = collector->get(ftn)) {
        partial[ftn] = stats->counters();
      }
    }
    co_return partial;
  };

  std::vector<folly::coro::TaskWithExecutor<TrackCountersMap>> tasks;
  tasks.reserve(collectors_.size());
  for (const auto& bound : collectors_) {
    tasks.push_back(folly::coro::co_withExecutor(bound.exec, snapshotOne(bound.collector, keys)));
  }

  auto results = co_await folly::coro::collectAllRange(std::move(tasks));
  TrackCountersMap combined;
  for (const auto& partial : results) {
    for (const auto& [ftn, counters] : partial) {
      combined[ftn] += counters;
    }
  }
  co_return combined;
}

} // namespace openmoq::moqx::stats
