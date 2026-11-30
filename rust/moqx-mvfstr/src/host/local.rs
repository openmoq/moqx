// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.
//
// Portions of this file are derived from mvfstr (https://github.com/meta/mvfst, directory mvfstr),
// which carries this notice:
//
// MIT License
//
// Copyright (c) Meta Platforms, Inc. and affiliates.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

//! [`EvbLocalHost`]: the crate's Roxygen `LocalHost` on a folly EventBase.
//!
//! `spawn_local` never polls inline: a spawned task first runs in a later pump. A wake on the owner
//! thread during a pump queues the task for that pump, unless the task was already polled in it (a
//! self-wake, or a wake after its poll), which waits for the next pump: normally the next loop
//! iteration's, after its epoll pass, but a pump C++ makes again in the same iteration
//! (`MvfstrWorker::forceRelease`) polls it there. Any other wake, from another thread or from the owner thread outside a pump, pushes the
//! task onto the host's MPSC queue and writes the host's eventfd, whose readiness makes the C++
//! host pump; each pump reads the eventfd before it pops the queue. `now()` reads CLOCK_MONOTONIC;
//! `wheel_timer()` is armed on timerfd W.

use std::cell::Cell;
use std::cell::RefCell;
use std::collections::VecDeque;
use std::future::Future;
use std::io;
use std::os::fd::AsRawFd;
use std::os::fd::FromRawFd;
use std::os::fd::OwnedFd;
use std::os::fd::RawFd;
use std::panic::AssertUnwindSafe;
use std::panic::catch_unwind;
use std::pin::Pin;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::PoisonError;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::task::Context;
use std::task::Poll;
use std::task::Wake;
use std::task::Waker;
use std::thread::ThreadId;
use std::time::Duration;
use std::time::Instant;

use roxygen_runtime::host::LocalFuture;
use roxygen_runtime::host::LocalHost;
use roxygen_runtime::host::timer::Expiry;
use roxygen_runtime::host::timer::Timeout;
use roxygen_runtime::host::timer::WheelTimer;
use roxygen_runtime::thread::current_id;

use super::timer::Timerfd;
use super::timer::WheelWake;

/// The tick of the host's wheel, as the Roxygen worker's. The wheel arms timerfd W at the earliest
/// exact deadline, so the tick sets bucket width, not lateness.
pub const WHEEL_TICK: Duration = Duration::from_millis(1);

/// A task's slot index and generation.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct TaskKey {
    index: u32,
    generation: u32,
}

/// What wakers on any thread share with the host.
struct WakeShared {
    owner: ThreadId,
    /// Whether the owner thread is inside this host's pump; read only on the owner thread.
    pumping: AtomicBool,
    /// Tasks woken outside the pump's own queue: the MPSC queue.
    queue: Mutex<Vec<TaskKey>>,
    /// Set by the first wake since the pump last cleared it; that wake writes the eventfd.
    notified: AtomicBool,
    eventfd: OwnedFd,
}

impl WakeShared {
    fn push(&self, key: TaskKey) {
        self.queue
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .push(key);
        // A wake on the owner thread inside the pump needs no eventfd: the pump drains the queue
        // before it polls each task and checks it before it returns.
        if current_id() == self.owner && self.pumping.load(Ordering::Relaxed) {
            return;
        }
        self.notify();
    }

    /// Makes the C++ host pump: the first notification since the pump last cleared the flag writes
    /// the eventfd.
    fn notify(&self) {
        if self.notified.swap(true, Ordering::SeqCst) {
            return;
        }
        let one = 1u64.to_ne_bytes();
        // SAFETY: writes 8 bytes from a live buffer to the host's eventfd, which lives as long as
        // this struct. A full counter (EAGAIN) already reports the fd readable.
        let _ = unsafe { libc::write(self.eventfd.as_raw_fd(), one.as_ptr().cast(), one.len()) };
    }

    /// Swaps the queue with `spare`, an empty vector, so both keep their capacity.
    fn swap_queue(&self, spare: &mut Vec<TaskKey>) {
        std::mem::swap(
            &mut *self.queue.lock().unwrap_or_else(PoisonError::into_inner),
            spare,
        );
    }

    fn clear(&self) {
        self.queue
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .clear();
    }

    fn is_empty(&self) -> bool {
        self.queue
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .is_empty()
    }
}

/// One task's waker: `scheduled` keeps the task in a queue at most once.
struct TaskWaker {
    key: TaskKey,
    scheduled: AtomicBool,
    shared: Arc<WakeShared>,
}

impl Wake for TaskWaker {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        if !self.scheduled.swap(true, Ordering::AcqRel) {
            self.shared.push(self.key);
        }
    }
}

struct Task {
    /// `None` while the task is being polled.
    future: Option<LocalFuture>,
    waker: Waker,
    flag: Arc<TaskWaker>,
    /// The last pump that polled the task.
    last_pump: u64,
}

struct Slot {
    generation: u32,
    task: Option<Task>,
}

/// A task waiting in `yield_to_io` for an epoll pass.
struct Yielder {
    /// The EventBase iteration in which it began waiting.
    iteration: u64,
    state: Rc<YieldState>,
}

/// What a `yield_to_io` future shares with the host while it waits.
#[derive(Default)]
struct YieldState {
    done: Cell<bool>,
    /// The waker of the future's latest poll.
    waker: RefCell<Option<Waker>>,
}

/// The Roxygen `LocalHost` of one IO EventBase, owned by its [`EvbHost`](super::EvbHost).
pub struct EvbLocalHost {
    shared: Arc<WakeShared>,
    slots: RefCell<Vec<Slot>>,
    free: RefCell<Vec<u32>>,
    /// Tasks to poll in this pump.
    ready: RefCell<VecDeque<TaskKey>>,
    /// Tasks woken after their poll in this pump: polled in the next pump.
    deferred: RefCell<Vec<TaskKey>>,
    /// The MPSC queue's other buffer: `drain_queue` swaps it in, so neither allocates in steady
    /// state.
    spare: RefCell<Vec<TaskKey>>,
    yields: Rc<Yields>,
    /// Pumps started; numbers each pump for `Task::last_pump`.
    pumps: Cell<u64>,
    wheel_fd: Rc<Timerfd>,
    wheel: Rc<WheelTimer>,
    /// Set by `shutdown`: later spawns are dropped at once.
    closed: Cell<bool>,
    /// Tasks whose poll panicked; each was dropped.
    panics: Cell<u64>,
}

impl EvbLocalHost {
    /// Creates the host's eventfd, timerfd W and wheel, on the owner thread.
    pub(crate) fn new() -> io::Result<Self> {
        // SAFETY: plain system call with constant flags; the result is checked.
        let fd = unsafe { libc::eventfd(0, libc::EFD_NONBLOCK | libc::EFD_CLOEXEC) };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: `fd` is a new descriptor that nothing else owns.
        let eventfd = unsafe { OwnedFd::from_raw_fd(fd) };
        let wheel_fd = Rc::new(Timerfd::new()?);
        let wheel = WheelTimer::new(
            WHEEL_TICK,
            Instant::now(),
            Box::new(WheelWake(Rc::clone(&wheel_fd))),
        );
        Ok(Self {
            shared: Arc::new(WakeShared {
                owner: current_id(),
                pumping: AtomicBool::new(false),
                queue: Mutex::new(Vec::new()),
                notified: AtomicBool::new(false),
                eventfd,
            }),
            slots: RefCell::new(Vec::new()),
            free: RefCell::new(Vec::new()),
            ready: RefCell::new(VecDeque::new()),
            deferred: RefCell::new(Vec::new()),
            spare: RefCell::new(Vec::new()),
            yields: Rc::default(),
            pumps: Cell::new(0),
            wheel_fd,
            wheel,
            closed: Cell::new(false),
            panics: Cell::new(0),
        })
    }

    pub(crate) fn eventfd(&self) -> RawFd {
        self.shared.eventfd.as_raw_fd()
    }

    pub(crate) fn wheel_fd(&self) -> RawFd {
        self.wheel_fd.raw_fd()
    }

    /// Tasks spawned and not yet completed or dropped.
    pub fn live_tasks(&self) -> usize {
        self.slots
            .borrow()
            .iter()
            .filter(|slot| slot.task.is_some())
            .count()
    }

    /// Tasks whose poll panicked; the host dropped each.
    pub fn panicked_tasks(&self) -> u64 {
        self.panics.get()
    }

    /// Starts a pump on the owner thread: owner-thread wakes until [`end_pump`](Self::end_pump)
    /// go to the queue without the eventfd. `eventfd_ready` says the eventfd's bit was set, so the
    /// pump reads it, before it pops the queue. `new_iteration` says the EventBase has made an
    /// epoll pass since the last pump, which completes the earlier iterations' `yield_to_io`s.
    pub(crate) fn begin_pump(&self, evb_iteration: u64, eventfd_ready: bool, new_iteration: bool) {
        self.shared.pumping.store(true, Ordering::Relaxed);
        self.pumps.set(self.pumps.get() + 1);
        self.yields.iteration.set(evb_iteration);
        if eventfd_ready {
            let mut counter = [0u8; 8];
            // SAFETY: the kernel writes at most 8 bytes, the size of `counter`; EAGAIN is fine.
            let _ = unsafe {
                libc::read(
                    self.shared.eventfd.as_raw_fd(),
                    counter.as_mut_ptr().cast(),
                    counter.len(),
                )
            };
        }
        // After the read: a wake that finds the flag set has its eventfd write pending or done, and
        // its task in the queue before the drain below.
        self.shared.notified.store(false, Ordering::SeqCst);
        self.ready
            .borrow_mut()
            .extend(self.deferred.borrow_mut().drain(..));
        if new_iteration {
            self.complete_yields(evb_iteration);
        }
    }

    /// Timerfd W fired: expires the wheel at the current time. Outside any task poll.
    pub(crate) fn expire_wheel(&self) {
        self.wheel_fd.clear();
        self.wheel.expire(Instant::now());
    }

    /// Polls ready tasks in wake order, each at most once in this pump, until none is ready or
    /// `stop()` says to leave the rest for the next pump (a closed work budget, checked before each
    /// poll).
    pub(crate) fn run(&self, stop: impl Fn() -> bool) {
        let pump = self.pumps.get();
        loop {
            self.drain_queue(pump);
            if stop() {
                break;
            }
            let Some(key) = self.ready.borrow_mut().pop_front() else {
                break;
            };
            self.poll_task(key, pump);
        }
    }

    /// Ends the pump; returns whether work is left for another pump: ready, deferred or queued
    /// tasks, or `yield_to_io`s waiting for an epoll pass.
    pub(crate) fn end_pump(&self) -> bool {
        self.shared.pumping.store(false, Ordering::Relaxed);
        // Tasks left unpolled go ahead of those this pump polled and that woke again, so a task
        // that closes the slice in every poll cannot keep the others from running.
        {
            let mut ready = self.ready.borrow_mut();
            let mut deferred = self.deferred.borrow_mut();
            ready.extend(deferred.drain(..));
            deferred.extend(ready.drain(..));
        }
        !self.deferred.borrow().is_empty()
            || !self.yields.waiting.borrow().is_empty()
            || !self.shared.is_empty()
    }

    /// Stops the wheel and drops every task, on the owner thread; later spawns are dropped at once.
    pub(crate) fn shutdown(&self) {
        self.closed.set(true);
        self.wheel.stop();
        let waiting = std::mem::take(&mut *self.yields.waiting.borrow_mut());
        drop(waiting);
        loop {
            let futures: Vec<LocalFuture> = self
                .slots
                .borrow_mut()
                .iter_mut()
                .filter_map(|slot| slot.task.take().and_then(|task| task.future))
                .collect();
            if futures.is_empty() {
                break;
            }
            // Dropped with no borrow held: a drop may spawn, wake or deregister.
            for future in futures {
                if catch_unwind(AssertUnwindSafe(move || drop(future))).is_err() {
                    self.panics.set(self.panics.get() + 1);
                }
            }
        }
        self.ready.borrow_mut().clear();
        self.deferred.borrow_mut().clear();
        self.shared.clear();
    }

    /// Moves queued tasks to the ready queue, or to the deferred list if this pump polled them.
    fn drain_queue(&self, pump: u64) {
        let mut keys = self.spare.borrow_mut();
        self.shared.swap_queue(&mut keys);
        if keys.is_empty() {
            return;
        }
        let slots = self.slots.borrow();
        let mut ready = self.ready.borrow_mut();
        let mut deferred = self.deferred.borrow_mut();
        for key in keys.drain(..) {
            let Some(task) = slots
                .get(key.index as usize)
                .filter(|slot| slot.generation == key.generation)
                .and_then(|slot| slot.task.as_ref())
            else {
                continue;
            };
            if task.last_pump == pump {
                deferred.push(key);
            } else {
                ready.push_back(key);
            }
        }
    }

    fn poll_task(&self, key: TaskKey, pump: u64) {
        let (mut future, waker) = {
            let mut slots = self.slots.borrow_mut();
            let Some(task) = slots
                .get_mut(key.index as usize)
                .filter(|slot| slot.generation == key.generation)
                .and_then(|slot| slot.task.as_mut())
            else {
                return;
            };
            let Some(future) = task.future.take() else {
                return;
            };
            task.last_pump = pump;
            // Cleared before the poll, so a wake during it queues the task again. A swap, not a
            // store: a wake that found the flag still set queued nothing and relies on this poll
            // to see what it published, so the clear must acquire that wake's release.
            task.flag.scheduled.swap(false, Ordering::AcqRel);
            (future, task.waker.clone())
        };
        let mut cx = Context::from_waker(&waker);
        let polled = catch_unwind(AssertUnwindSafe(|| future.as_mut().poll(&mut cx)));
        match polled {
            Ok(Poll::Pending) => {
                let mut slots = self.slots.borrow_mut();
                if let Some(task) = slots[key.index as usize].task.as_mut() {
                    task.future = Some(future);
                    return;
                }
                drop(slots);
                drop(future);
            }
            Ok(Poll::Ready(())) => {
                self.remove(key);
                drop(future);
            }
            Err(_) => {
                self.panics.set(self.panics.get() + 1);
                self.remove(key);
                if catch_unwind(AssertUnwindSafe(move || drop(future))).is_err() {
                    self.panics.set(self.panics.get() + 1);
                }
            }
        }
    }

    fn remove(&self, key: TaskKey) {
        let task = {
            let mut slots = self.slots.borrow_mut();
            let slot = &mut slots[key.index as usize];
            if slot.generation != key.generation {
                return;
            }
            slot.generation = slot.generation.wrapping_add(1);
            slot.task.take()
        };
        if task.is_some() {
            self.free.borrow_mut().push(key.index);
        }
        drop(task);
    }

    fn complete_yields(&self, evb_iteration: u64) {
        let done: Vec<Yielder> = {
            let mut waiting = self.yields.waiting.borrow_mut();
            let (done, still) = waiting
                .drain(..)
                .partition(|yielder| yielder.iteration < evb_iteration);
            *waiting = still;
            done
        };
        for yielder in done {
            yielder.state.done.set(true);
            let waker = yielder.state.waker.take();
            if let Some(waker) = waker {
                waker.wake();
            }
        }
    }
}

impl LocalHost for EvbLocalHost {
    fn spawn_local(&self, future: LocalFuture) {
        if self.closed.get() {
            drop(future);
            return;
        }
        let index = self.free.borrow_mut().pop().unwrap_or_else(|| {
            let mut slots = self.slots.borrow_mut();
            slots.push(Slot {
                generation: 0,
                task: None,
            });
            u32::try_from(slots.len() - 1).expect("fewer than 2^32 tasks")
        });
        let generation = self.slots.borrow()[index as usize].generation;
        let key = TaskKey { index, generation };
        let flag = Arc::new(TaskWaker {
            key,
            scheduled: AtomicBool::new(false),
            shared: Arc::clone(&self.shared),
        });
        let waker = Waker::from(Arc::clone(&flag));
        self.slots.borrow_mut()[index as usize].task = Some(Task {
            future: Some(future),
            waker: waker.clone(),
            flag,
            last_pump: 0,
        });
        // Queued like any wake: polled later in this pump, or, outside a pump, in the pump the
        // eventfd brings.
        waker.wake();
    }

    fn now(&self) -> Instant {
        Instant::now()
    }

    fn sleep_until(&self, deadline: Instant) -> LocalFuture {
        Box::pin(WheelSleep {
            deadline,
            timeout: Timeout::with_wheel(Rc::clone(&self.wheel)),
            scheduled: false,
        })
    }

    fn yield_to_io(&self) -> LocalFuture {
        Box::pin(YieldToIo {
            yields: Rc::clone(&self.yields),
            state: None,
        })
    }

    fn wheel_timer(&self) -> Option<Rc<WheelTimer>> {
        Some(Rc::clone(&self.wheel))
    }
}

/// `sleep_until` on the host's wheel: one timeout slot, scheduled at the first poll. A deadline
/// already past at the first poll is ready at once. A sleep whose wheel stopped (host shutdown)
/// never resolves; the host drops it with its task.
struct WheelSleep {
    deadline: Instant,
    timeout: Timeout,
    scheduled: bool,
}

impl Future for WheelSleep {
    type Output = ();

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<()> {
        let this = &mut *self;
        if !this.scheduled {
            if this.deadline <= Instant::now() {
                return Poll::Ready(());
            }
            this.timeout.schedule_at(this.deadline, cx.waker());
            this.scheduled = true;
        }
        match this.timeout.poll_expired(cx) {
            Poll::Ready(Expiry::Elapsed) => Poll::Ready(()),
            Poll::Ready(Expiry::Stopped) | Poll::Pending => Poll::Pending,
        }
    }
}

/// The `yield_to_io`s waiting for an epoll pass, shared with their futures.
#[derive(Default)]
struct Yields {
    waiting: RefCell<Vec<Yielder>>,
    /// The `evb_iteration` of the current or last pump.
    iteration: Cell<u64>,
}

/// `yield_to_io`: pending until a pump in a later EventBase iteration than the one that first
/// polled it, so until after an epoll pass.
struct YieldToIo {
    yields: Rc<Yields>,
    state: Option<Rc<YieldState>>,
}

impl Future for YieldToIo {
    type Output = ();

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<()> {
        if let Some(state) = &self.state {
            if state.done.get() {
                return Poll::Ready(());
            }
            state.waker.replace(Some(cx.waker().clone()));
            return Poll::Pending;
        }
        let state = Rc::new(YieldState::default());
        state.waker.replace(Some(cx.waker().clone()));
        self.yields.waiting.borrow_mut().push(Yielder {
            iteration: self.yields.iteration.get(),
            state: Rc::clone(&state),
        });
        self.state = Some(state);
        Poll::Pending
    }
}

#[cfg(test)]
#[path = "local_tests.rs"]
mod tests;
