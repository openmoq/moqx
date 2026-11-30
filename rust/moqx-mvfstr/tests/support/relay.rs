// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! A UDP relay between the clients and the worker, run from the test thread, that records the size
//! of every datagram the worker sends: the capture point on the loopback path.
//!
//! A test can also have it hold what the clients send for a fixed time before forwarding it (a
//! delay line that raises the round trip the worker measures), record each worker datagram's kernel
//! receive time (SO_TIMESTAMPNS), and run a hook before it opens its back sockets.

use std::any::Any;
use std::collections::HashMap;
use std::collections::VecDeque;
use std::io;
use std::io::ErrorKind;
use std::mem;
use std::net::Ipv4Addr;
use std::net::Ipv6Addr;
use std::net::SocketAddr;
use std::net::UdpSocket;
use std::os::fd::AsRawFd;
use std::rc::Rc;
use std::time::Duration;
use std::time::Instant;

/// Runs on the thread that is about to open client-side sockets (a lab's client sockets, a relay's
/// back sockets), just before it opens them; what it returns is held until they are open. A test
/// that needs those sockets elsewhere than the thread's defaults (another network namespace, for
/// example) sets one.
pub type SocketHook = Rc<dyn Fn() -> io::Result<Box<dyn Any>>>;

/// Runs `hook` if there is one, and returns what it gives to hold.
pub fn run_hook(hook: Option<&SocketHook>) -> Option<Box<dyn Any>> {
    hook.map(|hook| hook().expect("the socket hook runs"))
}

/// How a relay behaves beyond forwarding.
#[derive(Clone, Default)]
pub struct RelayOptions {
    /// How long each client datagram waits before it goes on to the worker; zero forwards at once.
    pub hold: Duration,
    /// Whether to record each worker datagram's kernel receive time in [`Relay::down`].
    pub timestamps: bool,
    /// Runs before each back socket opens; `None`: nothing runs.
    pub socket_hook: Option<SocketHook>,
}

/// One datagram the worker sent, as a timestamping relay received it.
#[derive(Clone, Copy, Debug)]
pub struct Down {
    /// The kernel's receive time (SO_TIMESTAMPNS, CLOCK_REALTIME), in nanoseconds.
    #[allow(dead_code)]
    pub at_ns: i128,
    /// Its UDP payload size.
    #[allow(dead_code)]
    pub len: usize,
}

/// The relay: clients send to `front`; each client gets its own back socket, connected to the
/// worker.
pub struct Relay {
    front: UdpSocket,
    worker: SocketAddr,
    backs: HashMap<SocketAddr, UdpSocket>,
    options: RelayOptions,
    /// Client datagrams waiting out the hold: when each may go, its client, its bytes.
    held: VecDeque<(Instant, SocketAddr, Vec<u8>)>,
    /// The UDP payload size of every datagram the worker sent, in arrival order.
    pub down_sizes: Vec<usize>,
    /// The first byte of every datagram the worker sent, in arrival order: with 0x80 clear, a
    /// short-header (1-RTT) packet leads the datagram, and nothing follows it.
    pub down_first: Vec<u8>,
    /// With `timestamps`, every datagram the worker sent with its receive time, in arrival order.
    pub down: Vec<Down>,
    buf: Vec<u8>,
}

impl Relay {
    /// A relay in front of the worker at `worker`, with `options`. Its front socket opens in the
    /// calling thread's namespace, on 127.0.0.1.
    pub fn with(worker: SocketAddr, options: RelayOptions) -> Self {
        let front = UdpSocket::bind("127.0.0.1:0").expect("the relay binds");
        front.set_nonblocking(true).expect("nonblocking");
        Self {
            front,
            worker,
            backs: HashMap::new(),
            options,
            held: VecDeque::new(),
            down_sizes: Vec::new(),
            down_first: Vec::new(),
            down: Vec::new(),
            buf: vec![0; 65_536],
        }
    }

    /// The address clients connect to.
    pub fn addr(&self) -> SocketAddr {
        self.front.local_addr().expect("the relay's address")
    }

    /// A back socket for one client, connected to the worker: on loopback for a loopback worker,
    /// else on the wildcard address, so the route to the worker picks the source.
    fn back(worker: SocketAddr, options: &RelayOptions) -> UdpSocket {
        let _hooked = run_hook(options.socket_hook.as_ref());
        let local: SocketAddr = match worker {
            SocketAddr::V4(a) if a.ip().is_loopback() => (Ipv4Addr::LOCALHOST, 0).into(),
            SocketAddr::V4(_) => (Ipv4Addr::UNSPECIFIED, 0).into(),
            SocketAddr::V6(a) if a.ip().is_loopback() => (Ipv6Addr::LOCALHOST, 0).into(),
            SocketAddr::V6(_) => (Ipv6Addr::UNSPECIFIED, 0).into(),
        };
        let back = UdpSocket::bind(local).expect("a back socket");
        back.connect(worker).expect("connected to the worker");
        back.set_nonblocking(true).expect("nonblocking");
        if options.timestamps {
            let on: libc::c_int = 1;
            // SAFETY: setsockopt reads `on`, an int that lives across the call.
            let rc = unsafe {
                libc::setsockopt(
                    back.as_raw_fd(),
                    libc::SOL_SOCKET,
                    libc::SO_TIMESTAMPNS,
                    (&on as *const libc::c_int).cast(),
                    mem::size_of::<libc::c_int>() as libc::socklen_t,
                )
            };
            assert_eq!(rc, 0, "SO_TIMESTAMPNS: {}", io::Error::last_os_error());
        }
        back
    }

    /// Forwards every datagram waiting in either direction, and every held one whose time has
    /// come.
    pub fn forward(&mut self) {
        let now = Instant::now();
        loop {
            match self.front.recv_from(&mut self.buf) {
                Ok((len, client)) => {
                    if self.options.hold.is_zero() {
                        self.send_up(client, len);
                    } else {
                        self.held.push_back((
                            now + self.options.hold,
                            client,
                            self.buf[..len].to_vec(),
                        ));
                    }
                }
                Err(e) if e.kind() == ErrorKind::WouldBlock => break,
                Err(e) => panic!("relay front: {e}"),
            }
        }
        while self.held.front().is_some_and(|(due, _, _)| *due <= now) {
            let (_, client, bytes) = self.held.pop_front().expect("a held datagram");
            let len = bytes.len();
            self.buf[..len].copy_from_slice(&bytes);
            self.send_up(client, len);
        }
        for (client, back) in &self.backs {
            loop {
                let received = if self.options.timestamps {
                    recv_stamped(back, &mut self.buf).map(|(len, at_ns)| {
                        self.down.push(Down { at_ns, len });
                        len
                    })
                } else {
                    back.recv(&mut self.buf)
                };
                match received {
                    Ok(len) => {
                        self.down_sizes.push(len);
                        // An empty datagram carries no packet: a long-header byte keeps it out of
                        // the 1-RTT ones.
                        self.down_first
                            .push(self.buf[..len].first().copied().unwrap_or(0x80));
                        let _ = self.front.send_to(&self.buf[..len], client);
                    }
                    Err(e) if e.kind() == ErrorKind::WouldBlock => break,
                    Err(e) if e.kind() == ErrorKind::ConnectionRefused => break,
                    Err(e) => panic!("relay back: {e}"),
                }
            }
        }
    }

    /// Sends the first `len` bytes of the buffer from `client`'s back socket to the worker.
    fn send_up(&mut self, client: SocketAddr, len: usize) {
        let (worker, options) = (self.worker, &self.options);
        let back = self
            .backs
            .entry(client)
            .or_insert_with(|| Self::back(worker, options));
        let _ = back.send(&self.buf[..len]);
    }
}

/// Receives one datagram into `buf` with its SO_TIMESTAMPNS receive time.
fn recv_stamped(socket: &UdpSocket, buf: &mut [u8]) -> io::Result<(usize, i128)> {
    let mut iov = libc::iovec {
        iov_base: buf.as_mut_ptr().cast(),
        iov_len: buf.len(),
    };
    let mut control = [0u64; 16];
    // SAFETY: an all-zero msghdr is a valid empty header; the fields set below point at `iov` and
    // `control`, which outlive the call.
    let mut msg: libc::msghdr = unsafe { mem::zeroed() };
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.as_mut_ptr().cast();
    msg.msg_controllen = mem::size_of_val(&control);
    // SAFETY: `msg` describes writable buffers that live across the call.
    let len = unsafe { libc::recvmsg(socket.as_raw_fd(), &mut msg, 0) };
    if len < 0 {
        return Err(io::Error::last_os_error());
    }
    let mut at_ns = None;
    // SAFETY: the kernel filled `msg.msg_control` with `msg.msg_controllen` bytes of control
    // messages; the CMSG macros walk only inside them.
    unsafe {
        let mut cmsg = libc::CMSG_FIRSTHDR(&msg);
        while !cmsg.is_null() {
            if (*cmsg).cmsg_level == libc::SOL_SOCKET && (*cmsg).cmsg_type == libc::SO_TIMESTAMPNS {
                let ts = libc::CMSG_DATA(cmsg)
                    .cast::<libc::timespec>()
                    .read_unaligned();
                at_ns = Some(i128::from(ts.tv_sec) * 1_000_000_000 + i128::from(ts.tv_nsec));
            }
            cmsg = libc::CMSG_NXTHDR(&msg, cmsg);
        }
    }
    let at_ns = at_ns.ok_or_else(|| io::Error::other("a datagram without SO_TIMESTAMPNS"))?;
    Ok((len as usize, at_ns))
}
