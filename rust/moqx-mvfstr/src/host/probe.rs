// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Test-only probes of the EventBase host.
//!
//! Built under the cargo feature `host-probe`, in the second archive CMake builds when
//! `MOQX_BUILD_TESTS` is on (only test executables link it), and in the crate's own unit tests. The
//! gtests in `test/transport/mvfstr` drive the probes on a real folly EventBase through the
//! `moqx_mvfstr_probe_*` entries in `ffi.rs`; `local_tests.rs` drives them on a stand-in loop. Each
//! probe runs a small task on the host through the traits mvfstr's driver and Roxygen use
//! (`LocalHost`, `IoHost`, `Readiness`), so the tests exercise the host the crate ships. A probe is
//! made, read and dropped on the host's owner thread, except where a method says otherwise.

use std::cell::Cell;
use std::cell::RefCell;
use std::future::Future;
use std::future::poll_fn;
use std::io;
use std::os::fd::BorrowedFd;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::PoisonError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::AtomicU32;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::task::Poll;
use std::task::Waker;
use std::thread;
use std::thread::ThreadId;
use std::time::Duration;
use std::time::Instant;

use bytes::Bytes;
use mvfstr_io::Interest;
use mvfstr_io::IoHost;
use mvfstr_io::Readiness;
use roxygen_runtime::host::LocalHost;

use super::EvbHost;
use super::EvbIoHost;
use super::io::EvbRegistration;

/// [`PumpProbe::panic_at`]: panic before any worker takes its ops, so no payload is adopted
/// (`MOQX_MVFSTR_PROBE_PANIC_BEFORE_STAGE`).
pub const PANIC_BEFORE_STAGE: u32 = 1;
/// [`PumpProbe::panic_at`]: panic once every worker's output is collected
/// (`MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECT`).
pub const PANIC_AFTER_COLLECT: u32 = 2;
/// [`PumpProbe::panic_at`]: panic once every worker's output is collected, in the first pump
/// whose output carries a segment (`MOQX_MVFSTR_PROBE_PANIC_AFTER_COLLECTING_A_SEGMENT`).
pub const PANIC_AFTER_COLLECTING_A_SEGMENT: u32 = 3;

/// The point at which the next pump of every host in the process panics ([`panic_every_pump`]);
/// 0 when disarmed.
static PANIC_EVERY_HOST: AtomicU32 = AtomicU32::new(0);

/// Makes the next pump of every host in the process that reaches `point` panic there, as
/// [`PumpProbe::panic_at`] does for one host; only [`PANIC_BEFORE_STAGE`] is taken. A host whose
/// pump failed pumps no more, so each host fails once. 0 disarms. Any thread.
pub fn panic_every_pump(point: u32) {
    PANIC_EVERY_HOST.store(point, Ordering::Relaxed);
}

/// Test-only failures and events of the host's pumps ([`EvbHost::pump_workers`]): a panic inside
/// `moqx_mvfstr_pump` outside any task poll, which `guard` would otherwise see only after a bug,
/// and events appended to a pump's output as if a worker had produced them, each with the bytes of
/// the segment it carries, if any.
#[derive(Default)]
pub struct PumpProbe {
    panic_at: Cell<u32>,
    injected: RefCell<Vec<(crate::ffi::Event, Option<Bytes>)>>,
    /// The segments added to the output of the pump in progress, whose tokens C++ gets only when
    /// that pump returns.
    unhanded: RefCell<Vec<crate::ffi::Segment>>,
}

impl PumpProbe {
    /// Makes the first later pump that reaches `point` (a `PANIC_*` value) panic there, once; 0
    /// disarms.
    pub fn panic_at(&self, point: u32) {
        self.panic_at.set(point);
    }

    /// Appends `event` to the events of the next pump, after the workers' own. Its segment and
    /// address indices are not rebased, so it should carry none.
    pub fn inject(&self, event: crate::ffi::Event) {
        self.injected.borrow_mut().push((event, None));
    }

    /// Appends `event` to the events of the next pump, after the workers' own, with a new ingress
    /// segment that holds `bytes` (its own token, as the workers' segments have); the segment's
    /// index in that pump's output replaces `event.a`, as for a STREAM_DATA or DATAGRAM event.
    pub fn inject_with_segment(&self, event: crate::ffi::Event, bytes: Bytes) {
        self.injected.borrow_mut().push((event, Some(bytes)));
    }

    pub(crate) fn before_stage(&self) {
        // The last pump returned, and handed its output to C++.
        self.unhanded.borrow_mut().clear();
        if self.panic_at.get() == PANIC_BEFORE_STAGE {
            self.panic_at.set(0);
            panic!("host probe: a pump panics before staging");
        }
        if PANIC_EVERY_HOST.load(Ordering::Relaxed) == PANIC_BEFORE_STAGE {
            panic!("host probe: every host's pump panics before staging");
        }
    }

    pub(crate) fn after_collect(&self, out: &mut super::workers::Merged) {
        for (mut event, bytes) in self.injected.borrow_mut().drain(..) {
            if let Some(bytes) = bytes {
                event.a = out.segments.len() as u64;
                let segment = crate::ffi::segment(bytes);
                out.segments.push(segment);
                self.unhanded.borrow_mut().push(segment);
            }
            out.events.push(event);
        }
        let point = self.panic_at.get();
        if point == PANIC_AFTER_COLLECT
            || (point == PANIC_AFTER_COLLECTING_A_SEGMENT && !out.segments.is_empty())
        {
            self.panic_at.set(0);
            panic!("host probe: a pump panics after collecting");
        }
    }

    /// Calls `f` with the segments added to the output of a pump that failed, for
    /// [`EvbHost::fail`] to free their tokens.
    pub(crate) fn unhanded_segments(&self, mut f: impl FnMut(&mut Vec<crate::ffi::Segment>)) {
        f(&mut self.unhanded.borrow_mut());
    }
}

/// Counters of a [`Storm`]; the C ABI's `moqx_mvfstr_probe_storm_counts_info`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StormCounts {
    /// Polls of every task, spurious ones included.
    pub polls: u64,
    /// Tasks polled at least once, which stored their waker.
    pub parked: u64,
    /// Tasks that ran after their wake, each counted once.
    pub ran: u64,
    /// Polls of a task after it had completed.
    pub reran: u64,
    /// Polls of a parked task that had not been woken.
    pub spurious: u64,
    /// Polls on a thread other than the host's owner thread.
    pub off_owner: u64,
}

/// Counting tasks woken from any thread: the spawn, cross-thread wake and wake-storm tests.
///
/// [`Storm::new`] spawns `tasks` tasks on the host. At its first poll a task stores its waker and
/// returns pending. [`Storm::wake`], on any thread, marks tasks woken and wakes each through its
/// stored waker; a woken task records one run when it is next polled, and completes. A task polled
/// without having been woken stays pending, so a host that polls tasks it was not asked to cannot
/// make up for a lost wake.
pub struct Storm {
    shared: Arc<StormShared>,
}

struct StormShared {
    owner: ThreadId,
    slots: Box<[Slot]>,
    polls: AtomicU64,
    parked: AtomicU64,
    ran: AtomicU64,
    reran: AtomicU64,
    spurious: AtomicU64,
    off_owner: AtomicU64,
}

#[derive(Default)]
struct Slot {
    waker: Mutex<Option<Waker>>,
    woken: AtomicBool,
}

impl Storm {
    /// Spawns `tasks` counting tasks on `host`'s `LocalHost`. Owner thread.
    pub fn new(host: &EvbHost, tasks: usize) -> Self {
        let shared = Arc::new(StormShared {
            owner: thread::current().id(),
            slots: (0..tasks).map(|_| Slot::default()).collect(),
            polls: AtomicU64::new(0),
            parked: AtomicU64::new(0),
            ran: AtomicU64::new(0),
            reran: AtomicU64::new(0),
            spurious: AtomicU64::new(0),
            off_owner: AtomicU64::new(0),
        });
        let local = host.local();
        for index in 0..tasks {
            local.spawn_local(Box::pin(storm_task(Arc::clone(&shared), index)));
        }
        Self { shared }
    }

    /// Wakes tasks `first..first + count` (clamped to the storm) through their stored wakers. Any
    /// thread. Each task is woken at most once over the storm's life; returns how many tasks this
    /// call woke through a stored waker.
    pub fn wake(&self, first: usize, count: usize) -> usize {
        let slots = &self.shared.slots;
        let start = first.min(slots.len());
        let end = first.saturating_add(count).min(slots.len());
        let mut woken = 0;
        for slot in &slots[start..end] {
            if slot.woken.swap(true, Ordering::AcqRel) {
                continue;
            }
            let waker = slot
                .waker
                .lock()
                .unwrap_or_else(PoisonError::into_inner)
                .clone();
            if let Some(waker) = waker {
                waker.wake();
                woken += 1;
            }
        }
        woken
    }

    /// The counters so far. Any thread.
    pub fn counts(&self) -> StormCounts {
        let s = &self.shared;
        StormCounts {
            polls: s.polls.load(Ordering::Acquire),
            parked: s.parked.load(Ordering::Acquire),
            ran: s.ran.load(Ordering::Acquire),
            reran: s.reran.load(Ordering::Acquire),
            spurious: s.spurious.load(Ordering::Acquire),
            off_owner: s.off_owner.load(Ordering::Acquire),
        }
    }
}

fn storm_task(shared: Arc<StormShared>, index: usize) -> impl Future<Output = ()> + 'static {
    let mut parked = false;
    let mut done = false;
    poll_fn(move |cx| {
        let s = &*shared;
        s.polls.fetch_add(1, Ordering::AcqRel);
        if thread::current().id() != s.owner {
            s.off_owner.fetch_add(1, Ordering::AcqRel);
        }
        if done {
            s.reran.fetch_add(1, Ordering::AcqRel);
            return Poll::Ready(());
        }
        let slot = &s.slots[index];
        // Under the slot's lock, which `Storm::wake` takes after marking the task woken: a wake
        // either is seen here or finds the stored waker.
        let mut waker = slot.waker.lock().unwrap_or_else(PoisonError::into_inner);
        if slot.woken.load(Ordering::Acquire) {
            done = true;
            s.ran.fetch_add(1, Ordering::AcqRel);
            return Poll::Ready(());
        }
        *waker = Some(cx.waker().clone());
        drop(waker);
        if parked {
            s.spurious.fetch_add(1, Ordering::AcqRel);
        } else {
            parked = true;
            s.parked.fetch_add(1, Ordering::AcqRel);
        }
        Poll::Pending
    })
}

/// Sleeps in sequence on the host: the `sleep_until` lateness test.
///
/// A task arms `arms` sleeps one after another, each `sleep_until(now() + delay)` on the host's
/// clock, and records each one's lateness: CLOCK_MONOTONIC (`Instant::now()`) when the task
/// resumed, minus the deadline, in ns, negative when it resumed before the deadline.
pub struct SleepSeries {
    lateness_ns: Rc<RefCell<Vec<i64>>>,
}

impl SleepSeries {
    /// Spawns the sleeping task on `host`'s `LocalHost`. Owner thread.
    pub fn new(host: &EvbHost, arms: usize, delay: Duration) -> Self {
        let lateness_ns = Rc::new(RefCell::new(Vec::with_capacity(arms)));
        let host = Rc::clone(host.local());
        let task_host = Rc::clone(&host);
        let task_lateness = Rc::clone(&lateness_ns);
        host.spawn_local(Box::pin(async move {
            for _ in 0..arms {
                let deadline = task_host.now() + delay;
                task_host.sleep_until(deadline).await;
                let resumed = Instant::now();
                task_lateness
                    .borrow_mut()
                    .push(signed_ns(resumed, deadline));
            }
        }));
        Self { lateness_ns }
    }

    /// Sleeps completed so far.
    pub fn done(&self) -> usize {
        self.lateness_ns.borrow().len()
    }

    /// The lateness of each completed sleep, in ns, in arming order.
    pub fn lateness_ns(&self) -> Vec<i64> {
        self.lateness_ns.borrow().clone()
    }
}

/// `at - deadline` in ns, negative when `at` is before `deadline`, saturating at `i64`'s range.
fn signed_ns(at: Instant, deadline: Instant) -> i64 {
    match at.checked_duration_since(deadline) {
        Some(late) => i64::try_from(late.as_nanos()).unwrap_or(i64::MAX),
        None => {
            i64::try_from(deadline.duration_since(at).as_nanos()).map_or(i64::MIN, |early| -early)
        }
    }
}

/// Counters of a [`YieldRounds`]; the C ABI's `moqx_mvfstr_probe_yield_counts_info`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct YieldCounts {
    /// Rounds that started their `yield_to_io`.
    pub begun: u64,
    /// Rounds whose `yield_to_io` completed.
    pub completed: u64,
    /// Completed rounds during which no epoll pass was marked.
    pub without_epoll_pass: u64,
}

/// Rounds of `yield_to_io` on the host: the yield test.
///
/// A task runs `rounds` rounds. Each round notes the epoll-pass count, awaits `yield_to_io()` and,
/// when it resumes, counts itself completed, and also without a pass if the count has not moved.
/// The count moves only through [`YieldRounds::mark_epoll_pass`], which the test calls from its own
/// handler on an fd it keeps readable, so once per epoll pass of the loop.
pub struct YieldRounds {
    shared: Rc<YieldShared>,
}

#[derive(Default)]
struct YieldShared {
    passes: Cell<u64>,
    counts: Cell<YieldCounts>,
}

impl YieldRounds {
    /// Spawns the yielding task on `host`'s `LocalHost`. Owner thread.
    pub fn new(host: &EvbHost, rounds: u32) -> Self {
        let shared = Rc::new(YieldShared::default());
        let host = Rc::clone(host.local());
        let task_host = Rc::clone(&host);
        let task_shared = Rc::clone(&shared);
        host.spawn_local(Box::pin(async move {
            for _ in 0..rounds {
                let before = task_shared.passes.get();
                task_shared.update(|counts| counts.begun += 1);
                task_host.yield_to_io().await;
                let passed = task_shared.passes.get() != before;
                task_shared.update(|counts| {
                    counts.completed += 1;
                    if !passed {
                        counts.without_epoll_pass += 1;
                    }
                });
            }
        }));
        Self { shared }
    }

    /// Records one epoll pass of the loop.
    pub fn mark_epoll_pass(&self) {
        self.shared.passes.set(self.shared.passes.get() + 1);
    }

    /// The counters so far.
    pub fn counts(&self) -> YieldCounts {
        self.shared.counts.get()
    }
}

impl YieldShared {
    fn update(&self, change: impl FnOnce(&mut YieldCounts)) {
        let mut counts = self.counts.get();
        change(&mut counts);
        self.counts.set(counts);
    }
}

/// Counters of an [`IoWatch`]; the C ABI's `moqx_mvfstr_probe_io_counts_info`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct IoCounts {
    /// Times the task found `Read` set (each time it clears it and waits for the next set).
    pub read_sets: u64,
    /// Times the task found `Write` set (likewise).
    pub write_sets: u64,
}

/// One fd registered with the host's `IoHost`, and a task that counts its readiness: the readable
/// socket and EAGAIN tests.
///
/// At each poll the task counts one read set if it finds `Read` set and one write set if it finds
/// `Write` set, clears what it found and waits for the next set; it never reads or writes the fd.
/// [`IoWatch::watch_writable`] asks the host for write readiness, as `HostBackend` does after a send
/// returned EAGAIN. Dropping the probe drops the registration.
pub struct IoWatch {
    shared: Rc<IoShared>,
}

struct IoShared {
    io: EvbIoHost,
    registration: RefCell<Option<EvbRegistration>>,
    readiness: Readiness,
    counts: Cell<IoCounts>,
}

impl IoWatch {
    /// Registers `fd` with `host`'s `IoHost` and spawns the counting task. Owner thread.
    pub fn new(host: &EvbHost, fd: BorrowedFd<'_>) -> io::Result<Self> {
        let io = host.io();
        let readiness = Readiness::default();
        let registration = io.register(fd, readiness.clone())?;
        let shared = Rc::new(IoShared {
            io,
            registration: RefCell::new(Some(registration)),
            readiness,
            counts: Cell::new(IoCounts::default()),
        });
        let task_shared = Rc::clone(&shared);
        host.local().spawn_local(Box::pin(poll_fn(move |cx| {
            let s = &*task_shared;
            let mut counts = s.counts.get();
            if s.readiness.is_set(Interest::Read) {
                counts.read_sets += 1;
                s.readiness.clear(Interest::Read);
            }
            if s.readiness.is_set(Interest::Write) {
                counts.write_sets += 1;
                s.readiness.clear(Interest::Write);
            }
            s.counts.set(counts);
            s.readiness.wake_when_set(Interest::Read, cx.waker());
            s.readiness.wake_when_set(Interest::Write, cx.waker());
            Poll::<()>::Pending
        })));
        Ok(Self { shared })
    }

    /// Asks the host for one write-readiness report on the fd (`IoHost::watch_writable`).
    pub fn watch_writable(&self) -> io::Result<()> {
        let registration = self.shared.registration.borrow();
        match registration.as_ref() {
            Some(registration) => self.shared.io.watch_writable(registration),
            None => Err(io::Error::from(io::ErrorKind::NotConnected)),
        }
    }

    /// The counters so far.
    pub fn counts(&self) -> IoCounts {
        self.shared.counts.get()
    }
}

impl Drop for IoWatch {
    fn drop(&mut self) {
        *self.shared.registration.borrow_mut() = None;
    }
}
