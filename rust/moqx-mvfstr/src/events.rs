// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The event, segment and address arenas a worker fills between two collects, and the records
//! that go into them.

use std::net::SocketAddr;

use bytes::Bytes;

use crate::ffi::Addr;
use crate::ffi::ConnKey;
use crate::ffi::Event;
use crate::ffi::Segment;
use crate::ffi::segment;

/// One pump's output arenas.
#[derive(Default)]
pub(crate) struct Output {
    pub(crate) events: Vec<Event>,
    pub(crate) segments: Vec<Segment>,
    pub(crate) addrs: Vec<Addr>,
    /// Bumped at each collect, so a [`Mark`] of an earlier pump no longer names an event.
    epoch: u64,
}

/// An event of the current output, for updating it in place.
#[derive(Clone, Copy, Debug)]
pub(crate) struct Mark {
    epoch: u64,
    index: usize,
}

impl Output {
    /// Appends `event` and returns its mark.
    pub(crate) fn push(&mut self, event: Event) -> Mark {
        self.events.push(event);
        Mark {
            epoch: self.epoch,
            index: self.events.len() - 1,
        }
    }

    /// The event `mark` names, if it is in the current output.
    pub(crate) fn get_mut(&mut self, mark: Option<Mark>) -> Option<&mut Event> {
        let mark = mark.filter(|m| m.epoch == self.epoch)?;
        self.events.get_mut(mark.index)
    }

    /// Hands `bytes` to C++ as a segment with its own token; returns its index.
    pub(crate) fn push_segment(&mut self, bytes: Bytes) -> u64 {
        self.segments.push(segment(bytes));
        (self.segments.len() - 1) as u64
    }

    /// Appends `addr`; returns its index.
    pub(crate) fn push_addr(&mut self, addr: SocketAddr) -> u64 {
        self.addrs.push(abi_addr(addr));
        (self.addrs.len() - 1) as u64
    }

    /// Moves the arenas' contents into `published` (whose old contents are dropped) and starts a
    /// new epoch.
    pub(crate) fn publish_into(&mut self, published: &mut Output) {
        std::mem::swap(&mut self.events, &mut published.events);
        std::mem::swap(&mut self.segments, &mut published.segments);
        std::mem::swap(&mut self.addrs, &mut published.addrs);
        self.events.clear();
        self.segments.clear();
        self.addrs.clear();
        self.epoch += 1;
    }
}

/// An event of `kind` for connection `key` of worker `worker`.
pub(crate) fn event(kind: u8, worker: u8, key: ConnKey, stream: u64, a: u64, b: u64) -> Event {
    Event {
        kind,
        worker,
        conn_index: key.index,
        conn_gen: key.r#gen,
        stream,
        a,
        b,
        ..Event::default()
    }
}

/// `addr` as the ABI carries it.
pub(crate) fn abi_addr(addr: SocketAddr) -> Addr {
    let mut out = Addr::default();
    match addr {
        SocketAddr::V4(v4) => {
            out.ip[..4].copy_from_slice(&v4.ip().octets());
            out.family = 4;
        }
        SocketAddr::V6(v6) => {
            out.ip = v6.ip().octets();
            out.scope_id = v6.scope_id();
            out.family = 6;
        }
    }
    out.port = addr.port();
    out
}
