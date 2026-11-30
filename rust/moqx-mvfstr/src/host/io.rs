// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! [`EvbIoHost`]: the crate's mvfstr `IoHost` on a folly EventBase, and the host's calls into the
//! C++ host (`HostCallbacks`).
//!
//! Each registered fd gets one folly `EventHandler`, registered `READ|PERSIST` once for the
//! registration's life and never toggled; its readiness reaches Rust as the fd's bit in
//! `PumpIn::ready_mask`, and the pump sets the fd's `Readiness`. `watch_writable` asks the C++
//! host for one one-shot WRITE handler, after a send returned EAGAIN; that handler sets the same
//! bit, so while a write watch is pending the pump asks the kernel (`poll` with no wait) which of
//! the two the fd is ready for, and asks for the watch again when the fd is readable but still
//! unwritable (`IoShared::dispatch`). Dropping a registration releases the fd's handlers through
//! `register_fd(cpp_host, -1, bit)` before the backend closes the socket.

use std::cell::Cell;
use std::cell::RefCell;
use std::ffi::c_void;
use std::io;
use std::os::fd::AsRawFd;
use std::os::fd::BorrowedFd;
use std::os::fd::RawFd;
use std::rc::Rc;

use mvfstr_io::Interest;
use mvfstr_io::IoHost;
use mvfstr_io::Readiness;

use crate::ffi::HostCallbacks;

/// The `ready_mask` bit of the host's eventfd.
pub const EVENTFD_BIT: u32 = 0;
/// The `ready_mask` bit of timerfd W (the wheel).
pub const WHEEL_BIT: u32 = 1;
/// The `ready_mask` bit of timerfd F (the fine timers).
pub const FINE_BIT: u32 = 2;
/// The first bit for sockets; bits up to 63 serve sockets, one each.
pub const FIRST_SOCKET_BIT: u32 = 3;
const BITS: u32 = 64;

/// The C++ host's callbacks, and the sockets registered with it by bit.
pub(crate) struct IoShared {
    callbacks: HostCallbacks,
    cpp_host: *mut c_void,
    sockets: RefCell<Vec<Option<Socket>>>,
    /// Set at host shutdown: the C++ host may be gone, so no callback is made after it.
    closed: Cell<bool>,
}

struct Socket {
    fd: RawFd,
    readiness: Readiness,
    /// `watch_writable` armed a WRITE handler that has not reported yet.
    write_watch: bool,
}

impl IoShared {
    /// Wraps the callbacks of `moqx_mvfstr_host_new`; `cpp_host` goes back to each of them.
    pub(crate) fn new(callbacks: HostCallbacks, cpp_host: *mut c_void) -> io::Result<Rc<Self>> {
        if callbacks.register_fd.is_none() || callbacks.watch_writable.is_none() {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "HostCallbacks lacks register_fd or watch_writable",
            ));
        }
        Ok(Rc::new(Self {
            callbacks,
            cpp_host,
            sockets: RefCell::new((0..BITS).map(|_| None).collect()),
            closed: Cell::new(false),
        }))
    }

    /// The C++ host's `iobuf_release`, which frees an adopted payload owner.
    pub(crate) fn iobuf_release(&self) -> Option<unsafe extern "C" fn(owner: *mut c_void)> {
        self.callbacks.iobuf_release
    }

    /// Registers one of the host's own fds (eventfd, timerfds) at its fixed `bit`.
    pub(crate) fn register_host_fd(&self, fd: RawFd, bit: u32) -> io::Result<()> {
        self.register_fd(fd, bit)
    }

    /// Releases the handlers of the host's own fds, before the host closes them, and stops every
    /// later callback: after this the C++ host may go away.
    pub(crate) fn shutdown(&self) {
        if self.closed.replace(true) {
            return;
        }
        for bit in [EVENTFD_BIT, WHEEL_BIT, FINE_BIT] {
            self.release(bit);
        }
    }

    /// Sets the `Readiness` of every socket whose bit is in `mask`, outside any task poll.
    ///
    /// The C++ host reports a WRITE handler it could not register by setting the fd's bit in the
    /// next loop iteration, so while a write watch is pending:
    /// - a bit with which the kernel shows the socket neither readable nor writable counts as
    ///   writable and ends the watch; the backend then retries its send and, on EAGAIN, asks for a
    ///   new watch. Otherwise such a report costs one send that meets EAGAIN;
    /// - a bit with which it shows the socket readable but not writable sets Read and asks the C++
    ///   host for the watch again, which arms nothing while its WRITE handler is registered and
    ///   retries the registration when it is not. The report may be the failure's, and the
    ///   backend, which still waits for Write, will not ask again.
    pub(crate) fn dispatch(&self, mask: u64) {
        let mut bits = mask & !((1u64 << FIRST_SOCKET_BIT) - 1);
        while bits != 0 {
            let bit = bits.trailing_zeros() as usize;
            bits &= bits - 1;
            let (readiness, read, write, rewatch) = {
                let mut sockets = self.sockets.borrow_mut();
                let Some(socket) = sockets[bit].as_mut() else {
                    continue;
                };
                let (read, write) = if socket.write_watch {
                    let (read, write) = poll_now(socket.fd);
                    (read, write || !read)
                } else {
                    (true, false)
                };
                if write {
                    socket.write_watch = false;
                }
                let rewatch = socket.write_watch.then_some(socket.fd);
                (socket.readiness.clone(), read, write, rewatch)
            };
            // Set and call out with no borrow held: a set wakes a task.
            if write {
                readiness.set(Interest::Write);
            }
            if read {
                readiness.set(Interest::Read);
            }
            if let Some(fd) = rewatch {
                let _ = self.call_watch_writable(fd);
            }
        }
    }

    fn register_fd(&self, fd: RawFd, bit: u32) -> io::Result<()> {
        if self.closed.get() {
            return Err(io::Error::new(
                io::ErrorKind::NotConnected,
                "the host has shut down",
            ));
        }
        let Some(register) = self.callbacks.register_fd else {
            return Err(io::Error::from(io::ErrorKind::Unsupported));
        };
        // SAFETY: `register` is the C++ host's callback, called on the owner thread with the
        // `cpp_host` it was given, which stays valid until the host shuts down (checked above).
        let rc = unsafe { register(self.cpp_host, fd, bit) };
        if rc == 0 {
            Ok(())
        } else {
            Err(io::Error::from_raw_os_error(if rc < 0 {
                -rc
            } else {
                libc::EIO
            }))
        }
    }

    /// Releases the handlers of `bit`: `register_fd(cpp_host, -1, bit)`.
    fn release(&self, bit: u32) {
        if let Some(register) = self.callbacks.register_fd {
            // SAFETY: as in `register_fd`; the release is made before the host is marked gone.
            let _ = unsafe { register(self.cpp_host, -1, bit) };
        }
    }

    fn watch(&self, bit: u32) -> io::Result<()> {
        if self.closed.get() {
            return Err(io::Error::new(
                io::ErrorKind::NotConnected,
                "the host has shut down",
            ));
        }
        let fd = {
            let mut sockets = self.sockets.borrow_mut();
            let socket = sockets[bit as usize]
                .as_mut()
                .ok_or_else(|| io::Error::from(io::ErrorKind::NotFound))?;
            socket.write_watch = true;
            socket.fd
        };
        self.call_watch_writable(fd)
    }

    /// Asks the C++ host for a one-shot WRITE handler on `fd`, a registered socket's fd.
    fn call_watch_writable(&self, fd: RawFd) -> io::Result<()> {
        if self.closed.get() {
            return Err(io::Error::new(
                io::ErrorKind::NotConnected,
                "the host has shut down",
            ));
        }
        let Some(watch) = self.callbacks.watch_writable else {
            return Err(io::Error::from(io::ErrorKind::Unsupported));
        };
        // SAFETY: `watch` is the C++ host's callback, called on the owner thread with its
        // `cpp_host`, valid until the host shuts down (checked above); `fd` is registered.
        unsafe { watch(self.cpp_host, fd) };
        Ok(())
    }
}

/// Which of read and write `fd` is ready for now, without waiting. An error or hangup counts as
/// readable, so the backend's next receive reports it. A failed `poll` reports both, which costs
/// the backend at most one receive and one send that meet EAGAIN.
fn poll_now(fd: RawFd) -> (bool, bool) {
    let mut entry = libc::pollfd {
        fd,
        events: libc::POLLIN | libc::POLLOUT,
        revents: 0,
    };
    // SAFETY: one live `pollfd`, no wait.
    let n = unsafe { libc::poll(&raw mut entry, 1, 0) };
    if n < 0 {
        return (true, true);
    }
    if n == 0 {
        return (false, false);
    }
    let read = entry.revents & (libc::POLLIN | libc::POLLERR | libc::POLLHUP) != 0;
    let write = entry.revents & libc::POLLOUT != 0;
    (read, write)
}

/// The mvfstr `IoHost` of one IO EventBase; a cheap handle onto its [`EvbHost`](super::EvbHost).
#[derive(Clone)]
pub struct EvbIoHost {
    shared: Rc<IoShared>,
}

impl EvbIoHost {
    pub(crate) fn new(shared: Rc<IoShared>) -> Self {
        Self { shared }
    }
}

/// One fd's registration with an [`EvbIoHost`]; dropping it deregisters the fd.
pub struct EvbRegistration {
    shared: Rc<IoShared>,
    bit: u32,
}

impl IoHost for EvbIoHost {
    type Registration = EvbRegistration;

    fn register(&self, fd: BorrowedFd<'_>, readiness: Readiness) -> io::Result<EvbRegistration> {
        let shared = &self.shared;
        let bit = {
            let mut sockets = shared.sockets.borrow_mut();
            let bit = (FIRST_SOCKET_BIT..BITS)
                .find(|&bit| sockets[bit as usize].is_none())
                .ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::OutOfMemory,
                        "the host's ready_mask has no bit left for another socket",
                    )
                })?;
            sockets[bit as usize] = Some(Socket {
                fd: fd.as_raw_fd(),
                readiness,
                write_watch: false,
            });
            bit
        };
        if let Err(error) = shared.register_fd(fd.as_raw_fd(), bit) {
            shared.sockets.borrow_mut()[bit as usize] = None;
            return Err(error);
        }
        Ok(EvbRegistration {
            shared: Rc::clone(shared),
            bit,
        })
    }

    fn watch_writable(&self, registration: &EvbRegistration) -> io::Result<()> {
        self.shared.watch(registration.bit)
    }
}

impl Drop for EvbRegistration {
    fn drop(&mut self) {
        let socket = self.shared.sockets.borrow_mut()[self.bit as usize].take();
        if !self.shared.closed.get() {
            self.shared.release(self.bit);
        }
        drop(socket);
    }
}
