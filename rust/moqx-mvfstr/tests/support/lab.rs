// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The lab: one worker on its own `LoopHost`, test clients on another, both on the test
//! thread. The worker runs only inside [`Lab::pump`], which does what one `moqx_mvfstr_pump` does
//! for the worker: stage the pump's operations, run the host's ready tasks, collect the output.

use std::cell::RefCell;
use std::collections::HashMap;
use std::fs;
use std::io::Read;
use std::net::SocketAddr;
use std::net::UdpSocket;
use std::os::fd::AsRawFd;
use std::os::fd::RawFd;
use std::path::PathBuf;
use std::rc::Rc;
use std::sync::Arc;
use std::time::Duration;
use std::time::Instant;

use moqx_mvfstr::ffi;
use moqx_mvfstr::ffi::*;
use moqx_mvfstr::settings::CcAlgo;
use moqx_mvfstr::settings::Settings;
use moqx_mvfstr::settings::SteeringMode;
use moqx_mvfstr::settings::Txtime;
use moqx_mvfstr::worker::HostParts;
use moqx_mvfstr::worker::Placement;
use moqx_mvfstr::worker::Worker;
use mvfstr_driver::ConnHandle;
use mvfstr_driver::EndpointDriver;
use mvfstr_driver::EndpointHandle;
use mvfstr_driver::HostTimers;
use mvfstr_io::HostBackend;
use mvfstr_io::HostOptions;
use mvfstr_io::ManualHost;
use mvfstr_io::MmsgOptions;
use mvfstr_io::SocketOptions;
use mvfstr_proto::ClientConfig;
use mvfstr_proto::ConnOptions;
use mvfstr_proto::EndpointConfig;
use mvfstr_proto::TransportConfig;
use mvfstr_proto::config::TransportConfigBuilder;
use mvfstr_tls::ServerVerification;
use roxygen_runtime::worker::WorkerContext;
use roxygen_runtime::worker::WorkerHandle;
use rustls::pki_types::ServerName;

use super::client::ClientApp;
use super::client::ClientSession;
use super::client::ClientState;
use super::client::Cmd;
use super::client::Shared;
use super::loop_host::LoopHost;
use super::loop_host::WHEEL_TICK;
use super::ops::Key;
use super::ops::Stage;
use super::ops::pattern_byte;
use super::ops::record_release;
use super::relay::Relay;
use super::relay::RelayOptions;
use super::relay::SocketHook;
use super::relay::run_hook;

/// The ALPN the clients offer; the worker lists it second.
pub const ALPN: &[u8] = b"moqt-16";

/// Whether `flags` has `flag` set.
fn has_flag(flags: u8, flag: u8) -> bool {
    flags & flag != 0
}

/// Server-initiated unidirectional stream `i` (0-based): 3, 7, 11, ...
#[allow(dead_code)]
pub fn server_uni(i: u64) -> u64 {
    3 + 4 * i
}

/// Server-initiated bidirectional stream `i` (0-based): 1, 5, 9, ...
#[allow(dead_code)]
pub fn server_bidi(i: u64) -> u64 {
    1 + 4 * i
}

/// moqx's test directory (`test/`), with `test_cert.pem` and `test_key.pem`.
pub fn test_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../test")
}

/// The worker settings of the tests unless a test changes them: moqx-like windows and limits,
/// userspace pacing off, no GSO or GRO, the peer's packet size, no stateless reset secret.
pub fn base_settings() -> Settings {
    Settings {
        cert_chain_pem: fs::read(test_dir().join("test_cert.pem")).expect("test_cert.pem"),
        private_key_pem: fs::read(test_dir().join("test_key.pem")).expect("test_key.pem"),
        alpn: vec![b"moqt-18".to_vec(), ALPN.to_vec()],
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
        cc_algo: CcAlgo::Cubic,
        txtime: Txtime::Off,
        steering: SteeringMode::Tuple,
        pacing: false,
        ignore_path_mtu: true,
        gso: false,
        gro: false,
        stateless_reset_secret: None,
    }
}

/// The client transport settings of the tests unless a test changes them: mvfstr's defaults, and
/// the mvfst client's 1,500-byte `kDefaultUDPReadBufferSize` as its max_udp_payload_size.
pub fn client_transport() -> TransportConfigBuilder {
    TransportConfig::builder().max_udp_payload_size(1_500)
}

/// How a lab is set up.
pub struct LabOptions {
    /// The worker's settings.
    pub settings: Settings,
    /// The clients' transport settings.
    pub client: Arc<TransportConfig>,
    /// Whether the clients reach the worker through a capturing [`Relay`].
    pub relay: bool,
}

/// Where a lab's sockets live and how they are sized, for a test that needs other than the
/// defaults. The default is the loopback lab of [`Lab::with`].
#[derive(Clone, Default)]
pub struct LabRig {
    /// The address the worker's socket binds; `None`: 127.0.0.1, port 0.
    pub worker_addr: Option<SocketAddr>,
    /// SO_SNDBUF and SO_RCVBUF of the worker's socket, set before the worker takes it, as moqx's
    /// server sizes its sockets from `udp_socket_buffer_bytes`; `None` leaves the kernel's.
    pub worker_socket_buffer: Option<usize>,
    /// Runs on the test thread before the clients, their sockets and the relay open; `None`:
    /// nothing runs.
    pub client_socket_hook: Option<SocketHook>,
    /// SO_RCVBUF of each client connection's socket; `None` leaves the kernel's.
    pub client_recv_buffer: Option<usize>,
    /// The relay's hold and timestamps, when [`LabOptions::relay`] is set. Its back sockets open
    /// after `client_socket_hook` runs.
    pub relay: RelayOptions,
}

impl Default for LabOptions {
    fn default() -> Self {
        Self {
            settings: base_settings(),
            client: client_transport()
                .build()
                .expect("a client transport config"),
            relay: false,
        }
    }
}

/// One event with the number of the pump that produced it.
#[derive(Clone, Copy, Debug)]
pub struct Event {
    /// The pump, counted from 1.
    #[allow(dead_code)]
    pub pump: u64,
    /// The event.
    pub ev: ffi::Event,
}

/// What the worker delivered of one ingress stream.
#[derive(Clone, Debug, Default)]
pub struct Ingress {
    /// Bytes delivered.
    pub len: u64,
    /// Segments delivered.
    pub segments: u64,
    /// Whether every delivered byte matched the pattern at its offset.
    pub pattern_ok: bool,
    /// Whether a `STREAM_DATA` carried FIN.
    pub fin: bool,
}

/// One client connection.
pub struct Client {
    /// The client session's state.
    pub state: Shared,
    /// The connection's handle.
    #[allow(dead_code)]
    pub handle: ConnHandle,
    /// The worker's key for it, from `NEW_CONN`.
    pub key: Key,
    /// The `ConnShared` from `NEW_CONN`.
    #[allow(dead_code)]
    pub shared: *const ConnShared,
}

impl Client {
    /// Queues `cmd` and wakes the session.
    #[allow(dead_code)]
    pub fn command(&self, cmd: Cmd) {
        super::client::command(&self.state, &self.handle, cmd);
    }
}

/// The lab.
pub struct Lab {
    /// The worker's loop.
    pub worker_loop: LoopHost,
    /// The clients' loop.
    pub client_loop: LoopHost,
    /// The worker.
    pub worker: Worker<ManualHost>,
    client_ep: EndpointHandle<ClientApp, HostBackend<ManualHost>>,
    client_config: Arc<ClientConfig>,
    /// The relay, if the clients reach the worker through one.
    pub relay: Option<Relay>,
    /// The clients, in connection order.
    pub clients: Vec<Client>,
    /// Pumps so far.
    pub pumps: u64,
    /// Every event, in order.
    pub events: Vec<Event>,
    /// Worker ingress, by connection and stream.
    pub ingress: HashMap<(Key, u64), Ingress>,
    /// When set, the tokens of ingress segments go to `held` instead of being released at once.
    pub hold_tokens: bool,
    /// Tokens held, in delivery order.
    pub held: Vec<u64>,
    /// Tokens delivered so far.
    pub tokens: u64,
    /// Datagrams the worker delivered, by connection, in order.
    pub datagrams: Vec<(Key, Vec<u8>)>,
    /// The worker socket's descriptor, which the worker's backend keeps.
    #[allow(dead_code)]
    pub worker_fd: RawFd,
    /// Runs before client connections open their sockets.
    client_socket_hook: Option<SocketHook>,
    /// The context the worker's driver runs on.
    worker_context: WorkerContext,
    _workers: (WorkerHandle, WorkerHandle),
}

/// A client endpoint's socket settings: SO_REUSEPORT off, so parallel tests never share a port,
/// and `recv_buffer` as SO_RCVBUF.
fn mmsg_options(recv_buffer: Option<usize>) -> MmsgOptions {
    MmsgOptions {
        socket: SocketOptions {
            reuse_port: false,
            recv_buffer,
            ..SocketOptions::default()
        },
        ..MmsgOptions::default()
    }
}

/// Sets SO_SNDBUF and SO_RCVBUF of `socket` to `bytes`.
fn size_buffers(socket: &UdpSocket, bytes: usize) {
    let value = libc::c_int::try_from(bytes).expect("a buffer size that fits an int");
    for name in [libc::SO_SNDBUF, libc::SO_RCVBUF] {
        // SAFETY: setsockopt reads `value`, an int that lives across the call.
        let rc = unsafe {
            libc::setsockopt(
                socket.as_raw_fd(),
                libc::SOL_SOCKET,
                name,
                (&value as *const libc::c_int).cast(),
                std::mem::size_of::<libc::c_int>() as libc::socklen_t,
            )
        };
        assert_eq!(rc, 0, "socket buffer: {}", std::io::Error::last_os_error());
    }
}

/// Starts a worker with `settings` on `worker_loop`, serving `socket`: the lab's only worker.
fn spawn_worker(
    worker_loop: &LoopHost,
    context: &WorkerContext,
    settings: &Settings,
    socket: UdpSocket,
) -> Worker<ManualHost> {
    let worker = Worker::spawn(
        context,
        HostParts {
            io: worker_loop.io(),
            timers: HostTimers::new(WHEEL_TICK, None),
            budget: None,
            iobuf_release: Some(record_release),
        },
        settings,
        socket,
        Placement {
            index: 0,
            workers: 1,
            steering: None,
        },
    )
    .expect("the worker starts");
    worker_loop.run_ready();
    worker
}

fn reset_key() -> [u8; 32] {
    let mut key = [0; 32];
    fs::File::open("/dev/urandom")
        .and_then(|mut source| source.read_exact(&mut key))
        .expect("the OS's random source reads");
    key
}

impl Lab {
    /// A lab with the default options.
    #[allow(dead_code)]
    pub fn new() -> Self {
        Self::with(LabOptions::default())
    }

    /// A lab with `options`.
    #[allow(dead_code)]
    pub fn with(options: LabOptions) -> Self {
        Self::with_rig(options, LabRig::default())
    }

    /// A lab with `options`, its sockets placed and sized as `rig` says.
    pub fn with_rig(options: LabOptions, rig: LabRig) -> Self {
        let worker_loop = LoopHost::new();
        let (worker_handle, worker_context) = worker_loop.worker();
        let worker_addr = rig
            .worker_addr
            .unwrap_or_else(|| "127.0.0.1:0".parse().expect("an address"));
        let socket = UdpSocket::bind(worker_addr).expect("the worker's socket binds");
        if let Some(bytes) = rig.worker_socket_buffer {
            size_buffers(&socket, bytes);
        }
        let worker_fd = socket.as_raw_fd();
        let worker = spawn_worker(&worker_loop, &worker_context, &options.settings, socket);

        let hooked = run_hook(rig.client_socket_hook.as_ref());
        let client_loop = LoopHost::new();
        let (client_handle, client_context) = client_loop.worker();
        let endpoint = EndpointConfig::builder(reset_key())
            .build()
            .expect("an endpoint config");
        let client_ep =
            EndpointDriver::<ClientApp, HostBackend<ManualHost>>::builder(endpoint, ClientApp)
                .backend_options(HostOptions {
                    host: Some(client_loop.io()),
                    mmsg: mmsg_options(rig.client_recv_buffer),
                })
                .host_timers(HostTimers::new(WHEEL_TICK, None))
                .spawn(&client_context)
                .expect("the client driver starts");
        client_loop.run_ready();
        let tls = mvfstr_tls::client_config(
            rustls::crypto::aws_lc_rs::default_provider(),
            Arc::new(rustls::time_provider::DefaultTimeProvider),
            ServerVerification::AcceptAnyCertificate,
            &[ALPN],
        )
        .expect("a client TLS config");
        let client_config = ClientConfig::builder(Arc::new(tls))
            .transport(options.client)
            .build()
            .expect("a client config");
        let relay_options = RelayOptions {
            socket_hook: rig.client_socket_hook.clone(),
            ..rig.relay
        };
        let relay = options
            .relay
            .then(|| Relay::with(worker.local_addr(), relay_options));
        drop(hooked);
        Self {
            worker_loop,
            client_loop,
            worker,
            client_ep,
            client_config,
            relay,
            clients: Vec::new(),
            pumps: 0,
            events: Vec::new(),
            ingress: HashMap::new(),
            hold_tokens: false,
            held: Vec::new(),
            tokens: 0,
            datagrams: Vec::new(),
            worker_fd,
            client_socket_hook: rig.client_socket_hook,
            worker_context,
            _workers: (worker_handle, client_handle),
        }
    }

    /// Replaces the worker with one started with `settings` on the same address, as a restarted
    /// relay serves its listener: the old worker's connections end without a packet, as at a
    /// crash, and the clients keep theirs.
    #[allow(dead_code)]
    pub fn restart_worker(&mut self, settings: &Settings) {
        let addr = self.worker.local_addr();
        // The address is free only once the old worker's driver has ended, and the field always
        // holds a worker, so one on another port stands in meanwhile.
        let stand_in = UdpSocket::bind("127.0.0.1:0").expect("the stand-in's socket binds");
        let stand_in = spawn_worker(&self.worker_loop, &self.worker_context, settings, stand_in);
        drop(std::mem::replace(&mut self.worker, stand_in));
        self.worker_loop.run_ready();
        let socket = UdpSocket::bind(addr).expect("the new worker's socket binds the old address");
        self.worker_fd = socket.as_raw_fd();
        self.worker = spawn_worker(&self.worker_loop, &self.worker_context, settings, socket);
    }

    /// One pump of the worker: stage `stage`, run the worker's host, collect. Returns the range of
    /// [`events`](Self::events) it produced.
    pub fn pump(&mut self, stage: Stage) -> std::ops::Range<usize> {
        self.pumps += 1;
        if let Some(relay) = &mut self.relay {
            relay.forward();
        }
        let first = self.events.len();
        let input = stage.pump_in(self.pumps);
        self.worker.stage(input);
        self.worker_loop.poll_io(Some(Duration::ZERO));
        self.worker_loop.run_ready();
        let pump = self.pumps;
        let out = self.worker.collect();
        let events: Vec<ffi::Event> = out.events.to_vec();
        let segments: Vec<Segment> = out.segments.to_vec();
        drop(stage);
        for ev in &events {
            self.events.push(Event { pump, ev: *ev });
            if ev.kind == MOQX_MVFSTR_EVENT_STREAM_DATA {
                let key = Key::of(ev);
                let entry = self.ingress.entry((key, ev.stream)).or_insert(Ingress {
                    pattern_ok: true,
                    ..Ingress::default()
                });
                for segment in &segments[ev.a as usize..(ev.a + ev.b) as usize] {
                    // SAFETY: the segment's bytes live until its token is released, below.
                    let bytes =
                        unsafe { std::slice::from_raw_parts(segment.data, segment.len as usize) };
                    for (i, b) in bytes.iter().enumerate() {
                        if *b != pattern_byte(entry.len + i as u64) {
                            entry.pattern_ok = false;
                        }
                    }
                    entry.len += segment.len;
                    entry.segments += 1;
                }
                if has_flag(ev.flags, MOQX_MVFSTR_EVENT_FLAG_FIN) {
                    entry.fin = true;
                }
                for segment in &segments[ev.a as usize..(ev.a + ev.b) as usize] {
                    self.take_token(segment.token);
                }
            } else if ev.kind == MOQX_MVFSTR_EVENT_DATAGRAM {
                let segment = segments[ev.a as usize];
                // SAFETY: the segment's bytes live until its token is released, below.
                let bytes =
                    unsafe { std::slice::from_raw_parts(segment.data, segment.len as usize) };
                self.datagrams.push((Key::of(ev), bytes.to_vec()));
                self.take_token(segment.token);
            }
        }
        if let Some(relay) = &mut self.relay {
            relay.forward();
        }
        first..self.events.len()
    }

    fn take_token(&mut self, token: u64) {
        self.tokens += 1;
        if self.hold_tokens {
            self.held.push(token);
        } else {
            // SAFETY: a token the worker just handed out, released once.
            unsafe { moqx_mvfstr_bytes_release(token) };
        }
    }

    /// One turn of the clients: poll their sockets, waiting up to `wait`, and run their tasks.
    pub fn client_turn(&mut self, wait: Duration) {
        if let Some(relay) = &mut self.relay {
            relay.forward();
        }
        self.client_loop.poll_io(Some(wait));
        self.client_loop.run_ready();
        if let Some(relay) = &mut self.relay {
            relay.forward();
        }
    }

    /// A client turn, then a pump with nothing staged.
    pub fn step(&mut self) {
        self.client_turn(Duration::from_millis(1));
        self.pump(Stage::new());
    }

    /// Steps until `done` holds, at most `timeout`; returns whether it held.
    pub fn run_until(&mut self, timeout: Duration, mut done: impl FnMut(&Lab) -> bool) -> bool {
        let end = Instant::now() + timeout;
        loop {
            if done(self) {
                return true;
            }
            if Instant::now() >= end {
                return false;
            }
            self.step();
        }
    }

    /// Steps for `period`.
    #[allow(dead_code)]
    pub fn run_for(&mut self, period: Duration) {
        let end = Instant::now() + period;
        while Instant::now() < end {
            self.step();
        }
    }

    /// Opens `n` client connections, one after another, each until its `NEW_CONN`.
    pub fn connect(&mut self, n: usize) {
        for _ in 0..n {
            self.connect_one(ClientState::default());
        }
    }

    /// Opens `n` client connections at once, so that their Initials reach the worker together, and
    /// steps until every one is `Connected` and the worker has given `n` more `NEW_CONN`s. The
    /// connections are not added to [`clients`](Self::clients); the caller keeps them open by
    /// keeping what this returns.
    #[allow(dead_code)]
    pub fn connect_together(&mut self, n: usize) -> Vec<(Shared, ConnHandle)> {
        let remote: SocketAddr = match &self.relay {
            Some(relay) => relay.addr(),
            None => self.worker.local_addr(),
        };
        let seen = self.events.len();
        let hooked = run_hook(self.client_socket_hook.as_ref());
        let conns: Vec<(Shared, ConnHandle)> = (0..n)
            .map(|_| {
                let state = Rc::new(RefCell::new(ClientState::default()));
                let handle = self
                    .client_ep
                    .connect(
                        remote,
                        ServerName::try_from("localhost").expect("a server name"),
                        Arc::clone(&self.client_config),
                        ConnOptions::default(),
                        ClientSession::new(Rc::clone(&state)),
                    )
                    .expect("the client connects");
                (state, handle)
            })
            .collect();
        drop(hooked);
        let up = self.run_until(Duration::from_secs(30), |lab| {
            conns.iter().all(|(state, _)| state.borrow().connected)
                && lab.events[seen..]
                    .iter()
                    .filter(|e| e.ev.kind == MOQX_MVFSTR_EVENT_NEW_CONN)
                    .count()
                    >= n
        });
        assert!(
            up,
            "{n} connections opened together reach Connected and NEW_CONN within 30 s"
        );
        conns
    }

    /// Opens one client connection with `state` until its `NEW_CONN`, and returns its index.
    pub fn connect_one(&mut self, state: ClientState) -> usize {
        let state = Rc::new(RefCell::new(state));
        let remote: SocketAddr = match &self.relay {
            Some(relay) => relay.addr(),
            None => self.worker.local_addr(),
        };
        let hooked = run_hook(self.client_socket_hook.as_ref());
        let handle = self
            .client_ep
            .connect(
                remote,
                ServerName::try_from("localhost").expect("a server name"),
                Arc::clone(&self.client_config),
                ConnOptions::default(),
                ClientSession::new(Rc::clone(&state)),
            )
            .expect("the client connects");
        drop(hooked);
        let seen = self.events.len();
        let up = self.run_until(Duration::from_secs(10), |lab| {
            state.borrow().connected
                && lab.events[seen..]
                    .iter()
                    .any(|e| e.ev.kind == MOQX_MVFSTR_EVENT_NEW_CONN)
        });
        assert!(
            up,
            "the connection reaches NEW_CONN and Connected within 10 s"
        );
        let new_conn = self.events[seen..]
            .iter()
            .find(|e| e.ev.kind == MOQX_MVFSTR_EVENT_NEW_CONN)
            .expect("a NEW_CONN")
            .ev;
        self.clients.push(Client {
            state,
            handle,
            key: Key::of(&new_conn),
            shared: new_conn.a as usize as *const ConnShared,
        });
        self.clients.len() - 1
    }

    /// The events of `kind` on `stream` of `key`.
    #[allow(dead_code)]
    pub fn stream_events(&self, key: Key, stream: u64, kind: u8) -> Vec<Event> {
        self.events
            .iter()
            .filter(|e| e.ev.kind == kind && Key::of(&e.ev) == key && e.ev.stream == stream)
            .copied()
            .collect()
    }

    /// The events of `kind` on connection `key`.
    #[allow(dead_code)]
    pub fn conn_events(&self, key: Key, kind: u8) -> Vec<Event> {
        self.events
            .iter()
            .filter(|e| e.ev.kind == kind && Key::of(&e.ev) == key)
            .copied()
            .collect()
    }

    /// The `ConnShared` of client `i`, copied.
    ///
    /// Valid between its `NEW_CONN` and the pump that stages its `RELEASE_CONN`.
    #[allow(dead_code)]
    pub fn shared(&self, i: usize) -> ConnShared {
        // SAFETY: the worker keeps the snapshot from NEW_CONN until RELEASE_CONN.
        unsafe { *self.clients[i].shared }
    }

    /// The counter block as of the last pump.
    #[allow(dead_code)]
    pub fn counters(&self) -> Counters {
        *self.worker.counters()
    }

    /// Releases every held token on this thread.
    pub fn release_held(&mut self) {
        for token in std::mem::take(&mut self.held) {
            // SAFETY: a token the worker handed out and the lab held, released once.
            unsafe { moqx_mvfstr_bytes_release(token) };
        }
    }
}

impl Drop for Lab {
    fn drop(&mut self) {
        self.release_held();
        self.worker_loop.close();
        self.client_loop.close();
    }
}
