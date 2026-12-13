/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

// Test-only probes of the crate's EventBase host: rust/moqx-mvfstr/src/host/probe.rs, with their
// entries in src/ffi.rs, built under the cargo feature host-probe into the second archive that
// cmake/MvfstrRust.cmake makes when MOQX_BUILD_TESTS is on, which only test executables link. Each
// probe runs a small task on the host through the traits mvfstr's driver and Roxygen use
// (LocalHost, IoHost, Readiness). Unless an entry says otherwise, call it on the host's EventBase
// thread. A null host or probe gives a null probe, zero counts and no effect.

#include <cstddef>
#include <cstdint>

#include "moqx_mvfstr.h"

extern "C" {

typedef struct moqx_mvfstr_probe_storm moqx_mvfstr_probe_storm;
typedef struct moqx_mvfstr_probe_sleep moqx_mvfstr_probe_sleep;
typedef struct moqx_mvfstr_probe_yield moqx_mvfstr_probe_yield;
typedef struct moqx_mvfstr_probe_io moqx_mvfstr_probe_io;

typedef struct moqx_mvfstr_probe_storm_counts_info {
  uint64_t polls;     // polls of every task, spurious ones included
  uint64_t parked;    // tasks polled at least once, which stored their waker
  uint64_t ran;       // tasks that ran after their wake, each counted once
  uint64_t reran;     // polls of a task after it had completed
  uint64_t spurious;  // polls of a parked task that had not been woken
  uint64_t off_owner; // polls on a thread other than the host's owner thread
} moqx_mvfstr_probe_storm_counts_info;

typedef struct moqx_mvfstr_probe_yield_counts_info {
  uint64_t begun;              // rounds that started their yield_to_io
  uint64_t completed;          // rounds whose yield_to_io completed
  uint64_t without_epoll_pass; // completed rounds during which no epoll pass was marked
} moqx_mvfstr_probe_yield_counts_info;

typedef struct moqx_mvfstr_probe_io_counts_info {
  uint64_t read_sets;  // times the task found Read set (it clears it and waits for the next set)
  uint64_t write_sets; // times the task found Write set (likewise)
} moqx_mvfstr_probe_io_counts_info;

// Storm: `tasks` counting tasks. At its first poll a task stores its waker and stays pending; once
// woken through storm_wake it records one run at its next poll and completes. A task polled without
// having been woken stays pending.
moqx_mvfstr_probe_storm* moqx_mvfstr_probe_storm_new(const moqx_mvfstr_host* host, uint64_t tasks);
// Any thread. Wakes tasks [first, first + count) (each at most once over the storm's life) through
// their stored wakers; returns how many it woke.
uint64_t
moqx_mvfstr_probe_storm_wake(const moqx_mvfstr_probe_storm* storm, uint64_t first, uint64_t count);
// Any thread.
moqx_mvfstr_probe_storm_counts_info
moqx_mvfstr_probe_storm_counts(const moqx_mvfstr_probe_storm* storm);
void moqx_mvfstr_probe_storm_free(moqx_mvfstr_probe_storm* storm);

// Sleep series: one task arms `arms` sleeps in sequence, each sleep_until(now() + delay_ns) on the
// host's clock, and records each one's lateness in ns: CLOCK_MONOTONIC when the task resumed minus
// the deadline, negative when it resumed before the deadline.
moqx_mvfstr_probe_sleep*
moqx_mvfstr_probe_sleep_new(const moqx_mvfstr_host* host, uint64_t arms, uint64_t delay_ns);
uint64_t moqx_mvfstr_probe_sleep_done(const moqx_mvfstr_probe_sleep* sleep);
// Copies up to `capacity` lateness values (arming order) to `out`; returns how many it copied.
uint64_t moqx_mvfstr_probe_sleep_lateness(
    const moqx_mvfstr_probe_sleep* sleep,
    int64_t* out,
    uint64_t capacity
);
void moqx_mvfstr_probe_sleep_free(moqx_mvfstr_probe_sleep* sleep);

// Yield rounds: one task runs `rounds` rounds of yield_to_io; a round that completes with no
// yield_mark call since it began counts as without an epoll pass.
moqx_mvfstr_probe_yield* moqx_mvfstr_probe_yield_new(const moqx_mvfstr_host* host, uint32_t rounds);
// Records one epoll pass (the test calls it from its own handler on an fd it keeps readable).
void moqx_mvfstr_probe_yield_mark(const moqx_mvfstr_probe_yield* rounds);
moqx_mvfstr_probe_yield_counts_info
moqx_mvfstr_probe_yield_counts(const moqx_mvfstr_probe_yield* rounds);
void moqx_mvfstr_probe_yield_free(moqx_mvfstr_probe_yield* rounds);

// Io watch: registers `fd` with the host's IoHost (read interest) and spawns a task that counts the
// fd's readiness sets; it never reads or writes the fd. Null if the registration fails. The probe
// borrows `fd`: keep it open until moqx_mvfstr_probe_io_free.
moqx_mvfstr_probe_io* moqx_mvfstr_probe_io_new(const moqx_mvfstr_host* host, int fd);
// IoHost::watch_writable on the fd's registration, as HostBackend does after EAGAIN. 0 or -errno.
int moqx_mvfstr_probe_io_watch_writable(const moqx_mvfstr_probe_io* watch);
moqx_mvfstr_probe_io_counts_info moqx_mvfstr_probe_io_counts(const moqx_mvfstr_probe_io* watch);
// Drops the registration.
void moqx_mvfstr_probe_io_free(moqx_mvfstr_probe_io* watch);

// The evb_iteration of the host's last pump (0 before the first).
uint64_t moqx_mvfstr_probe_last_iteration(const moqx_mvfstr_host* host);

// Pump failures: makes the first later pump of the host that reaches `point` panic there, inside
// moqx_mvfstr_pump and outside any task poll, once; 0 disarms.
#define MOQX_MVFSTR_PROBE_PANIC_BEFORE_STAGE 1u  // before any worker takes its ops
#define MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECT 2u // once every worker's output is collected
// The same, in the first pump whose output carries a segment.
#define MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECTING_A_SEGMENT 3u
void moqx_mvfstr_probe_panic_pump(const moqx_mvfstr_host* host, uint32_t point);
// Any thread. The same for every host in the process: the next pump of each host that reaches
// `point` panics there (only MOQX_MVFSTR_PROBE_PANIC_BEFORE_STAGE); a host whose pump failed pumps
// no more, so each host fails once. 0 disarms.
void moqx_mvfstr_probe_panic_every_pump(uint32_t point);

// Appends *event to the events of the host's next pump, after the workers' own. Its segment and
// address indices are not rebased, so it should carry none.
void moqx_mvfstr_probe_inject_event(const moqx_mvfstr_host* host, const moqx_mvfstr_event* event);
// The same, with a new ingress segment that holds a copy of data[0, len) (len 0: an empty one),
// with its own token as the crate's segments have; its index replaces event->a, as a STREAM_DATA or
// DATAGRAM event carries it.
void moqx_mvfstr_probe_inject_segment_event(
    const moqx_mvfstr_host* host,
    const moqx_mvfstr_event* event,
    const uint8_t* data,
    size_t len
);

// Any thread. Ingress segment tokens the crate has made and not freed yet, across the process.
int64_t moqx_mvfstr_probe_live_tokens(void);

} // extern "C"

static_assert(
    sizeof(moqx_mvfstr_probe_storm_counts_info) == 48,
    "moqx_mvfstr_probe_storm_counts_info differs from probe.rs"
);
static_assert(
    sizeof(moqx_mvfstr_probe_yield_counts_info) == 24,
    "moqx_mvfstr_probe_yield_counts_info differs from probe.rs"
);
static_assert(
    sizeof(moqx_mvfstr_probe_io_counts_info) == 16,
    "moqx_mvfstr_probe_io_counts_info differs from probe.rs"
);
