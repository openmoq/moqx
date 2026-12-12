// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The worker's connection registry and its `QuicApplication`: accepted connections get a
//! connection key, the slot C++ names them by, and a `Session`; after quiesce, attempts are
//! refused.

use std::cell::Cell;
use std::cell::RefCell;
use std::net::SocketAddr;
use std::rc::Rc;

use bytes::Bytes;
use mvfstr_driver::ConnHandle;
use mvfstr_driver::ConnInfo;
use mvfstr_driver::QuicApplication;
use mvfstr_driver::Refusal;
use mvfstr_proto::ConnOptions;

use crate::events::Output;
use crate::ffi::ConnKey;
use crate::ffi::Op;
use crate::ffi::SharedBox;
use crate::session::Session;
use crate::stats::TrafficSums;

/// State of one worker that its sessions share with the `Worker`, on the worker's thread.
pub(crate) struct Core {
    /// The worker's index, stamped on its events.
    pub(crate) worker: u8,
    /// The address the worker serves.
    pub(crate) local: SocketAddr,
    /// The ALPN list, in moqx's preference order.
    pub(crate) alpn: Vec<Vec<u8>>,
    /// The output of the pump in progress.
    pub(crate) out: RefCell<Output>,
    /// The connections C++ can name.
    pub(crate) conns: RefCell<Slab>,
    /// Counters the sessions keep.
    pub(crate) stats: RefCell<Stats>,
    /// Set by quiesce: new connection attempts are refused.
    pub(crate) quiesced: Cell<bool>,
}

impl Core {
    pub(crate) fn new(worker: u8, local: SocketAddr, alpn: Vec<Vec<u8>>) -> Self {
        Self {
            worker,
            local,
            alpn,
            out: RefCell::new(Output::default()),
            conns: RefCell::new(Slab::default()),
            stats: RefCell::new(Stats::default()),
            quiesced: Cell::new(false),
        }
    }
}

/// The counters of the counter block that the sessions keep (the worker's harvest sums them).
#[derive(Clone, Copy, Debug, Default)]
pub(crate) struct Stats {
    pub(crate) datagram_size_short: u64,
    pub(crate) datagram_room_min: Option<u64>,
    pub(crate) id_mismatch: u64,
    pub(crate) traffic: TrafficSums,
}

/// One connection as both the worker (staging its ops) and its session (applying them) see it.
pub(crate) struct ConnCell {
    pub(crate) key: ConnKey,
    pub(crate) inbox: RefCell<Inbox>,
}

/// What the worker hands a session, and what the session lets the worker know.
#[derive(Default)]
pub(crate) struct Inbox {
    /// Ops staged for the connection and not applied yet, in staging order; each `parts_count`
    /// counts its entries in `parts`.
    pub(crate) ops: Vec<Op>,
    /// The parts of the WRITE and DATAGRAM ops in `ops`, in order.
    pub(crate) parts: Vec<Bytes>,
    /// Wakes the session; set at its first callback.
    pub(crate) handle: Option<ConnHandle>,
    /// The session was woken for the ops in `ops`.
    pub(crate) woken: bool,
    /// The snapshot, from `NEW_CONN` until `RELEASE_CONN`.
    pub(crate) shared: Option<SharedBox>,
    /// C++ holds the connection: from `NEW_CONN` until `RELEASE_CONN`, which alone frees the slot
    /// meanwhile. Connection events are emitted only while it is set.
    pub(crate) announced: bool,
    /// Ops are taken: from accept until the connection drains or is released.
    pub(crate) open: bool,
}

/// The connection slots of one worker, named by (index, generation).
#[derive(Default)]
pub(crate) struct Slab {
    slots: Vec<Slot>,
    free: Vec<u32>,
}

#[derive(Default)]
struct Slot {
    generation: u32,
    cell: Option<Rc<ConnCell>>,
}

impl Slab {
    /// Takes a free slot for a new connection.
    pub(crate) fn insert(&mut self) -> Rc<ConnCell> {
        let index = self.free.pop().unwrap_or_else(|| {
            self.slots.push(Slot::default());
            u32::try_from(self.slots.len() - 1).unwrap_or(u32::MAX)
        });
        let slot = &mut self.slots[index as usize];
        let cell = Rc::new(ConnCell {
            key: ConnKey {
                index,
                r#gen: slot.generation,
            },
            inbox: RefCell::new(Inbox {
                open: true,
                ..Inbox::default()
            }),
        });
        slot.cell = Some(Rc::clone(&cell));
        cell
    }

    /// The connection named by `key`, if its slot still holds it.
    pub(crate) fn get(&self, key: ConnKey) -> Option<&Rc<ConnCell>> {
        let slot = self.slots.get(key.index as usize)?;
        slot.cell.as_ref().filter(|_| slot.generation == key.r#gen)
    }

    /// Frees the slot of `key`, if it still holds that connection.
    pub(crate) fn remove(&mut self, key: ConnKey) -> Option<Rc<ConnCell>> {
        let slot = self.slots.get_mut(key.index as usize)?;
        if slot.generation != key.r#gen || slot.cell.is_none() {
            return None;
        }
        slot.generation = slot.generation.wrapping_add(1);
        self.free.push(key.index);
        slot.cell.take()
    }
}

/// The worker's application: one `Session` per accepted connection.
pub(crate) struct App {
    core: Rc<Core>,
}

impl App {
    pub(crate) fn new(core: Rc<Core>) -> Self {
        Self { core }
    }
}

impl QuicApplication for App {
    type Session = Session;

    fn accept(&mut self, info: &ConnInfo, _options: &mut ConnOptions) -> Result<Session, Refusal> {
        if self.core.quiesced.get() {
            return Err(Refusal::Refuse);
        }
        let local = SocketAddr::new(
            info.local_ip.unwrap_or(self.core.local.ip()),
            self.core.local.port(),
        );
        let cell = self.core.conns.borrow_mut().insert();
        Ok(Session::new(Rc::clone(&self.core), cell, local))
    }

    fn quiesce(&mut self) {
        self.core.quiesced.set(true);
    }
}
