/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <folly/coro/BlockingWait.h>
#include <folly/io/async/ScopedEventBaseThread.h>
#include <gtest/gtest.h>

#include "stats/QuicStatsCollector.h"
#include "stats/StatsRegistry.h"

namespace openmoq::moqx::stats {

TEST(QuicStatsCollectorTest, CountsPacketLossByCause) {
  auto registry = std::make_shared<StatsRegistry>();
  QuicStatsCollector::Factory factory(registry);
  folly::ScopedEventBaseThread worker;
  std::unique_ptr<quic::QuicTransportStatsCallback> callback;

  // Callbacks run on the worker's EventBase, as mvfst runs them.
  worker.getEventBase()->runInEventBaseThreadAndWait([&] {
    callback = factory.make();
    callback->onPacketReceived();
    callback->onPacketLoss();
    callback->onPacketLossByTimeout();
    callback->onPacketLoss();
    callback->onPacketLossByReorderingThreshold();
    callback->onPacketLoss();
    callback->onPacketLossByReorderingThreshold();
  });

  auto snap = folly::coro::blockingWait(registry->aggregateAsync());
  EXPECT_EQ(snap.quicPacketLoss, 3);
  EXPECT_EQ(snap.quicPacketLossByTimeout, 1);
  EXPECT_EQ(snap.quicPacketLossByReorder, 2);

  worker.getEventBase()->runInEventBaseThreadAndWait([&] { callback.reset(); });
}

} // namespace openmoq::moqx::stats
