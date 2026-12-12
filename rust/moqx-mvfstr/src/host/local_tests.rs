// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Unit tests of the EventBase host: [`EvbLocalHost`], the `IoHost` and the fine timers, on a
//! stand-in for the C++ host; and the reasons `moqx_mvfstr_worker_new` gives C++ when it refuses
//! a worker on such a host.
//!
//! [`TestEvb`] plays `MvfstrEvbHost`'s part with an epoll instance. It is the `cpp_host` of
//! `moqx_mvfstr_host_new`: `register_fd` adds the fd once, level-triggered, for reads;
//! `watch_writable` arms one one-shot write watch on a duplicate of the fd, or, while
//! `fail_write_watch` is set or when the duplicate or its epoll entry fails, arms nothing and
//! reports the fd's bit in the next iteration, as the C++ host does when folly cannot register its
//! WRITE handler; while the fd's watch is armed it
//! arms nothing more, as the C++ host does while its WRITE handler is registered. Each iteration bumps
//! the iteration counter, makes one epoll pass, sets the bits of the fds found ready and pumps in
//! the same iteration when a bit is set, or when the previous pump returned `more`, as the C++ host
//! does with `runInLoop(&pump, true)` for its handlers and `runInLoop(&pump, false)` after a pump.
//! The tests drive the production entries (`moqx_mvfstr_host_new`, `moqx_mvfstr_pump`,
//! `moqx_mvfstr_host_free`) and run the probes of `host::probe` on the host's `EvbLocalHost`, so
//! the same task code runs here and in `test/transport/mvfstr/EvbHostTest.cpp`. Each test runs in
//! debug (`cargo test`) and release (`cargo test --release`) builds.

use std::alloc::GlobalAlloc;
use std::alloc::Layout;
use std::alloc::System;
use std::cell::Cell;
use std::cell::RefCell;
use std::ffi::c_char;
use std::ffi::c_int;
use std::ffi::c_void;
use std::io;
use std::net::UdpSocket;
use std::os::fd::AsFd;
use std::os::fd::AsRawFd;
use std::os::fd::FromRawFd;
use std::os::fd::OwnedFd;
use std::os::fd::RawFd;
use std::os::unix::net::UnixDatagram;
use std::ptr::null;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::mpsc;
use std::task::Context;
use std::task::Waker;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use mvfstr_driver::FineTimer;
use roxygen_runtime::host::LocalHost;

use crate::ffi::HostCallbacks;
use crate::ffi::MOQX_MVFSTR_CC_CUBIC;
use crate::ffi::MOQX_MVFSTR_STEERING_TUPLE;
use crate::ffi::MOQX_MVFSTR_TXTIME_OFF;
use crate::ffi::Payload;
use crate::ffi::PumpIn;
use crate::ffi::PumpOut;
use crate::ffi::WorkerConfig;
use crate::ffi::moqx_mvfstr_host_free;
use crate::ffi::moqx_mvfstr_host_new;
use crate::ffi::moqx_mvfstr_pump;
use crate::ffi::moqx_mvfstr_worker_free;
use crate::ffi::moqx_mvfstr_worker_new;
use crate::ffi::write_reason;
use crate::host::EvbHost;
use crate::host::probe::IoWatch;
use crate::host::probe::PANIC_AFTER_COLLECT;
use crate::host::probe::PANIC_BEFORE_STAGE;
use crate::host::probe::SleepSeries;
use crate::host::probe::Storm;
use crate::host::probe::StormCounts;
use crate::host::probe::YieldRounds;

/// Marks a write watch's epoll entry; the low 32 bits of `u64` data hold the fd's bit, bits 32-62
/// the duplicate's fd.
const WRITE_WATCH: u64 = 1 << 63;

/// A stand-in for `MvfstrEvbHost` on an epoll instance (see the module comment).
struct TestEvb {
    epoll: OwnedFd,
    /// Every `register_fd` call: (fd, bit).
    registered: RefCell<Vec<(RawFd, u32)>>,
    /// Duplicates of fds armed for one write report.
    write_watches: RefCell<Vec<OwnedFd>>,
    /// Iterations started (the `evb_iteration` of the next pump).
    iteration: Cell<u64>,
    /// Epoll passes made.
    epoll_passes: Cell<u64>,
    /// `moqx_mvfstr_pump` calls made.
    pumps: Cell<u64>,
    /// The last pump returned `more`: pump in the next iteration without waiting.
    pump_next: Cell<bool>,
    /// Called after each epoll pass.
    on_epoll_pass: RefCell<Vec<Box<dyn Fn()>>>,
    /// `watch_writable` fails to arm a watch and reports the fd's bit in the next iteration.
    fail_write_watch: Cell<bool>,
    /// Bits of failed write watches, reported in the next iteration.
    failed_watch_bits: Cell<u64>,
    /// Bits with a write watch armed that has not reported yet.
    armed_watch_bits: Cell<u64>,
    host: Cell<*mut EvbHost>,
}

impl TestEvb {
    /// Makes the stand-in loop and the Rust host on the calling thread.
    fn new() -> Box<Self> {
        // SAFETY: plain syscall; the result is checked.
        let epfd = unsafe { libc::epoll_create1(libc::EPOLL_CLOEXEC) };
        assert!(epfd >= 0, "epoll_create1: {}", io::Error::last_os_error());
        // SAFETY: `epfd` is a new descriptor owned by nothing else.
        let epoll = unsafe { OwnedFd::from_raw_fd(epfd) };
        let evb = Box::new(Self {
            epoll,
            registered: RefCell::new(Vec::new()),
            write_watches: RefCell::new(Vec::new()),
            iteration: Cell::new(0),
            epoll_passes: Cell::new(0),
            pumps: Cell::new(0),
            pump_next: Cell::new(false),
            on_epoll_pass: RefCell::new(Vec::new()),
            fail_write_watch: Cell::new(false),
            failed_watch_bits: Cell::new(0),
            armed_watch_bits: Cell::new(0),
            host: Cell::new(std::ptr::null_mut()),
        });
        let callbacks = HostCallbacks {
            register_fd: Some(register_fd),
            watch_writable: Some(watch_writable),
            iobuf_release: Some(iobuf_release),
        };
        let cpp_host = std::ptr::from_ref::<Self>(&*evb)
            .cast_mut()
            .cast::<c_void>();
        // SAFETY: `callbacks` is valid for the call; `evb` is boxed, so `cpp_host` stays valid
        // until `Drop` frees the host.
        let host = unsafe { moqx_mvfstr_host_new(&callbacks, cpp_host) };
        assert!(!host.is_null(), "moqx_mvfstr_host_new returned null");
        evb.host.set(host);
        evb
    }

    fn host(&self) -> &EvbHost {
        // SAFETY: `host` is the live host made in `new`, freed only in `Drop`.
        unsafe { &*self.host.get() }
    }

    /// One loop iteration: waits at most `wait` for an fd (not at all after a pump that returned
    /// `more`), then pumps if an fd was ready or the last pump returned `more`.
    fn loop_once(&self, wait: Duration) {
        self.iteration.set(self.iteration.get() + 1);
        let timeout_ms = if self.pump_next.get() || self.failed_watch_bits.get() != 0 {
            0
        } else {
            c_int::try_from(wait.as_millis()).unwrap_or(c_int::MAX)
        };
        let mut events = [libc::epoll_event { events: 0, u64: 0 }; 64];
        let n = loop {
            // SAFETY: `events` holds 64 entries.
            let n = unsafe {
                libc::epoll_wait(self.epoll.as_raw_fd(), events.as_mut_ptr(), 64, timeout_ms)
            };
            if n >= 0 {
                break usize::try_from(n).unwrap_or(0);
            }
            let error = io::Error::last_os_error();
            assert_eq!(
                error.kind(),
                io::ErrorKind::Interrupted,
                "epoll_wait: {error}"
            );
        };
        self.epoll_passes.set(self.epoll_passes.get() + 1);
        for hook in self.on_epoll_pass.borrow().iter() {
            hook();
        }
        let mut ready_mask = self.failed_watch_bits.take();
        for event in &events[..n] {
            let data = event.u64;
            ready_mask |= 1u64 << (data & 63);
            if data & WRITE_WATCH != 0 {
                self.armed_watch_bits
                    .set(self.armed_watch_bits.get() & !(1u64 << (data & 63)));
                let dup = RawFd::try_from((data & !WRITE_WATCH) >> 32).unwrap_or(-1);
                // SAFETY: `dup` is one of `write_watches`, still open; a null event is allowed
                // for EPOLL_CTL_DEL.
                unsafe {
                    libc::epoll_ctl(
                        self.epoll.as_raw_fd(),
                        libc::EPOLL_CTL_DEL,
                        dup,
                        std::ptr::null_mut(),
                    )
                };
                self.write_watches
                    .borrow_mut()
                    .retain(|watch| watch.as_raw_fd() != dup);
            }
        }
        if ready_mask != 0 || self.pump_next.get() {
            self.pump(ready_mask);
        }
    }

    fn pump(&self, ready_mask: u64) {
        let input = PumpIn {
            evb_iteration: self.iteration.get(),
            ready_mask,
            ops: null(),
            n_ops: 0,
            parts: null(),
            n_parts: 0,
            payloads: null(),
            n_payloads: 0,
            inline_bytes: null(),
            n_inline: 0,
        };
        let mut output = PumpOut {
            events: null(),
            n_events: 0,
            segments: null(),
            n_segments: 0,
            addrs: null(),
            n_addrs: 0,
            more: 0,
        };
        self.pumps.set(self.pumps.get() + 1);
        // SAFETY: the host is live; `input` has no arrays; `output` is writable.
        let rc = unsafe { moqx_mvfstr_pump(self.host.get(), &input, &mut output) };
        assert_eq!(rc, 0, "moqx_mvfstr_pump failed");
        self.pump_next.set(output.more != 0);
    }

    /// Runs iterations that wait at most `wait` each until `done()` or `limit` has passed;
    /// returns `done()`.
    fn loop_until(&self, wait: Duration, limit: Duration, done: impl Fn() -> bool) -> bool {
        let start = Instant::now();
        while !done() && start.elapsed() < limit {
            self.loop_once(wait);
        }
        done()
    }
}

impl Drop for TestEvb {
    fn drop(&mut self) {
        // SAFETY: the host was made in `new` and is not used after this.
        unsafe { moqx_mvfstr_host_free(self.host.get()) };
    }
}

/// `HostCallbacks::register_fd` of [`TestEvb`]: level-triggered read interest, once per fd.
unsafe extern "C" fn register_fd(cpp_host: *mut c_void, fd: c_int, bit: u32) -> c_int {
    // SAFETY: `cpp_host` is the boxed `TestEvb` passed to `moqx_mvfstr_host_new`.
    let evb = unsafe { &*cpp_host.cast::<TestEvb>() };
    let mut event = libc::epoll_event {
        events: libc::EPOLLIN as u32,
        u64: u64::from(bit),
    };
    // SAFETY: `event` is valid; the fd is the caller's.
    let rc = unsafe { libc::epoll_ctl(evb.epoll.as_raw_fd(), libc::EPOLL_CTL_ADD, fd, &mut event) };
    if rc != 0 {
        return -io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
    }
    evb.registered.borrow_mut().push((fd, bit));
    0
}

/// `HostCallbacks::watch_writable` of [`TestEvb`]: one one-shot write report, on a duplicate.
unsafe extern "C" fn watch_writable(cpp_host: *mut c_void, fd: c_int) {
    // SAFETY: `cpp_host` is the boxed `TestEvb` passed to `moqx_mvfstr_host_new`.
    let evb = unsafe { &*cpp_host.cast::<TestEvb>() };
    let Some(&(_, bit)) = evb.registered.borrow().iter().find(|(f, _)| *f == fd) else {
        return;
    };
    if evb.armed_watch_bits.get() & (1u64 << bit) != 0 {
        return;
    }
    let fail = || {
        evb.failed_watch_bits
            .set(evb.failed_watch_bits.get() | (1u64 << bit));
    };
    if evb.fail_write_watch.get() {
        fail();
        return;
    }
    // SAFETY: `fd` is open (registered and not yet closed by the host).
    let dup = unsafe { libc::fcntl(fd, libc::F_DUPFD_CLOEXEC, 0) };
    if dup < 0 {
        fail();
        return;
    }
    // SAFETY: `dup` is a new descriptor owned by nothing else.
    let dup = unsafe { OwnedFd::from_raw_fd(dup) };
    let mut event = libc::epoll_event {
        events: (libc::EPOLLOUT | libc::EPOLLONESHOT) as u32,
        u64: WRITE_WATCH | (u64::try_from(dup.as_raw_fd()).unwrap_or(0) << 32) | u64::from(bit),
    };
    // SAFETY: `event` is valid; `dup` is open.
    let rc = unsafe {
        libc::epoll_ctl(
            evb.epoll.as_raw_fd(),
            libc::EPOLL_CTL_ADD,
            dup.as_raw_fd(),
            &mut event,
        )
    };
    if rc == 0 {
        evb.write_watches.borrow_mut().push(dup);
        evb.armed_watch_bits
            .set(evb.armed_watch_bits.get() | (1u64 << bit));
    } else {
        fail();
    }
}

thread_local! {
    /// Every owner [`iobuf_release`] got on this thread, in order.
    static RELEASED: RefCell<Vec<usize>> = const { RefCell::new(Vec::new()) };
}

/// `HostCallbacks::iobuf_release` of [`TestEvb`]: records the owner (the tests' owners are
/// plain tags, never dereferenced).
unsafe extern "C" fn iobuf_release(owner: *mut c_void) {
    RELEASED.with(|released| released.borrow_mut().push(owner as usize));
}

/// Takes the owners released on this thread so far.
fn take_released() -> Vec<usize> {
    RELEASED.with(|released| std::mem::take(&mut *released.borrow_mut()))
}

/// One pump of `evb`'s host with `payloads` and no ops; returns what `moqx_mvfstr_pump` returned.
fn pump_payloads(evb: &TestEvb, payloads: &[Payload]) -> c_int {
    evb.iteration.set(evb.iteration.get() + 1);
    let input = PumpIn {
        evb_iteration: evb.iteration.get(),
        ready_mask: 0,
        ops: null(),
        n_ops: 0,
        parts: null(),
        n_parts: 0,
        payloads: payloads.as_ptr(),
        n_payloads: payloads.len(),
        inline_bytes: null(),
        n_inline: 0,
    };
    let mut output = PumpOut {
        events: null(),
        n_events: 0,
        segments: null(),
        n_segments: 0,
        addrs: null(),
        n_addrs: 0,
        more: 0,
    };
    // SAFETY: the host is live; `payloads` is valid for the call; `output` is writable.
    unsafe { moqx_mvfstr_pump(evb.host.get(), &input, &mut output) }
}

const NONBLOCKING: Duration = Duration::ZERO;

#[test]
fn a_spawned_task_is_not_polled_inline_and_runs_in_the_next_pump() {
    let evb = TestEvb::new();
    evb.loop_once(NONBLOCKING);
    evb.loop_once(NONBLOCKING);
    let pumps = evb.pumps.get();

    let storm = Storm::new(evb.host(), 1);
    assert_eq!(
        storm.counts().polls,
        0,
        "spawn_local polled the task inline"
    );

    evb.loop_once(NONBLOCKING);
    assert_eq!(
        evb.pumps.get(),
        pumps + 1,
        "the spawn did not make the host pump once in the next iteration"
    );
    assert_eq!(
        storm.counts().parked,
        1,
        "the next pump did not run the spawned task"
    );
}

#[test]
fn a_task_spawned_by_a_running_task_is_not_polled_inline() {
    let evb = TestEvb::new();
    let child_polls = Rc::new(Cell::new(0u32));
    let seen_at_spawn = Rc::new(Cell::new(None::<u32>));
    let local = Rc::clone(evb.host().local());
    let (parent_local, parent_child_polls, parent_seen) = (
        Rc::clone(&local),
        Rc::clone(&child_polls),
        Rc::clone(&seen_at_spawn),
    );
    local.spawn_local(Box::pin(async move {
        let polls = Rc::clone(&parent_child_polls);
        parent_local.spawn_local(Box::pin(async move { polls.set(polls.get() + 1) }));
        parent_seen.set(Some(parent_child_polls.get()));
    }));

    let ran = evb.loop_until(NONBLOCKING, Duration::from_secs(5), || {
        child_polls.get() > 0
    });
    assert_eq!(
        seen_at_spawn.get(),
        Some(0),
        "spawn_local polled the child inside the parent's poll"
    );
    assert!(ran, "the child task never ran");
    assert_eq!(child_polls.get(), 1);
}

#[test]
fn sleep_until_never_fires_early() {
    const ARMS: usize = 2_000;
    let evb = TestEvb::new();
    let series = SleepSeries::new(evb.host(), ARMS, Duration::from_micros(300));
    let finished = evb.loop_until(Duration::from_millis(50), Duration::from_secs(30), || {
        series.done() == ARMS
    });
    assert!(
        finished,
        "{} of {ARMS} sleeps completed in 30 s",
        series.done()
    );
    let early: Vec<i64> = series
        .lateness_ns()
        .into_iter()
        .filter(|&ns| ns < 0)
        .collect();
    assert!(
        early.is_empty(),
        "{} of {ARMS} sleeps of 300 us resumed before their deadline (first, in ns: {:?})",
        early.len(),
        &early[..early.len().min(10)]
    );
}

/// Wakes a parked task from another thread 20 ms after the owner thread blocked in one loop
/// iteration (an epoll wait of up to 2 s). Returns how many tasks the wake found, the task's
/// counts after the iteration, and how long the iteration took.
fn wake_from_another_thread() -> (usize, StormCounts, Duration) {
    let evb = TestEvb::new();
    let storm = Arc::new(Storm::new(evb.host(), 1));
    assert!(
        evb.loop_until(NONBLOCKING, Duration::from_secs(5), || storm
            .counts()
            .parked
            == 1),
        "the task never parked"
    );

    let remote = Arc::clone(&storm);
    let waker = thread::spawn(move || {
        thread::sleep(Duration::from_millis(20));
        remote.wake(0, 1)
    });
    let start = Instant::now();
    evb.loop_once(Duration::from_secs(2));
    let elapsed = start.elapsed();
    let woken = waker.join().expect("waker thread");
    (woken, storm.counts(), elapsed)
}

#[test]
fn a_wake_from_another_thread_runs_the_task_within_one_loop_iteration_on_the_owner_thread() {
    let (woken, counts, _) = wake_from_another_thread();
    assert_eq!(woken, 1, "the remote wake found no stored waker");
    assert_eq!(
        counts.ran, 1,
        "the woken task did not run in the iteration the wake ended"
    );
    assert_eq!(
        counts.off_owner, 0,
        "the task was polled off the owner thread"
    );
}

/// The wake ends the blocked epoll wait well before its 2 s timeout. A wall-clock bound, so
/// `cargo test` ignores it; the `mvfstr_cargo_host_timing_test` ctest runs it, under the ctest
/// label `mvfstr_timing`, which a run on a shared machine can leave out.
#[test]
#[ignore = "wall-clock: the mvfstr_cargo_host_timing_test ctest (label mvfstr_timing) runs it"]
fn a_wake_from_another_thread_ends_the_blocked_epoll_wait_within_1s() {
    let (woken, _, elapsed) = wake_from_another_thread();
    assert_eq!(woken, 1, "the remote wake found no stored waker");
    assert!(
        elapsed < Duration::from_secs(1),
        "the wake did not end the blocked epoll wait ({elapsed:?})"
    );
}

#[test]
fn yield_to_io_completes_only_after_an_epoll_pass() {
    const ROUNDS: u32 = 5;
    let evb = TestEvb::new();
    let rounds = Rc::new(YieldRounds::new(evb.host(), ROUNDS));
    let marker = Rc::clone(&rounds);
    evb.on_epoll_pass
        .borrow_mut()
        .push(Box::new(move || marker.mark_epoll_pass()));

    let finished = evb.loop_until(NONBLOCKING, Duration::from_secs(5), || {
        rounds.counts().completed == u64::from(ROUNDS)
    });
    let counts = rounds.counts();
    assert!(
        finished,
        "{} of {ROUNDS} yields completed",
        counts.completed
    );
    assert_eq!(
        counts.without_epoll_pass, 0,
        "a yield_to_io completed without an epoll pass"
    );
}

/// Runs `pump` until every one of `threads` has finished, then joins them and returns what they
/// returned. When `limit` passes first, it joins only the finished threads, since joining a
/// running one could block, and returns how many were still running. A joined thread's panic is
/// resumed here, with its own message.
fn join_while_pumping<T>(
    threads: Vec<thread::JoinHandle<T>>,
    limit: Duration,
    mut pump: impl FnMut(),
) -> Result<Vec<T>, String> {
    fn join<T>(thread: thread::JoinHandle<T>) -> T {
        thread
            .join()
            .unwrap_or_else(|panic| std::panic::resume_unwind(panic))
    }
    let start = Instant::now();
    while !threads.iter().all(thread::JoinHandle::is_finished) {
        if start.elapsed() >= limit {
            let total = threads.len();
            let (finished, running): (Vec<_>, Vec<_>) = threads
                .into_iter()
                .partition(thread::JoinHandle::is_finished);
            for thread in finished {
                join(thread);
            }
            return Err(format!(
                "{} of {total} threads were still running after {limit:?}",
                running.len()
            ));
        }
        pump();
    }
    Ok(threads.into_iter().map(join).collect())
}

/// `handle` once its thread has finished; fails when that takes 10 s.
fn finished<T>(handle: thread::JoinHandle<T>) -> thread::JoinHandle<T> {
    let start = Instant::now();
    while !handle.is_finished() {
        assert!(
            start.elapsed() < Duration::from_secs(10),
            "a thread that returns at once ran for 10 s"
        );
        thread::yield_now();
    }
    handle
}

/// A thread that runs until the returned sender is used or dropped, or for 10 s.
fn stuck_thread() -> (mpsc::Sender<()>, thread::JoinHandle<()>) {
    let (release, released) = mpsc::channel::<()>();
    let handle = thread::spawn(move || {
        let _ = released.recv_timeout(Duration::from_secs(10));
    });
    (release, handle)
}

#[test]
fn the_wait_for_threads_ends_at_its_limit_and_names_how_many_were_still_running() {
    let (release, stuck) = stuck_thread();
    let done = finished(thread::spawn(|| {}));
    let result = join_while_pumping(
        vec![done, stuck],
        Duration::from_millis(20),
        thread::yield_now,
    );
    let _ = release.send(());
    assert_eq!(
        result.err().as_deref(),
        Some("1 of 2 threads were still running after 20ms"),
        "the wait did not end at its limit with the count of running threads"
    );
}

#[test]
#[should_panic(expected = "a finished thread's panic")]
fn the_wait_for_threads_reports_a_finished_threads_panic_when_it_ends_at_its_limit() {
    let (_release, stuck) = stuck_thread();
    let panicked = finished(thread::spawn(|| panic!("a finished thread's panic")));
    let _ = join_while_pumping(
        vec![stuck, panicked],
        Duration::from_millis(20),
        thread::yield_now,
    );
}

#[test]
fn wake_storm_on_the_production_queue_runs_every_task_exactly_once_on_the_owner_thread() {
    const TASKS: usize = 1_000_000;
    const THREADS: usize = 4;
    const PER_THREAD: usize = TASKS / THREADS;
    let evb = TestEvb::new();
    let storm = Arc::new(Storm::new(evb.host(), TASKS));
    assert!(
        evb.loop_until(NONBLOCKING, Duration::from_secs(120), || {
            storm.counts().parked == TASKS as u64
        }),
        "{} of {TASKS} tasks parked",
        storm.counts().parked
    );

    let producers: Vec<_> = (0..THREADS)
        .map(|t| {
            let storm = Arc::clone(&storm);
            thread::spawn(move || storm.wake(t * PER_THREAD, PER_THREAD))
        })
        .collect();
    let woken: usize = join_while_pumping(producers, Duration::from_secs(120), || {
        evb.loop_once(NONBLOCKING);
    })
    .unwrap_or_else(|why| panic!("wake-storm producers: {why}"))
    .into_iter()
    .sum();
    assert_eq!(woken, TASKS, "the producers found {woken} stored wakers");

    // One loop iteration after the last wake.
    evb.loop_once(NONBLOCKING);
    let counts = storm.counts();
    assert_eq!(
        counts.ran, TASKS as u64,
        "{} of {TASKS} woken tasks ran within one iteration of the last wake",
        counts.ran
    );
    assert_eq!(counts.reran, 0, "a task was polled after it completed");
    assert_eq!(
        counts.off_owner, 0,
        "a task was polled off the owner thread"
    );
}

#[test]
fn the_work_budget_refills_once_per_evb_iteration_and_a_closed_slice_leaves_tasks_for_the_next() {
    let evb = TestEvb::new();
    let budget = evb.host().work_budget(Duration::from_micros(250));
    let local = Rc::clone(evb.host().local());
    // The first task closes the slice when it runs, as a driver's poll does once the slice's
    // deadline has passed; the second only counts its polls.
    let closer = budget.clone();
    local.spawn_local(Box::pin(std::future::poll_fn(move |_| {
        closer.open(Instant::now() - Duration::from_secs(1));
        closer.observe(Instant::now());
        std::task::Poll::<()>::Pending
    })));
    let polls = Rc::new(Cell::new(0u32));
    let counted = Rc::clone(&polls);
    local.spawn_local(Box::pin(async move { counted.set(counted.get() + 1) }));

    evb.loop_once(NONBLOCKING);
    assert!(budget.is_closed(), "the first task did not close the slice");
    assert_eq!(
        polls.get(),
        0,
        "a task ran in the pump after the slice closed"
    );
    assert!(
        evb.pump_next.get(),
        "the pump left a ready task without asking for another pump"
    );

    // Another pump in the same iteration: no refill, so the task still waits.
    evb.pump(0);
    assert!(
        budget.is_closed(),
        "a second pump in one iteration refilled the budget"
    );
    assert_eq!(polls.get(), 0, "a task ran on a closed slice");

    // The next iteration refills the budget, and the task runs.
    evb.loop_once(NONBLOCKING);
    assert!(
        !budget.is_closed(),
        "the next iteration's pump did not refill the budget"
    );
    assert_eq!(
        polls.get(),
        1,
        "the task left for the next iteration did not run"
    );
}

/// Counts the heap allocations made on each thread, for the steady-state pump test. Every call goes
/// to the system allocator unchanged.
struct CountingAlloc;

thread_local! {
    static ALLOCATIONS: Cell<u64> = const { Cell::new(0) };
}

impl CountingAlloc {
    fn count() {
        // A const-initialized `Cell` has no destructor, so this never allocates; `try_with` skips
        // threads whose locals are already gone.
        let _ = ALLOCATIONS.try_with(|n| n.set(n.get() + 1));
    }
}

// SAFETY: each method forwards its arguments to `System` unchanged, so `System`'s guarantees hold.
unsafe impl GlobalAlloc for CountingAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        Self::count();
        // SAFETY: the caller upholds `GlobalAlloc::alloc`'s contract, which is `System`'s.
        unsafe { System.alloc(layout) }
    }

    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        Self::count();
        // SAFETY: as in `alloc`.
        unsafe { System.alloc_zeroed(layout) }
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        Self::count();
        // SAFETY: `ptr` came from this allocator, so from `System`, with `layout`.
        unsafe { System.realloc(ptr, layout, new_size) }
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        // SAFETY: `ptr` came from this allocator, so from `System`, with `layout`.
        unsafe { System.dealloc(ptr, layout) }
    }
}

#[global_allocator]
static COUNTING: CountingAlloc = CountingAlloc;

/// Heap allocations made on the calling thread so far.
fn allocations() -> u64 {
    ALLOCATIONS.with(Cell::get)
}

/// Two connected, non-blocking UDP sockets on 127.0.0.1.
fn udp_pair() -> (UdpSocket, UdpSocket) {
    let a = UdpSocket::bind("127.0.0.1:0").expect("bind");
    let b = UdpSocket::bind("127.0.0.1:0").expect("bind");
    a.connect(b.local_addr().expect("addr")).expect("connect");
    b.connect(a.local_addr().expect("addr")).expect("connect");
    a.set_nonblocking(true).expect("nonblocking");
    b.set_nonblocking(true).expect("nonblocking");
    (a, b)
}

/// A connected, non-blocking AF_UNIX datagram pair: a send fails with EAGAIN once the peer's
/// receive queue is full, and the sender is writable again once the peer reads.
fn unix_dgram_pair() -> (UnixDatagram, UnixDatagram) {
    let (a, b) = UnixDatagram::pair().expect("socketpair");
    a.set_nonblocking(true).expect("nonblocking");
    b.set_nonblocking(true).expect("nonblocking");
    (a, b)
}

/// Sends 1-byte datagrams on `socket` until a send fails with EAGAIN; returns how many it sent.
fn fill_until_eagain(socket: &UnixDatagram) -> usize {
    let mut sent = 0;
    loop {
        match socket.send(b"x") {
            Ok(_) => sent += 1,
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => return sent,
            Err(error) => panic!("send: {error}"),
        }
    }
}

/// Reads every queued datagram; returns how many.
fn drain(socket: &UnixDatagram) -> usize {
    let mut buf = [0u8; 64];
    let mut n = 0;
    while socket.recv(&mut buf).is_ok() {
        n += 1;
    }
    n
}

#[test]
fn a_steady_state_pump_makes_no_heap_allocation() {
    const WARMUP: usize = 20;
    const ITERATIONS: u64 = 200;
    let evb = TestEvb::new();
    // A socket left readable: its bit comes in every iteration, sets Read and wakes the watch's
    // task, so every pump dispatches a socket bit and queues a wake on the owner thread.
    let (a, b) = udp_pair();
    b.send(b"x").expect("send");
    let watch = IoWatch::new(evb.host(), a.as_fd()).expect("register");
    // A task that wakes itself in every poll, as a driver with work left does: each pump defers it
    // to the next.
    let self_polls = Rc::new(Cell::new(0u64));
    let polls = Rc::clone(&self_polls);
    evb.host()
        .local()
        .spawn_local(Box::pin(std::future::poll_fn(move |cx| {
            polls.set(polls.get() + 1);
            cx.waker().wake_by_ref();
            std::task::Poll::<()>::Pending
        })));
    for _ in 0..WARMUP {
        evb.loop_once(NONBLOCKING);
    }
    let (reads, polls, pumps) = (watch.counts().read_sets, self_polls.get(), evb.pumps.get());

    let before = allocations();
    for _ in 0..ITERATIONS {
        evb.loop_once(NONBLOCKING);
    }
    let allocated = allocations() - before;

    assert_eq!(
        evb.pumps.get() - pumps,
        ITERATIONS,
        "the host did not pump once per iteration"
    );
    assert_eq!(
        watch.counts().read_sets - reads,
        ITERATIONS,
        "the readable socket was not reported in every pump"
    );
    assert_eq!(
        self_polls.get() - polls,
        ITERATIONS,
        "the self-waking task was not polled once per pump"
    );
    assert_eq!(
        allocated, 0,
        "{ITERATIONS} steady-state pumps made {allocated} heap allocations on the owner thread"
    );
}

#[test]
fn a_write_watch_the_host_could_not_arm_is_reported_as_writable() {
    let evb = TestEvb::new();
    let (a, b) = unix_dgram_pair();
    let watch = IoWatch::new(evb.host(), a.as_fd()).expect("register");
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert!(
        fill_until_eagain(&a) > 0,
        "the socket never returned EAGAIN"
    );

    // The C++ host cannot register the WRITE handler, so it reports the fd's bit instead; the
    // socket is still full and has nothing to read.
    evb.fail_write_watch.set(true);
    watch.watch_writable().expect("watch_writable");
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert_eq!(
        watch.counts().write_sets,
        1,
        "a write watch the host could not arm was not reported as writable once, so a backend \
         that saw EAGAIN would wait for write readiness with no watch armed"
    );

    // The backend retries its send, meets EAGAIN again and asks again; this watch is armed, and
    // it reports once the peer reads.
    evb.fail_write_watch.set(false);
    watch.watch_writable().expect("watch_writable");
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert_eq!(
        watch.counts().write_sets,
        1,
        "the socket was reported writable while still full"
    );
    assert!(drain(&b) > 0);
    assert!(
        evb.loop_until(NONBLOCKING, Duration::from_secs(2), || {
            watch.counts().write_sets == 2
        }),
        "the watch armed after the failed one never reported the socket writable"
    );
}

#[test]
fn a_failed_write_watch_on_a_readable_socket_is_reported_once_the_socket_is_read() {
    let evb = TestEvb::new();
    let (a, b) = unix_dgram_pair();
    let watch = IoWatch::new(evb.host(), a.as_fd()).expect("register");
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert!(
        fill_until_eagain(&a) > 0,
        "the socket never returned EAGAIN"
    );
    // Inbound data waits while the send queue is full, as ACKs do on a blocked relay socket.
    b.send(b"y").expect("send");

    // The C++ host cannot register the WRITE handler, and it keeps failing: each request is
    // reported by the fd's bit in the next iteration, which the readable socket also sets.
    evb.fail_write_watch.set(true);
    watch.watch_writable().expect("watch_writable");
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert_eq!(
        watch.counts().write_sets,
        0,
        "the socket was reported writable while still full"
    );
    assert!(
        watch.counts().read_sets > 0,
        "the readable socket was not reported"
    );

    // The backend reads the inbound data; the socket is still full.
    assert_eq!(drain(&a), 1);
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert_eq!(
        watch.counts().write_sets,
        1,
        "a write watch the host could not arm while the socket was readable was not reported as \
         writable once the socket was read, so a backend that saw EAGAIN would wait for write \
         readiness with no watch armed"
    );
}

#[test]
fn a_failed_write_watch_on_a_readable_socket_is_armed_once_the_host_can() {
    let evb = TestEvb::new();
    let (a, b) = unix_dgram_pair();
    let watch = IoWatch::new(evb.host(), a.as_fd()).expect("register");
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert!(
        fill_until_eagain(&a) > 0,
        "the socket never returned EAGAIN"
    );
    b.send(b"y").expect("send");

    // The C++ host cannot register the WRITE handler for this request, but can again by the
    // pump that reports the failure, while the socket is readable and still full.
    evb.fail_write_watch.set(true);
    watch.watch_writable().expect("watch_writable");
    evb.fail_write_watch.set(false);
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }

    // The backend reads the inbound data, and later the peer reads.
    assert_eq!(drain(&a), 1);
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert_eq!(
        watch.counts().write_sets,
        0,
        "the socket was reported writable while still full"
    );
    assert!(drain(&b) > 0);
    assert!(
        evb.loop_until(NONBLOCKING, Duration::from_secs(2), || {
            watch.counts().write_sets > 0
        }),
        "the socket was never reported writable: the write watch the host could not arm while the \
         socket was readable was not asked for again"
    );
    for _ in 0..3 {
        evb.loop_once(NONBLOCKING);
    }
    assert_eq!(
        watch.counts().write_sets,
        1,
        "the socket was reported writable more than once for one watch"
    );
}

/// Lateness in ns of a resume at `resumed` for `deadline`: negative when it came early.
fn signed_ns(resumed: Instant, deadline: Instant) -> i64 {
    let ns = |d: Duration| i64::try_from(d.as_nanos()).unwrap_or(i64::MAX);
    if resumed >= deadline {
        ns(resumed - deadline)
    } else {
        -ns(deadline - resumed)
    }
}

/// One task on the host that arms a fine timer `rounds` times in sequence, each time for `first`
/// from now and then, if `moved_to` is set, again for `moved_to` from the same now, waits for the
/// expiry and records the lateness. After the last round the task keeps its timer and never arms it
/// again, as an idle driver does, so the other timers' expiries must re-arm F by themselves.
struct FineSeries {
    lateness: RefCell<Vec<i64>>,
    /// Expiries observed while `deadline()` still named the armed deadline.
    deadline_kept: Cell<usize>,
    /// Expiries after which `deadline()` was `None`.
    deadline_cleared: Cell<usize>,
}

impl FineSeries {
    fn spawn(
        host: &EvbHost,
        rounds: usize,
        first: Duration,
        moved_to: Option<Duration>,
    ) -> Rc<Self> {
        let series = Rc::new(Self {
            lateness: RefCell::new(Vec::with_capacity(rounds)),
            deadline_kept: Cell::new(0),
            deadline_cleared: Cell::new(0),
        });
        let task_series = Rc::clone(&series);
        let mut timer = host.fine_timer();
        host.local().spawn_local(Box::pin(async move {
            for _ in 0..rounds {
                let now = Instant::now();
                timer.arm(now + first).expect("arm");
                let deadline = match moved_to {
                    Some(later) => {
                        timer.arm(now + later).expect("re-arm");
                        now + later
                    }
                    None => now + first,
                };
                if timer.deadline() == Some(deadline) {
                    task_series
                        .deadline_kept
                        .set(task_series.deadline_kept.get() + 1);
                }
                std::future::poll_fn(|cx| timer.poll_expired(cx)).await;
                let resumed = Instant::now();
                task_series
                    .lateness
                    .borrow_mut()
                    .push(signed_ns(resumed, deadline));
                if timer.deadline().is_none() {
                    task_series
                        .deadline_cleared
                        .set(task_series.deadline_cleared.get() + 1);
                }
            }
            std::future::pending::<()>().await;
            drop(timer);
        }));
        series
    }

    fn done(&self) -> usize {
        self.lateness.borrow().len()
    }
}

#[test]
fn fine_timers_sharing_timerfd_f_never_fire_early_and_a_disarmed_or_dropped_one_never_fires() {
    const ROUNDS: usize = 200;
    let evb = TestEvb::new();
    let host = evb.host();
    // A is armed for 600 us and then moved to 900 us, so F is first armed for a deadline that no
    // longer exists; B is armed for 700 us.
    let a = FineSeries::spawn(
        host,
        ROUNDS,
        Duration::from_micros(600),
        Some(Duration::from_micros(900)),
    );
    let b = FineSeries::spawn(host, ROUNDS, Duration::from_micros(700), None);
    // C takes F's earliest deadline before every iteration and is disarmed right after; halfway
    // it is dropped while armed instead.
    let mut c = Some(host.fine_timer());
    let noop = Waker::noop();
    let mut cx = Context::from_waker(noop);
    let start = Instant::now();
    let mut c_fires = 0usize;
    while (a.done() < ROUNDS || b.done() < ROUNDS) && start.elapsed() < Duration::from_secs(30) {
        if let Some(timer) = c.as_mut() {
            timer
                .arm(Instant::now() + Duration::from_micros(200))
                .expect("arm C");
            if a.done() >= ROUNDS / 2 {
                c = None;
            } else {
                timer.disarm();
            }
        }
        evb.loop_once(Duration::from_millis(50));
        if let Some(timer) = c.as_mut()
            && timer.poll_expired(&mut cx).is_ready()
        {
            c_fires += 1;
        }
    }

    assert_eq!(
        a.done(),
        ROUNDS,
        "{} of {ROUNDS} expiries of A in 30 s",
        a.done()
    );
    assert_eq!(
        b.done(),
        ROUNDS,
        "{} of {ROUNDS} expiries of B in 30 s",
        b.done()
    );
    assert_eq!(c_fires, 0, "the disarmed timer C fired {c_fires} times");
    for (name, series) in [("A", &a), ("B", &b)] {
        let lateness = series.lateness.borrow();
        let early: Vec<i64> = lateness.iter().copied().filter(|&ns| ns < 0).collect();
        assert!(
            early.is_empty(),
            "{} of {ROUNDS} expiries of {name} came before their deadline (first, in ns: {:?})",
            early.len(),
            &early[..early.len().min(10)]
        );
        assert_eq!(
            series.deadline_kept.get(),
            ROUNDS,
            "{name}'s deadline() did not name the armed deadline before its expiry"
        );
        assert_eq!(
            series.deadline_cleared.get(),
            ROUNDS,
            "{name}'s deadline() was not cleared once its expiry was observed"
        );
    }
}

#[test]
fn a_fine_timer_armed_for_a_deadline_already_past_fires_in_the_next_pump() {
    let evb = TestEvb::new();
    let mut timer = evb.host().fine_timer();
    let past = Instant::now() - Duration::from_millis(1);
    timer.arm(past).expect("arm");
    assert_eq!(timer.deadline(), Some(past));
    let fired = Rc::new(Cell::new(false));
    let task_fired = Rc::clone(&fired);
    evb.host().local().spawn_local(Box::pin(async move {
        std::future::poll_fn(|cx| timer.poll_expired(cx)).await;
        assert_eq!(timer.deadline(), None, "deadline() kept an observed expiry");
        task_fired.set(true);
    }));
    let start = evb.iteration.get();
    assert!(
        evb.loop_until(Duration::from_millis(10), Duration::from_secs(1), || {
            fired.get()
        }),
        "a fine timer armed for a past deadline never fired"
    );
    assert!(
        evb.iteration.get() - start <= 2,
        "a fine timer armed for a past deadline took {} iterations to fire",
        evb.iteration.get() - start
    );
}

/// A payload with `owner` as its owner tag, over a static byte.
fn payload(owner: usize) -> Payload {
    static BYTE: u8 = 0;
    Payload {
        data: &BYTE,
        len: 1,
        _pad: 0,
        owner: owner as *mut c_void,
    }
}

#[test]
fn a_pump_that_panics_outside_a_task_poll_returns_the_owners_no_worker_adopted_and_fails_the_host()
{
    for point in [PANIC_BEFORE_STAGE, PANIC_AFTER_COLLECT] {
        let evb = TestEvb::new();
        evb.loop_once(NONBLOCKING);
        take_released();
        assert_eq!(
            pump_payloads(&evb, &[payload(0x10), payload(0x20)]),
            0,
            "a pump before the failure"
        );
        assert!(
            take_released().is_empty(),
            "a pump that did not fail returned owners no worker adopted"
        );

        evb.host().pump_probe().panic_at(point);
        let rc = pump_payloads(&evb, &[payload(0x30), payload(0), payload(0x40)]);
        assert_eq!(
            rc, -1,
            "the pump that panicked (point {point}) did not fail"
        );
        assert!(
            evb.host().failed(),
            "the host is not failed (point {point})"
        );
        assert_eq!(
            take_released(),
            vec![0x30, 0x40],
            "the failed pump (point {point}) did not return each owner it held exactly once"
        );

        assert_eq!(
            pump_payloads(&evb, &[payload(0x50)]),
            -1,
            "a failed host pumped again (point {point})"
        );
        assert_eq!(
            take_released(),
            vec![0x50],
            "a refused pump (point {point}) did not return its owner"
        );
    }
}

/// The bytes a [`worker_config`] record views: the test certificate and key, and the ALPN list
/// (`moqt-16`, length-prefixed).
struct WorkerConfigBytes {
    cert: Vec<u8>,
    key: Vec<u8>,
    alpn: Vec<u8>,
}

impl WorkerConfigBytes {
    fn new() -> Self {
        let dir = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../test");
        let read = |name: &str| {
            let path = dir.join(name);
            std::fs::read(&path).unwrap_or_else(|error| panic!("{}: {error}", path.display()))
        };
        let name = b"moqt-16";
        let mut alpn = vec![u8::try_from(name.len()).expect("a short ALPN")];
        alpn.extend_from_slice(name);
        Self {
            cert: read("test_cert.pem"),
            key: read("test_key.pem"),
            alpn,
        }
    }
}

/// A `WorkerConfig` as C++ passes one, viewing `bytes`: moqx-like windows and limits, cubic,
/// no kernel release, tuple steering, userspace pacing off, no GSO or GRO, no stateless reset
/// secret.
fn worker_config(bytes: &WorkerConfigBytes) -> WorkerConfig {
    WorkerConfig {
        cert_chain_pem: bytes.cert.as_ptr(),
        cert_chain_pem_len: bytes.cert.len(),
        private_key_pem: bytes.key.as_ptr(),
        private_key_pem_len: bytes.key.len(),
        alpn: bytes.alpn.as_ptr(),
        alpn_len: bytes.alpn.len(),
        initial_max_data: 64 << 20,
        initial_max_stream_data_bidi_local: 1 << 20,
        initial_max_stream_data_bidi_remote: 1 << 20,
        initial_max_stream_data_uni: 1 << 20,
        initial_max_streams_bidi: 100,
        initial_max_streams_uni: 1_000,
        idle_timeout_ms: 30_000,
        udp_socket_buffer_bytes: 4 << 20,
        max_cwnd_in_mss: 860_000,
        max_ack_delay_us: 25_000,
        build_horizon_us: 2_000,
        work_budget_us: 0,
        tx_batch: 64,
        tx_slots: 2_048,
        max_unsent_kb: 128,
        rx_batch: 64,
        inline_copy_threshold: 256,
        release_hold_us: 0,
        cc_algo: MOQX_MVFSTR_CC_CUBIC,
        txtime: MOQX_MVFSTR_TXTIME_OFF,
        steering: MOQX_MVFSTR_STEERING_TUPLE,
        pacing: 0,
        ignore_path_mtu: 1,
        gso: 0,
        gro: 0,
        has_stateless_reset_secret: 0,
        stateless_reset_secret: [0; 32],
        _pad: [0; 4],
    }
}

/// A byte no reason contains, filling the error buffers before each call.
const UNWRITTEN: u8 = 0xAA;

/// What one failed `moqx_mvfstr_worker_new` call left in its error buffer.
struct Refusal {
    /// The worker handle the call returned was null.
    null: bool,
    /// The whole buffer after the call (`UNWRITTEN` where the call wrote nothing).
    buffer: Vec<u8>,
}

impl Refusal {
    /// The reason: the bytes before the first NUL within `capacity`, or `None` without a NUL there.
    fn reason(&self, capacity: usize) -> Option<String> {
        let window = &self.buffer[..capacity.min(self.buffer.len())];
        let end = window.iter().position(|&b| b == 0)?;
        Some(String::from_utf8(window[..end].to_vec()).expect("the reason is UTF-8"))
    }
}

/// Calls `moqx_mvfstr_worker_new` on `evb`'s host with an error buffer of `len` bytes filled with
/// `UNWRITTEN`, of which it passes the first `capacity` (or a null buffer when `null_buffer`), and
/// frees the worker if one started.
fn start_worker(
    evb: &TestEvb,
    config: *const WorkerConfig,
    udp_fd: c_int,
    index: u32,
    len: usize,
    capacity: usize,
    null_buffer: bool,
) -> Refusal {
    let mut buffer = vec![UNWRITTEN; len];
    let error = if null_buffer {
        std::ptr::null_mut()
    } else {
        buffer.as_mut_ptr().cast::<c_char>()
    };
    // SAFETY: the host is live on this thread; `config` is null or viewing live bytes; `udp_fd` is
    // -1 or an open UDP socket the caller keeps; `error` is null or writable for `capacity` bytes.
    let worker = unsafe {
        moqx_mvfstr_worker_new(
            evb.host.get(),
            config,
            udp_fd,
            std::ptr::null_mut(),
            index,
            1,
            error,
            capacity,
        )
    };
    let null = worker.is_null();
    // SAFETY: `worker` is null or the worker just started, not used again.
    unsafe { moqx_mvfstr_worker_free(worker) };
    Refusal { null, buffer }
}

/// A bound, nonblocking UDP socket on the loopback.
fn udp_socket() -> UdpSocket {
    let socket = UdpSocket::bind("127.0.0.1:0").expect("bind a UDP socket");
    socket.set_nonblocking(true).expect("nonblocking");
    socket
}

#[test]
fn a_worker_without_a_socket_is_refused_with_the_reason_no_socket() {
    let evb = TestEvb::new();
    let bytes = WorkerConfigBytes::new();
    let config = worker_config(&bytes);
    let refusal = start_worker(&evb, &config, -1, 0, 256, 256, false);
    assert!(refusal.null, "a worker started with udp_fd -1");
    let reason = refusal.reason(256);
    assert!(
        reason.as_deref().is_some_and(|r| r.contains("no socket")),
        "the reason for udp_fd -1 is {reason:?}, not one that says \"no socket\""
    );
}

#[test]
fn a_worker_with_index_300_is_refused_with_the_reason_out_of_range() {
    let evb = TestEvb::new();
    let bytes = WorkerConfigBytes::new();
    let config = worker_config(&bytes);
    let socket = udp_socket();
    let refusal = start_worker(&evb, &config, socket.as_raw_fd(), 300, 256, 256, false);
    assert!(refusal.null, "a worker started with index 300");
    let reason = refusal.reason(256);
    assert!(
        reason
            .as_deref()
            .is_some_and(|r| r.contains("out of range")),
        "the reason for index 300 is {reason:?}, not one that says \"out of range\""
    );
}

#[test]
fn a_worker_with_a_null_config_is_refused_with_a_reason() {
    let evb = TestEvb::new();
    let socket = udp_socket();
    let refusal = start_worker(&evb, null(), socket.as_raw_fd(), 0, 256, 256, false);
    assert!(refusal.null, "a worker started with a null config");
    let reason = refusal.reason(256);
    assert!(
        reason.as_deref().is_some_and(|r| !r.is_empty()),
        "the reason for a null config is {reason:?}, not a non-empty NUL-terminated text"
    );
}

#[test]
fn a_reason_longer_than_the_capacity_is_cut_with_a_nul_inside_it() {
    const CAPACITY: usize = 8;
    let evb = TestEvb::new();
    let bytes = WorkerConfigBytes::new();
    let config = worker_config(&bytes);
    let full = start_worker(&evb, &config, -1, 0, 256, 256, false)
        .reason(256)
        .expect("the reason for udp_fd -1, in a 256-byte buffer");
    assert!(
        full.len() >= CAPACITY,
        "the reason {full:?} fits in {CAPACITY} bytes, so it cannot show the cut"
    );
    let mut fits = CAPACITY - 1;
    while !full.is_char_boundary(fits) {
        fits -= 1;
    }

    let refusal = start_worker(&evb, &config, -1, 0, 64, CAPACITY, false);
    assert!(refusal.null);
    assert_eq!(
        refusal.reason(CAPACITY).as_deref(),
        Some(&full[..fits]),
        "with capacity {CAPACITY}: the longest prefix of {full:?} that fits with its NUL, at a UTF-8 \
         boundary (buffer {:?})",
        &refusal.buffer[..CAPACITY]
    );
    assert!(
        refusal.buffer[CAPACITY..].iter().all(|&b| b == UNWRITTEN),
        "bytes past the capacity were written: {:?}",
        &refusal.buffer[CAPACITY..]
    );
}

/// The host's work budget is sliced by the first worker with a nonzero budget that starts: a worker
/// whose start fails (here on its certificate, after the budget is read) leaves none behind.
#[test]
fn a_worker_that_fails_to_start_leaves_no_work_budget_on_the_host() {
    let evb = TestEvb::new();
    let mut bytes = WorkerConfigBytes::new();
    bytes.cert = b"not a certificate".to_vec();
    let mut config = worker_config(&bytes);
    config.work_budget_us = 1;
    let socket = udp_socket();
    let refusal = start_worker(&evb, &config, socket.as_raw_fd(), 0, 256, 256, false);
    assert!(
        refusal.null,
        "a worker started with a malformed certificate"
    );

    let budget = evb.host().work_budget(Duration::from_micros(250));
    let now = Instant::now();
    budget.open(now);
    assert_eq!(
        budget.deadline(),
        Some(now + Duration::from_micros(250)),
        "the failed start's 1 us slice stayed on the host"
    );
}

#[test]
fn a_null_or_empty_error_buffer_still_refuses_the_worker_and_gets_no_write() {
    let evb = TestEvb::new();
    let bytes = WorkerConfigBytes::new();
    let config = worker_config(&bytes);

    let null_buffer = start_worker(&evb, &config, -1, 0, 64, 64, true);
    assert!(
        null_buffer.null,
        "a worker started with udp_fd -1 and a null buffer"
    );
    let empty = start_worker(&evb, &config, -1, 0, 64, 0, false);
    assert!(empty.null, "a worker started with udp_fd -1 and capacity 0");
    assert!(
        empty.buffer.iter().all(|&b| b == UNWRITTEN),
        "capacity 0 got a write: {:?}",
        empty.buffer
    );

    // The same refusal with room for its reason writes it, so the two calls above had one to give.
    let written = start_worker(&evb, &config, -1, 0, 64, 64, false);
    assert!(
        written.reason(64).is_some_and(|r| !r.is_empty()),
        "no reason in a 64-byte buffer: {:?}",
        written.buffer
    );
}

#[test]
fn write_reason_cuts_a_reason_inside_a_character_before_that_character() {
    // "\u{e9}" is two bytes in UTF-8, so "a\u{e9}!" is 4: capacity 3 has room for "a", half of the
    // "\u{e9}" and the NUL, and gets "a" alone.
    let reason = "a\u{e9}!";
    for (capacity, want) in [
        (1, ""),
        (2, "a"),
        (3, "a"),
        (4, "a\u{e9}"),
        (5, "a\u{e9}!"),
        (8, "a\u{e9}!"),
    ] {
        let mut buffer = [UNWRITTEN; 8];
        // SAFETY: the buffer is writable for 8 bytes, and every capacity here is at most 8.
        unsafe { write_reason(buffer.as_mut_ptr().cast::<c_char>(), capacity, reason) };
        let end = buffer[..capacity]
            .iter()
            .position(|&b| b == 0)
            .unwrap_or_else(|| panic!("no NUL within capacity {capacity}: {buffer:?}"));
        assert_eq!(
            &buffer[..end],
            want.as_bytes(),
            "capacity {capacity}: {buffer:?}"
        );
        assert!(
            buffer[end + 1..].iter().all(|&b| b == UNWRITTEN),
            "capacity {capacity}: bytes past the NUL were written: {buffer:?}"
        );
    }
}
