// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The EventBase host of the crate: the Rust half of one IO EventBase's host.
//!
//! [`EvbHost`] is the C ABI's opaque `moqx_mvfstr_host`, one per IO EventBase. It owns
//! [`EvbLocalHost`], the Roxygen `LocalHost` the crate's drivers and tasks run on, and hands out
//! [`EvbIoHost`], the mvfstr `IoHost` whose socket readiness comes from the C++ host's folly
//! handlers through `PumpIn::ready_mask`, and [`EvbFineTimer`]s, the drivers' fine timers on
//! timerfd F. Everything runs on the EventBase's thread inside `moqx_mvfstr_pump`; only wakes cross
//! threads.
//!
//! The host's own fds take fixed `ready_mask` bits: the eventfd [`io::EVENTFD_BIT`], timerfd W
//! [`io::WHEEL_BIT`] and timerfd F [`io::FINE_BIT`]; sockets take the bits from
//! [`io::FIRST_SOCKET_BIT`] to 63.

#[allow(unsafe_code)]
pub mod io;
#[allow(unsafe_code)]
pub mod local;
#[cfg(any(test, feature = "host-probe"))]
pub mod probe;
#[allow(unsafe_code)]
pub mod timer;
pub(crate) mod workers;

use std::cell::Cell;
use std::cell::RefCell;
use std::ffi::c_void;
use std::net::UdpSocket;
use std::os::fd::OwnedFd;
use std::rc::Rc;
use std::sync::Arc;
use std::time::Duration;
use std::time::Instant;

use mvfstr_driver::HostTimers;
use mvfstr_driver::Steering;
use mvfstr_driver::WorkBudget;
use roxygen_runtime::driver::WorkerDriver;
use roxygen_runtime::host::Host;
use roxygen_runtime::host::LocalHost;
use roxygen_runtime::worker::WorkerHandle;

pub use io::EvbIoHost;
pub use local::EvbLocalHost;
pub use timer::EvbFineTimer;

use crate::ffi::Counters;
use crate::ffi::HostCallbacks;
use crate::ffi::PumpOut;
use crate::ffi::PumpView;
use crate::ffi::Segment;
use crate::ffi::WorkerStartInfo;
use crate::settings::Settings;
use crate::worker::Error;
use crate::worker::HostParts;
use crate::worker::Placement;
use crate::worker::Worker;
use io::IoShared;
use timer::FineTimers;
use timer::Timerfd;
use workers::Workers;

/// Commands a listener worker's Roxygen worker queues; the crate sends it none after it starts.
const WORKER_COMMANDS: usize = 64;

/// A listener worker as its host's table and its C++ owner share it.
type SharedWorker = Rc<RefCell<Worker<EvbIoHost>>>;

/// The C ABI's `moqx_mvfstr_host`: made by `moqx_mvfstr_host_new`, pumped by `moqx_mvfstr_pump` and
/// freed by `moqx_mvfstr_host_free`, all on its EventBase's thread. Safe code cannot make one, since
/// the host calls the C++ callbacks with the raw `cpp_host` it is given:
///
/// ```compile_fail,E0624
/// fn host(callbacks: moqx_mvfstr::ffi::HostCallbacks) {
///     let _ = moqx_mvfstr::host::EvbHost::new(callbacks, std::ptr::null_mut());
/// }
/// ```
pub struct EvbHost {
    local: Rc<EvbLocalHost>,
    io: Rc<IoShared>,
    fine: Rc<FineTimers>,
    /// The work budget the host's drivers share, once one is asked for; refilled by the first
    /// pump of each EventBase iteration.
    budget: RefCell<Option<WorkBudget>>,
    last_iteration: Cell<u64>,
    /// The listener workers on the host, by tag, and the merged output of the last pump.
    workers: Rc<Workers<SharedWorker>>,
    /// A pump failed (it panicked outside a task poll): the host pumps no more.
    failed: Cell<bool>,
    /// The adoption ledger of the pump in progress, one flag per payload (`PumpView`).
    adopted: RefCell<Vec<Cell<bool>>>,
    /// The tags of the workers whose output the pump in progress has collected.
    collected: RefCell<Vec<u8>>,
    /// Test-only failures and events (`probe`).
    #[cfg(any(test, feature = "host-probe"))]
    probe: probe::PumpProbe,
}

impl EvbHost {
    /// Creates the host on the calling thread, its EventBase's, and registers its eventfd and
    /// timerfds with the C++ host through `callbacks.register_fd`. The host calls `callbacks` with
    /// `cpp_host`, on this thread only, from this call and from its pumps, workers and drop, so
    /// `cpp_host` must stay valid for them until the host drops: the contract of
    /// `moqx_mvfstr_host_new`, its only caller, which is why safe code outside the crate cannot
    /// make a host.
    pub(crate) fn new(callbacks: HostCallbacks, cpp_host: *mut c_void) -> std::io::Result<Self> {
        let io = IoShared::new(callbacks, cpp_host)?;
        let local = Rc::new(EvbLocalHost::new()?);
        let fine = FineTimers::new(Rc::new(Timerfd::new()?));
        let host = Self {
            local,
            io,
            fine,
            budget: RefCell::new(None),
            last_iteration: Cell::new(0),
            workers: Rc::default(),
            failed: Cell::new(false),
            adopted: RefCell::new(Vec::new()),
            collected: RefCell::new(Vec::new()),
            #[cfg(any(test, feature = "host-probe"))]
            probe: probe::PumpProbe::default(),
        };
        host.io
            .register_host_fd(host.local.eventfd(), io::EVENTFD_BIT)?;
        host.io
            .register_host_fd(host.local.wheel_fd(), io::WHEEL_BIT)?;
        host.io.register_host_fd(host.fine.raw_fd(), io::FINE_BIT)?;
        Ok(host)
    }

    /// The host's `LocalHost`: the crate's tasks are spawned on it and polled in pumps.
    pub fn local(&self) -> &Rc<EvbLocalHost> {
        &self.local
    }

    /// The host as a Roxygen [`Host`], for `WorkerDriver::with_host`. Owner thread.
    pub fn roxygen_host(&self) -> Host {
        Host::new(Rc::clone(&self.local) as Rc<dyn roxygen_runtime::host::LocalHost>)
    }

    /// The host's `IoHost`, for the `HostBackend` of each socket the crate opens on this EventBase.
    pub fn io(&self) -> EvbIoHost {
        EvbIoHost::new(Rc::clone(&self.io))
    }

    /// A new fine timer on the host's timerfd F, for one endpoint driver.
    pub fn fine_timer(&self) -> EvbFineTimer {
        self.fine.timer()
    }

    /// The timers of one endpoint driver on this host: the wheel's tick and a fine timer.
    pub fn host_timers(&self) -> HostTimers {
        HostTimers::new(local::WHEEL_TICK, Some(Box::new(self.fine_timer())))
    }

    /// The work budget the host's drivers share: `slice` per EventBase iteration, refilled by the
    /// first pump of each iteration. The first call fixes the slice; later calls return the same
    /// budget.
    pub fn work_budget(&self, slice: Duration) -> WorkBudget {
        self.budget
            .borrow_mut()
            .get_or_insert_with(|| WorkBudget::new(slice))
            .clone()
    }

    /// The `PumpIn::evb_iteration` of the last pump (0 before the first).
    pub fn last_evb_iteration(&self) -> u64 {
        self.last_iteration.get()
    }

    /// One pump: refills the work budget when the EventBase iteration advanced, reads the eventfd
    /// and drains the cross-thread queue, expires the timers and sets the readiness of the sockets
    /// whose bits are in `ready_mask`, completes the `yield_to_io`s of earlier iterations, then
    /// polls the ready tasks until none is ready or the budget's slice closes. Returns whether work
    /// is left for another pump, which the C++ host then schedules for the next iteration
    /// (`PumpOut::more`).
    pub fn pump(&self, evb_iteration: u64, ready_mask: u64) -> bool {
        let new_iteration = self.last_iteration.replace(evb_iteration) != evb_iteration;
        let budget = self.budget.borrow().clone();
        if new_iteration && let Some(budget) = &budget {
            budget.refill();
        }
        let bit = |b: u32| ready_mask & (1u64 << b) != 0;
        self.local
            .begin_pump(evb_iteration, bit(io::EVENTFD_BIT), new_iteration);
        if bit(io::WHEEL_BIT) {
            self.local.expire_wheel();
        }
        if bit(io::FINE_BIT) {
            self.fine.expire(Instant::now());
        }
        self.io.dispatch(ready_mask);
        self.local
            .run(|| budget.as_ref().is_some_and(WorkBudget::is_closed));
        self.local.end_pump()
    }
}

impl EvbHost {
    /// Starts a listener worker on the host (`moqx_mvfstr_worker_new`): its Roxygen worker and
    /// endpoint driver become tasks of the host, and it takes the smallest free tag. The work
    /// budget is the host's, sliced by the first worker with one that starts. Owner thread.
    pub fn start_worker(
        &self,
        settings: &Settings,
        socket: UdpSocket,
        steering: Option<Arc<Steering>>,
        index: u8,
        workers: u16,
    ) -> Result<HostedWorker, Error> {
        let io_error = |what: &str| Error::Io(std::io::Error::other(what.to_string()));
        let tag = self
            .workers
            .free_tag()
            .ok_or_else(|| io_error("the host has a worker at every tag"))?;
        let (driver, roxygen) = WorkerDriver::with_host(WORKER_COMMANDS, self.roxygen_host())
            .map_err(|error| io_error(&error.to_string()))?;
        let slice = Duration::from_micros(u64::from(settings.work_budget_us));
        let budget = (settings.work_budget_us > 0).then(|| {
            self.budget
                .borrow()
                .clone()
                .unwrap_or_else(|| WorkBudget::new(slice))
        });
        let parts = HostParts {
            io: self.io(),
            timers: self.host_timers(),
            budget: budget.clone(),
            iobuf_release: self.io.iobuf_release(),
        };
        let placement = Placement {
            index,
            workers,
            steering,
        };
        let worker =
            Worker::spawn_tagged(roxygen.context(), parts, settings, socket, placement, tag)?;
        if let Some(budget) = budget {
            self.budget.borrow_mut().get_or_insert(budget);
        }
        self.local.spawn_local(Box::pin(roxygen));
        let worker = Rc::new(RefCell::new(worker));
        self.workers.insert(tag, Rc::clone(&worker));
        Ok(HostedWorker {
            tag,
            worker,
            workers: Rc::clone(&self.workers),
            driver,
            _socket: None,
        })
    }

    /// One pump with the host's workers (`moqx_mvfstr_pump`): each worker takes its ops of `input`,
    /// the host pumps, and each worker's output is merged into one set of arrays that the host owns
    /// until its next pump.
    pub fn pump_workers(&self, input: PumpView<'_>) -> PumpOut {
        self.collected.borrow_mut().clear();
        #[cfg(any(test, feature = "host-probe"))]
        self.probe.before_stage();
        self.workers
            .each(|worker| worker.borrow_mut().stage_view(&input));
        let mut more = self.pump(input.evb_iteration(), input.ready_mask());
        let mut out = self.workers.out();
        out.clear();
        self.workers.each(|worker| {
            let mut worker = worker.borrow_mut();
            let tag = worker.tag();
            let collected = worker.collect();
            more |= collected.more;
            out.append(&collected);
            self.collected.borrow_mut().push(tag);
        });
        #[cfg(any(test, feature = "host-probe"))]
        self.probe.after_collect(&mut out);
        PumpOut {
            events: out.events.as_ptr(),
            n_events: out.events.len(),
            segments: out.segments.as_ptr(),
            n_segments: out.segments.len(),
            addrs: out.addrs.as_ptr(),
            n_addrs: out.addrs.len(),
            more: u8::from(more),
        }
    }
}

impl EvbHost {
    /// Whether a pump failed; the host pumps no more after one (`moqx_mvfstr_pump`).
    pub fn failed(&self) -> bool {
        self.failed.get()
    }

    /// The adoption ledger for a pump of `payloads` payloads, every flag clear.
    pub(crate) fn adoption_ledger(&self, payloads: usize) -> std::cell::Ref<'_, Vec<Cell<bool>>> {
        {
            let mut ledger = self.adopted.borrow_mut();
            ledger.clear();
            ledger.resize_with(payloads, || Cell::new(false));
        }
        self.adopted.borrow()
    }

    /// The host's `HostCallbacks::iobuf_release`.
    pub(crate) fn iobuf_release(&self) -> Option<unsafe extern "C" fn(owner: *mut c_void)> {
        self.io.iobuf_release()
    }

    /// Marks the host failed after a pump that panicked outside a task poll, and calls `f` with
    /// each segment array whose tokens that pump produced and never handed to C++, so the caller
    /// frees them. The merged output is dropped: it only copies the workers' arrays and the
    /// probe's segments. Then every task of the host is dropped, since no pump will poll one
    /// again: each worker's Roxygen worker and endpoint driver end there, the driver's steering
    /// member goes with it, so its listener's other workers hand it no new connection, and the
    /// payload owners its connections held go back to C++. The workers' counter blocks, connection
    /// snapshots and sockets stay until C++ frees the workers.
    ///
    /// Each worker's socket stays open and bound at its index of its listener's reuseport group
    /// through the descriptor [`HostedWorker`] keeps, though nothing reads it any more and the
    /// kernel drops what arrives there once its receive queue is full. The kernel and mvfstr's
    /// steering both number a group's sockets by bind order, so a socket that left would move the
    /// group's last-bound socket into its index and send the datagrams of the other workers'
    /// connections to the wrong socket. What a failed worker still loses, until its listener
    /// stops: its established connections, and the new connections whose first datagram reaches
    /// its socket. With `steering: cid` those are the connections whose client-chosen first
    /// destination ID names it in its first byte, about 1 in N on a listener of N workers; with
    /// `tuple`, the new flows the kernel's hash puts on its socket.
    pub(crate) fn fail(&self, mut f: impl FnMut(&mut Vec<Segment>)) {
        self.failed.set(true);
        let collected = std::mem::take(&mut *self.collected.borrow_mut());
        self.workers.each(|worker| {
            let mut worker = worker.borrow_mut();
            let collected_now = collected.contains(&worker.tag());
            worker.unhanded_segments(collected_now, &mut f);
        });
        #[cfg(any(test, feature = "host-probe"))]
        self.probe.unhanded_segments(&mut f);
        self.workers.out().clear();
        self.local.shutdown();
    }

    /// The test-only pump probe (`probe::PumpProbe`).
    #[cfg(any(test, feature = "host-probe"))]
    pub fn pump_probe(&self) -> &probe::PumpProbe {
        &self.probe
    }
}

/// A listener worker started by [`EvbHost::start_worker`]: the C ABI's `moqx_mvfstr_worker`.
/// Dropping it takes the worker out of its host's table, freeing its tag, aborts its endpoint
/// driver and ends its Roxygen worker, which the host's later pumps finish, and closes the
/// descriptor it keeps.
pub struct HostedWorker {
    tag: u8,
    worker: SharedWorker,
    workers: Rc<Workers<SharedWorker>>,
    driver: WorkerHandle,
    /// A descriptor of the socket the endpoint driver serves through a descriptor of its own,
    /// never read or registered: it keeps the socket in its listener's reuseport group until the
    /// worker is freed, after a failed pump has dropped the driver too ([`EvbHost::fail`]).
    _socket: Option<OwnedFd>,
}

impl HostedWorker {
    /// The worker's tag on its host.
    pub fn tag(&self) -> u8 {
        self.tag
    }

    /// Keeps `socket`, a descriptor of the socket the worker serves, open until the worker is
    /// freed.
    pub fn keep_socket(&mut self, socket: OwnedFd) {
        self._socket = Some(socket);
    }

    /// The worker's counter block, at a fixed address while the worker lives.
    pub fn counters(&self) -> *const Counters {
        std::ptr::from_ref(self.worker.borrow().counters())
    }

    /// What the worker's start found (`Worker::start_report`), at a fixed address while the
    /// worker lives.
    pub fn start_report(&self) -> *const WorkerStartInfo {
        std::ptr::from_ref(self.worker.borrow().start_report())
    }

    /// Starts a graceful shutdown (`Worker::quiesce`).
    pub fn quiesce(&self, grace: Duration) {
        self.worker.borrow().quiesce(grace);
    }

    /// Starts a new span of the worker's waiting peaks (`Worker::reset_waiting_peaks`).
    pub fn reset_waiting_peaks(&self) {
        self.worker.borrow_mut().reset_waiting_peaks();
    }
}

impl Drop for HostedWorker {
    fn drop(&mut self) {
        // The table's reference goes first, so the field drop after this body is the worker's
        // last and aborts its endpoint driver.
        drop(self.workers.remove(self.tag));
        self.driver.begin_shutdown();
    }
}

impl Drop for EvbHost {
    fn drop(&mut self) {
        // Workers C++ did not free first lose the table's reference, so their drivers end with the
        // host's tasks.
        drop(self.workers.clear());
        // Tasks first: dropping them drops their registrations, which release their handlers while
        // the C++ host is still there. Then the host's own fds' handlers, before the fds close.
        self.local.shutdown();
        self.io.shutdown();
    }
}
