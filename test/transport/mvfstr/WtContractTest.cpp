/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// The WebTransport contract, run against two backends: QuicWtSession on an mvfst loopback pair (the
// oracle) and MvfstrWtSession on mvfstr. The peer is always an mvfst client. Server stream IDs
// follow QUIC: uni 3, 7, 11; bidi 1, 5, 9.

#include <malloc.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <folly/CPortability.h>
#include <folly/CancellationToken.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <gtest/gtest.h>

#include "HostProbe.h"
#include "WtContractHarness.h"
#include "moqx_mvfstr.h"

// While a test holds a PoisonFreedMemory, operator delete overwrites each block with 0xA5 before
// freeing it. A later use of a freed WtStreamManager handle then follows a garbage pointer and
// crashes, where it would otherwise pass unnoticed in a build without ASan. The default operator
// new allocates with malloc; noinline keeps GCC from pairing an inlined free with that operator new
// (-Wmismatched-new-delete). An ASan build keeps its own operator delete, whose new it would
// otherwise report as freed by the wrong function, and its quarantine catches such a use itself.
namespace {
std::atomic<bool> gPoisonFreedMemory{false};
} // namespace

#ifndef FOLLY_SANITIZE_ADDRESS
namespace {
// size 0: the block's usable size.
void poisonThenFree(void* p, std::size_t size) noexcept {
  if (p != nullptr && gPoisonFreedMemory.load(std::memory_order_relaxed)) {
    std::memset(p, 0xA5, size != 0 ? size : malloc_usable_size(p));
    // The fill must survive: without this the compiler drops it as a dead store before free.
    asm volatile("" : : "r"(p) : "memory");
  }
  std::free(p);
}
} // namespace

[[gnu::noinline]] void operator delete(void* p) noexcept {
  poisonThenFree(p, 0);
}

[[gnu::noinline]] void operator delete(void* p, std::size_t size) noexcept {
  poisonThenFree(p, size);
}
#endif

namespace openmoq::moqx::mvfstr::test {
namespace {

class PoisonFreedMemory {
public:
  PoisonFreedMemory() { gPoisonFreedMemory = true; }
  ~PoisonFreedMemory() { gPoisonFreedMemory = false; }
  PoisonFreedMemory(const PoisonFreedMemory&) = delete;
  PoisonFreedMemory& operator=(const PoisonFreedMemory&) = delete;
};

// Flow-control sizes. QuicWtSession starts its WtStreamManager's peer windows at 65,535 bytes
// (kDefaultWtWrite) and only raises them from the QUIC socket, so the windows sit above that; and
// WtStreamManager reports BLOCKED, and holds awaitWritable, while 65,535 bytes or more are buffered
// above the committed offset (kMaxEgressBuf), so one write leaves 100,000 bytes past the window.
constexpr uint64_t kPeerWindow = 100000;
constexpr uint64_t kOverWindow = 200000;
constexpr uint64_t kRaisedWindow = 1000000;

WT::StreamWriteHandle* createUniOn(WT& wt) {
  auto h = wt.createUniStream();
  if (h.hasError()) {
    throw std::runtime_error("createUniStream refused");
  }
  return *h;
}

// The peer opens a bidi stream and sends `request`; returns the server's handles once the server
// app has read the request. With requestFin the request ends with FIN and the app reads it to the
// end, so the server's read half is finished.
WT::BidiStreamHandle requestFetch(
    Loop& loop,
    RecordingHandler& handler,
    Peer& peer,
    bool peerPaused,
    const std::string& request,
    bool requestFin = false
) {
  const size_t before = handler.bidi.size();
  const auto id = peer.openBidi(peerPaused);
  peer.write(id, request, requestFin);
  if (!loop.until([&] { return handler.bidi.size() > before; })) {
    throw std::runtime_error("no onNewBidiStream");
  }
  auto bh = handler.bidi.back();
  auto req = readToEnd(loop, bh.readHandle, requestFin ? SIZE_MAX : request.size());
  if (req.data != request || req.fin != requestFin) {
    throw std::runtime_error("request not read");
  }
  return bh;
}

// The test payload does not repeat at any shift up to 64 KiB, so a transport that moves part of a
// payload by a whole number of blocks fails the byte-order checks.
TEST(WtContractPattern, NoShiftUpTo64KiBRepeatsThePayload) {
  const std::string head = patternString(0, 64);
  for (uint64_t shift = 1; shift <= 64 * 1024; ++shift) {
    ASSERT_NE(patternString(shift, 64), head) << "the pattern repeats after " << shift << " bytes";
  }
}

class WtContractTest : public ::testing::TestWithParam<Backend>, public BackendFixture {
protected:
  void TearDown() override { teardown(); }

  void start(const ServerSettings& s = {}) { startServer(GetParam(), s); }
  bool isMvfstr() const { return GetParam() == Backend::Mvfstr; }
  WT& wt(size_t i = 0) { return server_->session(i); }
  RecordingHandler& handler(size_t i = 0) { return server_->handler(i); }
  uint64_t closeOps() {
    return isMvfstr() ? server_->worker()->stagedOps(MOQX_MVFSTR_OP_CLOSE) : 0;
  }

  WT::StreamWriteHandle* createUni() { return createUniOn(wt()); }

  WT::BidiStreamHandle
  fetchRequest(Peer& peer, bool peerPaused, const std::string& request, bool requestFin = false) {
    return requestFetch(loop_, handler(), peer, peerPaused, request, requestFin);
  }
};

// --- Byte events ---

TEST_P(WtContractTest, WriteThenAckGivesByteEventAtMvfstOffset) {
  start();
  auto& peer = connect();
  auto* w = createUni();
  ASSERT_EQ(w->getID(), 3u);

  ASSERT_TRUE(w->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() >= 1; }));
  EXPECT_EQ(events_.events[0], (ByteEvent{3, mvfstOffset(0, 100, false), Kind::Delivered}));
  EXPECT_EQ(events_.events[0].offset, 99u);

  ASSERT_TRUE(w->writeStreamData(pattern(100, 50), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() >= 2; }));
  // A data+FIN write reports the FIN as the byte at the final size.
  EXPECT_EQ(events_.events[1], (ByteEvent{3, 150, Kind::Delivered}));

  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).eof; }));
  EXPECT_EQ(peer.stream(3).data, patternString(0, 150));
  loop_.runFor(100ms);
  EXPECT_EQ(events_.size(), 2u) << "each callback write gets exactly one event";
}

TEST_P(WtContractTest, FinOnlyWrites) {
  start();
  auto& peer = connect();
  auto* w = createUni();
  ASSERT_TRUE(w->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() >= 1; }));
  ASSERT_TRUE(w->writeStreamData(nullptr, true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() >= 2; }));
  EXPECT_EQ(events_.events[1], (ByteEvent{3, 100, Kind::Delivered}))
      << "a FIN-only write reports at the final size";

  // A stream whose only write is FIN-only reports at offset 0.
  auto* w2 = createUni();
  ASSERT_EQ(w2->getID(), 7u);
  ASSERT_TRUE(w2->writeStreamData(nullptr, true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() >= 3; }));
  EXPECT_EQ(events_.events[2], (ByteEvent{7, 0, Kind::Delivered}));

  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).eof && peer.stream(7).eof; }));
  EXPECT_EQ(peer.stream(3).data, patternString(0, 100));
  EXPECT_TRUE(peer.stream(7).data.empty());
  loop_.runFor(100ms);
  EXPECT_EQ(events_.size(), 3u);
}

TEST_P(WtContractTest, AckCoalescingSeveralWrites) {
  start();
  connect();
  auto* w = createUni();
  // Five writes in one synchronous step leave in one flight, and one ACK covers them all.
  for (uint64_t i = 0; i < 5; ++i) {
    ASSERT_TRUE(w->writeStreamData(pattern(i * 10, 10), false, &events_).hasValue());
  }
  ASSERT_TRUE(loop_.until([&] { return events_.size() >= 5; }));
  loop_.runFor(100ms);
  ASSERT_EQ(events_.size(), 5u);
  for (uint64_t i = 0; i < 5; ++i) {
    EXPECT_EQ(events_.events[i], (ByteEvent{3, i * 10 + 9, Kind::Delivered})) << "write " << i;
  }
}

TEST_P(WtContractTest, ResetStreamCancelsEveryPendingCallbackSynchronously) {
  start();
  auto& peer = connect({.uniWindow = 1000});
  auto* w = createUni();
  ASSERT_TRUE(w->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(3, 99, Kind::Delivered) == 1; }));

  // w2 fits the peer's window and is handed over unacknowledged; w3 is mostly blocked by it.
  ASSERT_TRUE(w->writeStreamData(pattern(100, 100), false, &events_).hasValue());
  ASSERT_TRUE(w->writeStreamData(pattern(200, 2000), false, &events_).hasValue());
  ASSERT_EQ(events_.size(), 1u);
  ASSERT_TRUE(w->resetStream(11).hasValue());
  EXPECT_EQ(events_.count(3, 199, Kind::Canceled), 1u) << "before resetStream returns";
  EXPECT_EQ(events_.count(3, 2199, Kind::Canceled), 1u) << "before resetStream returns";
  EXPECT_EQ(events_.size(), 3u);

  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).resetCode.has_value(); }));
  EXPECT_EQ(*peer.stream(3).resetCode, 11u);
  loop_.runFor(200ms);
  EXPECT_EQ(events_.size(), 3u) << "no event after the cancellations";
}

// --- STOP_SENDING ---

TEST_P(WtContractTest, PeerStopSendingFiresCancelTokenWithCodeAndResetsIfAppDoesNot) {
  start();
  auto& peer = connect();
  auto* w = createUni();
  ASSERT_TRUE(w->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() == 1; }));

  bool fired = false;
  uint32_t code = 0;
  folly::CancellationCallback cb(w->getCancelToken(), [&] {
    fired = true;
    if (auto* ex = w->exception()) {
      code = ex->error;
    }
  });
  peer.stopSending(3, 7);
  ASSERT_TRUE(loop_.until([&] { return fired; }));
  EXPECT_EQ(code, 7u);

  // The app does nothing from the callback.
  if (isMvfstr()) {
    ASSERT_TRUE(loop_.until([&] { return peer.stream(3).resetCode.has_value(); }))
        << "mvfstr resets the stream when the app does not";
    EXPECT_EQ(*peer.stream(3).resetCode, 7u) << "RFC 9000 3.5: the reset copies the code";
  } else {
    // The oracle at this pin never resets on its own (WtStreamManager's WriteHandle::onStopSending
    // only sets the exception and cancels; mvfst leaves it to the app): recorded, not asserted.
    loop_.runFor(300ms);
    RecordProperty("oracle_auto_reset", peer.stream(3).resetCode.has_value() ? "yes" : "no");
  }
}

TEST_P(WtContractTest, PeerStopSendingAppResetsFromCancelCallback) {
  start();
  auto& peer = connect();
  auto* w = createUni();
  ASSERT_TRUE(w->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() == 1; }));

  uint32_t code = 0;
  bool resetOk = false;
  folly::CancellationCallback cb(w->getCancelToken(), [&] {
    code = w->exception() ? w->exception()->error : 0;
    resetOk = w->resetStream(9).hasValue();
  });
  const uint64_t resetsBefore = isMvfstr() ? server_->worker()->stagedOps(MOQX_MVFSTR_OP_RESET) : 0;
  peer.stopSending(3, 7);
  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).resetCode.has_value(); }));
  EXPECT_EQ(code, 7u);
  EXPECT_TRUE(resetOk) << "the app's reset from its cancel callback succeeds";
  if (isMvfstr()) {
    // mvfstr resets the send half with the peer's code when the STOP_SENDING arrives, before the
    // app sees it (mvfstr proto streams/guard.rs on_stop_sending), so the app's code cannot reach
    // the wire on mvfstr.
    EXPECT_EQ(*peer.stream(3).resetCode, 7u) << "mvfstr's reset, with the peer's code";
    EXPECT_EQ(server_->worker()->stagedOps(MOQX_MVFSTR_OP_RESET) - resetsBefore, 1u)
        << "the app's RESET op, not a second automatic one";
  } else {
    EXPECT_EQ(*peer.stream(3).resetCode, 9u) << "the app's reset, not a second automatic one";
  }
}

// STREAM_STOPPED: when the app does not reset, the worker stages the RESET itself, once, which
// closes the handle.
TEST_P(WtContractTest, PeerStopSendingWithoutAppResetStagesOneReset) {
  start();
  auto& peer = connect();
  auto* w = createUni();
  ASSERT_TRUE(w->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() == 1; }));
  auto token = w->getCancelToken(); // the handle may be gone once the stream is reset

  const uint64_t resetsBefore = isMvfstr() ? server_->worker()->stagedOps(MOQX_MVFSTR_OP_RESET) : 0;
  peer.stopSending(3, 7);
  ASSERT_TRUE(loop_.until([&] { return token.isCancellationRequested(); }));
  if (!isMvfstr()) {
    return; // the oracle leaves the reset to the app (PeerStopSendingFiresCancelToken...)
  }
  EXPECT_EQ(server_->worker()->stagedOps(MOQX_MVFSTR_OP_RESET) - resetsBefore, 1u)
      << "one RESET op, staged by the worker";
  EXPECT_TRUE(wt().writeStreamData(3, pattern(100, 10), false, nullptr).hasError())
      << "the reset closed the handle";
  loop_.runFor(100ms);
  EXPECT_EQ(server_->worker()->stagedOps(MOQX_MVFSTR_OP_RESET) - resetsBefore, 1u);
  EXPECT_EQ(events_.size(), 1u);
}

// --- Reads ---

TEST_P(WtContractTest, ReadFinInvalidatesHandle) {
  start();
  auto& peer = connect();
  const auto id = peer.openUni();
  peer.write(id, "hello", true);
  ASSERT_TRUE(loop_.until([&] { return handler().uni.size() == 1; }));
  auto* r = handler().uni[0];
  EXPECT_EQ(r->getID(), id);
  auto res = readToEnd(loop_, r);
  EXPECT_FALSE(res.timedOut);
  EXPECT_TRUE(res.fin);
  EXPECT_EQ(res.data, "hello");
  EXPECT_TRUE(wt().readStreamData(id).hasError()) << "the handle is gone after a read FIN";
}

TEST_P(WtContractTest, ReadExceptionInvalidatesHandle) {
  start();
  auto& peer = connect();
  const auto id = peer.openUni();
  peer.write(id, patternString(0, 50), false);
  ASSERT_TRUE(loop_.until([&] { return handler().uni.size() == 1; }));
  auto* r = handler().uni[0];
  auto first = readToEnd(loop_, r, 50);
  ASSERT_EQ(first.data, patternString(0, 50));

  auto fut = r->readStreamData();
  EXPECT_FALSE(fut.isReady());
  peer.reset(id, 9);
  ASSERT_TRUE(loop_.until([&] { return fut.isReady(); }));
  auto t = std::move(fut).getTry();
  ASSERT_TRUE(t.hasException());
  auto* ex = t.exception().get_exception<WT::Exception>();
  ASSERT_NE(ex, nullptr);
  EXPECT_EQ(ex->error, 9u);
  EXPECT_TRUE(wt().readStreamData(id).hasError()) << "the handle is gone after a read exception";
}

TEST_P(WtContractTest, ResetWithUnreadDataStillEndsTheRead) {
  start();
  auto& peer = connect();
  const auto id = peer.openUni();
  peer.write(id, patternString(0, 50), false);
  ASSERT_TRUE(loop_.until([&] { return handler().uni.size() == 1; }));
  auto* r = handler().uni[0];
  ASSERT_EQ(readToEnd(loop_, r, 50).data, patternString(0, 50));

  // Final size above what the app has read.
  peer.write(id, patternString(50, 50), false);
  peer.reset(id, 9);
  auto res = readToEnd(loop_, r);
  ASSERT_FALSE(res.timedOut) << "the read must not hang";
  ASSERT_TRUE(res.error);
  auto* ex = res.error.get_exception<WT::Exception>();
  ASSERT_NE(ex, nullptr);
  EXPECT_EQ(ex->error, 9u);
  EXPECT_TRUE(wt().readStreamData(id).hasError());
}

TEST_P(WtContractTest, OneOutstandingReadDeliversEveryByteInOrder) {
  start();
  auto& peer = connect();
  const auto id = peer.openUni();
  peer.write(id, patternString(0, 65536), false);
  ASSERT_TRUE(loop_.until([&] { return handler().uni.size() == 1; }));
  auto* r = handler().uni[0];
  auto res = readToEnd(loop_, r, 65536);
  ASSERT_EQ(res.data.size(), 65536u);

  // One read outstanding while the rest arrives in 14 writes and a FIN-only write.
  auto pending = r->readStreamData();
  EXPECT_FALSE(pending.isReady());
  for (uint64_t i = 0; i < 14; ++i) {
    peer.write(id, patternString(65536 + i * 10000, 10000), false);
  }
  peer.write(id, "", true);
  ASSERT_TRUE(loop_.until([&] { return pending.isReady(); }));
  auto t = std::move(pending).getTry();
  ASSERT_TRUE(t.hasValue());
  res.data += toString(t->data.get());
  if (!t->fin) {
    auto rest = readToEnd(loop_, r);
    ASSERT_FALSE(rest.timedOut);
    ASSERT_FALSE(rest.error);
    res.data += rest.data;
    EXPECT_TRUE(rest.fin);
  }
  EXPECT_EQ(res.data, patternString(0, 65536 + 140000));
}

// --- Stream-count credit (peer advertises 2 uni and 1 bidi) ---

TEST_P(WtContractTest, UniStreamCreditRefusesThenResolvesOnMaxStreams) {
  start();
  auto& peer = connect({.maxStreamsUni = 2, .maxStreamsBidi = 1});
  auto a = wt().createUniStream();
  ASSERT_TRUE(a.hasValue());
  EXPECT_EQ((*a)->getID(), 3u);
  auto b = wt().createUniStream();
  ASSERT_TRUE(b.hasValue());
  EXPECT_EQ((*b)->getID(), 7u);
  auto c = wt().createUniStream();
  ASSERT_TRUE(c.hasError());
  EXPECT_EQ(c.error(), WT::ErrorCode::STREAM_CREATION_ERROR);

  auto credit = wt().awaitUniStreamCredit();
  EXPECT_FALSE(credit.isReady()) << "not ready while creation refuses";
  loop_.runFor(100ms);
  EXPECT_FALSE(credit.isReady());
  EXPECT_TRUE(wt().createUniStream().hasError());

  // Finishing stream 3 lets the peer raise MAX_STREAMS.
  ASSERT_TRUE((*a)->writeStreamData(pattern(0, 10), true, nullptr).hasValue());
  ASSERT_TRUE(loop_.until([&] { return credit.isReady(); }));
  EXPECT_TRUE(std::move(credit).getTry().hasValue());
  auto d = wt().createUniStream();
  ASSERT_TRUE(d.hasValue()) << "creation succeeds once the wait resolves";
  EXPECT_EQ((*d)->getID(), 11u);
  EXPECT_TRUE(peer.stream(3).eof);
}

TEST_P(WtContractTest, BidiStreamCreditRefusesThenResolvesOnMaxStreams) {
  start();
  auto& peer = connect({.maxStreamsUni = 2, .maxStreamsBidi = 1});
  auto a = wt().createBidiStream();
  ASSERT_TRUE(a.hasValue());
  ASSERT_EQ(a->writeHandle->getID(), 1u);
  auto b = wt().createBidiStream();
  ASSERT_TRUE(b.hasError());
  EXPECT_EQ(b.error(), WT::ErrorCode::STREAM_CREATION_ERROR);
  auto credit = wt().awaitBidiStreamCredit();
  EXPECT_FALSE(credit.isReady());
  loop_.runFor(100ms);
  EXPECT_FALSE(credit.isReady());

  // Both directions of stream 1 finish.
  ASSERT_TRUE(a->writeHandle->writeStreamData(pattern(0, 10), true, nullptr).hasValue());
  ASSERT_TRUE(loop_.until([&] { return peer.stream(1).eof; }));
  peer.write(1, "", true);
  auto rest = readToEnd(loop_, a->readHandle);
  EXPECT_TRUE(rest.fin);
  ASSERT_TRUE(loop_.until([&] { return credit.isReady(); }));
  EXPECT_TRUE(std::move(credit).getTry().hasValue());
  auto c = wt().createBidiStream();
  ASSERT_TRUE(c.hasValue());
  EXPECT_EQ(c->writeHandle->getID(), 5u);
}

TEST_P(WtContractTest, StreamCreditRaisedBeforeTheWaitIsStillGranted) {
  start();
  auto& peer = connect({.maxStreamsUni = 2, .maxStreamsBidi = 1});
  auto a = wt().createUniStream();
  ASSERT_TRUE(a.hasValue());
  ASSERT_TRUE(wt().createUniStream().hasValue());
  ASSERT_TRUE(wt().createUniStream().hasError());

  // The raise arrives while no wait is armed.
  ASSERT_TRUE((*a)->writeStreamData(pattern(0, 10), true, nullptr).hasValue());
  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).eof; }));
  loop_.runFor(200ms);

  // The request as moxygen's UniStreamQueue makes it: create; if refused, wait, then create.
  int refused = 0;
  auto s = wt().createUniStream();
  if (s.hasError()) {
    ++refused;
    const uint64_t pumps = isMvfstr() ? server_->host()->pumpCount() : 0;
    auto credit = wt().awaitUniStreamCredit();
    if (credit.isReady()) {
      s = wt().createUniStream();
      ASSERT_TRUE(s.hasValue()) << "a ready wait while creation refuses";
    } else {
      if (isMvfstr()) {
        ASSERT_TRUE(loop_.until([&] { return server_->host()->pumpCount() > pumps; }));
        EXPECT_TRUE(credit.isReady()) << "the wait resolves in the next pump";
      }
      ASSERT_TRUE(loop_.until([&] { return credit.isReady(); }));
      s = wt().createUniStream();
    }
  }
  ASSERT_TRUE(s.hasValue()) << "the next request is granted";
  EXPECT_EQ((*s)->getID(), 11u);
  EXPECT_LE(refused, 1) << "at most one refused create";
}

// --- Per-stream credit (mvfstr's absolute stream send credit) ---

TEST_P(WtContractTest, FetchWriterBlocksAtPeerWindowAndResumesOnMaxStreamData) {
  start();
  auto& peer = connect({.bidiLocalWindow = kPeerWindow});
  auto bh = fetchRequest(peer, /*peerPaused=*/true, "fetch");
  auto* w = bh.writeHandle;
  const auto id = w->getID();

  auto r1 = w->writeStreamData(pattern(0, kOverWindow), false, &events_);
  ASSERT_TRUE(r1.hasValue());
  EXPECT_EQ(*r1, WT::FCState::BLOCKED) << "200,000 bytes against a 100,000-byte window";
  auto aw = w->awaitWritable();
  ASSERT_TRUE(aw.hasValue());
  auto writable = std::move(*aw);
  EXPECT_FALSE(writable.isReady());
  loop_.runFor(300ms);
  EXPECT_FALSE(writable.isReady()) << "the paused peer raises nothing";
  EXPECT_EQ(events_.size(), 0u);

  peer.resume(id);
  ASSERT_TRUE(loop_.until([&] { return writable.isReady(); })) << "resumes after MAX_STREAM_DATA";
  EXPECT_TRUE(writable.hasValue()) << "the wait completes with a value";
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, kOverWindow - 1, Kind::Delivered) == 1; })
  );
  ASSERT_TRUE(w->writeStreamData(pattern(kOverWindow, kOverWindow), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, 2 * kOverWindow, Kind::Delivered) == 1; })
  );
  ASSERT_TRUE(loop_.until([&] { return peer.stream(id).eof; }));
  EXPECT_EQ(peer.stream(id).data, patternString(0, 2 * kOverWindow));
  EXPECT_EQ(events_.size(), 2u);
}

TEST_P(WtContractTest, MaxStreamDataBeforeTheArmIsNotLost) {
  start();
  auto& peer = connect({.bidiLocalWindow = kPeerWindow});
  const size_t before = handler().bidi.size();
  const auto id = peer.openBidi(/*paused=*/true);
  peer.write(id, "fetch", false);
  // The raise follows the request, before the server writes anything.
  peer.setStreamWindow(id, kRaisedWindow);
  ASSERT_TRUE(loop_.until([&] { return handler().bidi.size() > before; }));
  auto bh = handler().bidi.back();
  ASSERT_EQ(readToEnd(loop_, bh.readHandle, 5).data, "fetch");
  ASSERT_TRUE(loop_.until([&] { return peer.flowControl(id).second >= kRaisedWindow; }))
      << "harness: the peer advertised its raised window";
  loop_.runFor(100ms);

  auto* w = bh.writeHandle;
  auto r1 = w->writeStreamData(pattern(0, kOverWindow), false, &events_);
  ASSERT_TRUE(r1.hasValue());
  if (*r1 == WT::FCState::BLOCKED) {
    auto aw = w->awaitWritable();
    ASSERT_TRUE(aw.hasValue());
    auto writable = std::move(*aw);
    ASSERT_TRUE(loop_.until([&] { return writable.isReady(); }))
        << "a raise that came before the arm must still unblock the writer";
    EXPECT_TRUE(writable.hasValue()) << "the wait completes with a value";
  }
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, kOverWindow - 1, Kind::Delivered) == 1; })
  );
  ASSERT_TRUE(w->writeStreamData(pattern(kOverWindow, kOverWindow), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, 2 * kOverWindow, Kind::Delivered) == 1; })
  );
  EXPECT_TRUE(peer.stream(id).data.empty()) << "the peer never read: the raise alone carried it";
}

TEST_P(WtContractTest, FetchWriterAtAZeroPeerWindowResumesOnMaxStreamData) {
  start();
  auto& peer = connect({.bidiLocalWindow = 0});
  auto bh = fetchRequest(peer, /*peerPaused=*/true, "fetch");
  auto* w = bh.writeHandle;
  const auto id = w->getID();

  auto r1 = w->writeStreamData(pattern(0, kOverWindow), false, &events_);
  ASSERT_TRUE(r1.hasValue());
  EXPECT_EQ(*r1, WT::FCState::BLOCKED);
  auto aw = w->awaitWritable();
  ASSERT_TRUE(aw.hasValue());
  auto writable = std::move(*aw);
  loop_.runFor(300ms);
  EXPECT_FALSE(writable.isReady()) << "a window of 0 lets nothing through";
  EXPECT_EQ(events_.size(), 0u);

  // The peer's first MAX_STREAM_DATA for the stream, with no read.
  peer.setStreamWindow(id, kRaisedWindow);
  ASSERT_TRUE(loop_.until([&] { return writable.isReady(); })) << "resumes after MAX_STREAM_DATA";
  EXPECT_TRUE(writable.hasValue()) << "the wait completes with a value";
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, kOverWindow - 1, Kind::Delivered) == 1; })
  );
  ASSERT_TRUE(w->writeStreamData(pattern(kOverWindow, 100), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, kOverWindow + 100, Kind::Delivered) == 1; }
  ));
  EXPECT_EQ(events_.size(), 2u);
}

// A FETCH answered with data and FIN while the peer's window is still 0, after the app read the
// request's FIN: the raise that lets the FIN out finishes the stream, which frees its handle, so
// the STREAM_CREDIT dispatch on mvfstr must not touch the handle after the raise.
TEST_P(WtContractTest, FetchAnsweredWithFinAtAZeroPeerWindowGoesOutOnOneRaise) {
  constexpr uint64_t kResponse = 3000;
  start();
  auto& peer = connect({.bidiLocalWindow = 0});
  auto bh = fetchRequest(peer, /*peerPaused=*/true, "fetch", /*requestFin=*/true);
  auto* w = bh.writeHandle;
  const auto id = w->getID(); // the handle is gone once its FIN is written
  PoisonFreedMemory poison;

  ASSERT_TRUE(w->writeStreamData(pattern(0, kResponse), true, &events_).hasValue());
  loop_.runFor(200ms);
  EXPECT_EQ(events_.size(), 0u) << "a window of 0 lets nothing through";

  peer.setStreamWindow(id, kRaisedWindow);
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, kResponse, Kind::Delivered) == 1; }))
      << "the raise lets the data and the FIN out";
  peer.resume(id);
  ASSERT_TRUE(loop_.until([&] { return peer.stream(id).eof; }));
  EXPECT_EQ(peer.stream(id).data, patternString(0, kResponse));
  EXPECT_EQ(events_.size(), 1u);

  auto* u = createUni();
  const auto uId = u->getID();
  ASSERT_TRUE(u->writeStreamData(pattern(0, 100), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(uId, 100, Kind::Delivered) == 1; }))
      << "the session still works";
}

// The same response over two raises: the first lets part of it out and the stream blocks again at
// that window, so on mvfstr the second STREAM_CREDIT is the one that lets the FIN out.
TEST_P(WtContractTest, FetchAnsweredWithFinAtAZeroPeerWindowGoesOutOverTwoRaises) {
  constexpr uint64_t kResponse = 3000;
  constexpr uint64_t kFirstRaise = 1000;
  start();
  auto& peer = connect({.bidiLocalWindow = 0});
  auto bh = fetchRequest(peer, /*peerPaused=*/true, "fetch", /*requestFin=*/true);
  auto* w = bh.writeHandle;
  const auto id = w->getID();
  PoisonFreedMemory poison;

  ASSERT_TRUE(w->writeStreamData(pattern(0, kResponse), true, &events_).hasValue());
  loop_.runFor(100ms);
  const uint64_t arms = isMvfstr() ? server_->worker()->stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT) : 0;

  peer.setStreamWindow(id, kFirstRaise);
  if (isMvfstr()) {
    ASSERT_TRUE(loop_.until([&] {
      return server_->worker()->stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT) == arms + 1;
    })) << "harness: the first raise came back and the stream armed again at it";
  }
  loop_.runFor(200ms);
  EXPECT_EQ(events_.size(), 0u) << "the FIN write still waits for credit";

  peer.setStreamWindow(id, kRaisedWindow);
  ASSERT_TRUE(loop_.until([&] { return events_.count(id, kResponse, Kind::Delivered) == 1; }))
      << "the second raise lets the rest and the FIN out";
  peer.resume(id);
  ASSERT_TRUE(loop_.until([&] { return peer.stream(id).eof; }));
  EXPECT_EQ(peer.stream(id).data, patternString(0, kResponse));
  EXPECT_EQ(events_.size(), 1u);
  if (isMvfstr()) {
    EXPECT_EQ(server_->worker()->stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT), arms + 1)
        << "the second raise covered the rest, so nothing was armed again";
  }

  auto* u = createUni();
  const auto uId = u->getID();
  ASSERT_TRUE(u->writeStreamData(pattern(0, 100), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(uId, 100, Kind::Delivered) == 1; }))
      << "the session still works";
}

TEST_P(WtContractTest, StreamCreditAfterResetIsIgnoredUni) {
  start();
  auto& peer = connect({.uniWindow = kPeerWindow, .readIncoming = false});
  auto* w = createUni();
  auto r1 = w->writeStreamData(pattern(0, kOverWindow), false, &events_);
  ASSERT_TRUE(r1.hasValue());
  EXPECT_EQ(*r1, WT::FCState::BLOCKED);
  loop_.runFor(100ms);
  ASSERT_EQ(events_.size(), 0u);

  // The reset and the peer's raise in one step: the raise reaches the server after the reset.
  ASSERT_TRUE(w->resetStream(5).hasValue());
  EXPECT_EQ(events_.count(3, kOverWindow - 1, Kind::Canceled), 1u);
  peer.setStreamWindow(3, kRaisedWindow);
  peer.resume(3);
  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).resetCode.has_value(); }));
  EXPECT_EQ(*peer.stream(3).resetCode, 5u);
  loop_.runFor(300ms);
  EXPECT_EQ(events_.size(), 1u) << "nothing fires for the reset stream";

  auto* u = createUni();
  const auto uId = u->getID(); // the handle is gone once its FIN is written
  ASSERT_TRUE(u->writeStreamData(pattern(0, 100), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(uId, 100, Kind::Delivered) == 1; }))
      << "the session still works";
}

TEST_P(WtContractTest, StreamCreditAfterResetIsIgnoredFetch) {
  start();
  auto& peer = connect({.bidiLocalWindow = kPeerWindow});
  auto bh = fetchRequest(peer, /*peerPaused=*/true, "fetch");
  auto* w = bh.writeHandle;
  const auto id = w->getID();
  auto r1 = w->writeStreamData(pattern(0, kOverWindow), false, &events_);
  ASSERT_TRUE(r1.hasValue());
  EXPECT_EQ(*r1, WT::FCState::BLOCKED);
  loop_.runFor(100ms);
  ASSERT_EQ(events_.size(), 0u);

  ASSERT_TRUE(w->resetStream(5).hasValue());
  EXPECT_EQ(events_.count(id, kOverWindow - 1, Kind::Canceled), 1u);
  peer.setStreamWindow(id, kRaisedWindow);
  peer.resume(id);
  ASSERT_TRUE(loop_.until([&] { return peer.stream(id).resetCode.has_value(); }));
  EXPECT_EQ(*peer.stream(id).resetCode, 5u);
  loop_.runFor(300ms);
  EXPECT_EQ(events_.size(), 1u);

  // The read half is still open and the session still works.
  peer.write(id, "more", true);
  auto rest = readToEnd(loop_, bh.readHandle);
  EXPECT_EQ(rest.data, "more");
  EXPECT_TRUE(rest.fin);
  auto* u = createUni();
  const auto uId = u->getID();
  ASSERT_TRUE(u->writeStreamData(pattern(0, 100), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(uId, 100, Kind::Delivered) == 1; }));
}

// --- Receive flow control ---

TEST_P(WtContractTest, SlowReaderBackpressuresPeer) {
  constexpr uint64_t kWindow = 20000;
  constexpr size_t kTotal = 200000;
  start({.uniWindow = kWindow});
  auto& peer = connect();
  const auto id = peer.openUni();
  peer.write(id, patternString(0, kTotal), true);
  ASSERT_TRUE(loop_.until([&] { return handler().uni.size() == 1; }));
  loop_.runFor(300ms);
  EXPECT_EQ(peer.flowControl(id).first, kWindow) << "no credit while the app reads nothing";

  auto* r = handler().uni[0];
  std::string got;
  bool fin = false;
  while (!fin) {
    auto f = r->readStreamData();
    ASSERT_TRUE(loop_.until([&] { return f.isReady(); }));
    auto t = std::move(f).getTry();
    ASSERT_TRUE(t.hasValue());
    got += toString(t->data.get());
    fin = t->fin;
    EXPECT_LE(peer.flowControl(id).first, got.size() + kWindow)
        << "credit follows the app's reads (read " << got.size() << " bytes)";
  }
  EXPECT_EQ(got, patternString(0, kTotal));
}

// --- Session end ---

TEST_P(WtContractTest, CloseSessionEndsSessionOnceSynchronously) {
  start();
  auto& peer = connect({.uniWindow = kPeerWindow, .readIncoming = false});
  auto& h = handler();

  // A tracked write blocked by the peer's window (its callback is still buffered).
  auto* a = createUni();
  ASSERT_TRUE(a->writeStreamData(pattern(0, kOverWindow), false, &events_).hasValue());
  // A peer bidi with a read pending.
  auto bh = fetchRequest(peer, false, "req");
  auto pendingRead = bh.readHandle->readStreamData();
  ASSERT_FALSE(pendingRead.isReady());
  auto aToken = a->getCancelToken();
  auto bwToken = bh.writeHandle->getCancelToken();
  auto brToken = bh.readHandle->getCancelToken();
  loop_.runFor(50ms);
  // A tracked write handed over in this same step (the worker has staged it; the oracle has passed
  // it to the QUIC socket).
  auto* c = createUni();
  const auto cId = c->getID();
  ASSERT_TRUE(c->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  ASSERT_EQ(events_.size(), 0u);

  struct {
    bool called{false};
    bool handlesCancelled{false};
    bool readFailed{false};
    size_t canceledEvents{0};
    bool reentrantOk{false};
  } at;
  h.onEnd = [&](folly::Optional<uint32_t>) {
    at.called = true;
    at.handlesCancelled = aToken.isCancellationRequested() && bwToken.isCancellationRequested() &&
                          brToken.isCancellationRequested();
    at.readFailed = pendingRead.isReady() && pendingRead.hasException();
    at.canceledEvents = events_.count(Kind::Canceled);
    at.reentrantOk = wt().closeSession(43).hasValue();
  };
  const auto opsBefore = closeOps();
  auto res = wt().closeSession(42);
  EXPECT_TRUE(res.hasValue());
  EXPECT_TRUE(at.called) << "onSessionEnd runs before closeSession returns";
  EXPECT_EQ(h.sessionEnds, 1);
  EXPECT_EQ(h.endError, folly::Optional<uint32_t>(42));
  EXPECT_TRUE(at.handlesCancelled) << "handles are cancelled before onSessionEnd";
  EXPECT_TRUE(at.readFailed) << "the pending read has failed before onSessionEnd";
  EXPECT_TRUE(at.reentrantOk) << "a closeSession from inside onSessionEnd returns success";
  EXPECT_EQ(events_.count(3, kOverWindow - 1, Kind::Canceled), 1u)
      << "by the time closeSession returns";
  EXPECT_EQ(events_.count(cId, 99, Kind::Canceled), 1u) << "by the time closeSession returns";
  EXPECT_EQ(events_.count(Kind::Delivered), 0u);
  if (isMvfstr()) {
    EXPECT_EQ(at.canceledEvents, 2u)
        << "mvfstr cancels every pending byte event before the callback";
    EXPECT_EQ(closeOps() - opsBefore, 1u)
        << "one CLOSE; the re-entrant closeSession stages nothing";
  }

  // The peer close that follows calls nothing more.
  ASSERT_TRUE(loop_.until([&] { return peer.ended(); }));
  loop_.runFor(300ms);
  EXPECT_EQ(h.sessionEnds, 1);
  EXPECT_EQ(events_.size(), 2u);
  if (isMvfstr()) {
    EXPECT_EQ(closeOps() - opsBefore, 1u);
  }
}

TEST_P(WtContractTest, PeerCloseEndsSessionOnceWithCode) {
  start();
  auto& peer = connect();
  auto& h = handler();
  auto* a = createUni();
  ASSERT_TRUE(a->writeStreamData(pattern(0, 10), false, nullptr).hasValue());
  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).data.size() == 10; }));
  auto aToken = a->getCancelToken();

  bool handlesCancelled = false;
  bool reentrantOk = false;
  h.onEnd = [&](folly::Optional<uint32_t>) {
    handlesCancelled = aToken.isCancellationRequested();
    reentrantOk = wt().closeSession(5).hasValue();
  };
  const auto opsBefore = closeOps();
  peer.close(77);
  ASSERT_TRUE(loop_.until([&] { return h.sessionEnds >= 1; }));
  EXPECT_EQ(h.endError, folly::Optional<uint32_t>(77));
  EXPECT_TRUE(handlesCancelled);
  EXPECT_TRUE(reentrantOk);
  loop_.runFor(300ms);
  EXPECT_EQ(h.sessionEnds, 1);
  if (isMvfstr()) {
    EXPECT_EQ(closeOps() - opsBefore, 0u)
        << "a re-entrant closeSession after a peer close stages nothing";
  }
  EXPECT_TRUE(wt().closeSession(6).hasValue());
  EXPECT_EQ(h.sessionEnds, 1);
}

TEST_P(WtContractTest, PeerCloseWithoutErrorEndsSessionWithNoCode) {
  start();
  auto& peer = connect();
  auto& h = handler();
  auto* a = createUni();
  ASSERT_TRUE(a->writeStreamData(pattern(0, 10), false, nullptr).hasValue());
  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).data.size() == 10; }));

  peer.close(0);
  ASSERT_TRUE(loop_.until([&] { return h.sessionEnds >= 1; }));
  EXPECT_FALSE(h.endError.has_value())
      << "an application close with code 0 is no error (mvfst's APP_NO_ERROR)";
  loop_.runFor(100ms);
  EXPECT_EQ(h.sessionEnds, 1);
}

// --- Datagrams ---

TEST_P(WtContractTest, DatagramRoundTripAndOversizeRefusal) {
  start();
  auto& peer = connect();
  ASSERT_TRUE(wt().sendDatagram(folly::IOBuf::copyBuffer(patternString(0, 500))).hasValue());
  ASSERT_TRUE(loop_.until([&] { return peer.datagrams().size() == 1; }));
  EXPECT_EQ(peer.datagrams()[0], patternString(0, 500));

  ASSERT_TRUE(peer.sendDatagram(patternString(7, 500)));
  ASSERT_TRUE(loop_.until([&] { return handler().datagrams.size() == 1; }));
  EXPECT_EQ(handler().datagrams[0], patternString(7, 500));

  // Above the peer's max_datagram_frame_size (mvfst advertises 65,535) and any UDP payload.
  EXPECT_TRUE(wt().sendDatagram(folly::IOBuf::copyBuffer(std::string(70000, 'x'))).hasError());

  ASSERT_TRUE(wt().sendDatagram(folly::IOBuf::copyBuffer(patternString(1, 500))).hasValue());
  ASSERT_TRUE(loop_.until([&] { return peer.datagrams().size() == 2; }));
  EXPECT_EQ(peer.datagrams()[1], patternString(1, 500));
}

// --- Transport info ---

TEST_P(WtContractTest, TransportInfoAfterTrafficDrainAndShutdown) {
  start();
  auto& peer = connect();
  auto* a = createUni();
  ASSERT_TRUE(a->writeStreamData(pattern(0, 1000), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.size() == 1; }));
  auto session = server_->sessionPtr(0);
  EXPECT_GT(session->getTransportInfo().srtt.count(), 0);

  ASSERT_TRUE(session->closeSession(0).hasValue());
  ASSERT_TRUE(loop_.until([&] { return peer.ended(); }));
  ASSERT_TRUE(loop_.until([&] { return server_->drained(); }));
  EXPECT_GT(session->getTransportInfo().srtt.count(), 0) << "after drain";

  server_->shutdownAndFree();
  EXPECT_GT(session->getTransportInfo().srtt.count(), 0) << "after worker shutdown";
  EXPECT_TRUE(session->closeSession(1).hasValue());
}

TEST_P(WtContractTest, ForcedReleaseCancelsThenEndsOnceAndKeepsTransportInfo) {
  start();
  auto& peer = connect({.uniWindow = kPeerWindow, .readIncoming = false});
  auto& h = handler();
  auto session = server_->sessionPtr(0);

  auto* a = createUni();
  ASSERT_TRUE(a->writeStreamData(pattern(0, kOverWindow), false, &events_).hasValue());
  auto bh = fetchRequest(peer, false, "req");
  auto pendingRead = bh.readHandle->readStreamData();
  ASSERT_FALSE(pendingRead.isReady());
  ASSERT_GT(session->getTransportInfo().srtt.count(), 0);

  h.log = &log_;
  events_.log = &log_;
  folly::CancellationCallback aCb(a->getCancelToken(), [&] { log_.push_back("cancel 3"); });
  bool readFailedAtEnd = false;
  bool infoAtEnd = false;
  h.onEnd = [&](folly::Optional<uint32_t>) {
    readFailedAtEnd = pendingRead.isReady() && pendingRead.hasException();
    infoAtEnd = session->getTransportInfo().srtt.count() > 0;
  };

  // The peer never closes; the connection outlives the grace.
  server_->quiesce();
  loop_.runFor(300ms);
  EXPECT_EQ(h.sessionEnds, 0);
  auto* c = createUni();
  const auto cId = c->getID();
  ASSERT_TRUE(c->writeStreamData(pattern(0, 100), false, &events_).hasValue());
  server_->shutdownAndFree();

  EXPECT_EQ(h.sessionEnds, 1);
  EXPECT_FALSE(h.endError.has_value()) << "onSessionEnd with no code, as at mvfst server shutdown";
  EXPECT_TRUE(readFailedAtEnd);
  EXPECT_TRUE(infoAtEnd);
  EXPECT_EQ(events_.count(3, kOverWindow - 1, Kind::Canceled), 1u);
  EXPECT_EQ(events_.count(cId, 99, Kind::Canceled), 1u);
  EXPECT_EQ(events_.count(Kind::Delivered), 0u);
  const auto end = std::find(log_.begin(), log_.end(), "sessionEnd");
  ASSERT_NE(end, log_.end());
  auto before = [&](const std::string& entry) {
    return std::find(log_.begin(), end, entry) != end;
  };
  EXPECT_TRUE(before("cancel 3"));
  EXPECT_TRUE(before("canceled 3@" + std::to_string(kOverWindow - 1)));
  if (isMvfstr()) {
    EXPECT_TRUE(before("canceled " + std::to_string(cId) + "@99"))
        << "mvfstr cancels every pending byte event before the callback";
  }

  EXPECT_GT(session->getTransportInfo().srtt.count(), 0) << "from the copy after worker_free";
  EXPECT_TRUE(session->closeSession(1).hasValue());
  EXPECT_EQ(h.sessionEnds, 1);
}

// --- Checkpoints ---

TEST_P(WtContractTest, CheckpointWritesAreRefused) {
  start();
  connect();
  auto* a = createUni();
  EXPECT_TRUE(a->writeStreamData(pattern(0, 10), false, nullptr, true).hasError());
  EXPECT_TRUE(wt().writeStreamData(a->getID(), pattern(0, 10), false, nullptr, true).hasError());
  ASSERT_TRUE(a->writeStreamData(pattern(0, 10), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(3, 10, Kind::Delivered) == 1; }));
}

INSTANTIATE_TEST_SUITE_P(
    Backends,
    WtContractTest,
    ::testing::Values(Backend::Oracle, Backend::Mvfstr),
    backendName
);

// --- The byte-event FIFO ---

TEST(ByteEventFifo, HoldsAboutTwiceItsLiveEntriesOnAStreamThatAlwaysHasWritesOutstanding) {
  constexpr size_t kOutstanding = 3;
  detail::ByteEventFifo fifo;
  uint64_t next = 0;
  for (size_t i = 0; i < kOutstanding; ++i) {
    fifo.push({3, next++, nullptr});
  }
  size_t mostHeld = 0;
  for (int i = 0; i < 100000; ++i) {
    fifo.push({3, next++, nullptr});
    ASSERT_EQ(fifo.front().offset, next - 1 - kOutstanding) << "oldest first";
    fifo.pop();
    mostHeld = std::max(mostHeld, fifo.held());
  }
  EXPECT_EQ(fifo.size(), kOutstanding);
  EXPECT_LE(mostHeld, 2 * (kOutstanding + 1) + detail::ByteEventFifo::kCompactAt)
      << "entries already fired stay held";
}

TEST(ByteEventFifo, TakeFromMovesTheSuffixAfterFiredEntriesWereDropped) {
  detail::ByteEventFifo fifo;
  for (uint64_t k = 0; k < 40; ++k) {
    fifo.push({3, k, nullptr});
  }
  for (int i = 0; i < 30; ++i) {
    fifo.pop();
  }
  std::vector<detail::ByteEvent> out;
  fifo.takeFrom(35, out);
  ASSERT_EQ(out.size(), 5u);
  for (size_t i = 0; i < out.size(); ++i) {
    EXPECT_EQ(out[i].offset, 35 + i);
  }
  ASSERT_EQ(fifo.size(), 5u);
  for (uint64_t k = 30; k < 35; ++k) {
    ASSERT_EQ(fifo.front().offset, k);
    fifo.pop();
  }
  EXPECT_TRUE(fifo.empty());
}

// --- mvfstr only: dispatch and pump failure ---

// Counts the frees of the buffers it makes, so a test sees when the crate returns a payload owner.
struct FreeCounter {
  // An unshared buffer of len bytes: from inline_copy_threshold (256) up, a payload of its own,
  // whose owner is this buffer.
  std::unique_ptr<folly::IOBuf> buffer(size_t len) {
    auto* bytes = new uint8_t[len];
    const auto text = patternString(0, len);
    std::memcpy(bytes, text.data(), len);
    return folly::IOBuf::takeOwnership(
        bytes,
        len,
        len,
        [](void* buf, void* self) {
          delete[] static_cast<uint8_t*>(buf);
          ++static_cast<FreeCounter*>(self)->freed;
        },
        this
    );
  }
  int freed{0};
};

// Every folly log message at ERR or above while it lives, as its text.
class ErrCapture {
public:
  ErrCapture() : root_(folly::LoggerDB::get().getCategory("")) {
    savedLevel_ = root_->getLevel();
    savedHandlers_ = root_->getHandlers();
    if (savedLevel_ > folly::LogLevel::ERR) {
      root_->setLevel(folly::LogLevel::ERR);
    }
    root_->addHandler(handler_);
  }

  ~ErrCapture() {
    root_->replaceHandlers(savedHandlers_);
    root_->setLevel(savedLevel_);
  }

  ErrCapture(const ErrCapture&) = delete;
  ErrCapture& operator=(const ErrCapture&) = delete;

  // The captured messages whose text contains each of `parts`.
  std::vector<std::string> matching(const std::vector<std::string>& parts) const {
    std::vector<std::string> out;
    for (const auto& text : handler_->messages()) {
      bool all = true;
      for (const auto& part : parts) {
        all = all && text.find(part) != std::string::npos;
      }
      if (all) {
        out.push_back(text);
      }
    }
    return out;
  }

private:
  class Handler : public folly::LogHandler {
  public:
    void handleMessage(const folly::LogMessage& message, const folly::LogCategory*) override {
      if (message.getLevel() < folly::LogLevel::ERR) {
        return;
      }
      std::lock_guard<std::mutex> g(mu_);
      messages_.push_back(message.getMessage());
    }
    void flush() override {}
    folly::LogHandlerConfig getConfig() const override {
      return folly::LogHandlerConfig("mvfstr_wt_contract_test");
    }
    std::vector<std::string> messages() const {
      std::lock_guard<std::mutex> g(mu_);
      return messages_;
    }

  private:
    mutable std::mutex mu_;
    std::vector<std::string> messages_;
  };

  folly::LogCategory* root_;
  folly::LogLevel savedLevel_{folly::LogLevel::INFO};
  std::vector<std::shared_ptr<folly::LogHandler>> savedHandlers_;
  std::shared_ptr<Handler> handler_{std::make_shared<Handler>()};
};

class MvfstrOnlyTest : public ::testing::Test, public BackendFixture {
protected:
  void TearDown() override { teardown(); }

  void start() { startServer(Backend::Mvfstr); }
  WT& wt() { return server_->session(0); }
  RecordingHandler& handler() { return server_->handler(0); }
  MvfstrWorker& worker() { return *server_->worker(); }
  MvfstrEvbHost& host() { return *server_->host(); }
  moqx_mvfstr_conn_key connKey() {
    return std::dynamic_pointer_cast<MvfstrWtSession>(server_->sessionPtr(0))->key();
  }
  WT::StreamWriteHandle* createUni() { return createUniOn(wt()); }

  // A STREAM_CREDIT the next pump hands the session as if mvfstr had raised it.
  void injectCredit(uint64_t id, uint64_t limit) {
    const auto key = connKey();
    moqx_mvfstr_event credit{};
    credit.kind = MOQX_MVFSTR_EVENT_STREAM_CREDIT;
    credit.worker = worker().tag();
    credit.conn_index = key.index;
    credit.conn_gen = key.gen;
    credit.stream = id;
    credit.a = limit;
    moqx_mvfstr_probe_inject_event(host().rustHost(), &credit);
  }

  // A STREAM_DATA with no segment the next pump hands the session, with FIN when fin is set.
  void injectStreamData(uint64_t id, bool fin) {
    const auto key = connKey();
    moqx_mvfstr_event data{};
    data.kind = MOQX_MVFSTR_EVENT_STREAM_DATA;
    data.flags = fin ? MOQX_MVFSTR_EVENT_FLAG_FIN : 0;
    data.worker = worker().tag();
    data.conn_index = key.index;
    data.conn_gen = key.gen;
    data.stream = id;
    moqx_mvfstr_probe_inject_event(host().rustHost(), &data);
  }

  // A DATAGRAM the next pump hands the session as the crate emits one: its payload in a new
  // ingress segment with its own token.
  void injectDatagram(const std::string& payload) {
    const auto key = connKey();
    moqx_mvfstr_event datagram{};
    datagram.kind = MOQX_MVFSTR_EVENT_DATAGRAM;
    datagram.worker = worker().tag();
    datagram.conn_index = key.index;
    datagram.conn_gen = key.gen;
    moqx_mvfstr_probe_inject_segment_event(
        host().rustHost(),
        &datagram,
        reinterpret_cast<const uint8_t*>(payload.data()),
        payload.size()
    );
  }

  FreeCounter owners_; // declared after BackendFixture: outlives teardown()
};

// A nonblocking UDP socket bound to addr with SO_REUSEPORT, as the sharded server binds each socket
// of a listener (port 0 picks one); -1 on failure.
int bindReusePort(const folly::SocketAddress& addr) {
  const int fd = ::socket(addr.getFamily(), SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return -1;
  }
  const int on = 1;
  sockaddr_storage storage{};
  const socklen_t len = addr.getAddress(&storage);
  if (::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) != 0 ||
      ::bind(fd, reinterpret_cast<const sockaddr*>(&storage), len) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// The CPU time the calling thread has used.
std::chrono::nanoseconds threadCpuTime() {
  timespec ts{};
  ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
}

TEST_F(MvfstrOnlyTest, StreamCreditAfterResetReachesTheSessionAndIsIgnoredUni) {
  start();
  auto& peer = connect({.uniWindow = kPeerWindow, .readIncoming = false});
  auto* w = createUni();
  auto r1 = w->writeStreamData(pattern(0, kOverWindow), false, &events_);
  ASSERT_TRUE(r1.hasValue());
  EXPECT_EQ(*r1, WT::FCState::BLOCKED);
  loop_.runFor(100ms);
  ASSERT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT), 1u) << "harness: blocked and armed";

  ASSERT_TRUE(w->resetStream(5).hasValue());
  EXPECT_EQ(events_.count(3, kOverWindow - 1, Kind::Canceled), 1u);
  // The pump that takes the RESET hands back a credit raise, as if mvfstr had raised it before.
  const auto credits = worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT);
  const auto writes = worker().stagedOps(MOQX_MVFSTR_OP_WRITE);
  const auto arms = worker().stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT);
  injectCredit(3, kRaisedWindow);
  ASSERT_TRUE(loop_.until([&] {
    return worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT) == credits + 1;
  })) << "the session got the STREAM_CREDIT";
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_WRITE), writes) << "the reset stream writes nothing";
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT), arms);
  ASSERT_TRUE(loop_.until([&] { return peer.stream(3).resetCode.has_value(); }));
  EXPECT_EQ(*peer.stream(3).resetCode, 5u);
  EXPECT_EQ(events_.size(), 1u);

  auto* u = createUni();
  const auto uId = u->getID();
  ASSERT_TRUE(u->writeStreamData(pattern(0, 100), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(uId, 100, Kind::Delivered) == 1; }))
      << "the session still works";
}

TEST_F(MvfstrOnlyTest, StreamCreditAfterResetReachesTheSessionAndIsIgnoredFetch) {
  start();
  auto& peer = connect({.bidiLocalWindow = kPeerWindow});
  auto bh = requestFetch(loop_, handler(), peer, /*peerPaused=*/true, "fetch");
  auto* w = bh.writeHandle;
  const auto id = w->getID();
  auto r1 = w->writeStreamData(pattern(0, kOverWindow), false, &events_);
  ASSERT_TRUE(r1.hasValue());
  EXPECT_EQ(*r1, WT::FCState::BLOCKED);
  loop_.runFor(100ms);

  ASSERT_TRUE(w->resetStream(5).hasValue());
  const auto credits = worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT);
  const auto writes = worker().stagedOps(MOQX_MVFSTR_OP_WRITE);
  injectCredit(id, kRaisedWindow);
  ASSERT_TRUE(loop_.until([&] {
    return worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT) == credits + 1;
  })) << "the session got the STREAM_CREDIT";
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_WRITE), writes);
  EXPECT_EQ(events_.size(), 1u);

  // The read half is still open and the session still works.
  peer.write(id, "more", true);
  auto rest = readToEnd(loop_, bh.readHandle);
  EXPECT_EQ(rest.data, "more");
  EXPECT_TRUE(rest.fin);
}

// A server uni stream at a zero peer window with its data and FIN queued: the STREAM_CREDIT that
// lets the FIN out frees the handle inside the raise (a uni stream's read half is always closed),
// and the dispatch must not touch it afterwards.
TEST_F(
    MvfstrOnlyTest,
    StreamCreditThatLetsAQueuedFinOutOfAZeroWindowUniStreamTouchesNoFreedHandle
) {
  start();
  connect({.uniWindow = 0, .readIncoming = false});
  PoisonFreedMemory poison;
  auto* w = createUni();
  const auto id = w->getID(); // the handle is gone once its FIN is written
  ASSERT_TRUE(w->writeStreamData(pattern(0, 1000), true, &events_).hasValue());
  loop_.runFor(100ms);
  ASSERT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT), 1u) << "harness: armed at the window 0";
  const auto writes = worker().stagedOps(MOQX_MVFSTR_OP_WRITE);
  EXPECT_EQ(writes, 0u) << "a window of 0 lets nothing through";

  const auto credits = worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT);
  injectCredit(id, kRaisedWindow);
  host().requestPump();
  ASSERT_TRUE(loop_.until([&] {
    return worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT) == credits + 1;
  })) << "the session got the STREAM_CREDIT";
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_WRITE), writes + 1) << "the data and its FIN";
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_ARM_CREDIT), 1u) << "nothing armed again";
  EXPECT_EQ(events_.size(), 0u);

  // mvfstr never had the credit, so the write is still pending when the session closes.
  EXPECT_TRUE(wt().closeSession(0).hasValue());
  EXPECT_EQ(events_.count(id, 1000, Kind::Canceled), 1u);
  EXPECT_EQ(events_.size(), 1u);
}

TEST_F(MvfstrOnlyTest, APumpThatFailsClosesTheWorkerReturnsItsOwnersAndTheHostPumpsNoMore) {
  start();
  auto& peer = connect({.uniWindow = kPeerWindow, .readIncoming = false});
  auto& h = handler();
  auto session = server_->sessionPtr(0);

  // A tracked write blocked at the peer's window, and a pending read on a peer bidi.
  auto* a = createUni();
  ASSERT_TRUE(a->writeStreamData(pattern(0, kOverWindow), false, &events_).hasValue());
  auto aToken = a->getCancelToken();
  auto bh = requestFetch(loop_, h, peer, false, "req");
  auto pendingRead = bh.readHandle->readStreamData();
  ASSERT_FALSE(pendingRead.isReady());
  loop_.runFor(50ms);
  ASSERT_GT(session->getTransportInfo().srtt.count(), 0);

  // A tracked write whose payload the failing pump holds before any worker adopts it.
  auto* c = createUni();
  const auto cId = c->getID();
  ASSERT_TRUE(c->writeStreamData(owners_.buffer(1000), false, &events_).hasValue());
  const auto pumps = host().pumpCount();
  moqx_mvfstr_probe_panic_pump(host().rustHost(), MOQX_MVFSTR_PROBE_PANIC_BEFORE_STAGE);
  ASSERT_TRUE(loop_.until([&] { return host().pumpCount() > pumps; }));

  EXPECT_TRUE(host().failed());
  EXPECT_EQ(owners_.freed, 1) << "the failed pump returned the owner no worker adopted";
  EXPECT_EQ(h.sessionEnds, 1) << "the worker's session ended";
  EXPECT_EQ(h.endError, folly::Optional<uint32_t>(0)) << "as the oracle reports an internal error";
  EXPECT_TRUE(aToken.isCancellationRequested());
  EXPECT_TRUE(pendingRead.isReady() && pendingRead.hasException());
  EXPECT_EQ(events_.count(3, kOverWindow - 1, Kind::Canceled), 1u);
  EXPECT_EQ(events_.count(cId, 999, Kind::Canceled), 1u);
  EXPECT_EQ(events_.count(Kind::Delivered), 0u);
  EXPECT_EQ(worker().connectionCount(), 0u);
  EXPECT_GT(session->getTransportInfo().srtt.count(), 0) << "from the session's copy";
  EXPECT_EQ(host().readHandlersRegistered(), 0u) << "no handler left to keep the loop busy";

  // The peer keeps sending; the host pumps no more.
  const auto pumpsAfter = host().pumpCount();
  ASSERT_TRUE(peer.sendDatagram(patternString(0, 100)));
  peer.write(peer.openUni(), patternString(0, 5000), true);
  loop_.runFor(200ms);
  EXPECT_EQ(host().pumpCount(), pumpsAfter);
  EXPECT_TRUE(wt().closeSession(1).hasValue());
  EXPECT_EQ(h.sessionEnds, 1);

  // No worker starts on a failed host.
  try {
    MvfstrWorker::create(host(), moqx_mvfstr_worker_config{}, -1, nullptr, 0, 1, nullptr);
    ADD_FAILURE() << "a worker started on a failed host";
  } catch (const std::runtime_error& ex) {
    EXPECT_NE(std::string(ex.what()).find("has failed"), std::string::npos) << ex.what();
  }

  server_->shutdownAndFree();
  EXPECT_EQ(h.sessionEnds, 1);
  EXPECT_EQ(owners_.freed, 1);
}

// Two workers of one listener on two hosts with cid steering, as the sharded server runs a listener
// on two IO threads. When worker 0's host fails, worker 0's socket stays open and bound at its
// index of the listener's reuseport group until the worker is freed, so the group keeps its size
// and order: a socket that joins the group afterwards (here a probe bound to the same port, which
// would take index 1 of a group that had lost worker 0's socket) gets none of the datagrams that
// name worker 1, and worker 1's connection keeps working. The failed worker's payload owner still
// comes back with its dropped endpoint driver, the host logs the failure once with the listener
// and the worker, and the datagrams that queue at the socket nobody reads keep no loop busy.
TEST_F(MvfstrOnlyTest, APumpThatFailsKeepsTheWorkersSocketInItsListenersGroup) {
  start();
  auto* server = dynamic_cast<MvfstrServer*>(server_.get());
  ASSERT_NE(server, nullptr);
  moqx_mvfstr_worker_config cfg = server->config();
  cfg.steering = MOQX_MVFSTR_STEERING_CID;

  // Worker i's socket binds i-th into an empty group, as the sharded server binds them.
  std::array<int, 2> fds{bindReusePort(folly::SocketAddress("::1", 0)), -1};
  ASSERT_GE(fds[0], 0);
  folly::SocketAddress addr;
  addr.setFromLocalAddress(folly::NetworkSocket::fromFd(fds[0]));
  fds[1] = bindReusePort(addr);
  ASSERT_GE(fds[1], 0);
  struct stat bound{};
  ASSERT_EQ(::fstat(fds[0], &bound), 0);

  // Each outlives the next: the handlers the sessions, the sessions the hosts, the hosts the
  // workers.
  std::array<std::vector<std::unique_ptr<RecordingHandler>>, 2> handlers;
  std::array<std::vector<std::shared_ptr<MvfstrWtSession>>, 2> sessions;
  MvfstrEvbHost failing(evb_);
  MvfstrEvbHost healthy(evb_);
  const std::array<MvfstrEvbHost*, 2> hosts{&failing, &healthy};
  moqx_mvfstr_steering* steering = moqx_mvfstr_steering_new(2);
  ASSERT_NE(steering, nullptr);
  std::array<std::unique_ptr<MvfstrWorker>, 2> workers;
  for (uint32_t i = 0; i < 2; ++i) {
    workers[i] = MvfstrWorker::create(
        *hosts[i],
        cfg,
        fds[i],
        steering,
        i,
        2,
        [&, i](std::shared_ptr<MvfstrWtSession> session) {
          handlers[i].push_back(std::make_unique<RecordingHandler>());
          session->setHandler(handlers[i].back().get());
          sessions[i].push_back(std::move(session));
        }
    );
  }
  moqx_mvfstr_steering_free(steering);
  loop_.runFor(20ms); // both drivers join the steering group before the first connection

  // mvfstr's steering counter puts the first new connection on worker 0 and the second on worker 1.
  for (size_t want = 1; want <= 2; ++want) {
    peers_.push_back(std::make_unique<Peer>(evb_, addr, PeerOptions{}));
    auto& peer = *peers_.back();
    ASSERT_TRUE(loop_.until([&] {
      return (peer.ready() && sessions[0].size() + sessions[1].size() >= want) || peer.ended();
    }));
    ASSERT_TRUE(peer.ready()) << "harness: peer " << want - 1 << " connected";
  }
  ASSERT_EQ(sessions[0].size(), 1u) << "harness: one connection on each worker";
  ASSERT_EQ(sessions[1].size(), 1u) << "harness: one connection on each worker";
  ASSERT_TRUE(peers_[0]->sendDatagram("to worker 0"));
  ASSERT_TRUE(peers_[1]->sendDatagram("to worker 1"));
  ASSERT_TRUE(loop_.until([&] {
    return handlers[0][0]->datagrams.size() == 1 && handlers[1][0]->datagrams.size() == 1;
  })) << "harness: each worker's connection delivers";
  ASSERT_EQ(handlers[0][0]->datagrams[0], "to worker 0") << "harness: peer 0 is on worker 0";

  // Worker 0's host fails in a pump that adopted a payload of a tracked write.
  auto* write = createUniOn(*sessions[0][0]);
  const auto writeId = write->getID();
  ASSERT_TRUE(write->writeStreamData(owners_.buffer(1000), false, &events_).hasValue());
  ErrCapture capture;
  moqx_mvfstr_probe_panic_pump(failing.rustHost(), MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECT);
  ASSERT_TRUE(loop_.until([&] { return failing.failed(); }));
  EXPECT_FALSE(healthy.failed());
  EXPECT_EQ(owners_.freed, 1) << "the failed worker's payload owner came back";
  EXPECT_EQ(events_.count(writeId, 999, Kind::Canceled), 1u);
  EXPECT_EQ(handlers[0][0]->sessionEnds, 1);
  EXPECT_EQ(handlers[1][0]->sessionEnds, 0);
  EXPECT_EQ(failing.readHandlersRegistered(), 0u);
  const auto lines = capture.matching({"moqx_mvfstr_pump failed"});
  ASSERT_EQ(lines.size(), 1u) << "one ERR line for the host";
  EXPECT_NE(lines[0].find("listener " + addr.describe() + " worker 0 of 2"), std::string::npos)
      << lines[0];

  // The descriptor worker 0 took is still open, and is still its socket.
  struct stat kept{};
  EXPECT_EQ(::fstat(fds[0], &kept), 0) << "worker 0's socket was closed";
  EXPECT_EQ(kept.st_ino, bound.st_ino) << "fd " << fds[0] << " is not worker 0's socket";

  // A socket that joins the group now takes the index after worker 1's.
  const int probe = bindReusePort(addr);
  ASSERT_GE(probe, 0);
  peers_[1]->write(peers_[1]->openUni(), "after the failure", true);
  EXPECT_TRUE(loop_.until([&] { return handlers[1][0]->uni.size() == 1; }, 2s))
      << "worker 1 lost the datagrams that name it";
  char byte = 0;
  EXPECT_LT(::recv(probe, &byte, 1, MSG_DONTWAIT), 0) << "the probe got a datagram for worker 1";
  ::close(probe);

  // Datagrams that name worker 0 queue at its socket, which nothing reads or watches any more.
  ASSERT_TRUE(peers_[0]->sendDatagram("after the failure"));
  peers_[0]->write(peers_[0]->openUni(), patternString(0, 5000), true);
  loop_.runFor(50ms);
  int queued = 0;
  EXPECT_EQ(::ioctl(fds[0], FIONREAD, &queued), 0);
  EXPECT_GT(queued, 0) << "datagrams that name worker 0 still reach its socket";
  const auto pumps = failing.pumpCount();
  const auto cpu = threadCpuTime();
  loop_.runFor(300ms);
  const auto busy = std::chrono::duration_cast<std::chrono::milliseconds>(threadCpuTime() - cpu);
  EXPECT_LT(busy.count(), 150) << "the loop spun on worker 0's unread socket: " << busy.count()
                               << " ms of CPU in 300 ms";
  EXPECT_EQ(failing.pumpCount(), pumps);
}

// A pump that fails after collecting frees the tokens of the segments the host probe added to its
// output too: C++ never sees that output.
TEST_F(MvfstrOnlyTest, APumpThatFailsAfterCollectingFreesTheTokensOfInjectedSegments) {
  start();
  connect();
  loop_.runFor(50ms);
  const auto live = moqx_mvfstr_probe_live_tokens();
  injectDatagram("injected");
  moqx_mvfstr_probe_panic_pump(host().rustHost(), MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECT);
  host().requestPump();
  ASSERT_TRUE(loop_.until([&] { return host().failed(); }));
  EXPECT_EQ(moqx_mvfstr_probe_live_tokens(), live) << "the injected segment's token leaked";
  EXPECT_TRUE(handler().datagrams.empty());
}

// An empty DATAGRAM is a valid QUIC DATAGRAM: the session delivers it to the handler as an empty
// buffer, in order with the datagrams around it, and its segment's token is freed with that
// buffer. No mvfst peer can send one (mvfst refuses to write an empty datagram), so the host probe
// hands the pump one the way the crate emits it: a DATAGRAM event with a zero-length segment. Once
// the session is closed, a datagram of either size is discarded and its token freed.
TEST_F(MvfstrOnlyTest, AnEmptyReceivedDatagramIsDeliveredAsAnEmptyBuffer) {
  start();
  connect();
  auto& h = handler();
  const auto live = moqx_mvfstr_probe_live_tokens();
  const auto dispatched = worker().dispatchedEvents(MOQX_MVFSTR_EVENT_DATAGRAM);
  injectDatagram("before");
  injectDatagram("");
  injectDatagram("after");
  host().requestPump();
  ASSERT_TRUE(loop_.until([&] {
    return worker().dispatchedEvents(MOQX_MVFSTR_EVENT_DATAGRAM) == dispatched + 3;
  })) << "harness: the session got the three DATAGRAM events";
  loop_.runFor(20ms);
  EXPECT_EQ(h.datagrams, (std::vector<std::string>{"before", "", "after"}));
  EXPECT_EQ(h.nullDatagrams, 0) << "each datagram is a buffer, the empty one too";
  EXPECT_EQ(moqx_mvfstr_probe_live_tokens(), live)
      << "every segment's token is freed once the handler drops its buffer";

  const auto delivered = h.datagrams.size();
  EXPECT_TRUE(wt().closeSession(0).hasValue());
  injectDatagram("");
  injectDatagram("late");
  host().requestPump();
  loop_.runFor(100ms);
  EXPECT_EQ(h.datagrams.size(), delivered) << "nothing is delivered after the close";
  EXPECT_EQ(moqx_mvfstr_probe_live_tokens(), live) << "the discarded datagrams' tokens are freed";
}

// A worker that cannot start says why: the library's reason for refusing it reaches the
// exception. Here the socket is invalid, on a live host with valid settings.
TEST_F(MvfstrOnlyTest, AWorkerStartedWithAnInvalidSocketThrowsWithTheReason) {
  start();
  auto* server = dynamic_cast<MvfstrServer*>(server_.get());
  ASSERT_NE(server, nullptr);
  ASSERT_FALSE(host().failed());
  try {
    MvfstrWorker::create(host(), server->config(), -1, nullptr, 0, 1, nullptr);
    ADD_FAILURE() << "a worker started with socket -1";
  } catch (const std::runtime_error& ex) {
    const std::string what = ex.what();
    EXPECT_EQ(what.rfind("mvfstr listener: worker start failed: ", 0), 0u) << what;
    EXPECT_NE(what.find("no socket"), std::string::npos) << what;
  }
  EXPECT_FALSE(host().failed());
}

// The ERR line for stream data WtStreamManager refuses is rate-limited: two refusals within 60 s
// log one line. The harness cannot overflow a receive window itself (the session's
// WtStreamManager and mvfstr grant credit from one config by the same rule, at the same reads, and
// mvfstr enforces its window on the wire), so it reaches the same refusal with a STREAM_DATA
// carrying FIN for a peer bidi stream whose read half the app has already read to its FIN (the
// stream stays in the manager while its write half is open).
TEST_F(MvfstrOnlyTest, TwoRefusedStreamDataWithin60sLogOneErrLine) {
  start();
  auto& peer = connect();
  ErrCapture capture;
  std::vector<uint64_t> ids;
  for (int i = 0; i < 2; ++i) {
    auto bh =
        requestFetch(loop_, handler(), peer, /*peerPaused=*/false, "req", /*requestFin=*/true);
    const auto id = bh.writeHandle->getID();
    ids.push_back(id);
    const auto data = worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_DATA);
    injectStreamData(id, /*fin=*/true);
    host().requestPump();
    ASSERT_TRUE(loop_.until([&] {
      return worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_DATA) == data + 1;
    })) << "the session got the STREAM_DATA";
  }
  const auto lines = capture.matching({"stream ", "overflowed", "receive window"});
  ASSERT_EQ(lines.size(), 1u) << "refusals of streams " << ids[0] << " and " << ids[1]
                              << " within 60 s";
  EXPECT_EQ(
      lines[0],
      "mvfstr: stream " + std::to_string(ids[0]) + " overflowed its" + " receive window"
  );
}

TEST_F(MvfstrOnlyTest, APumpThatFailsAfterCollectingFreesTheIngressTokensItMade) {
  start();
  auto& peer = connect();
  loop_.runFor(50ms);
  const auto live = moqx_mvfstr_probe_live_tokens();
  moqx_mvfstr_probe_panic_pump(
      host().rustHost(),
      MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECTING_A_SEGMENT
  );
  const auto id = peer.openUni();
  peer.write(id, patternString(0, 5000), true);
  ASSERT_TRUE(peer.sendDatagram(patternString(1, 100)));
  ASSERT_TRUE(loop_.until([&] { return host().failed(); }));
  EXPECT_EQ(moqx_mvfstr_probe_live_tokens(), live)
      << "tokens the failed pump made and never handed to C++ are freed";
  EXPECT_EQ(handler().sessionEnds, 1);
}

// The worker adopted the payload and its connection holds it, so the failed pump returns it with
// the endpoint driver it drops, and nothing returns it again when the host goes.
TEST_F(MvfstrOnlyTest, APumpThatFailsAfterAdoptingAPayloadReturnsItsOwnerOnce) {
  start();
  connect();
  auto* c = createUni();
  const auto cId = c->getID(); // the handle goes with the session
  ASSERT_TRUE(c->writeStreamData(owners_.buffer(1000), false, &events_).hasValue());
  moqx_mvfstr_probe_panic_pump(host().rustHost(), MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECT);
  ASSERT_TRUE(loop_.until([&] { return host().failed(); }));
  EXPECT_EQ(owners_.freed, 1) << "returned with the endpoint driver the failed pump dropped";
  EXPECT_EQ(events_.count(cId, 999, Kind::Canceled), 1u);

  server_->shutdownAndFree();
  server_.reset();
  EXPECT_EQ(owners_.freed, 1) << "returned once";
}

// The ops of a freed worker that no pump has taken name a freed tag: removing the worker returns
// the owners of their payloads, once.
TEST_F(MvfstrOnlyTest, AWorkerFreedWithAWriteStillStagedReturnsItsPayloadOwnerOnce) {
  start();
  connect();
  auto* c = createUni();
  const auto cId = c->getID();
  ASSERT_TRUE(c->writeStreamData(owners_.buffer(1000), false, &events_).hasValue());
  ASSERT_EQ(owners_.freed, 0);

  // No loop turn: the write is still in the host's batch when the worker goes.
  server_->shutdownAndFree();
  EXPECT_EQ(owners_.freed, 1) << "the worker's removal returned the staged payload's owner";
  EXPECT_EQ(events_.count(cId, 999, Kind::Canceled), 1u);
  loop_.runFor(50ms);
  server_.reset();
  EXPECT_EQ(owners_.freed, 1) << "and nothing returned it again";
}

// A failed host takes no batch any more: a payload staged after the failure, here by one session's
// onSessionEnd writing on another session the failure has not closed yet, has its owner returned
// when the host discards the batch.
TEST_F(MvfstrOnlyTest, AFailedHostReturnsTheOwnerOfAPayloadStagedAfterTheFailure) {
  start();
  connect();
  connect();
  WT::StreamWriteHandle* uni[2] = {
      createUniOn(server_->session(0)),
      createUniOn(server_->session(1))
  };
  loop_.runFor(50ms);
  bool wrote = false;
  for (size_t i = 0; i < 2; ++i) {
    server_->handler(i).onEnd = [&, other = 1 - i](folly::Optional<uint32_t>) {
      if (!std::exchange(wrote, true)) {
        EXPECT_TRUE(uni[other]->writeStreamData(owners_.buffer(1000), false, &events_).hasValue());
      }
    };
  }
  moqx_mvfstr_probe_panic_pump(host().rustHost(), MOQX_MVFSTR_PROBE_PANIC_BEFORE_STAGE);
  host().requestPump();
  ASSERT_TRUE(loop_.until([&] { return host().failed(); }));
  EXPECT_TRUE(wrote) << "harness: one session's end wrote on the other";
  ASSERT_TRUE(loop_.until([&] { return owners_.freed == 1; }))
      << "the discarded batch returned the payload's owner";
  EXPECT_EQ(server_->handler(0).sessionEnds + server_->handler(1).sessionEnds, 2);

  server_->clearHooks();
  server_->shutdownAndFree();
  server_.reset();
  EXPECT_EQ(owners_.freed, 1) << "returned once";
}

// A NEW_CONN that names the key of a live session can only come from a broken invariant of the
// crate. The key's ops belong to the live session, so the worker stages nothing for it: a CLOSE or
// a RELEASE_CONN would end that session's connection and free the snapshot it reads.
TEST_F(MvfstrOnlyTest, ANewConnWithTheKeyOfALiveSessionLeavesThatSessionAlone) {
  start();
  auto& peer = connect();
  const auto key = connKey();
  moqx_mvfstr_conn_shared stray{};
  moqx_mvfstr_event duplicate{};
  duplicate.kind = MOQX_MVFSTR_EVENT_NEW_CONN;
  duplicate.worker = worker().tag();
  duplicate.conn_index = key.index;
  duplicate.conn_gen = key.gen;
  duplicate.a = reinterpret_cast<uintptr_t>(&stray);
  const auto closes = worker().stagedOps(MOQX_MVFSTR_OP_CLOSE);
  const auto releases = worker().stagedOps(MOQX_MVFSTR_OP_RELEASE_CONN);
  const auto credits = worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT);
  moqx_mvfstr_probe_inject_event(host().rustHost(), &duplicate);
  // A marker after it in the same pump: a STREAM_CREDIT for a stream the session does not have.
  injectCredit(1001, kRaisedWindow);
  host().requestPump();
  ASSERT_TRUE(loop_.until([&] {
    return worker().dispatchedEvents(MOQX_MVFSTR_EVENT_STREAM_CREDIT) == credits + 1;
  })) << "harness: the injected events were dispatched";
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_CLOSE), closes);
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_RELEASE_CONN), releases);
  EXPECT_EQ(server_->sessionCount(), 1u) << "no second session";
  EXPECT_EQ(worker().connectionCount(), 1u);

  auto* u = createUni();
  const auto uId = u->getID();
  ASSERT_TRUE(u->writeStreamData(pattern(0, 100), true, &events_).hasValue());
  ASSERT_TRUE(loop_.until([&] { return events_.count(uId, 100, Kind::Delivered) == 1; }))
      << "the live session still works";
  EXPECT_FALSE(peer.ended());
  EXPECT_EQ(handler().sessionEnds, 0);
}

// A NEW_CONN that reaches a shut-down worker is refused: the connection is closed and released at
// once, and no session is built.
TEST_F(MvfstrOnlyTest, ANewConnAfterShutdownIsClosedAndReleased) {
  start();
  connect();
  worker().shutdown();
  ASSERT_EQ(worker().connectionCount(), 0u);
  const auto closes = worker().stagedOps(MOQX_MVFSTR_OP_CLOSE);
  const auto releases = worker().stagedOps(MOQX_MVFSTR_OP_RELEASE_CONN);
  moqx_mvfstr_conn_shared stray{};
  moqx_mvfstr_event late{};
  late.kind = MOQX_MVFSTR_EVENT_NEW_CONN;
  late.worker = worker().tag();
  late.conn_index = 1000;
  late.conn_gen = 1;
  late.a = reinterpret_cast<uintptr_t>(&stray);
  moqx_mvfstr_probe_inject_event(host().rustHost(), &late);
  host().requestPump();
  ASSERT_TRUE(loop_.until([&] {
    return worker().stagedOps(MOQX_MVFSTR_OP_RELEASE_CONN) == releases + 1;
  })) << "the refused connection is released";
  EXPECT_EQ(worker().stagedOps(MOQX_MVFSTR_OP_CLOSE), closes + 1);
  EXPECT_EQ(worker().connectionCount(), 0u);
  EXPECT_EQ(server_->sessionCount(), 1u) << "no session for the refused connection";
}

// --- mvfstr only: the waiting peaks ---

// Initials that reach the worker together wait past the handshakes mvfstr admits per turn, so the
// worker's counter block shows the waiting queue's peaks. MvfstrWorker::resetWaitingPeaks, through
// the C ABI's moqx_mvfstr_worker_reset_waiting_peaks (the relay's collector calls it after each
// periodic harvest), zeroes them in the block at once, before any pump, and leaves the other
// counters alone; nothing raises them again while no Initial waits.
TEST_F(MvfstrOnlyTest, ResetWaitingPeaksZeroesTheBlocksPeaksAfterAnInitialBurst) {
  start();
  constexpr size_t kBurst = 24;
  // Each client writes its Initial in its constructor, so the whole burst is on the worker's socket
  // before the loop runs the worker's first read.
  for (size_t i = 0; i < kBurst; ++i) {
    peers_.push_back(std::make_unique<Peer>(evb_, server_->address(), PeerOptions{}));
  }
  ASSERT_TRUE(loop_.until([&] {
    return server_->sessionCount() >= kBurst &&
           std::all_of(peers_.begin(), peers_.end(), [](const auto& p) { return p->ready(); });
  })) << "the burst connects";
  const auto* block = worker().counters();
  ASSERT_NE(block, nullptr);
  ASSERT_GT(block->waiting_peak_datagrams, 0u) << "some of the burst waited";
  EXPECT_GT(block->waiting_longest_us, 0u);
  EXPECT_GE(block->waiting_peak_bytes, 1200 * block->waiting_peak_datagrams)
      << "each waiting datagram is charged at least 1,200 bytes";

  const auto pumps = block->pumps;
  const auto sent = block->packets_sent;
  const auto calls = block->sendmmsg_calls;
  worker().resetWaitingPeaks();
  EXPECT_EQ(block->waiting_peak_bytes, 0u);
  EXPECT_EQ(block->waiting_peak_datagrams, 0u);
  EXPECT_EQ(block->waiting_longest_us, 0u);
  EXPECT_EQ(block->pumps, pumps) << "the reset leaves the other counters alone";
  EXPECT_EQ(block->packets_sent, sent);
  EXPECT_EQ(block->sendmmsg_calls, calls);

  host().requestPump();
  ASSERT_TRUE(loop_.until([&] { return worker().counters()->pumps > pumps; }))
      << "harness: the worker pumps after the reset";
  loop_.runFor(20ms);
  EXPECT_EQ(worker().counters()->waiting_peak_datagrams, 0u) << "nothing has waited since";
  EXPECT_EQ(worker().counters()->waiting_peak_bytes, 0u);
}

} // namespace
} // namespace openmoq::moqx::mvfstr::test
