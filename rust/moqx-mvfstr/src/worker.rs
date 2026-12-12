// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! `Worker`: one listener's mvfstr endpoint on one host thread, fed by the staged operations of
//! each pump and drained of the events, segments and addresses that pump produced.

use std::ffi::c_void;
use std::fmt;
use std::net::SocketAddr;
use std::net::UdpSocket;
use std::rc::Rc;
use std::sync::Arc;
use std::time::Duration;
use std::time::Instant;

use bytes::Bytes;
use mvfstr_driver::EndpointDriver;
use mvfstr_driver::EndpointHandle;
use mvfstr_driver::HostTimers;
use mvfstr_driver::Steering;
use mvfstr_driver::WorkBudget;
use mvfstr_io::HostBackend;
use mvfstr_io::HostOptions;
use mvfstr_io::IoHost;
use mvfstr_io::MmsgOptions;
use mvfstr_io::ReleaseSupport;
use mvfstr_proto::SUPPORTED_VERSIONS;
use mvfstr_proto::ServerConfig;
use roxygen_runtime::worker::WorkerContext;

use crate::app::App;
use crate::app::Core;
use crate::events::Output;
use crate::ffi::*;
use crate::payload::ReleaseFn;
use crate::payload::adopt;
use crate::rtnetlink;
use crate::session::MALFORMED_OP;
use crate::settings::Settings;
use crate::settings::SettingsError;
use crate::settings::SocketBuffers;
use crate::settings::SteeringMode;
use crate::settings::Txtime;

/// What a worker takes from the host thread it runs on.
pub struct HostParts<H> {
    /// The host that reports the worker's socket readiness.
    pub io: H,
    /// The timers that wake the worker's endpoint driver.
    pub timers: HostTimers,
    /// The work budget the drivers of the host share, if any.
    pub budget: Option<WorkBudget>,
    /// Frees an adopted payload owner (`HostCallbacks::iobuf_release`), on the host thread,
    /// once mvfstr drops the payload's last clone.
    pub iobuf_release: Option<unsafe extern "C" fn(owner: *mut c_void)>,
}

/// Where a worker sits among the workers of one listener.
#[derive(Clone)]
pub struct Placement {
    /// This worker's index among the listener's workers; also its tag under
    /// [`Worker::spawn`].
    pub index: u8,
    /// Workers serving the listener's address.
    pub workers: u16,
    /// The steering group of `SteeringMode::Cid`, if any.
    pub steering: Option<Arc<Steering>>,
}

/// One pump's output for one worker, valid until the worker's next `stage` or `collect`.
#[derive(Clone, Copy, Debug)]
pub struct PumpOut<'a> {
    /// Events, in order.
    pub events: &'a [Event],
    /// Ingress data and datagram segments, indexed by `STREAM_DATA` and `DATAGRAM` events.
    pub segments: &'a [Segment],
    /// Addresses, indexed by `NEW_CONN` and `PATH_MIGRATED` events.
    pub addrs: &'a [Addr],
    /// Whether the worker's tasks are still ready.
    pub more: bool,
}

/// One listener's mvfstr endpoint on one host thread.
pub struct Worker<H: IoHost + Clone> {
    core: Rc<Core>,
    endpoint: EndpointHandle<App, HostBackend<H>>,
    local: SocketAddr,
    release: Option<ReleaseFn>,
    txtime: bool,
    /// What the start found worth a warning, one line each.
    warnings: Vec<String>,
    /// The socket's buffers as the kernel reported them at the start.
    buffers: SocketBuffers,
    /// The warnings as one text, a line each: owned here for `start`, which points into it.
    _warning_text: String,
    /// What the start found, for C++ (`moqx_mvfstr_worker_start`), at a fixed address.
    start: Box<WorkerStartInfo>,
    /// The output handed out by the last `collect`.
    published: Output,
    /// This pump's adopted payloads, by index; cleared at the end of `stage`.
    payloads: Vec<Option<Bytes>>,
    /// When the pump in progress was staged.
    staged_at: Option<Instant>,
    /// The counter block, at a fixed address for C++.
    counters: Box<Counters>,
}

impl<H: IoHost + Clone + 'static> Worker<H> {
    /// Starts the worker's endpoint driver on `context`, serving `socket` (bound, nonblocking or
    /// not) with `settings`. Must run on the host thread. The worker's tag is its placement index.
    pub fn spawn(
        context: &WorkerContext,
        host: HostParts<H>,
        settings: &Settings,
        socket: UdpSocket,
        placement: Placement,
    ) -> Result<Self, Error> {
        let tag = placement.index;
        Self::spawn_tagged(context, host, settings, socket, placement, tag)
    }

    /// As [`Worker::spawn`], with `tag` as the `Op.worker` of the worker's ops and the
    /// `Event.worker` of its events: the tag its host gave it, unique among the host's workers
    /// whatever listener each serves.
    pub fn spawn_tagged(
        context: &WorkerContext,
        host: HostParts<H>,
        settings: &Settings,
        socket: UdpSocket,
        placement: Placement,
        tag: u8,
    ) -> Result<Self, Error> {
        let invalid = |what: &str, error: &dyn fmt::Display| {
            Error::Settings(SettingsError::Invalid(format!("{what}: {error}")))
        };
        let transport = settings.transport_config().map_err(Error::Settings)?;
        let release_hold = settings.release_hold().map_err(Error::Settings)?;
        let tls = crate::tls::server_config(settings).map_err(Error::Settings)?;
        let server = ServerConfig::builder(tls)
            .transport(transport)
            .versions(SUPPORTED_VERSIONS.to_vec())
            .build()
            .map_err(|error| invalid("server config", &error))?;
        // Drawn even when the listener has a secret: the first draw sets up the TLS library's
        // random source, which takes tens of milliseconds, and it belongs here rather than in the
        // first handshake after a restart.
        let mut random_key = [0; 32];
        server
            .tls()
            .secure_random()
            .fill(&mut random_key)
            .map_err(|_| Error::Io(std::io::Error::other("no random source")))?;
        let mut warnings = Vec::new();
        let release = match settings.txtime {
            Txtime::On => true,
            Txtime::Off => false,
            Txtime::Auto => match rtnetlink::routed_devices_have_fq() {
                Ok(()) => true,
                Err(why) => {
                    warnings.push(why);
                    false
                }
            },
        };
        let endpoint = settings
            .endpoint_config(random_key)
            .map_err(Error::Settings)?;
        let mut mmsg = MmsgOptions {
            txtime: release,
            ..settings.mmsg_options().map_err(Error::Settings)?
        };
        let local = socket.local_addr().map_err(Error::Io)?;
        let steering = placement
            .steering
            .filter(|_| settings.steering == SteeringMode::Cid);
        let socket = socket.into();
        if steering.is_some() {
            mvfstr_io::socket::steer_by_connection_id(&socket, placement.workers)
                .map_err(Error::Io)?;
        }
        let buffers = SocketBuffers {
            send: socket.send_buffer_size().map_err(Error::Io)?,
            recv: socket.recv_buffer_size().map_err(Error::Io)?,
        };
        warnings.extend(settings.socket_buffer_warning(buffers));
        let backend = if release && settings.txtime == Txtime::Auto {
            // Only `on` fails the start when the socket refuses SO_TXTIME: `auto` opens the same
            // socket again, through a second descriptor, for userspace pacing.
            let spare = socket.try_clone().map_err(Error::Io)?;
            match HostBackend::from_socket(socket, host.io.clone(), &mmsg) {
                Ok(backend) => backend,
                Err(error) => {
                    mmsg.txtime = false;
                    warnings.push(format!(
                        "txtime auto: every routed device has root fq, but the socket did not open \
                         for kernel release ({error}); userspace pacing instead"
                    ));
                    HostBackend::from_socket(spare, host.io.clone(), &mmsg).map_err(Error::Io)?
                }
            }
        } else {
            HostBackend::from_socket(socket, host.io.clone(), &mmsg).map_err(Error::Io)?
        };
        let core = Rc::new(Core::new(tag, local, settings.alpn.clone()));
        let mut builder =
            EndpointDriver::<App, HostBackend<H>>::builder(endpoint, App::new(Rc::clone(&core)))
                .serve(backend, server)
                .backend_options(HostOptions {
                    host: Some(host.io),
                    mmsg,
                })
                .host_timers(host.timers);
        if let Some(budget) = host.budget {
            builder = builder.work_budget(budget);
        }
        if !settings.gso {
            builder = builder.max_segments(1);
        }
        if placement.workers > 1 {
            builder = builder.worker(u16::from(placement.index), placement.workers);
        }
        if let Some(group) = steering {
            builder = builder.steering(group);
        }
        if let Some(hold) = release_hold {
            builder = builder.release_hold(hold);
        }
        let endpoint = builder
            .spawn(context)
            .map_err(|error| Error::Io(std::io::Error::other(error.to_string())))?;
        let txtime = endpoint
            .server_caps()
            .is_some_and(|caps| caps.release != ReleaseSupport::None);
        let warning_text: String = warnings.iter().map(|line| format!("{line}\n")).collect();
        let start = Box::new(WorkerStartInfo {
            socket_send_buffer: buffers.send as u64,
            socket_recv_buffer: buffers.recv as u64,
            warnings: if warning_text.is_empty() {
                std::ptr::null()
            } else {
                warning_text.as_ptr()
            },
            warnings_len: warning_text.len(),
        });
        let mut worker = Self {
            core,
            endpoint,
            local,
            release: host.iobuf_release,
            txtime,
            warnings,
            buffers,
            _warning_text: warning_text,
            start,
            published: Output::default(),
            payloads: Vec::new(),
            staged_at: None,
            counters: Box::default(),
        };
        worker.fill_counters();
        Ok(worker)
    }

    /// The address the worker serves.
    pub fn local_addr(&self) -> SocketAddr {
        self.local
    }

    /// The worker's tag: the `Op::worker` of its ops and the `Event::worker` of its events.
    pub fn tag(&self) -> u8 {
        self.core.worker
    }

    /// Calls `f` with each segment array whose tokens no pump has handed to C++, for a pump that
    /// failed: the output produced since the last `collect`, and the last `collect`'s output too
    /// when `collected_now` (that pump collected it and then failed before handing it over).
    pub(crate) fn unhanded_segments(
        &mut self,
        collected_now: bool,
        mut f: impl FnMut(&mut Vec<Segment>),
    ) {
        f(&mut self.core.out.borrow_mut().segments);
        if collected_now {
            f(&mut self.published.segments);
        }
    }

    /// What the worker's start found worth a warning, one line each, for the host to log at WARN
    /// level once: why `txtime: auto` kept kernel release off, and socket buffers short of
    /// `udp_socket_buffer_bytes`.
    pub fn warnings(&self) -> &[String] {
        &self.warnings
    }

    /// The socket's buffers as the kernel reported them at the start (twice what a setsockopt was
    /// granted), for the host to log.
    pub fn socket_buffers(&self) -> SocketBuffers {
        self.buffers
    }

    /// What the start found, for C++ to log once per listener (`moqx_mvfstr_worker_start`): the
    /// buffers of [`socket_buffers`](Self::socket_buffers) and the lines of
    /// [`warnings`](Self::warnings), each ending in `\n`. At a fixed address while the worker
    /// lives.
    pub fn start_report(&self) -> &WorkerStartInfo {
        &self.start
    }

    /// Takes this worker's operations of one pump, in staging order, and the payload owners they
    /// reference; the host's tasks then run them.
    ///
    /// Each payload belongs to the one worker whose ops reference it: that worker adopts it, once,
    /// at its first reference, and returns its owner through `iobuf_release` after mvfstr drops
    /// the last clone. A payload no op references is never returned.
    pub fn stage(&mut self, input: PumpView<'_>) {
        self.stage_view(&input);
    }

    /// [`stage`](Self::stage) on a borrowed view: the host's pump hands its one view to each of
    /// its workers.
    pub(crate) fn stage_view(&mut self, input: &PumpView<'_>) {
        self.staged_at = Some(Instant::now());
        self.payloads.clear();
        self.payloads.resize(input.payloads().len(), None);
        let mut arena: Option<Bytes> = None;
        let core = Rc::clone(&self.core);
        for op in input.ops().iter().filter(|op| op.worker == core.worker) {
            self.counters.ops += 1;
            let key = ConnKey {
                index: op.conn_index,
                r#gen: op.conn_gen,
            };
            if op.kind == MOQX_MVFSTR_OP_RELEASE_CONN {
                self.release_conn(key);
                continue;
            }
            if op.kind == MOQX_MVFSTR_OP_WRITE {
                self.counters.write_ops += 1;
            }
            let conns = core.conns.borrow();
            let cell = conns.get(key);
            let mut inbox = cell
                .map(|cell| cell.inbox.borrow_mut())
                .filter(|inbox| inbox.open);
            let mut staged = *op;
            staged.parts_count = 0;
            if op.kind == MOQX_MVFSTR_OP_WRITE || op.kind == MOQX_MVFSTR_OP_DATAGRAM {
                let first = op.parts_first as usize;
                let parts = first
                    .checked_add(op.parts_count as usize)
                    .and_then(|last| input.parts().get(first..last));
                let mut taken = Vec::new();
                let sink = match inbox.as_deref_mut() {
                    Some(inbox) => &mut inbox.parts,
                    None => &mut taken,
                };
                let start = sink.len();
                let mut malformed = parts.is_none();
                // Every part is looked at, so each payload an op names is adopted, and returned.
                for part in parts.unwrap_or_default() {
                    match self.part(input, part, &mut arena) {
                        Some(bytes) => {
                            sink.push(bytes);
                            staged.parts_count += 1;
                        }
                        None => malformed = true,
                    }
                }
                if malformed {
                    // Applied with fewer bytes, the op would leave Rust's stream offset behind
                    // the callback offsets C++ derived: the session closes the connection instead.
                    sink.truncate(start);
                    staged.parts_count = 0;
                    staged.kind = MALFORMED_OP;
                    self.counters.malformed_ops += 1;
                }
            }
            let Some(inbox) = inbox.as_deref_mut() else {
                continue;
            };
            inbox.ops.push(staged);
            if !inbox.woken
                && let Some(handle) = &inbox.handle
                && handle.wake().is_ok()
            {
                inbox.woken = true;
            }
        }
        self.payloads.clear();
    }

    /// One part of a WRITE or DATAGRAM: a slice of the pump's inline arena, copied once per
    /// pump, or a clone of an adopted payload. `None` when the part is malformed: of an unknown
    /// kind, outside the arena or the payloads, or longer than its payload.
    fn part(
        &mut self,
        input: &PumpView<'_>,
        part: &Part,
        arena: &mut Option<Bytes>,
    ) -> Option<Bytes> {
        let kind = part.kind_and_len >> MOQX_MVFSTR_PART_KIND_SHIFT;
        let len = (part.kind_and_len & MOQX_MVFSTR_PART_LEN_MASK) as usize;
        let at = part.offset_or_index as usize;
        match kind {
            MOQX_MVFSTR_PART_INLINE => {
                let arena =
                    arena.get_or_insert_with(|| Bytes::copy_from_slice(input.inline_bytes()));
                let end = at.checked_add(len).filter(|end| *end <= arena.len())?;
                Some(arena.slice(at..end))
            }
            MOQX_MVFSTR_PART_PAYLOAD => {
                self.counters.payload_parts += 1;
                let release = self.release;
                let slot = self.payloads.get_mut(at)?;
                let payload = slot.get_or_insert_with(|| {
                    self.counters.payloads += 1;
                    adopt(input, at, release)
                });
                if len == payload.len() {
                    Some(payload.clone())
                } else {
                    (len < payload.len()).then(|| payload.slice(..len))
                }
            }
            _ => None,
        }
    }

    /// RELEASE_CONN: free the connection's snapshot and its slot.
    fn release_conn(&mut self, key: ConnKey) {
        let Some(cell) = self.core.conns.borrow_mut().remove(key) else {
            return;
        };
        let mut inbox = cell.inbox.borrow_mut();
        inbox.shared = None;
        inbox.announced = false;
        inbox.open = false;
        inbox.handle = None;
    }

    /// Ends the pump: the events, segments and addresses produced since the last `collect`, and
    /// the counter block brought up to date.
    pub fn collect(&mut self) -> PumpOut<'_> {
        if let Some(at) = self.staged_at.take() {
            let nanos = u64::try_from(at.elapsed().as_nanos()).unwrap_or(u64::MAX);
            let bucket = (63 - nanos.max(1).leading_zeros()) as usize;
            self.counters.pump_duration_hist[bucket.min(MOQX_MVFSTR_PUMP_HIST_BUCKETS - 1)] += 1;
        }
        self.counters.pumps += 1;
        self.core.out.borrow_mut().publish_into(&mut self.published);
        self.fill_counters();
        PumpOut {
            events: &self.published.events,
            segments: &self.published.segments,
            addrs: &self.published.addrs,
            more: false,
        }
    }

    /// The counter block, as of the last `collect`.
    pub fn counters(&self) -> &Counters {
        &self.counters
    }

    /// Starts a new span of the waiting queue's peaks (`EndpointHandle::reset_waiting_peaks`),
    /// and zeroes them in the counter block at once, so a harvest before the next pump does not
    /// read the old span's peaks again.
    pub fn reset_waiting_peaks(&mut self) {
        self.endpoint.reset_waiting_peaks();
        let c = &mut *self.counters;
        c.waiting_peak_bytes = 0;
        c.waiting_peak_datagrams = 0;
        c.waiting_longest_us = 0;
    }

    /// Starts a graceful shutdown: new connections are refused, and those left after `grace` are
    /// closed.
    pub fn quiesce(&self, grace: Duration) {
        self.core.quiesced.set(true);
        self.endpoint.quiesce(grace);
    }

    fn fill_counters(&mut self) {
        let endpoint = self.endpoint.stats();
        let stats = *self.core.stats.borrow();
        let c = &mut *self.counters;
        crate::stats::fill_endpoint(&endpoint, c);
        stats.traffic.fill(&endpoint, c);
        c.txtime_enabled = u64::from(self.txtime);
        c.datagram_size_short = stats.datagram_size_short;
        c.datagram_room_min = stats.datagram_room_min.unwrap_or(0);
        c.id_mismatch = stats.id_mismatch;
    }
}

impl<H: IoHost + Clone> Drop for Worker<H> {
    fn drop(&mut self) {
        self.endpoint.abort();
    }
}

/// Why a worker could not start.
#[derive(Debug)]
pub enum Error {
    /// The settings could not be translated.
    Settings(crate::settings::SettingsError),
    /// The socket or the driver failed.
    Io(std::io::Error),
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Settings(error) => write!(f, "settings: {error}"),
            Self::Io(error) => write!(f, "{error}"),
        }
    }
}

impl std::error::Error for Error {}
