// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! `Session`: one connection's side of the seam. It applies the ops C++ staged for the
//! connection, keeps each stream's port and byte-event thresholds, hands received bytes out as
//! segments, and turns mvfstr's events and readiness edges into C ABI events.

use std::collections::HashMap;
use std::collections::VecDeque;
use std::hash::BuildHasherDefault;
use std::hash::Hasher;
use std::net::SocketAddr;
use std::rc::Rc;
use std::task::Context;
use std::task::Poll;
use std::time::Instant;

use bytes::Bytes;
use mvfstr_driver::Conn;
use mvfstr_driver::QuicSession;
use mvfstr_driver::SendSink;
use mvfstr_proto::AppCode;
use mvfstr_proto::CloseReason;
use mvfstr_proto::ConnEvent;
use mvfstr_proto::ConnStats;
use mvfstr_proto::Connection;
use mvfstr_proto::Dir;
use mvfstr_proto::Initiator;
use mvfstr_proto::OpenError;
use mvfstr_proto::PathEvent;
use mvfstr_proto::SendOrder;
use mvfstr_proto::StreamId;
use mvfstr_proto::StreamReady;
use mvfstr_proto::TransportErrorCode;
use mvfstr_proto::VarInt;

use crate::app::ConnCell;
use crate::app::Core;
use crate::events::Mark;
use crate::events::event;
use crate::ffi::*;
use crate::port::Port;

/// A DATAGRAM room at or below this is short (counted in `datagram_size_short`).
const SHORT_DATAGRAM_ROOM: u64 = 1_200;

/// Added to a `CONN_CLOSED` initiator when the code is a transport error code.
const TRANSPORT_CODE: u64 = 0x100;

/// The kind the worker gives a WRITE or DATAGRAM whose parts it could not take (it counts it in
/// `malformed_ops`); the session closes the connection on it. Crate-internal, outside the ABI's
/// op kinds.
pub(crate) const MALFORMED_OP: u8 = 0xff;

/// One byte-event threshold of a stream: reached once every byte below `at` is acknowledged, the
/// FIN counting as the byte at the final size.
#[derive(Clone, Copy, Debug)]
struct Threshold {
    /// `callback_offset + 1`.
    at: u64,
    /// The stream offset of the write's first byte.
    from: u64,
    /// The write carried FIN.
    fin: bool,
}

/// The session's streams by ID. Stream IDs are small integers handed out in order, so a
/// multiply-and-rotate hash (rustc-hash 2's) stands in for SipHash: one multiply per lookup, and
/// every bit of an ID below 2^31 reaches both the bucket index (the hash's low bits) and
/// hashbrown's control byte (its top 7). The hash is not keyed: a peer that chooses which streams
/// stay open can make their IDs collide, but the map never holds more streams than the two sides'
/// stream limits keep open.
type StreamMap = HashMap<u64, StreamState, StreamIdHash>;

/// Builds [`StreamIdHasher`]s.
type StreamIdHash = BuildHasherDefault<StreamIdHasher>;

/// The hasher of [`StreamMap`], unkeyed: the stream limits bound how many peer-chosen IDs it holds.
#[derive(Default)]
struct StreamIdHasher(u64);

/// rustc-hash 2's 64-bit multiplier.
const STREAM_ID_MULTIPLIER: u64 = 0xf135_7aea_2e62_a9c5;

impl Hasher for StreamIdHasher {
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.write_u64(u64::from(b));
        }
    }

    fn write_u64(&mut self, n: u64) {
        self.0 = self.0.wrapping_add(n).wrapping_mul(STREAM_ID_MULTIPLIER);
    }

    /// The product's well-mixed high bits rotated down to the bucket index.
    fn finish(&self) -> u64 {
        self.0.rotate_left(26)
    }
}

/// What the session keeps of one stream.
#[derive(Debug, Default)]
struct StreamState {
    /// The stream offset after the last byte written.
    written: u64,
    /// A write carried FIN; later writes are refused.
    fin_written: bool,
    /// The send half is reset or stopped: writes are canceled.
    dead: bool,
    port: Port,
    /// Thresholds of the TRACK writes not yet reported, oldest first; the oldest is armed.
    thresholds: VecDeque<Threshold>,
    /// Received bytes handed to C++, and those of them C++ consumed.
    handed: u64,
    consumed: u64,
    /// The FIN went out on a `STREAM_DATA`, or the receive half was stopped.
    ingress_done: bool,
    /// This pump's `BYTES_ACKED` and `WRITE_CANCELED` of the stream, coalesced in place.
    acked: Option<Mark>,
    canceled: Option<Mark>,
}

/// The session of one connection.
pub(crate) struct Session {
    core: Rc<Core>,
    cell: Rc<ConnCell>,
    /// The local address the client's Initial reached.
    local: SocketAddr,
    streams: StreamMap,
    /// The ops and parts being applied, swapped with the inbox's, so neither allocates in
    /// steady state.
    ops: Vec<Op>,
    parts: Vec<Bytes>,
    /// A predicted ID did not match: the connection is closing and later ops are dropped.
    failed: bool,
    /// The connection's stats at the last refresh, for the worker's sums.
    last: ConnStats,
    /// The driver's reading for the phase of the last refresh: one per visit.
    refreshed_at: Option<Instant>,
    /// `CONN_CLOSED` went out.
    closed: bool,
    drained: bool,
}

/// The QUIC direction of an op's BIDI flag.
fn dir_of(flags: u8) -> Dir {
    if flags & MOQX_MVFSTR_OP_FLAG_BIDI != 0 {
        Dir::Bi
    } else {
        Dir::Uni
    }
}

/// The ABI's code for `dir`.
fn dir_code(dir: Dir) -> u64 {
    match dir {
        Dir::Bi => MOQX_MVFSTR_DIR_BIDI,
        Dir::Uni => MOQX_MVFSTR_DIR_UNI,
    }
}

/// MoQ's priority as mvfstr's wire order: class 0 for every stream.
fn send_order(op: &Op) -> SendOrder {
    SendOrder {
        class: 0,
        urgency: op.urgency,
        incremental: op.flags & MOQX_MVFSTR_OP_FLAG_INCREMENTAL != 0,
        order: u128::from(op.order),
    }
}

/// An application error code; values past the varint range are clamped.
fn app_code(value: u64) -> AppCode {
    AppCode(VarInt::from_u64(value).unwrap_or(VarInt::MAX))
}

fn stream_id(id: u64) -> Option<StreamId> {
    VarInt::from_u64(id).ok().map(StreamId::from_varint)
}

fn micros(duration: std::time::Duration) -> u64 {
    u64::try_from(duration.as_micros()).unwrap_or(u64::MAX)
}

/// The ABI's `CONN_CLOSED` initiator code.
fn initiator_code(initiator: Initiator) -> u64 {
    match initiator {
        Initiator::Local => 0,
        Initiator::Peer => 1,
        Initiator::IdleTimeout => 2,
        Initiator::StatelessReset => 3,
        Initiator::PtoLimit => 4,
        Initiator::Internal => 5,
    }
}

/// The peer's `initial_max_stream_data_bidi_local`, `_bidi_remote` and `_uni` (0x05, 0x06, 0x07),
/// each 0 when absent.
fn peer_windows(conn: &Connection) -> [u64; 3] {
    let mut windows = [0; 3];
    let Some(params) = conn.peer_transport_params() else {
        return windows;
    };
    for (id, value) in params.iter() {
        let slot = match id.into_inner() {
            0x05 => 0,
            0x06 => 1,
            0x07 => 2,
            _ => continue,
        };
        windows[slot] = VarInt::decode(value).map_or(0, |(v, _)| v.into_inner());
    }
    windows
}

/// Reports the TRACK writes of `stream` acknowledged through `through`, rewriting through `mark`
/// the stream's report of this pump if it has one: one event per stream per pump.
fn report_acked(core: &Core, key: ConnKey, mark: &mut Option<Mark>, stream: u64, through: u64) {
    let mut out = core.out.borrow_mut();
    if let Some(event) = out.get_mut(*mark) {
        event.a = through;
        return;
    }
    let ev = event(
        MOQX_MVFSTR_EVENT_BYTES_ACKED,
        core.worker,
        key,
        stream,
        through,
        0,
    );
    *mark = Some(out.push(ev));
}

/// Reports the TRACK writes of `stream` from offset `from` on canceled, lowering through `mark`
/// the stream's report of this pump if it has one: one event per stream per pump, at the lowest
/// offset.
fn report_canceled(core: &Core, key: ConnKey, mark: &mut Option<Mark>, stream: u64, from: u64) {
    let mut out = core.out.borrow_mut();
    if let Some(event) = out.get_mut(*mark) {
        event.a = event.a.min(from);
        return;
    }
    let ev = event(
        MOQX_MVFSTR_EVENT_WRITE_CANCELED,
        core.worker,
        key,
        stream,
        from,
        0,
    );
    *mark = Some(out.push(ev));
}

impl Session {
    pub(crate) fn new(core: Rc<Core>, cell: Rc<ConnCell>, local: SocketAddr) -> Self {
        Self {
            core,
            cell,
            local,
            streams: StreamMap::default(),
            ops: Vec::new(),
            parts: Vec::new(),
            failed: false,
            last: ConnStats::default(),
            refreshed_at: None,
            closed: false,
            drained: false,
        }
    }

    fn push(&self, kind: u8, stream: u64, a: u64, b: u64) -> Mark {
        self.core
            .out
            .borrow_mut()
            .push(event(kind, self.core.worker, self.cell.key, stream, a, b))
    }

    /// Keeps the connection's handle, so the worker can wake the session for staged ops.
    fn capture_handle(&self, conn: &Conn<'_>) {
        let mut inbox = self.cell.inbox.borrow_mut();
        if inbox.handle.is_some() || !inbox.open {
            return;
        }
        let handle = conn.handle();
        if !inbox.ops.is_empty() && !inbox.woken && handle.wake().is_ok() {
            inbox.woken = true;
        }
        inbox.handle = Some(handle);
    }

    /// Brings the snapshot and the worker's traffic sums up to date.
    fn refresh(&mut self, conn: &Conn<'_>) {
        let stats = conn.stats();
        self.core.stats.borrow_mut().traffic.add(&self.last, &stats);
        let inbox = self.cell.inbox.borrow();
        if let Some(shared) = &inbox.shared {
            let mut snapshot = shared.get();
            snapshot.srtt_us = micros(stats.smoothed_rtt);
            snapshot.rttvar_us = micros(stats.rtt_var);
            snapshot.latest_rtt_us = micros(stats.latest_rtt);
            snapshot.cwnd_bytes = stats.cwnd;
            snapshot.bytes_in_flight = stats.bytes_in_flight;
            snapshot.bytes_sent = stats.sent_bytes;
            snapshot.bytes_received = stats.recv_bytes;
            snapshot.packets_sent = stats.sent_packets;
            snapshot.packets_received = stats.recv_packets;
            snapshot.packets_lost = stats.lost_packets;
            snapshot.max_datagram_size =
                u32::try_from(conn.max_datagram_size()).unwrap_or(u32::MAX);
            shared.write(snapshot);
        }
        drop(inbox);
        self.last = stats;
        self.refreshed_at = Some(conn.now());
    }

    /// Refreshes once per application visit: every callback of a visit gets the same reading.
    fn visit(&mut self, conn: &Conn<'_>) {
        if self.refreshed_at != Some(conn.now()) {
            self.refresh(conn);
        }
    }

    /// `Connected`: the snapshot with the peer's initial limits, the datagram-size counters, and
    /// `NEW_CONN` with the connection's addresses.
    fn connected(&mut self, conn: &Conn<'_>) {
        let room = conn.max_datagram_size() as u64;
        {
            let mut stats = self.core.stats.borrow_mut();
            if room <= SHORT_DATAGRAM_ROOM {
                stats.datagram_size_short += 1;
            }
            stats.datagram_room_min = Some(stats.datagram_room_min.map_or(room, |m| m.min(room)));
        }
        let [bidi_local, bidi_remote, uni] = peer_windows(conn);
        let alpn_index = conn
            .alpn()
            .and_then(|alpn| self.core.alpn.iter().position(|a| a == alpn))
            .map_or(u32::MAX, |i| u32::try_from(i).unwrap_or(u32::MAX));
        let shared = SharedBox::new();
        shared.write(ConnShared {
            peer_max_streams_bidi: conn.peer_max_streams(Dir::Bi),
            peer_max_streams_uni: conn.peer_max_streams(Dir::Uni),
            peer_initial_max_stream_data_bidi_local: bidi_local,
            peer_initial_max_stream_data_bidi_remote: bidi_remote,
            peer_initial_max_stream_data_uni: uni,
            alpn_index,
            ..ConnShared::default()
        });
        let pointer = shared.as_ptr() as usize as u64;
        {
            let mut inbox = self.cell.inbox.borrow_mut();
            inbox.shared = Some(shared);
            inbox.announced = true;
        }
        self.refresh(conn);
        let index = {
            let mut out = self.core.out.borrow_mut();
            let index = out.push_addr(self.local);
            out.push_addr(conn.remote_address());
            index
        };
        self.push(MOQX_MVFSTR_EVENT_NEW_CONN, 0, pointer, index);
    }

    /// Closes the connection after a predicted stream ID did not match.
    fn mismatch(&mut self, conn: &mut Conn<'_>) {
        self.core.stats.borrow_mut().id_mismatch += 1;
        self.fail(conn, b"stream id prediction mismatch");
    }

    /// Closes the connection with INTERNAL_ERROR after an op C++ staged broke the contract; its
    /// later ops are dropped.
    fn fail(&mut self, conn: &mut Conn<'_>, reason: &'static [u8]) {
        self.failed = true;
        let now = conn.now();
        conn.close_transport(
            now,
            TransportErrorCode::INTERNAL_ERROR,
            Bytes::from_static(reason),
        );
    }

    /// Applies the ops staged for the connection, in staging order.
    fn apply_ops(&mut self, conn: &mut Conn<'_>) {
        {
            let mut inbox = self.cell.inbox.borrow_mut();
            inbox.woken = false;
            std::mem::swap(&mut inbox.ops, &mut self.ops);
            std::mem::swap(&mut inbox.parts, &mut self.parts);
        }
        let ops = std::mem::take(&mut self.ops);
        let mut parts = std::mem::take(&mut self.parts);
        let mut next = 0;
        for op in &ops {
            let count = op.parts_count as usize;
            let end = (next + count).min(parts.len());
            let range = next..end;
            next = end;
            if self.failed {
                continue;
            }
            match op.kind {
                MOQX_MVFSTR_OP_OPEN => self.open(conn, op),
                MOQX_MVFSTR_OP_WRITE => self.write(conn, op, &mut parts[range]),
                MOQX_MVFSTR_OP_SET_ORDER => {
                    if let Some(mut stream) =
                        stream_id(op.stream).and_then(|id| conn.stream(id).ok())
                    {
                        stream.set_order(send_order(op));
                    }
                }
                MOQX_MVFSTR_OP_RESET => self.reset(conn, op),
                MOQX_MVFSTR_OP_STOP_SENDING => {
                    if let Some(mut stream) =
                        stream_id(op.stream).and_then(|id| conn.stream(id).ok())
                    {
                        let _ = stream.stop_sending(app_code(op.value));
                    }
                    if let Some(state) = self.streams.get_mut(&op.stream) {
                        state.ingress_done = true;
                    }
                }
                MOQX_MVFSTR_OP_CONSUME => self.consume(conn, op),
                MOQX_MVFSTR_OP_ARM_CREDIT => {
                    if let Some(mut stream) =
                        stream_id(op.stream).and_then(|id| conn.stream(id).ok())
                    {
                        let _ = stream.notify_credit_above(op.value);
                    }
                }
                MOQX_MVFSTR_OP_ARM_STREAMS => self.arm_streams(conn, op),
                MOQX_MVFSTR_OP_DATAGRAM => {
                    let _ = conn.send_datagram(&parts[range], send_order(op), None);
                }
                MOQX_MVFSTR_OP_CLOSE => {
                    let now = conn.now();
                    conn.close(now, app_code(op.value), Bytes::new());
                }
                MALFORMED_OP => self.fail(conn, b"malformed op"),
                _ => {}
            }
        }
        parts.clear();
        self.parts = parts;
        let mut ops = ops;
        ops.clear();
        self.ops = ops;
    }

    /// OPEN: the stream must get the ID C++ predicted.
    fn open(&mut self, conn: &mut Conn<'_>, op: &Op) {
        match conn.open_stream(dir_of(op.flags), send_order(op)) {
            Ok(id) if id.into_inner() == op.stream => {
                self.streams.insert(op.stream, StreamState::default());
            }
            Ok(_) | Err(OpenError::StreamLimit) => self.mismatch(conn),
            Err(OpenError::Closed) => {}
        }
    }

    /// WRITE: append to the stream's port; a TRACK write gets a threshold; a write that meets a
    /// dead stream is canceled.
    fn write(&mut self, conn: &mut Conn<'_>, op: &Op, parts: &mut [Bytes]) {
        let fin = op.flags & MOQX_MVFSTR_OP_FLAG_FIN != 0;
        let track = op.flags & MOQX_MVFSTR_OP_FLAG_TRACK != 0;
        let id = op.stream;
        let Some(state) = self.streams.get_mut(&id) else {
            if track {
                report_canceled(&self.core, self.cell.key, &mut None, id, 0);
            }
            return;
        };
        if state.dead || state.fin_written {
            if track {
                let from = state.written;
                report_canceled(&self.core, self.cell.key, &mut state.canceled, id, from);
            }
            return;
        }
        let len: u64 = parts.iter().map(|p| p.len() as u64).sum();
        let from = state.written;
        state.written += len;
        state.port.append(parts.iter_mut().map(std::mem::take));
        if fin {
            state.fin_written = true;
            state.port.finish();
        }
        let mut arm = None;
        if track && (len > 0 || fin) {
            // callback_offset = from + len - 1 + fin; the threshold is one past it.
            let at = from + len + u64::from(fin);
            state.thresholds.push_back(Threshold { at, from, fin });
            if state.thresholds.len() == 1 {
                arm = Some(at);
            }
        }
        if let Some(mut stream) = stream_id(id).and_then(|sid| conn.stream(sid).ok()) {
            if let Some(at) = arm {
                let _ = stream.track(at);
            }
            stream.wake_producer();
        }
    }

    /// RESET: C++ cancels the stream's byte events itself; drop what is unsent.
    fn reset(&mut self, conn: &mut Conn<'_>, op: &Op) {
        if let Some(mut stream) = stream_id(op.stream).and_then(|id| conn.stream(id).ok()) {
            let _ = stream.reset(app_code(op.value));
        }
        if let Some(state) = self.streams.get_mut(&op.stream) {
            state.dead = true;
            state.port.clear();
            state.thresholds.clear();
        }
    }

    /// CONSUME: return read credit for bytes C++ has read.
    fn consume(&mut self, conn: &mut Conn<'_>, op: &Op) {
        let Some(state) = self.streams.get_mut(&op.stream) else {
            return;
        };
        let n = op.value.min(state.handed - state.consumed);
        if n == 0 {
            return;
        }
        let Some(mut stream) = stream_id(op.stream).and_then(|id| conn.stream(id).ok()) else {
            return;
        };
        if stream.consume(n as usize).is_ok() {
            state.consumed += n;
        }
    }

    /// ARM_STREAMS: answer at once if the peer's limit is above the mirrored one, else make the
    /// open mvfstr refuses, which arms its `StreamsAvailable`.
    fn arm_streams(&mut self, conn: &mut Conn<'_>, op: &Op) {
        let dir = dir_of(op.flags);
        let limit = conn.peer_max_streams(dir);
        if limit > op.value {
            self.push(MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE, 0, dir_code(dir), limit);
            return;
        }
        match conn.open_stream(dir, send_order(op)) {
            Err(OpenError::StreamLimit | OpenError::Closed) => {}
            Ok(_) => self.mismatch(conn),
        }
    }

    /// `Readable` / `Finished`: the received bytes not handed out yet, one segment each, and the
    /// FIN once every byte before it is out.
    fn ingress(&mut self, conn: &mut Conn<'_>, id: StreamId) {
        let state = self.streams.entry(id.into_inner()).or_default();
        if state.ingress_done {
            return;
        }
        let Ok(stream) = conn.stream(id) else {
            return;
        };
        let mut skip = state.handed - state.consumed;
        let mut out = self.core.out.borrow_mut();
        let first = out.segments.len() as u64;
        for segment in stream.readable().segments() {
            let len = segment.len() as u64;
            if skip >= len {
                skip -= len;
                continue;
            }
            let piece = if skip > 0 {
                segment.slice(skip as usize..)
            } else {
                segment.clone()
            };
            skip = 0;
            state.handed += piece.len() as u64;
            out.push_segment(piece);
        }
        let count = out.segments.len() as u64 - first;
        let fin = stream.peer_finished();
        if count == 0 && !fin {
            return;
        }
        let mut ev = event(
            MOQX_MVFSTR_EVENT_STREAM_DATA,
            self.core.worker,
            self.cell.key,
            id.into_inner(),
            first,
            count,
        );
        if fin {
            ev.flags = MOQX_MVFSTR_EVENT_FLAG_FIN;
            state.ingress_done = true;
        }
        out.push(ev);
    }

    /// `Progress`: pop the armed threshold and the data thresholds `acked_end` covers, re-arm the
    /// next, and report the last popped.
    fn progress(&mut self, conn: &mut Conn<'_>, id: StreamId) {
        let raw = id.into_inner();
        let Some(state) = self.streams.get_mut(&raw) else {
            return;
        };
        let Some(armed) = state.thresholds.pop_front() else {
            return;
        };
        let Ok(mut stream) = conn.stream(id) else {
            return;
        };
        let acked_end = stream.acked_end();
        let mut last = armed.at;
        while let Some(next) = state.thresholds.front() {
            if next.fin || next.at > acked_end {
                break;
            }
            last = next.at;
            state.thresholds.pop_front();
        }
        if let Some(next) = state.thresholds.front() {
            let _ = stream.track(next.at);
        }
        report_acked(&self.core, self.cell.key, &mut state.acked, raw, last - 1);
    }

    /// `Stopped`: the peer's STOP_SENDING reset the send half; the TRACK writes not yet
    /// acknowledged are canceled.
    fn stopped(&mut self, raw: u64) {
        let Some(state) = self.streams.get_mut(&raw) else {
            return;
        };
        state.dead = true;
        state.port.clear();
        let first = state.thresholds.front().map(|t| t.from);
        state.thresholds.clear();
        if let Some(from) = first {
            report_canceled(&self.core, self.cell.key, &mut state.canceled, raw, from);
        }
    }

    /// The connection is gone from the crate's point of view: no more ops, and its slot is freed
    /// unless C++ holds it (`NEW_CONN` emitted), which only `RELEASE_CONN` ends.
    fn retire(&mut self) {
        let Ok(mut inbox) = self.cell.inbox.try_borrow_mut() else {
            return;
        };
        inbox.open = false;
        inbox.handle = None;
        inbox.ops.clear();
        inbox.parts.clear();
        let announced = inbox.announced;
        drop(inbox);
        if !announced && let Ok(mut conns) = self.core.conns.try_borrow_mut() {
            conns.remove(self.cell.key);
        }
    }
}

impl QuicSession for Session {
    fn on_event(&mut self, conn: &mut Conn<'_>, event: ConnEvent) {
        self.capture_handle(conn);
        match event {
            ConnEvent::Connected => self.connected(conn),
            ConnEvent::StreamsAvailable { dir } => {
                let limit = conn.peer_max_streams(dir);
                self.push(MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE, 0, dir_code(dir), limit);
            }
            ConnEvent::Path(PathEvent::Migrated { remote }) => {
                let index = self.core.out.borrow_mut().push_addr(remote);
                self.push(MOQX_MVFSTR_EVENT_PATH_MIGRATED, 0, 0, index);
            }
            ConnEvent::DatagramsReadable => {
                while let Some(datagram) = conn.read_datagram() {
                    let index = self.core.out.borrow_mut().push_segment(datagram);
                    self.push(MOQX_MVFSTR_EVENT_DATAGRAM, 0, index, 0);
                }
            }
            ConnEvent::Closed { reason, initiator } => {
                self.refresh(conn);
                let (code, transport) = match reason {
                    CloseReason::Transport { code, .. } => (code.into_inner(), true),
                    CloseReason::Application { code, .. } => (code.0.into_inner(), false),
                    CloseReason::Silent | CloseReason::NoCommonVersion => (0, false),
                };
                let b = initiator_code(initiator) + if transport { TRANSPORT_CODE } else { 0 };
                if self.cell.inbox.borrow().announced {
                    self.push(MOQX_MVFSTR_EVENT_CONN_CLOSED, 0, code, b);
                    self.closed = true;
                }
            }
            ConnEvent::Drained => {
                self.refresh(conn);
                self.drained = true;
                if self.cell.inbox.borrow().announced {
                    self.push(MOQX_MVFSTR_EVENT_CONN_DRAINED, 0, 0, 0);
                }
                self.retire();
            }
            _ => {}
        }
        self.visit(conn);
    }

    fn on_stream(&mut self, conn: &mut Conn<'_>, id: StreamId, ready: StreamReady) {
        let raw = id.into_inner();
        match ready {
            StreamReady::Opened => {
                self.streams.entry(raw).or_default();
                self.push(MOQX_MVFSTR_EVENT_STREAM_OPENED, raw, 0, 0);
            }
            StreamReady::Readable | StreamReady::Finished => self.ingress(conn, id),
            StreamReady::Reset { code, final_size } => {
                if let Some(state) = self.streams.get_mut(&raw) {
                    state.ingress_done = true;
                }
                self.push(
                    MOQX_MVFSTR_EVENT_STREAM_RESET,
                    raw,
                    code.0.into_inner(),
                    final_size,
                );
            }
            StreamReady::Stopped { code } => {
                self.push(
                    MOQX_MVFSTR_EVENT_STREAM_STOPPED,
                    raw,
                    code.0.into_inner(),
                    0,
                );
                self.stopped(raw);
            }
            StreamReady::Writable => {
                if self.streams.get(&raw).is_some_and(|s| s.port.has_work())
                    && let Ok(mut stream) = conn.stream(id)
                {
                    stream.wake_producer();
                }
            }
            StreamReady::CreditRaised => {
                let Ok(mut stream) = conn.stream(id) else {
                    return;
                };
                let limit = stream.credit_limit();
                if self.streams.get(&raw).is_some_and(|s| s.port.has_work()) {
                    stream.wake_producer();
                }
                self.push(MOQX_MVFSTR_EVENT_STREAM_CREDIT, raw, limit, 0);
            }
            StreamReady::Progress => self.progress(conn, id),
            StreamReady::Sent => {}
            StreamReady::Closed => {
                self.streams.remove(&raw);
                self.push(MOQX_MVFSTR_EVENT_STREAM_CLOSED, raw, 0, 0);
            }
        }
        self.visit(conn);
    }

    fn poll_send(
        &mut self,
        cx: &mut Context<'_>,
        id: StreamId,
        sink: &mut SendSink<'_>,
    ) -> Poll<()> {
        let Some(state) = self.streams.get_mut(&id.into_inner()) else {
            return Poll::Pending;
        };
        if state.dead {
            state.port.clear();
            return Poll::Pending;
        }
        if state.port.drain(sink) {
            // The driver keeps a producer that returned Ready with progress on the pull-ready
            // list, so it is polled again whenever the stream has room.
            return Poll::Ready(());
        }
        if state.port.has_work() {
            // Pending parks the producer: wake it, so it is polled once the stream has room.
            cx.waker().wake_by_ref();
        }
        Poll::Pending
    }

    fn poll_session(&mut self, _cx: &mut Context<'_>, conn: &mut Conn<'_>) -> Poll<()> {
        self.capture_handle(conn);
        self.apply_ops(conn);
        self.refresh(conn);
        Poll::Pending
    }
}

impl Drop for Session {
    /// mvfstr drops a session without `Closed` or `Drained` when it tears the connection down
    /// after a contained panic (the driver's `poison`) or when the endpoint is aborted. A
    /// connection C++ holds still gets its close and its drain, so its session ends once and its
    /// `RELEASE_CONN` frees the slot.
    fn drop(&mut self) {
        if self.drained {
            return;
        }
        let announced = self
            .cell
            .inbox
            .try_borrow()
            .is_ok_and(|inbox| inbox.announced);
        if announced && let Ok(mut out) = self.core.out.try_borrow_mut() {
            let (worker, key) = (self.core.worker, self.cell.key);
            if !self.closed {
                out.push(event(
                    MOQX_MVFSTR_EVENT_CONN_CLOSED,
                    worker,
                    key,
                    0,
                    TransportErrorCode::INTERNAL_ERROR.into_inner(),
                    initiator_code(Initiator::Internal) + TRANSPORT_CODE,
                ));
            }
            out.push(event(MOQX_MVFSTR_EVENT_CONN_DRAINED, worker, key, 0, 0, 0));
        }
        self.retire();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A session of worker 2 on a fresh slot; `announced` as if `NEW_CONN` went out.
    fn session(announced: bool) -> (Rc<Core>, Rc<ConnCell>, Session) {
        let local: SocketAddr = "127.0.0.1:4433".parse().expect("an address");
        let core = Rc::new(Core::new(2, local, vec![b"moqt-16".to_vec()]));
        let cell = core.conns.borrow_mut().insert();
        if announced {
            let mut inbox = cell.inbox.borrow_mut();
            inbox.announced = true;
            inbox.shared = Some(SharedBox::new());
        }
        let session = Session::new(Rc::clone(&core), Rc::clone(&cell), local);
        (core, cell, session)
    }

    /// The events pushed so far, as (kind, worker, slot index, a, b).
    fn events(core: &Core) -> Vec<(u8, u8, u32, u64, u64)> {
        core.out
            .borrow()
            .events
            .iter()
            .map(|e| (e.kind, e.worker, e.conn_index, e.a, e.b))
            .collect()
    }

    /// mvfstr drops a session without `Closed` or `Drained` when it tears the connection down
    /// after a panic in the session, its connection or the TLS host (the driver's `poison`). C++
    /// holds the connection, so it still gets `CONN_CLOSED` (INTERNAL_ERROR, internal, transport
    /// code) and then `CONN_DRAINED`, and the slot stays until its `RELEASE_CONN`.
    #[test]
    fn an_announced_session_dropped_without_closed_or_drained_reports_both() {
        let (core, cell, session) = session(true);
        drop(session);
        let index = cell.key.index;
        assert_eq!(
            events(&core),
            vec![
                (
                    MOQX_MVFSTR_EVENT_CONN_CLOSED,
                    2,
                    index,
                    TransportErrorCode::INTERNAL_ERROR.into_inner(),
                    5 + 0x100
                ),
                (MOQX_MVFSTR_EVENT_CONN_DRAINED, 2, index, 0, 0),
            ]
        );
        assert!(
            core.conns.borrow().get(cell.key).is_some(),
            "the slot waits for RELEASE_CONN"
        );
        let inbox = cell.inbox.borrow();
        assert!(!inbox.open, "later ops are dropped");
        assert!(
            inbox.shared.is_some(),
            "the snapshot lives until RELEASE_CONN"
        );
    }

    /// A session that reported `CONN_CLOSED` (mvfstr's `Closed` came, then the panic in the
    /// draining period) adds only `CONN_DRAINED`, so C++ sees one close.
    #[test]
    fn a_closed_session_dropped_before_drained_reports_only_the_drain() {
        let (core, cell, mut session) = session(true);
        session.closed = true;
        drop(session);
        assert_eq!(
            events(&core),
            vec![(MOQX_MVFSTR_EVENT_CONN_DRAINED, 2, cell.key.index, 0, 0)]
        );
    }

    /// A session C++ never heard of reports nothing and frees its own slot.
    #[test]
    fn an_unannounced_session_dropped_reports_nothing_and_frees_its_slot() {
        let (core, cell, session) = session(false);
        drop(session);
        assert_eq!(events(&core), vec![]);
        assert!(core.conns.borrow().get(cell.key).is_none());
    }

    /// A session that drained already reported `CONN_DRAINED`; its drop adds nothing.
    #[test]
    fn a_drained_session_dropped_reports_nothing_more() {
        let (core, _cell, mut session) = session(true);
        session.drained = true;
        drop(session);
        assert_eq!(events(&core), vec![]);
    }

    /// The stream map's hash spreads the IDs of each of QUIC's four stream kinds (the two low
    /// bits) over the table's buckets and its control bytes: for 4,096 consecutive IDs of a kind,
    /// the low 12 bits of the hashes (the bucket index of a 4,096-bucket table) take at least
    /// 2,048 values, where a hash that keeps the kind bits fixed takes 1,024, and the top 7 bits
    /// (hashbrown's control byte) take all 128.
    #[test]
    fn stream_id_hashes_spread_over_buckets_and_control_bytes() {
        use std::collections::HashSet;
        use std::hash::BuildHasher;
        let build = StreamIdHash::default();
        for kind in 0..4u64 {
            let hashes: Vec<u64> = (0..4_096u64)
                .map(|n| build.hash_one((n << 2) | kind))
                .collect();
            let buckets: HashSet<u64> = hashes.iter().map(|h| h & 0xfff).collect();
            let control: HashSet<u64> = hashes.iter().map(|h| h >> 57).collect();
            assert!(
                buckets.len() >= 2_048,
                "kind {kind}: {} bucket indices for 4,096 IDs",
                buckets.len()
            );
            assert_eq!(control.len(), 128, "kind {kind}: control bytes");
        }
    }
}
