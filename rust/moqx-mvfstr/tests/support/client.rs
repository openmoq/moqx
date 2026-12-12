// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The test client: an mvfstr client driver whose session records what the worker sends and runs
//! the commands the test queues.

use std::cell::RefCell;
use std::collections::BTreeMap;
use std::collections::VecDeque;
use std::rc::Rc;
use std::task::Context;
use std::task::Poll;

use bytes::Bytes;
use mvfstr_driver::Conn;
use mvfstr_driver::ConnHandle;
use mvfstr_driver::ConnInfo;
use mvfstr_driver::QuicApplication;
use mvfstr_driver::QuicSession;
use mvfstr_driver::Refusal;
use mvfstr_driver::SendSink;
use mvfstr_proto::AppCode;
use mvfstr_proto::CloseReason;
use mvfstr_proto::ConnEvent;
use mvfstr_proto::ConnOptions;
use mvfstr_proto::Dir;
use mvfstr_proto::Initiator;
use mvfstr_proto::SendOrder;
use mvfstr_proto::StreamId;
use mvfstr_proto::StreamReady;
use mvfstr_proto::VarInt;

use super::ops::pattern;

/// The client application: it opens connections only.
pub struct ClientApp;

impl QuicApplication for ClientApp {
    type Session = ClientSession;

    fn accept(
        &mut self,
        _info: &ConnInfo,
        _options: &mut ConnOptions,
    ) -> Result<ClientSession, Refusal> {
        Err(Refusal::Ignore)
    }
}

/// What the client saw of one stream, and what it still has to send on it.
#[derive(Debug, Default)]
pub struct StreamState {
    /// Bytes received, in order (the worker's egress); empty under [`ClientState::discard`].
    pub received: Vec<u8>,
    /// How many bytes were received, kept or not.
    pub received_len: u64,
    /// Whether the worker's FIN arrived with every byte before it.
    pub fin: bool,
    /// The code of the worker's RESET_STREAM, if one came.
    pub reset: Option<u64>,
    /// The code of the worker's STOP_SENDING, if one came.
    pub stopped: Option<u64>,
    /// Whether the stream's `Closed` edge came (both halves terminal; it is reaped).
    pub closed: bool,
    /// Bytes queued to send, in order.
    pub outgoing: VecDeque<Bytes>,
    /// The stream offset of the next byte to queue, for the pattern.
    pub queued_end: u64,
    /// Bytes pushed into mvfstr so far.
    pub pushed: u64,
    /// Whether to finish the send half once `outgoing` is empty.
    pub finish: bool,
    /// Whether the send half was finished.
    pub finished: bool,
    /// Bytes pushed per poll in drip mode (0: off).
    pub drip: usize,
}

/// A command for the session, run at its next `poll_session`.
#[derive(Clone, Debug)]
pub enum Cmd {
    /// Open a stream and queue `len` pattern bytes, then FIN if `fin`.
    #[allow(dead_code)]
    Open {
        /// Direction.
        dir: Dir,
        /// Pattern bytes to send.
        len: usize,
        /// Whether to finish after them.
        fin: bool,
    },
    /// Open `count` unidirectional streams in drip mode: `chunk` bytes per poll, without end.
    #[allow(dead_code)]
    OpenDrips {
        /// Streams.
        count: usize,
        /// Bytes per poll.
        chunk: usize,
    },
    /// Queue `len` more pattern bytes on stream `id`.
    #[allow(dead_code)]
    Send {
        /// Stream.
        id: u64,
        /// Bytes.
        len: usize,
    },
    /// Wake the producer of every drip stream once.
    #[allow(dead_code)]
    WakeDrips,
    /// Stop every drip stream: finish its send half.
    #[allow(dead_code)]
    StopDrips,
    /// Send STOP_SENDING on stream `id`.
    #[allow(dead_code)]
    StopSending {
        /// Stream.
        id: u64,
        /// Application code.
        code: u64,
    },
    /// Close the connection with an application code.
    #[allow(dead_code)]
    Close {
        /// Application code.
        code: u64,
    },
    /// Send a datagram.
    #[allow(dead_code)]
    Datagram {
        /// Its bytes.
        data: Vec<u8>,
    },
}

/// What the client saw of its connection.
#[derive(Debug, Default)]
pub struct ClientState {
    /// The handshake completed.
    pub connected: bool,
    /// The connection closed.
    pub closed: bool,
    /// Why the connection closed.
    pub close_reason: Option<CloseReason>,
    /// Who or what closed the connection.
    pub close_initiator: Option<Initiator>,
    /// The connection drained.
    pub drained: bool,
    /// Streams, by ID.
    pub streams: BTreeMap<u64, StreamState>,
    /// Streams the worker opened, in the order of their `Opened` edges.
    pub opened_by_peer: Vec<u64>,
    /// Streams this client opened, in order.
    pub opened_locally: Vec<u64>,
    /// While set, received bytes are left unread, so no credit returns to the worker.
    pub hold: bool,
    /// While set, received bytes are read, consumed and counted, but not kept.
    pub discard: bool,
    /// Finish the client's send half of a bidirectional stream once the worker's FIN arrived.
    pub finish_bidi_after_peer_fin: bool,
    /// Commands not yet run.
    pub commands: VecDeque<Cmd>,
    /// STOP_SENDING calls made, by stream.
    pub stop_sent: Vec<u64>,
    /// Datagrams received, in order.
    pub datagrams: Vec<Bytes>,
}

/// A connection's shared state, for the test and the session.
pub type Shared = Rc<RefCell<ClientState>>;

/// The client's per-connection session.
pub struct ClientSession {
    state: Shared,
}

impl ClientSession {
    /// A session that records into `state`.
    pub fn new(state: Shared) -> Self {
        Self { state }
    }
}

const ORDER: SendOrder = SendOrder {
    class: 1,
    urgency: 3,
    incremental: true,
    order: 0,
};

fn code(value: u64) -> AppCode {
    AppCode(VarInt::from_u64(value).expect("a varint code"))
}

impl ClientSession {
    /// Reads every readable byte of every stream unless held, consuming it.
    fn read_all(&mut self, conn: &mut Conn<'_>) {
        let (ids, finish_bidi, discard) = {
            let st = self.state.borrow();
            if st.hold {
                return;
            }
            let ids: Vec<u64> = st.streams.keys().copied().collect();
            (ids, st.finish_bidi_after_peer_fin, st.discard)
        };
        for id in ids {
            let Ok(mut stream) = conn.stream(sid(id)) else {
                continue;
            };
            let queue = stream.readable();
            let n = queue.chain_length();
            let mut bytes = Vec::with_capacity(if discard { 0 } else { n });
            if !discard {
                for segment in queue.segments() {
                    bytes.extend_from_slice(segment);
                }
            }
            if n > 0 {
                let _ = stream.consume(n);
            }
            let finished = stream.peer_finished();
            let mut wake = false;
            {
                let mut st = self.state.borrow_mut();
                let entry = st.streams.get_mut(&id).expect("a known stream");
                entry.received.extend_from_slice(&bytes);
                entry.received_len += n as u64;
                if finished && !entry.fin {
                    entry.fin = true;
                    if finish_bidi && sid(id).dir() == Dir::Bi && !entry.finish {
                        entry.finish = true;
                        wake = true;
                    }
                }
            }
            if wake {
                stream.wake_producer();
            }
        }
    }

    fn run_commands(&mut self, conn: &mut Conn<'_>) {
        loop {
            let Some(cmd) = self.state.borrow_mut().commands.pop_front() else {
                return;
            };
            match cmd {
                Cmd::Open { dir, len, fin } => {
                    let id = conn
                        .open_stream(dir, ORDER)
                        .expect("the client opens a stream");
                    let mut st = self.state.borrow_mut();
                    st.opened_locally.push(id.into_inner());
                    let entry = st.streams.entry(id.into_inner()).or_default();
                    if len > 0 {
                        entry.outgoing.push_back(Bytes::from(pattern(0, len)));
                        entry.queued_end = len as u64;
                    }
                    entry.finish = fin;
                    drop(st);
                    conn.stream(id).expect("an open stream").wake_producer();
                }
                Cmd::OpenDrips { count, chunk } => {
                    for _ in 0..count {
                        let id = conn
                            .open_stream(Dir::Uni, ORDER)
                            .expect("the client opens a stream");
                        let mut st = self.state.borrow_mut();
                        st.opened_locally.push(id.into_inner());
                        st.streams.entry(id.into_inner()).or_default().drip = chunk;
                        drop(st);
                        conn.stream(id).expect("an open stream").wake_producer();
                    }
                }
                Cmd::Send { id, len } => {
                    let mut st = self.state.borrow_mut();
                    let entry = st.streams.entry(id).or_default();
                    entry
                        .outgoing
                        .push_back(Bytes::from(pattern(entry.queued_end, len)));
                    entry.queued_end += len as u64;
                    drop(st);
                    if let Ok(mut s) = conn.stream(sid(id)) {
                        s.wake_producer();
                    }
                }
                Cmd::WakeDrips | Cmd::StopDrips => {
                    let stop = matches!(cmd, Cmd::StopDrips);
                    let ids: Vec<u64> = {
                        let mut st = self.state.borrow_mut();
                        st.streams
                            .iter_mut()
                            .filter(|(_, s)| s.drip > 0 && !s.finished)
                            .map(|(id, s)| {
                                if stop {
                                    s.finish = true;
                                }
                                *id
                            })
                            .collect()
                    };
                    for id in ids {
                        if let Ok(mut s) = conn.stream(sid(id)) {
                            s.wake_producer();
                        }
                    }
                }
                Cmd::StopSending { id, code: c } => {
                    if let Ok(mut s) = conn.stream(sid(id)) {
                        s.stop_sending(code(c)).expect("STOP_SENDING");
                        self.state.borrow_mut().stop_sent.push(id);
                    }
                }
                Cmd::Close { code: c } => {
                    let now = conn.now();
                    conn.close(now, code(c), Bytes::new());
                }
                Cmd::Datagram { data } => {
                    conn.send_datagram(&[Bytes::from(data)], ORDER, None)
                        .expect("the client queues the datagram");
                }
            }
        }
    }
}

/// The stream ID `id`.
pub fn sid(id: u64) -> StreamId {
    StreamId::from_varint(VarInt::from_u64(id).expect("a stream id"))
}

impl QuicSession for ClientSession {
    fn on_event(&mut self, conn: &mut Conn<'_>, event: ConnEvent) {
        match event {
            ConnEvent::Connected => {
                self.state.borrow_mut().connected = true;
                self.run_commands(conn);
            }
            ConnEvent::Closed { reason, initiator } => {
                let mut st = self.state.borrow_mut();
                st.closed = true;
                st.close_reason = Some(reason);
                st.close_initiator = Some(initiator);
            }
            ConnEvent::Drained => self.state.borrow_mut().drained = true,
            ConnEvent::DatagramsReadable => {
                while let Some(datagram) = conn.read_datagram() {
                    self.state.borrow_mut().datagrams.push(datagram);
                }
            }
            _ => {}
        }
    }

    fn on_stream(&mut self, conn: &mut Conn<'_>, id: StreamId, ready: StreamReady) {
        let raw = id.into_inner();
        {
            let mut st = self.state.borrow_mut();
            let fresh = !st.streams.contains_key(&raw);
            let entry = st.streams.entry(raw).or_default();
            match ready {
                StreamReady::Closed => entry.closed = true,
                StreamReady::Reset { code, .. } => entry.reset = Some(code.0.into_inner()),
                StreamReady::Stopped { code } => entry.stopped = Some(code.0.into_inner()),
                _ => {}
            }
            let peer_opened = matches!(ready, StreamReady::Opened)
                || (fresh && !st.opened_locally.contains(&raw));
            if peer_opened && !st.opened_by_peer.contains(&raw) {
                st.opened_by_peer.push(raw);
            }
        }
        match ready {
            StreamReady::Readable | StreamReady::Finished | StreamReady::Opened => {
                self.read_all(conn)
            }
            StreamReady::Writable | StreamReady::CreditRaised => {
                if let Ok(mut s) = conn.stream(id) {
                    s.wake_producer();
                }
            }
            _ => {}
        }
    }

    fn poll_send(
        &mut self,
        cx: &mut Context<'_>,
        id: StreamId,
        sink: &mut SendSink<'_>,
    ) -> Poll<()> {
        let mut st = self.state.borrow_mut();
        let Some(entry) = st.streams.get_mut(&id.into_inner()) else {
            return Poll::Pending;
        };
        if entry.finished {
            return Poll::Pending;
        }
        let mut progressed = false;
        if entry.drip > 0 && !entry.finish {
            if sink.allowance() >= entry.drip {
                let chunk = Bytes::from(pattern(entry.queued_end, entry.drip));
                entry.queued_end += entry.drip as u64;
                if sink.push(chunk).is_ok() {
                    entry.pushed += entry.drip as u64;
                    progressed = true;
                }
            }
            // One chunk per poll. `Ready` keeps the stream on the pull-ready list, so the driver
            // polls it again for its next packet; with no room it waits for a credit edge or the
            // next `WakeDrips`.
            return if progressed {
                Poll::Ready(())
            } else {
                Poll::Pending
            };
        }
        while let Some(front) = entry.outgoing.front_mut() {
            let room = sink.allowance();
            if room == 0 {
                break;
            }
            let chunk = if front.len() <= room {
                entry.outgoing.pop_front().expect("a front chunk")
            } else {
                front.split_to(room)
            };
            let len = chunk.len() as u64;
            if sink.push(chunk).is_err() {
                return Poll::Pending;
            }
            entry.pushed += len;
            progressed = true;
        }
        if entry.outgoing.is_empty() {
            if entry.finish && sink.finish().is_ok() {
                entry.finished = true;
                progressed = true;
            }
        } else {
            // Data left and no room: ready again as soon as the stream has room.
            cx.waker().wake_by_ref();
        }
        if progressed {
            Poll::Ready(())
        } else {
            Poll::Pending
        }
    }

    fn poll_session(&mut self, _cx: &mut Context<'_>, conn: &mut Conn<'_>) -> Poll<()> {
        if self.state.borrow().connected {
            self.run_commands(conn);
            self.read_all(conn);
        }
        Poll::Pending
    }
}

/// Queues `cmd` on a connection and wakes its session.
#[allow(dead_code)]
pub fn command(state: &Shared, handle: &ConnHandle, cmd: Cmd) {
    state.borrow_mut().commands.push_back(cmd);
    handle.wake().expect("the client driver runs");
}
