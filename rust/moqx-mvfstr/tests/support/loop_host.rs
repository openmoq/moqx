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

//! `LoopHost`: a single-threaded Roxygen `LocalHost` over an mvfstr `ManualHost`, run by hand from
//! the test thread, for the worker and the client drivers alike.
//!
//! Modeled on mvfstr tperf's manual `Loop` (`mvfstr/crates/tperf/src/manual.rs`, MIT), which is
//! crate-private. Unlike it, a `LoopHost` is not run to completion: the test runs the ready tasks
//! with [`LoopHost::run_ready`] and polls the host with [`LoopHost::poll_io`], so the worker's work
//! happens only inside the pumps the test makes. Wakes go through one queue per loop (no
//! thread-local state), so several loops can share the test thread.

use std::cell::Cell;
use std::cell::OnceCell;
use std::cell::RefCell;
use std::future::poll_fn;
use std::rc::Rc;
use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::AtomicBool;
use std::sync::atomic::Ordering;
use std::task::Context;
use std::task::Poll;
use std::task::Wake;
use std::task::Waker;
use std::thread;
use std::thread::ThreadId;
use std::time::Duration;
use std::time::Instant;

use mvfstr_io::ManualHost;
use mvfstr_io::Notifier;
use roxygen_runtime::driver::WorkerDriver;
use roxygen_runtime::host::Host;
use roxygen_runtime::host::LocalFuture;
use roxygen_runtime::host::LocalHost;
use roxygen_runtime::host::timer::Timeout;
use roxygen_runtime::host::timer::WheelTimer;
use roxygen_runtime::host::timer::WheelWakeup;
use roxygen_runtime::worker::WorkerContext;
use roxygen_runtime::worker::WorkerHandle;

/// The wheel's tick, as a managed worker's.
pub const WHEEL_TICK: Duration = Duration::from_millis(1);

/// Task polls one [`LoopHost::run_ready`] makes at most; a loop that is still busy after them has a
/// task that wakes itself without end.
const MAX_POLLS: usize = 1_000_000;

/// A loop, cheap to clone; every clone is the same loop.
#[derive(Clone)]
pub struct LoopHost(Rc<Loop>);

struct Loop {
    io: ManualHost,
    shared: Arc<Shared>,
    tasks: RefCell<Vec<Option<Task>>>,
    free: RefCell<Vec<usize>>,
    spawned: RefCell<Vec<LocalFuture>>,
    wheel: OnceCell<Rc<WheelTimer>>,
    wake_at: Rc<Cell<Option<Instant>>>,
    io_polls: Rc<Cell<u64>>,
    yielders: Rc<RefCell<Vec<Waker>>>,
}

/// The state that wakers on any thread reach.
struct Shared {
    ready: Mutex<Vec<usize>>,
    owner: ThreadId,
    notifier: Notifier,
}

struct Task {
    future: LocalFuture,
    wake: Arc<TaskWake>,
    waker: Waker,
}

struct TaskWake {
    index: usize,
    queued: AtomicBool,
    shared: Arc<Shared>,
}

impl Wake for TaskWake {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        if self.queued.swap(true, Ordering::AcqRel) {
            return;
        }
        self.shared
            .ready
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .push(self.index);
        if thread::current().id() != self.shared.owner {
            self.shared.notifier.notify();
        }
    }
}

impl LoopHost {
    /// Creates a loop on the calling thread.
    pub fn new() -> Self {
        let io = ManualHost::new().expect("an epoll instance");
        let notifier = io.notifier();
        Self(Rc::new(Loop {
            io,
            shared: Arc::new(Shared {
                ready: Mutex::new(Vec::new()),
                owner: thread::current().id(),
                notifier,
            }),
            tasks: RefCell::new(Vec::new()),
            free: RefCell::new(Vec::new()),
            spawned: RefCell::new(Vec::new()),
            wheel: OnceCell::new(),
            wake_at: Rc::new(Cell::new(None)),
            io_polls: Rc::new(Cell::new(0)),
            yielders: Rc::new(RefCell::new(Vec::new())),
        }))
    }

    /// The `IoHost` the loop polls, for the backends of drivers spawned on it.
    pub fn io(&self) -> ManualHost {
        self.0.io.clone()
    }

    /// Starts a Roxygen worker on the loop and returns its handle and its context, on which
    /// endpoint drivers are spawned.
    pub fn worker(&self) -> (WorkerHandle, WorkerContext) {
        let host = Host::new(self.0.clone() as Rc<dyn LocalHost>);
        let (handle, driver) = WorkerDriver::with_host(64, host).expect("a worker driver");
        let context = driver.context().clone();
        self.0.spawned.borrow_mut().push(Box::pin(driver));
        self.run_ready();
        (handle, context)
    }

    /// Polls the host once, waiting up to `timeout`, wakes the tasks that yielded to it, and
    /// expires the wheel if its wakeup is due. Returns the number of readiness events.
    pub fn poll_io(&self, timeout: Option<Duration>) -> usize {
        let timeout = match (timeout, self.0.wake_at.get()) {
            (Some(t), Some(at)) => Some(t.min(at.saturating_duration_since(Instant::now()))),
            (t, _) => t,
        };
        let n = self.0.io.poll(timeout).expect("the host polls");
        self.0.io_polls.set(self.0.io_polls.get() + 1);
        for waker in self.0.yielders.take() {
            waker.wake();
        }
        self.expire();
        n
    }

    /// Runs ready tasks until none is ready, without polling the host except for tasks that
    /// yield to it (each such round polls it without blocking).
    pub fn run_ready(&self) {
        let mut polls = 0;
        let mut batch = Vec::new();
        loop {
            for future in self.0.spawned.take() {
                self.admit(future);
            }
            self.expire();
            batch.append(
                &mut self
                    .0
                    .shared
                    .ready
                    .lock()
                    .unwrap_or_else(|poisoned| poisoned.into_inner()),
            );
            if batch.is_empty() {
                if self.0.yielders.borrow().is_empty() {
                    return;
                }
                self.poll_io(Some(Duration::ZERO));
                continue;
            }
            for index in batch.drain(..) {
                self.poll_task(index);
                polls += 1;
            }
            assert!(polls < MAX_POLLS, "a task of the loop never settles");
        }
    }

    /// Drops every task, which breaks the cycle from the tasks through the host back to the loop.
    pub fn close(&self) {
        let tasks = self.0.tasks.take();
        let spawned = self.0.spawned.take();
        drop((tasks, spawned));
    }

    fn expire(&self) {
        if let Some(at) = self.0.wake_at.get() {
            let now = Instant::now();
            if now >= at {
                self.0.wake_at.set(None);
                if let Some(wheel) = self.0.wheel.get() {
                    wheel.expire(now);
                }
            }
        }
    }

    fn admit(&self, future: LocalFuture) {
        let index = self.0.free.borrow_mut().pop().unwrap_or_else(|| {
            let mut tasks = self.0.tasks.borrow_mut();
            tasks.push(None);
            tasks.len() - 1
        });
        let wake = Arc::new(TaskWake {
            index,
            queued: AtomicBool::new(true),
            shared: Arc::clone(&self.0.shared),
        });
        let waker = Waker::from(Arc::clone(&wake));
        self.0.tasks.borrow_mut()[index] = Some(Task {
            future,
            wake,
            waker,
        });
        self.0
            .shared
            .ready
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .push(index);
    }

    fn poll_task(&self, index: usize) {
        let Some(mut task) = self
            .0
            .tasks
            .borrow_mut()
            .get_mut(index)
            .and_then(Option::take)
        else {
            return;
        };
        task.wake.queued.store(false, Ordering::Release);
        let mut cx = Context::from_waker(&task.waker);
        if task.future.as_mut().poll(&mut cx).is_ready() {
            self.0.free.borrow_mut().push(index);
            return;
        }
        self.0.tasks.borrow_mut()[index] = Some(task);
    }
}

impl Default for LoopHost {
    fn default() -> Self {
        Self::new()
    }
}

impl LocalHost for Loop {
    fn spawn_local(&self, future: LocalFuture) {
        self.spawned.borrow_mut().push(future);
    }

    fn now(&self) -> Instant {
        Instant::now()
    }

    fn sleep_until(&self, deadline: Instant) -> LocalFuture {
        let mut timeout = Timeout::with_wheel(self.wheel());
        let mut armed = false;
        Box::pin(poll_fn(move |cx| {
            if !armed {
                timeout.schedule_at(deadline, cx.waker());
                armed = true;
            }
            timeout.poll_expired(cx).map(drop)
        }))
    }

    fn yield_to_io(&self) -> LocalFuture {
        let polls = Rc::clone(&self.io_polls);
        let yielders = Rc::clone(&self.yielders);
        let after = polls.get();
        Box::pin(poll_fn(move |cx| {
            if polls.get() > after {
                return Poll::Ready(());
            }
            yielders.borrow_mut().push(cx.waker().clone());
            Poll::Pending
        }))
    }

    fn wheel_timer(&self) -> Option<Rc<WheelTimer>> {
        Some(self.wheel())
    }
}

impl Loop {
    fn wheel(&self) -> Rc<WheelTimer> {
        let wheel = self.wheel.get_or_init(|| {
            WheelTimer::new(
                WHEEL_TICK,
                Instant::now(),
                Box::new(Wakeup(Rc::clone(&self.wake_at))),
            )
        });
        Rc::clone(wheel)
    }
}

struct Wakeup(Rc<Cell<Option<Instant>>>);

impl WheelWakeup for Wakeup {
    fn arm(&self, deadline: Instant) {
        self.0.set(Some(deadline));
    }

    fn disarm(&self) {
        self.0.set(None);
    }
}
