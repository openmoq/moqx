/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <folly/io/async/EventBase.h>

#include "moqx_mvfstr.h"

namespace openmoq::moqx::mvfstr {

/**
 * The mvfstr host on one IO EventBase: the C++ half, over the crate's Rust host
 * (moqx_mvfstr_host_new).
 *
 * Each fd Rust registers through moqx_mvfstr_host_callbacks::register_fd gets one folly
 * EventHandler, registered READ|PERSIST once and never toggled; watch_writable arms one one-shot
 * WRITE handler, which sets the same bit, and does nothing while that handler is registered.
 * register_fd with fd -1 releases the handlers of that bit (Rust does it before it closes the fd).
 * The handlers set the fd's bit in the next pump's ready_mask and schedule the pump, a loop
 * callback that makes exactly one moqx_mvfstr_pump call: runInLoop(&pump, true) from a handler,
 * runInLoop(&pump, false) when a pump returns `more` or when folly cannot register a WRITE handler
 * (the fd's bit then reports the failure). A before-loop callback that re-arms itself counts the
 * EventBase's iterations for moqx_mvfstr_pump_in.evb_iteration; it is cancelled before the host
 * goes away. The host starts no threads. Make, use and destroy it on the EventBase's thread.
 *
 * The host also carries the batch of the next pump: every worker of the host appends its ops,
 * parts, payloads and inline bytes to batch() and calls requestPump(). The pump hands the batch to
 * Rust, empties it before it dispatches the returned events, so ops staged from that dispatch go to
 * the next pump, and routes each event to the pump client registered for its
 * moqx_mvfstr_event.worker.
 */
class MvfstrEvbHost {
public:
  explicit MvfstrEvbHost(folly::EventBase& evb);
  ~MvfstrEvbHost();

  MvfstrEvbHost(const MvfstrEvbHost&) = delete;
  MvfstrEvbHost& operator=(const MvfstrEvbHost&) = delete;

  // The crate's Rust host; null if moqx_mvfstr_host_new failed.
  moqx_mvfstr_host* rustHost() const;

  folly::EventBase& eventBase() const { return evb_; }

  // EventBase iterations started since the host was made: the evb_iteration of a pump run now.
  uint64_t iteration() const;

  // moqx_mvfstr_pump calls made.
  uint64_t pumpCount() const;

  // folly read-handler registrations made so far (one per fd Rust registered, never repeated).
  uint64_t readRegistrations() const;

  // One-shot WRITE handlers armed now.
  size_t writeHandlersArmed() const;

  // READ handlers registered now.
  size_t readHandlersRegistered() const;

  // A pump failed (moqx_mvfstr_pump returned -1: the crate panicked outside a task poll and dropped
  // its tasks; each worker's socket stays in its listener's reuseport group until the worker is
  // freed, and moqx_mvfstr_pump says which connections the failure loses). The host then logs once
  // at ERR, naming each pump client, drops its fd handlers, tells every pump client (hostFailed),
  // and calls the crate no more: later batches are discarded, their payload owners freed here.
  bool failed() const { return failed_; }

  // Schedules a pump as a handler does: in this loop iteration's loop callbacks if they have not
  // run yet or are running, else in the next.
  void schedulePump();

  // Runs a pump now, as a scheduled one would, and returns true. Inside a pump, or when the host
  // cannot pump (no Rust host, or failed), it does nothing and returns false. A scheduled pump
  // still runs.
  bool pumpNow();

  // The staging arrays of the next pump, shared by every worker of the host.
  struct Batch {
    std::vector<moqx_mvfstr_op> ops;
    std::vector<moqx_mvfstr_part> parts;
    std::vector<moqx_mvfstr_payload> payloads;
    std::vector<uint8_t> inlineBytes;
  };
  Batch& batch() { return batch_; }

  // Bumped each time a pump takes the batch: an index into the batch is valid while it is
  // unchanged.
  uint64_t batchEpoch() const { return batchEpoch_; }

  // Schedules a pump for staged ops, as schedulePump does, unless one is scheduled already.
  void requestPump();

  // A worker's half of the pump: the host calls dispatch for each event of the client's tag, in
  // order, then endDispatch once if the client got any; hostFailed once when a pump fails, after
  // which no event comes. name() names the client in the host's failure line.
  class PumpClient {
  public:
    virtual ~PumpClient() = default;
    virtual void
    dispatch(const moqx_mvfstr_event& event, const moqx_mvfstr_pump_out& out) noexcept = 0;
    virtual void endDispatch() noexcept = 0;
    virtual void hostFailed() noexcept = 0;
    virtual std::string name() const = 0;
  };

  // Routes the events of tag (moqx_mvfstr_worker_tag) to client from the next pump on.
  void addClient(uint8_t tag, PumpClient* client);

  // Sees every pump that returns 0, right after moqx_mvfstr_pump: in.ops still point into the
  // batch, and no event has been dispatched yet (MvfstrStatsCollector::onPump). When a pump
  // fails, hostFailed runs once instead, before the pump clients hear of it: every connection of
  // the host's workers has ended, and no pump follows.
  class PumpObserver {
  public:
    virtual ~PumpObserver() = default;
    virtual void
    onPump(const moqx_mvfstr_pump_in& in, const moqx_mvfstr_pump_out& out) noexcept = 0;
    virtual void hostFailed() noexcept = 0;
  };

  // Shows every later pump to observer, for the host's life; adding it again does nothing.
  void addPumpObserver(std::shared_ptr<PumpObserver> observer);

  // Stops routing tag's events, and retires the client's ops that no pump has taken: they get the
  // tag MOQX_MVFSTR_WORKER_NONE, which no worker applies, and the payload owners they reference are
  // freed here. Events of the tag that no client takes have their segments released.
  void removeClient(uint8_t tag);

private:
  class FdHandler;
  class WriteHandler;

  // A loop callback that calls a member of the host.
  class Hook : public folly::EventBase::LoopCallback {
  public:
    Hook(MvfstrEvbHost& host, void (MvfstrEvbHost::*fn)()) : host_(host), fn_(fn) {}
    void runLoopCallback() noexcept override { (host_.*fn_)(); }

  private:
    MvfstrEvbHost& host_;
    void (MvfstrEvbHost::*fn_)();
  };

  static constexpr size_t kBits = 64;

  static int registerFdCallback(void* cppHost, int fd, uint32_t bit);
  static void watchWritableCallback(void* cppHost, int fd);
  static void iobufReleaseCallback(void* owner);

  int registerFd(int fd, uint32_t bit);
  void watchWritable(int fd);
  void markReady(uint32_t bit);
  void countIteration();
  void pump();
  void dispatch(const moqx_mvfstr_pump_out& out);
  void fail();
  void clearBatch();
  void discardBatch();

  folly::EventBase& evb_;
  Hook counter_;
  Hook pump_;
  std::array<std::unique_ptr<FdHandler>, kBits> readers_;
  std::array<std::unique_ptr<WriteHandler>, kBits> writers_;
  uint64_t readyMask_{0};
  uint64_t iteration_{0};
  uint64_t pumps_{0};
  uint64_t readRegistrations_{0};
  Batch batch_;
  uint64_t batchEpoch_{0};
  // The client of each tag, and the pump count when it was added: a client added during a pump's
  // dispatch gets nothing of that pump.
  struct ClientSlot {
    PumpClient* client{nullptr};
    uint64_t since{0};
  };
  std::array<ClientSlot, 256> clients_{};
  std::vector<uint8_t> dispatched_;
  std::vector<std::shared_ptr<PumpObserver>> observers_;
  bool pumping_{false};
  bool failed_{false};
  moqx_mvfstr_host* rustHost_{nullptr};
};

} // namespace openmoq::moqx::mvfstr
