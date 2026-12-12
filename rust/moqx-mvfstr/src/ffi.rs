// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Rust mirror of the C ABI in `include/moqx_mvfstr.h`.
//!
//! Every record is `#[repr(C)]` with the natural alignment of an LP64 target and no packing. The
//! `const` assertions below check every record's size and alignment and every field's offset and
//! width in each build, and `layout_tests` checks them again under `cargo test`; the header
//! asserts the same numbers in every C and C++ translation unit that includes it. `EvbHost`,
//! `Worker` and `Steering` are opaque handles owned by Rust; they appear here with the
//! entries that create them.
//!
//! Every `extern "C"` entry runs its body under [`guard`], so a panic never unwinds into C++.

use std::cell::Cell;
use std::ffi::{c_char, c_int, c_void};
use std::mem::{align_of, offset_of, size_of};
use std::net::UdpSocket;
use std::os::fd::{BorrowedFd, FromRawFd, OwnedFd};
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::ptr::NonNull;
use std::sync::Arc;

use bytes::Bytes;

use crate::host::{EvbHost, HostedWorker};
use crate::settings::{CcAlgo, Settings, SettingsError, SteeringMode, Txtime};

/// The ABI revision this library implements; `MOQX_MVFSTR_ABI_VERSION` in the header.
pub const MOQX_MVFSTR_ABI_VERSION: u32 = 2;

/// Number of buckets in [`Counters::pump_duration_hist`]
/// (`MOQX_MVFSTR_PUMP_HIST_BUCKETS` in the header).
pub const MOQX_MVFSTR_PUMP_HIST_BUCKETS: usize = 64;

/// Number of buckets in [`Counters::release_lateness`] and
/// [`Counters::messages_per_call`] (`MOQX_MVFSTR_TX_HIST_BUCKETS` in the header).
pub const MOQX_MVFSTR_TX_HIST_BUCKETS: usize = 8;

// The values of the records' enum and flag fields, each named as its `#define` in the header.
// Operation, event and config enum values start at 1, so a zeroed record carries none; the
// directions are QUIC's stream direction bit.

/// `Op::kind`: open a local stream at its predicted ID.
pub const MOQX_MVFSTR_OP_OPEN: u8 = 1;
/// `Op::kind`: append parts to a stream.
pub const MOQX_MVFSTR_OP_WRITE: u8 = 2;
/// `Op::kind`: move a stream in the wire order.
pub const MOQX_MVFSTR_OP_SET_ORDER: u8 = 3;
/// `Op::kind`: reset a stream's send half.
pub const MOQX_MVFSTR_OP_RESET: u8 = 4;
/// `Op::kind`: send STOP_SENDING.
pub const MOQX_MVFSTR_OP_STOP_SENDING: u8 = 5;
/// `Op::kind`: return read credit for `value` consumed bytes.
pub const MOQX_MVFSTR_OP_CONSUME: u8 = 6;
/// `Op::kind`: ask for `STREAM_CREDIT` once the stream's limit is above `value`.
pub const MOQX_MVFSTR_OP_ARM_CREDIT: u8 = 7;
/// `Op::kind`: ask for `STREAMS_AVAILABLE` once the peer's stream limit is above `value`.
pub const MOQX_MVFSTR_OP_ARM_STREAMS: u8 = 8;
/// `Op::kind`: send a datagram.
pub const MOQX_MVFSTR_OP_DATAGRAM: u8 = 9;
/// `Op::kind`: close the connection with application code `value`.
pub const MOQX_MVFSTR_OP_CLOSE: u8 = 10;
/// `Op::kind`: free the connection's `ConnShared`.
pub const MOQX_MVFSTR_OP_RELEASE_CONN: u8 = 11;

/// `Op::flags`: the write ends the stream.
pub const MOQX_MVFSTR_OP_FLAG_FIN: u8 = 0x01;
/// `Op::flags`: the write carries a byte callback.
pub const MOQX_MVFSTR_OP_FLAG_TRACK: u8 = 0x02;
/// `Op::flags`: bidirectional (OPEN, ARM_STREAMS).
pub const MOQX_MVFSTR_OP_FLAG_BIDI: u8 = 0x04;
/// `Op::flags`: RFC 9218 incremental (OPEN, SET_ORDER).
pub const MOQX_MVFSTR_OP_FLAG_INCREMENTAL: u8 = 0x08;

/// `Part` kind: `offset_or_index` is an offset into the inline arena.
pub const MOQX_MVFSTR_PART_INLINE: u32 = 1;
/// `Part` kind: `offset_or_index` is an index into the payloads.
pub const MOQX_MVFSTR_PART_PAYLOAD: u32 = 2;
/// The lowest bit of the kind in `Part::kind_and_len`.
pub const MOQX_MVFSTR_PART_KIND_SHIFT: u32 = 28;
/// The length bits of `Part::kind_and_len`.
pub const MOQX_MVFSTR_PART_LEN_MASK: u32 = 0x0fff_ffff;

/// `Event::kind`: a connection completed its handshake.
pub const MOQX_MVFSTR_EVENT_NEW_CONN: u8 = 1;
/// `Event::kind`: the peer opened a stream.
pub const MOQX_MVFSTR_EVENT_STREAM_OPENED: u8 = 2;
/// `Event::kind`: new ingress segments of a stream.
pub const MOQX_MVFSTR_EVENT_STREAM_DATA: u8 = 3;
/// `Event::kind`: the peer reset a stream.
pub const MOQX_MVFSTR_EVENT_STREAM_RESET: u8 = 4;
/// `Event::kind`: the peer sent STOP_SENDING.
pub const MOQX_MVFSTR_EVENT_STREAM_STOPPED: u8 = 5;
/// `Event::kind`: tracked writes acknowledged through `a`.
pub const MOQX_MVFSTR_EVENT_BYTES_ACKED: u8 = 6;
/// `Event::kind`: tracked writes from offset `a` cancelled.
pub const MOQX_MVFSTR_EVENT_WRITE_CANCELED: u8 = 7;
/// `Event::kind`: the stream's absolute send limit is now `a`.
pub const MOQX_MVFSTR_EVENT_STREAM_CREDIT: u8 = 8;
/// `Event::kind`: both halves of a stream are terminal.
pub const MOQX_MVFSTR_EVENT_STREAM_CLOSED: u8 = 9;
/// `Event::kind`: the peer's stream limit for direction `a` is now `b`.
pub const MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE: u8 = 10;
/// `Event::kind`: a received datagram.
pub const MOQX_MVFSTR_EVENT_DATAGRAM: u8 = 11;
/// `Event::kind`: the peer migrated.
pub const MOQX_MVFSTR_EVENT_PATH_MIGRATED: u8 = 12;
/// `Event::kind`: the connection closed.
pub const MOQX_MVFSTR_EVENT_CONN_CLOSED: u8 = 13;
/// `Event::kind`: the connection drained.
pub const MOQX_MVFSTR_EVENT_CONN_DRAINED: u8 = 14;

/// `Event::flags`: the segments end the stream.
pub const MOQX_MVFSTR_EVENT_FLAG_FIN: u8 = 0x01;

/// Stream direction (`STREAMS_AVAILABLE`'s `a`): bidirectional.
pub const MOQX_MVFSTR_DIR_BIDI: u64 = 0;
/// Stream direction (`STREAMS_AVAILABLE`'s `a`): unidirectional.
pub const MOQX_MVFSTR_DIR_UNI: u64 = 1;

/// `WorkerConfig::cc_algo`: BBRv3.
pub const MOQX_MVFSTR_CC_BBR3: u8 = 1;
/// `WorkerConfig::cc_algo`: CUBIC.
pub const MOQX_MVFSTR_CC_CUBIC: u8 = 2;
/// `WorkerConfig::cc_algo`: NewReno.
pub const MOQX_MVFSTR_CC_NEWRENO: u8 = 3;

/// `WorkerConfig::txtime`: kernel release when fq is on every routed egress device.
pub const MOQX_MVFSTR_TXTIME_AUTO: u8 = 1;
/// `WorkerConfig::txtime`: kernel release, or fail.
pub const MOQX_MVFSTR_TXTIME_ON: u8 = 2;
/// `WorkerConfig::txtime`: userspace pacing.
pub const MOQX_MVFSTR_TXTIME_OFF: u8 = 3;

/// `WorkerConfig::steering`: mvfstr `Steering` by connection ID.
pub const MOQX_MVFSTR_STEERING_CID: u8 = 1;
/// `WorkerConfig::steering`: reuseport hashing, migration off.
pub const MOQX_MVFSTR_STEERING_TUPLE: u8 = 2;

/// A `Op::worker` no worker has: `moqx_mvfstr_worker_tag` never returns it, and C++ gives it to
/// the ops of a freed worker that no pump has taken.
pub const MOQX_MVFSTR_WORKER_NONE: u8 = 255;

/// A connection in a worker's driver slab: slot index and generation.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub struct ConnKey {
    /// Slot index.
    pub index: u32,
    /// Slot generation (`gen` in C; reserved in Rust 2024).
    pub r#gen: u32,
}

/// Callbacks into the C++ host, copied at `host_new` and called on the owner thread.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct HostCallbacks {
    /// Registers `fd` with the EventBase; readiness sets `bit` in the next `ready_mask`. With `fd`
    /// -1 it releases the handlers of `bit`, which Rust does before it closes the fd.
    pub register_fd:
        Option<unsafe extern "C" fn(cpp_host: *mut c_void, fd: c_int, bit: u32) -> c_int>,
    /// Installs a one-shot WRITE handler on `fd` (after EAGAIN only); it sets the fd's own bit.
    pub watch_writable: Option<unsafe extern "C" fn(cpp_host: *mut c_void, fd: c_int)>,
    /// Frees an adopted payload owner (a heap `folly::IOBuf*`).
    pub iobuf_release: Option<unsafe extern "C" fn(owner: *mut c_void)>,
}

/// A socket address. IPv6 in `ip`, or IPv4 in `ip[0..4]`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Addr {
    /// Address bytes, network order.
    pub ip: [u8; 16],
    /// IPv6 scope id.
    pub scope_id: u32,
    /// Port, host byte order.
    pub port: u16,
    /// 4 or 6.
    pub family: u8,
    /// Zero.
    pub _pad: u8,
}

/// Input of one pump: readiness, and the operations staged by every worker of the host.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct PumpIn {
    /// The host's EventBase iteration counter; the work budget refills when it advances.
    pub evb_iteration: u64,
    /// fd bits set by C++ handlers since the last pump.
    pub ready_mask: u64,
    /// Staged operations, in staging order.
    pub ops: *const Op,
    /// Number of `ops`.
    pub n_ops: usize,
    /// Parts referenced by `ops`.
    pub parts: *const Part,
    /// Number of `parts`.
    pub n_parts: usize,
    /// Payload segments; their owners transfer to Rust at the pump call.
    pub payloads: *const Payload,
    /// Number of `payloads`.
    pub n_payloads: usize,
    /// Inline arena: headers and small unshared segments.
    pub inline_bytes: *const u8,
    /// Length of `inline_bytes`.
    pub n_inline: usize,
}

/// One staged operation.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Op {
    /// Operation kind.
    pub kind: u8,
    /// Operation flags.
    pub flags: u8,
    /// MoQ urgency (OPEN, SET_ORDER).
    pub urgency: u8,
    /// Worker index within the host.
    pub worker: u8,
    /// Connection slot index.
    pub conn_index: u32,
    /// Connection slot generation.
    pub conn_gen: u32,
    /// MoQ's 32-bit order (OPEN, SET_ORDER).
    pub order: u32,
    /// First entry in `PumpIn::parts`.
    pub parts_first: u32,
    /// Number of parts.
    pub parts_count: u32,
    /// Stream id.
    pub stream: u64,
    /// Kind-specific value: error code, byte count, credit limit or stream limit.
    pub value: u64,
}

/// One part of a write: an inline range or a payload reference.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Part {
    /// Part kind in the top bits, 28-bit length below.
    pub kind_and_len: u32,
    /// Offset into the inline arena, or index into the payloads.
    pub offset_or_index: u32,
}

/// A payload segment whose owner transfers to Rust at the pump call. It belongs to the one worker
/// whose ops reference it, which returns the owner through `iobuf_release` once the stack drops
/// its last reference to the bytes: stream data once acknowledged or abandoned, a datagram once
/// sent or dropped, and within the pump for an op on a closed connection or a malformed op. A
/// payload no op references is returned only by a failed pump ([`moqx_mvfstr_pump`]).
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct Payload {
    /// First byte.
    pub data: *const u8,
    /// Length in bytes.
    pub len: u32,
    /// Zero.
    pub _pad: u32,
    /// Heap `folly::IOBuf*`, returned through `HostCallbacks::iobuf_release`.
    pub owner: *mut c_void,
}

/// Output of one pump; every array is Rust-owned and valid until the next pump.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct PumpOut {
    /// Events, in order.
    pub events: *const Event,
    /// Number of `events`.
    pub n_events: usize,
    /// Ingress data and datagram segments.
    pub segments: *const Segment,
    /// Number of `segments`.
    pub n_segments: usize,
    /// Addresses of NEW_CONN and PATH_MIGRATED events.
    pub addrs: *const Addr,
    /// Number of `addrs`.
    pub n_addrs: usize,
    /// Nonzero when tasks are still ready, so C++ schedules another pump.
    pub more: u8,
}

/// One event for C++ to dispatch after the pump returns.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Event {
    /// Event kind.
    pub kind: u8,
    /// Event flags.
    pub flags: u8,
    /// Worker index within the host.
    pub worker: u8,
    /// Zero.
    pub _pad0: u8,
    /// Connection slot index.
    pub conn_index: u32,
    /// Connection slot generation.
    pub conn_gen: u32,
    /// Zero.
    pub _pad1: u32,
    /// Stream id.
    pub stream: u64,
    /// First kind-specific value.
    pub a: u64,
    /// Second kind-specific value.
    pub b: u64,
}

/// An ingress segment; `token` is freed by `moqx_mvfstr_bytes_release`.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct Segment {
    /// First byte.
    pub data: *const u8,
    /// Length in bytes.
    pub len: u64,
    /// Release token.
    pub token: u64,
}

/// Worker configuration, read only inside `worker_new`; no pointer outlives that call.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct WorkerConfig {
    /// PEM certificate chain.
    pub cert_chain_pem: *const u8,
    /// Length of `cert_chain_pem`.
    pub cert_chain_pem_len: usize,
    /// PEM private key.
    pub private_key_pem: *const u8,
    /// Length of `private_key_pem`.
    pub private_key_pem_len: usize,
    /// ALPN names, length-prefixed, in moqx's preference order.
    pub alpn: *const u8,
    /// Length of `alpn`.
    pub alpn_len: usize,
    /// Connection receive window.
    pub initial_max_data: u64,
    /// Receive window of locally opened bidirectional streams.
    pub initial_max_stream_data_bidi_local: u64,
    /// Receive window of peer-opened bidirectional streams.
    pub initial_max_stream_data_bidi_remote: u64,
    /// Receive window of unidirectional streams.
    pub initial_max_stream_data_uni: u64,
    /// Bidirectional streams the peer may open.
    pub initial_max_streams_bidi: u64,
    /// Unidirectional streams the peer may open.
    pub initial_max_streams_uni: u64,
    /// Idle timeout in milliseconds.
    pub idle_timeout_ms: u64,
    /// Requested UDP socket buffer size in bytes.
    pub udp_socket_buffer_bytes: u64,
    /// Congestion window cap in MSS.
    pub max_cwnd_in_mss: u64,
    /// Maximum ACK delay in microseconds.
    pub max_ack_delay_us: u32,
    /// Kernel-release build horizon in microseconds.
    pub build_horizon_us: u32,
    /// Work budget per EventBase iteration in microseconds; 0 disables it.
    pub work_budget_us: u32,
    /// Messages per `sendmmsg`.
    pub tx_batch: u32,
    /// Transmit slots.
    pub tx_slots: u32,
    /// Unsent bytes per connection, in KiB.
    pub max_unsent_kb: u32,
    /// Messages per `recvmmsg`.
    pub rx_batch: u32,
    /// Unshared segments below this many bytes are copied.
    pub inline_copy_threshold: u32,
    /// Kernel-release hold in microseconds; 0 is off.
    pub release_hold_us: u32,
    /// Congestion controller.
    pub cc_algo: u8,
    /// Kernel release mode.
    pub txtime: u8,
    /// Worker placement mode.
    pub steering: u8,
    /// Pacing on (1) or off (0).
    pub pacing: u8,
    /// Use the peer's maximum UDP payload (1) or the minimum (0).
    pub ignore_path_mtu: u8,
    /// UDP GSO on (1) or off (0).
    pub gso: u8,
    /// UDP GRO on (1) or off (0).
    pub gro: u8,
    /// `stateless_reset_secret` is set (1) or not (0).
    pub has_stateless_reset_secret: u8,
    /// The listener's stateless reset secret, the worker's reset key, when
    /// `has_stateless_reset_secret` is 1.
    pub stateless_reset_secret: [u8; 32],
    /// Zero.
    pub _pad: [u8; 4],
}

/// The per-worker counter block. Rust writes it at the end of each pump; C++ reads it on the
/// owner thread outside pumps. New fields go at the end only.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct Counters {
    /// `size_of::<Counters>()`, checked by C++ against its own `sizeof`.
    pub size: u32,
    /// Zero.
    pub _pad0: u32,
    /// `sendmmsg` calls.
    pub sendmmsg_calls: u64,
    /// Messages sent by `sendmmsg`.
    pub sendmmsg_messages: u64,
    /// `sendmmsg` calls carrying more than one connection.
    pub multi_connection_calls: u64,
    /// Initials dropped before a connection was created.
    pub dropped_initials: u64,
    /// Initials steered in from other workers.
    pub steered_in: u64,
    /// Initials steered out to other workers.
    pub steered_out: u64,
    /// 1 when kernel release is on, else 0.
    pub txtime_enabled: u64,
    /// Send calls whose first message failed with ENOBUFS (`EndpointStats::tx_enobufs`).
    pub tx_enobufs: u64,
    /// Send calls that returned fewer messages than given (`EndpointStats::tx_partial`).
    pub tx_partial: u64,
    /// Connections whose DATAGRAM room is 1,200 bytes or less.
    pub datagram_size_short: u64,
    /// Smallest DATAGRAM room seen; 0 before the first connection.
    pub datagram_room_min: u64,
    /// Stream id predictions that did not match.
    pub id_mismatch: u64,
    /// Pumps.
    pub pumps: u64,
    /// Operations applied.
    pub ops: u64,
    /// Payload parts referenced by writes.
    pub payload_parts: u64,
    /// Payload segments adopted.
    pub payloads: u64,
    /// WRITE operations.
    pub write_ops: u64,
    /// Bytes sent, summed from the connections' `ConnStats` deltas.
    pub bytes_sent: u64,
    /// Bytes received, summed as `bytes_sent`.
    pub bytes_received: u64,
    /// Packets sent: the endpoint's `EndpointStats::sent_packets`.
    pub packets_sent: u64,
    /// Packets received, summed as `bytes_sent`.
    pub packets_received: u64,
    /// Packets declared lost, summed as `bytes_sent`.
    pub packets_lost: u64,
    /// Pump-duration histogram: bucket `i` counts pumps that took `[2^i, 2^(i+1))` ns.
    pub pump_duration_hist: [u64; MOQX_MVFSTR_PUMP_HIST_BUCKETS],
    /// WRITE and DATAGRAM ops with a part outside the pump's arrays, of an unknown kind, or longer
    /// than its payload; the connection of each, if still open, is closed with INTERNAL_ERROR.
    pub malformed_ops: u64,
    /// Accepted messages with a release time, by how late they reached the kernel
    /// (`EndpointStats::release_lateness`): 0 us or less, up to 10, 25, 50, 100, 250 and 1,000 us,
    /// over 1,000 us.
    pub release_lateness: [u64; MOQX_MVFSTR_TX_HIST_BUCKETS],
    /// `sendmmsg` calls by the messages the kernel accepted (`EndpointStats::messages_per_call`):
    /// 1, 2-3, 4-7, 8-15, 16-31, 32-63, 64-127, 128 or more.
    pub messages_per_call: [u64; MOQX_MVFSTR_TX_HIST_BUCKETS],
    /// `EndpointStats::hold_flushes_age`.
    pub hold_flushes_age: u64,
    /// `EndpointStats::hold_flushes_stamp`.
    pub hold_flushes_stamp: u64,
    /// `EndpointStats::hold_stop_flushes`.
    pub hold_stop_flushes: u64,
    /// `EndpointStats::hold_late`.
    pub hold_late: u64,
    /// `EndpointStats::hold_blocked`.
    pub hold_blocked: u64,
    /// `EndpointStats::hold_carried_flushes`.
    pub hold_carried_flushes: u64,
    /// `EndpointStats::waiting_peak_bytes`, since the start or the last reset of the peaks.
    pub waiting_peak_bytes: u64,
    /// `EndpointStats::waiting_peak_datagrams`, over the same span.
    pub waiting_peak_datagrams: u64,
    /// `EndpointStats::waiting_longest` in whole microseconds, over the same span.
    pub waiting_longest_us: u64,
}

impl Default for Counters {
    fn default() -> Self {
        Self {
            size: size_of::<Self>() as u32,
            _pad0: 0,
            sendmmsg_calls: 0,
            sendmmsg_messages: 0,
            multi_connection_calls: 0,
            dropped_initials: 0,
            steered_in: 0,
            steered_out: 0,
            txtime_enabled: 0,
            tx_enobufs: 0,
            tx_partial: 0,
            datagram_size_short: 0,
            datagram_room_min: 0,
            id_mismatch: 0,
            pumps: 0,
            ops: 0,
            payload_parts: 0,
            payloads: 0,
            write_ops: 0,
            bytes_sent: 0,
            bytes_received: 0,
            packets_sent: 0,
            packets_received: 0,
            packets_lost: 0,
            pump_duration_hist: [0; MOQX_MVFSTR_PUMP_HIST_BUCKETS],
            malformed_ops: 0,
            release_lateness: [0; MOQX_MVFSTR_TX_HIST_BUCKETS],
            messages_per_call: [0; MOQX_MVFSTR_TX_HIST_BUCKETS],
            hold_flushes_age: 0,
            hold_flushes_stamp: 0,
            hold_stop_flushes: 0,
            hold_late: 0,
            hold_blocked: 0,
            hold_carried_flushes: 0,
            waiting_peak_bytes: 0,
            waiting_peak_datagrams: 0,
            waiting_longest_us: 0,
        }
    }
}

/// One connection's snapshot for C++, Rust-owned from `NEW_CONN` (its `a`) until the connection's
/// `RELEASE_CONN` frees it.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ConnShared {
    /// Smoothed RTT in microseconds.
    pub srtt_us: u64,
    /// RTT variation in microseconds.
    pub rttvar_us: u64,
    /// Newest RTT sample in microseconds.
    pub latest_rtt_us: u64,
    /// Congestion window in bytes.
    pub cwnd_bytes: u64,
    /// Bytes in flight.
    pub bytes_in_flight: u64,
    /// Bytes sent.
    pub bytes_sent: u64,
    /// Bytes received.
    pub bytes_received: u64,
    /// Packets sent.
    pub packets_sent: u64,
    /// Packets received.
    pub packets_received: u64,
    /// Packets declared lost.
    pub packets_lost: u64,
    /// Bidirectional streams the peer let us open, at `Connected`.
    pub peer_max_streams_bidi: u64,
    /// Unidirectional streams the peer let us open, at `Connected`.
    pub peer_max_streams_uni: u64,
    /// The peer's `initial_max_stream_data_bidi_local` (0x05).
    pub peer_initial_max_stream_data_bidi_local: u64,
    /// The peer's `initial_max_stream_data_bidi_remote` (0x06).
    pub peer_initial_max_stream_data_bidi_remote: u64,
    /// The peer's `initial_max_stream_data_uni` (0x07).
    pub peer_initial_max_stream_data_uni: u64,
    /// Longest DATAGRAM payload the peer takes now; 0 when it takes none.
    pub max_datagram_size: u32,
    /// The negotiated protocol's place in the worker's ALPN list.
    pub alpn_index: u32,
}

/// What a worker's start found, for the host to log once per listener: its socket's buffers as the
/// kernel reported them, and the start's warnings. Rust-owned, at a fixed address from
/// `moqx_mvfstr_worker_new` until `moqx_mvfstr_worker_free`, and never changed.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct WorkerStartInfo {
    /// SO_SNDBUF in bytes, as the kernel reported it at the start (twice what a setsockopt was
    /// granted).
    pub socket_send_buffer: u64,
    /// SO_RCVBUF in bytes, as `socket_send_buffer`.
    pub socket_recv_buffer: u64,
    /// The warnings, one WARN line each, as UTF-8 lines that each end in `\n`; null when there are
    /// none. Valid as long as the record.
    pub warnings: *const u8,
    /// Bytes at `warnings`.
    pub warnings_len: usize,
}

/// The input of one pump as Rust reads it: borrowed views of the C++ staging arrays. Staging
/// consumes it, so the owners one view transfers are adopted once:
///
/// ```compile_fail,E0382
/// use moqx_mvfstr::ffi::PumpView;
/// use moqx_mvfstr::host::EvbIoHost;
/// use moqx_mvfstr::worker::Worker;
///
/// fn stage_twice(worker: &mut Worker<EvbIoHost>, view: PumpView<'_>) {
///     worker.stage(view);
///     worker.stage(view);
/// }
/// ```
#[derive(Debug)]
pub struct PumpView<'a> {
    evb_iteration: u64,
    ready_mask: u64,
    ops: &'a [Op],
    parts: &'a [Part],
    payloads: &'a [Payload],
    inline_bytes: &'a [u8],
    /// One flag per payload, set when a worker adopts it; empty when nobody keeps count.
    adopted: &'a [Cell<bool>],
}

impl<'a> PumpView<'a> {
    /// Views one pump's staged operations.
    ///
    /// # Safety
    ///
    /// Every owner transfers to the crate with this call, and the ops of at most one worker
    /// reference each payload. Each payload's `data` must stay readable for `len` bytes until the
    /// crate returns its `owner` through the host's `iobuf_release`, which it does at most once.
    /// The crate never returns the owner of a payload that no op of the worker references (the
    /// header's `moqx_mvfstr_payload` rule), nor any owner when the worker has no release callback,
    /// in which case it copies the bytes during the pump.
    pub unsafe fn new(
        evb_iteration: u64,
        ready_mask: u64,
        ops: &'a [Op],
        parts: &'a [Part],
        payloads: &'a [Payload],
        inline_bytes: &'a [u8],
    ) -> Self {
        Self {
            evb_iteration,
            ready_mask,
            ops,
            parts,
            payloads,
            inline_bytes,
            adopted: &[],
        }
    }

    /// The same input, with `adopted[i]` set once payload `i` is adopted, so a pump that fails
    /// part way knows which owners it still has to return (`moqx_mvfstr_pump`).
    pub fn with_adoption_ledger(self, adopted: &'a [Cell<bool>]) -> Self {
        Self { adopted, ..self }
    }

    /// Records that payload `index` was adopted.
    pub(crate) fn mark_adopted(&self, index: usize) {
        if let Some(flag) = self.adopted.get(index) {
            flag.set(true);
        }
    }

    /// The host's EventBase iteration counter.
    pub fn evb_iteration(&self) -> u64 {
        self.evb_iteration
    }

    /// fd bits set by C++ handlers since the last pump.
    pub fn ready_mask(&self) -> u64 {
        self.ready_mask
    }

    /// The staged operations, in staging order.
    pub fn ops(&self) -> &'a [Op] {
        self.ops
    }

    /// The parts the operations reference.
    pub fn parts(&self) -> &'a [Part] {
        self.parts
    }

    /// The payloads the parts reference.
    pub fn payloads(&self) -> &'a [Payload] {
        self.payloads
    }

    /// The inline arena.
    pub fn inline_bytes(&self) -> &'a [u8] {
        self.inline_bytes
    }
}

impl Settings {
    /// Copies and decodes `config`, as `moqx_mvfstr_worker_new` receives it.
    ///
    /// # Safety
    ///
    /// Each of `config`'s byte ranges (`cert_chain_pem`, `private_key_pem`, `alpn`) must be
    /// readable for its length for the duration of the call; a range of length 0 may be null.
    pub unsafe fn from_ffi(config: &WorkerConfig) -> Result<Self, SettingsError> {
        // SAFETY: the caller keeps each range readable for its length during the call.
        let (cert, key, alpn) = unsafe {
            (
                byte_range(config.cert_chain_pem, config.cert_chain_pem_len),
                byte_range(config.private_key_pem, config.private_key_pem_len),
                byte_range(config.alpn, config.alpn_len),
            )
        };
        Ok(Self {
            cert_chain_pem: cert.to_vec(),
            private_key_pem: key.to_vec(),
            alpn: alpn_list(alpn)?,
            initial_max_data: config.initial_max_data,
            initial_max_stream_data_bidi_local: config.initial_max_stream_data_bidi_local,
            initial_max_stream_data_bidi_remote: config.initial_max_stream_data_bidi_remote,
            initial_max_stream_data_uni: config.initial_max_stream_data_uni,
            initial_max_streams_bidi: config.initial_max_streams_bidi,
            initial_max_streams_uni: config.initial_max_streams_uni,
            idle_timeout_ms: config.idle_timeout_ms,
            udp_socket_buffer_bytes: config.udp_socket_buffer_bytes,
            max_cwnd_in_mss: config.max_cwnd_in_mss,
            max_ack_delay_us: config.max_ack_delay_us,
            build_horizon_us: config.build_horizon_us,
            work_budget_us: config.work_budget_us,
            tx_batch: config.tx_batch,
            tx_slots: config.tx_slots,
            max_unsent_kb: config.max_unsent_kb,
            rx_batch: config.rx_batch,
            inline_copy_threshold: config.inline_copy_threshold,
            release_hold_us: config.release_hold_us,
            cc_algo: CcAlgo::try_from(config.cc_algo)?,
            txtime: Txtime::try_from(config.txtime)?,
            steering: SteeringMode::try_from(config.steering)?,
            pacing: flag("pacing", config.pacing)?,
            ignore_path_mtu: flag("ignore_path_mtu", config.ignore_path_mtu)?,
            gso: flag("gso", config.gso)?,
            gro: flag("gro", config.gro)?,
            stateless_reset_secret: flag(
                "has_stateless_reset_secret",
                config.has_stateless_reset_secret,
            )?
            .then_some(config.stateless_reset_secret),
        })
    }
}

/// Views `len` bytes at `data`; empty when `len` is 0, whatever `data` is.
///
/// # Safety
///
/// Unless `len` is 0, `data` must be readable for `len` bytes for the returned lifetime.
unsafe fn byte_range<'a>(data: *const u8, len: usize) -> &'a [u8] {
    if len == 0 || data.is_null() {
        return &[];
    }
    // SAFETY: the caller keeps `len` bytes at `data` readable.
    unsafe { std::slice::from_raw_parts(data, len) }
}

/// Splits the length-prefixed ALPN list: each name is one length byte, then that many bytes.
fn alpn_list(mut bytes: &[u8]) -> Result<Vec<Vec<u8>>, SettingsError> {
    let mut names = Vec::new();
    while let Some((&len, rest)) = bytes.split_first() {
        let len = usize::from(len);
        if len == 0 || rest.len() < len {
            return Err(SettingsError::Invalid(format!(
                "alpn: a name of {len} bytes with {} left",
                rest.len()
            )));
        }
        names.push(rest[..len].to_vec());
        bytes = &rest[len..];
    }
    if names.is_empty() {
        return Err(SettingsError::Invalid("alpn: no protocol".to_owned()));
    }
    Ok(names)
}

/// Decodes a flag byte: 0 or 1.
fn flag(field: &'static str, value: u8) -> Result<bool, SettingsError> {
    match value {
        0 => Ok(false),
        1 => Ok(true),
        _ => Err(SettingsError::Enum { field, value }),
    }
}

/// An ingress segment for C++: `bytes` boxed as its token, freed by `moqx_mvfstr_bytes_release`.
pub(crate) fn segment(bytes: Bytes) -> Segment {
    let data = bytes.as_ptr();
    let len = bytes.len() as u64;
    let token = Box::into_raw(Box::new(bytes)) as usize as u64;
    #[cfg(feature = "host-probe")]
    probe_entries::LIVE_TOKENS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
    Segment { data, len, token }
}

/// Frees a token that [`segment`] made; 0 is ignored.
///
/// # Safety
///
/// `token` is 0 or a token [`segment`] made that nobody freed before.
unsafe fn free_token(token: u64) {
    if token == 0 {
        return;
    }
    // SAFETY: a token is a `Box<Bytes>` that `segment` leaked, freed once, as the caller promises;
    // `Bytes` is `Send`, so it may drop on any thread.
    drop(unsafe { Box::from_raw(token as usize as *mut Bytes) });
    #[cfg(feature = "host-probe")]
    probe_entries::LIVE_TOKENS.fetch_sub(1, std::sync::atomic::Ordering::Relaxed);
}

/// A connection's `ConnShared`, on the heap at a fixed address that `NEW_CONN` hands to C++.
/// Dropping it frees the record, which only `RELEASE_CONN` (or the worker's end) does.
pub(crate) struct SharedBox(NonNull<ConnShared>);

impl SharedBox {
    /// A zeroed record.
    pub(crate) fn new() -> Self {
        Self(NonNull::from(Box::leak(Box::new(ConnShared::default()))))
    }

    /// The address C++ reads.
    pub(crate) fn as_ptr(&self) -> *const ConnShared {
        self.0.as_ptr()
    }

    /// Overwrites the record. C++ reads it only outside pumps, on this thread.
    pub(crate) fn write(&self, value: ConnShared) {
        // SAFETY: the record lives until `self` drops; Rust holds no reference into it, and C++
        // reads it only on this thread outside pumps, so this write races with nothing.
        unsafe { self.0.as_ptr().write(value) }
    }

    /// The record as last written.
    pub(crate) fn get(&self) -> ConnShared {
        // SAFETY: as in `write`; C++ never writes the record.
        unsafe { self.0.as_ptr().read() }
    }
}

impl Drop for SharedBox {
    fn drop(&mut self) {
        // SAFETY: the box was leaked in `new` and is freed once, here.
        drop(unsafe { Box::from_raw(self.0.as_ptr()) });
    }
}

/// Size, alignment, and the offset and width of every field of every record, checked whenever
/// the crate compiles, so a drift from the header fails the cargo build itself. `layout_tests`
/// checks the same numbers and lists every difference of a record at once.
const _: () = {
    const fn width<T, F>(_projection: fn(&T) -> &F) -> usize {
        size_of::<F>()
    }
    macro_rules! record {
        ($t:ty, $size:expr, $align:expr) => {
            assert!(
                size_of::<$t>() == $size && align_of::<$t>() == $align,
                concat!(stringify!($t), ": size or alignment differs from the C ABI")
            );
        };
    }
    macro_rules! field {
        ($t:ty, $f:ident, $offset:expr, $width:expr) => {
            assert!(
                offset_of!($t, $f) == $offset && width(|r: &$t| &r.$f) == $width,
                concat!(
                    stringify!($t),
                    ".",
                    stringify!($f),
                    ": offset or width differs from the C ABI"
                )
            );
        };
    }

    record!(ConnKey, 8, 4);
    field!(ConnKey, index, 0, 4);
    field!(ConnKey, r#gen, 4, 4);

    record!(HostCallbacks, 24, 8);
    field!(HostCallbacks, register_fd, 0, 8);
    field!(HostCallbacks, watch_writable, 8, 8);
    field!(HostCallbacks, iobuf_release, 16, 8);

    record!(Addr, 24, 4);
    field!(Addr, ip, 0, 16);
    field!(Addr, scope_id, 16, 4);
    field!(Addr, port, 20, 2);
    field!(Addr, family, 22, 1);
    field!(Addr, _pad, 23, 1);

    record!(PumpIn, 80, 8);
    field!(PumpIn, evb_iteration, 0, 8);
    field!(PumpIn, ready_mask, 8, 8);
    field!(PumpIn, ops, 16, 8);
    field!(PumpIn, n_ops, 24, 8);
    field!(PumpIn, parts, 32, 8);
    field!(PumpIn, n_parts, 40, 8);
    field!(PumpIn, payloads, 48, 8);
    field!(PumpIn, n_payloads, 56, 8);
    field!(PumpIn, inline_bytes, 64, 8);
    field!(PumpIn, n_inline, 72, 8);

    record!(Op, 40, 8);
    field!(Op, kind, 0, 1);
    field!(Op, flags, 1, 1);
    field!(Op, urgency, 2, 1);
    field!(Op, worker, 3, 1);
    field!(Op, conn_index, 4, 4);
    field!(Op, conn_gen, 8, 4);
    field!(Op, order, 12, 4);
    field!(Op, parts_first, 16, 4);
    field!(Op, parts_count, 20, 4);
    field!(Op, stream, 24, 8);
    field!(Op, value, 32, 8);

    record!(Part, 8, 4);
    field!(Part, kind_and_len, 0, 4);
    field!(Part, offset_or_index, 4, 4);

    record!(Payload, 24, 8);
    field!(Payload, data, 0, 8);
    field!(Payload, len, 8, 4);
    field!(Payload, _pad, 12, 4);
    field!(Payload, owner, 16, 8);

    record!(PumpOut, 56, 8);
    field!(PumpOut, events, 0, 8);
    field!(PumpOut, n_events, 8, 8);
    field!(PumpOut, segments, 16, 8);
    field!(PumpOut, n_segments, 24, 8);
    field!(PumpOut, addrs, 32, 8);
    field!(PumpOut, n_addrs, 40, 8);
    field!(PumpOut, more, 48, 1);

    record!(Event, 40, 8);
    field!(Event, kind, 0, 1);
    field!(Event, flags, 1, 1);
    field!(Event, worker, 2, 1);
    field!(Event, _pad0, 3, 1);
    field!(Event, conn_index, 4, 4);
    field!(Event, conn_gen, 8, 4);
    field!(Event, _pad1, 12, 4);
    field!(Event, stream, 16, 8);
    field!(Event, a, 24, 8);
    field!(Event, b, 32, 8);

    record!(Segment, 24, 8);
    field!(Segment, data, 0, 8);
    field!(Segment, len, 8, 8);
    field!(Segment, token, 16, 8);

    record!(WorkerConfig, 200, 8);
    field!(WorkerConfig, cert_chain_pem, 0, 8);
    field!(WorkerConfig, cert_chain_pem_len, 8, 8);
    field!(WorkerConfig, private_key_pem, 16, 8);
    field!(WorkerConfig, private_key_pem_len, 24, 8);
    field!(WorkerConfig, alpn, 32, 8);
    field!(WorkerConfig, alpn_len, 40, 8);
    field!(WorkerConfig, initial_max_data, 48, 8);
    field!(WorkerConfig, initial_max_stream_data_bidi_local, 56, 8);
    field!(WorkerConfig, initial_max_stream_data_bidi_remote, 64, 8);
    field!(WorkerConfig, initial_max_stream_data_uni, 72, 8);
    field!(WorkerConfig, initial_max_streams_bidi, 80, 8);
    field!(WorkerConfig, initial_max_streams_uni, 88, 8);
    field!(WorkerConfig, idle_timeout_ms, 96, 8);
    field!(WorkerConfig, udp_socket_buffer_bytes, 104, 8);
    field!(WorkerConfig, max_cwnd_in_mss, 112, 8);
    field!(WorkerConfig, max_ack_delay_us, 120, 4);
    field!(WorkerConfig, build_horizon_us, 124, 4);
    field!(WorkerConfig, work_budget_us, 128, 4);
    field!(WorkerConfig, tx_batch, 132, 4);
    field!(WorkerConfig, tx_slots, 136, 4);
    field!(WorkerConfig, max_unsent_kb, 140, 4);
    field!(WorkerConfig, rx_batch, 144, 4);
    field!(WorkerConfig, inline_copy_threshold, 148, 4);
    field!(WorkerConfig, release_hold_us, 152, 4);
    field!(WorkerConfig, cc_algo, 156, 1);
    field!(WorkerConfig, txtime, 157, 1);
    field!(WorkerConfig, steering, 158, 1);
    field!(WorkerConfig, pacing, 159, 1);
    field!(WorkerConfig, ignore_path_mtu, 160, 1);
    field!(WorkerConfig, gso, 161, 1);
    field!(WorkerConfig, gro, 162, 1);
    field!(WorkerConfig, has_stateless_reset_secret, 163, 1);
    field!(WorkerConfig, stateless_reset_secret, 164, 32);
    field!(WorkerConfig, _pad, 196, 4);

    record!(Counters, 904, 8);
    field!(Counters, size, 0, 4);
    field!(Counters, _pad0, 4, 4);
    field!(Counters, sendmmsg_calls, 8, 8);
    field!(Counters, sendmmsg_messages, 16, 8);
    field!(Counters, multi_connection_calls, 24, 8);
    field!(Counters, dropped_initials, 32, 8);
    field!(Counters, steered_in, 40, 8);
    field!(Counters, steered_out, 48, 8);
    field!(Counters, txtime_enabled, 56, 8);
    field!(Counters, tx_enobufs, 64, 8);
    field!(Counters, tx_partial, 72, 8);
    field!(Counters, datagram_size_short, 80, 8);
    field!(Counters, datagram_room_min, 88, 8);
    field!(Counters, id_mismatch, 96, 8);
    field!(Counters, pumps, 104, 8);
    field!(Counters, ops, 112, 8);
    field!(Counters, payload_parts, 120, 8);
    field!(Counters, payloads, 128, 8);
    field!(Counters, write_ops, 136, 8);
    field!(Counters, bytes_sent, 144, 8);
    field!(Counters, bytes_received, 152, 8);
    field!(Counters, packets_sent, 160, 8);
    field!(Counters, packets_received, 168, 8);
    field!(Counters, packets_lost, 176, 8);
    field!(Counters, pump_duration_hist, 184, 512);
    field!(Counters, malformed_ops, 696, 8);
    field!(Counters, release_lateness, 704, 64);
    field!(Counters, messages_per_call, 768, 64);
    field!(Counters, hold_flushes_age, 832, 8);
    field!(Counters, hold_flushes_stamp, 840, 8);
    field!(Counters, hold_stop_flushes, 848, 8);
    field!(Counters, hold_late, 856, 8);
    field!(Counters, hold_blocked, 864, 8);
    field!(Counters, hold_carried_flushes, 872, 8);
    field!(Counters, waiting_peak_bytes, 880, 8);
    field!(Counters, waiting_peak_datagrams, 888, 8);
    field!(Counters, waiting_longest_us, 896, 8);

    record!(ConnShared, 128, 8);
    field!(ConnShared, srtt_us, 0, 8);
    field!(ConnShared, rttvar_us, 8, 8);
    field!(ConnShared, latest_rtt_us, 16, 8);
    field!(ConnShared, cwnd_bytes, 24, 8);
    field!(ConnShared, bytes_in_flight, 32, 8);
    field!(ConnShared, bytes_sent, 40, 8);
    field!(ConnShared, bytes_received, 48, 8);
    field!(ConnShared, packets_sent, 56, 8);
    field!(ConnShared, packets_received, 64, 8);
    field!(ConnShared, packets_lost, 72, 8);
    field!(ConnShared, peer_max_streams_bidi, 80, 8);
    field!(ConnShared, peer_max_streams_uni, 88, 8);
    field!(ConnShared, peer_initial_max_stream_data_bidi_local, 96, 8);
    field!(ConnShared, peer_initial_max_stream_data_bidi_remote, 104, 8);
    field!(ConnShared, peer_initial_max_stream_data_uni, 112, 8);
    field!(ConnShared, max_datagram_size, 120, 4);
    field!(ConnShared, alpn_index, 124, 4);

    record!(WorkerStartInfo, 32, 8);
    field!(WorkerStartInfo, socket_send_buffer, 0, 8);
    field!(WorkerStartInfo, socket_recv_buffer, 8, 8);
    field!(WorkerStartInfo, warnings, 16, 8);
    field!(WorkerStartInfo, warnings_len, 24, 8);
};

/// Runs an FFI entry's body; a panic returns `on_panic` instead of unwinding into C++.
fn guard<T>(on_panic: T, body: impl FnOnce() -> T) -> T {
    catch_unwind(AssertUnwindSafe(body)).unwrap_or(on_panic)
}

/// The ABI revision the library was built for; C++ compares it with `MOQX_MVFSTR_ABI_VERSION`.
#[unsafe(no_mangle)]
pub extern "C" fn moqx_mvfstr_version() -> u32 {
    guard(0, || MOQX_MVFSTR_ABI_VERSION)
}

/// Creates the crate's host for the calling thread's EventBase. Rust copies `*callbacks`, registers
/// each fd it watches (its eventfd and timerfds now, sockets later) through `register_fd`, and
/// passes `cpp_host` back to every callback. Returns null on failure. Owner thread.
///
/// # Safety
///
/// `callbacks` points to a valid `HostCallbacks`; `cpp_host` stays valid until
/// [`moqx_mvfstr_host_free`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_host_new(
    callbacks: *const HostCallbacks,
    cpp_host: *mut c_void,
) -> *mut EvbHost {
    guard(std::ptr::null_mut(), || {
        // SAFETY: the caller passes null or a valid `HostCallbacks`, copied here.
        let Some(callbacks) = (unsafe { callbacks.as_ref() }).copied() else {
            return std::ptr::null_mut();
        };
        match EvbHost::new(callbacks, cpp_host) {
            Ok(host) => Box::into_raw(Box::new(host)),
            Err(_) => std::ptr::null_mut(),
        }
    })
}

/// One pump of the host: exactly one call per pump, on the owner thread. Returns 0, or
/// -1 on failure.
///
/// A pump fails when it panics outside a task poll (a task's own panic drops only that task), and
/// the host is failed from then on: every later pump returns -1 at once. A failing pump drops every
/// task of the host (`EvbHost::fail`), so the workers serve no more, while their sockets stay in
/// their listeners' reuseport groups until the workers are freed; the header and `EvbHost::fail`
/// say which connections that loses. Either way the input's payload owners are the crate's (the
/// header's `moqx_mvfstr_payload` rule): a failing pump returns at once every owner no worker
/// adopted, and frees the ingress tokens it produced, which C++ never sees; the adopted owners come
/// back with the dropped tasks that held them, or, for those still staged for a session, when the
/// workers and the host are freed. The one exception is a null `host`, `input` or `output`, which
/// the safety contract rules out: the call then returns -1 at once, takes no owner (the caller
/// keeps them all) and does not fail the host.
///
/// # Safety
///
/// `host` came from [`moqx_mvfstr_host_new`] and was not freed; `input` points to a valid
/// `PumpIn` whose arrays are valid for the call; `output` points to writable memory for a
/// `PumpOut`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_pump(
    host: *mut EvbHost,
    input: *const PumpIn,
    output: *mut PumpOut,
) -> c_int {
    guard(-1, || {
        // SAFETY: the caller passes a live host, used on its owner thread, a valid input and
        // writable output, or null, which fails the call.
        let (Some(host), Some(input)) = (unsafe { host.as_ref() }, unsafe { input.as_ref() })
        else {
            return -1;
        };
        if output.is_null() {
            return -1;
        }
        // SAFETY: each array of `input` is valid for its count during the call, as the caller
        // promises; a count of 0 reads nothing, whatever the pointer.
        let (ops, parts, payloads, inline_bytes) = unsafe {
            (
                raw_slice(input.ops, input.n_ops),
                raw_slice(input.parts, input.n_parts),
                raw_slice(input.payloads, input.n_payloads),
                raw_slice(input.inline_bytes, input.n_inline),
            )
        };
        if host.failed() {
            release_unadopted(host, payloads, &[]);
            return -1;
        }
        let adopted = host.adoption_ledger(payloads.len());
        // SAFETY: the payload owners transfer to the crate with this call (the header's
        // `moqx_mvfstr_payload` rule), and their bytes stay readable until the crate returns each
        // owner.
        let pump_in = unsafe {
            PumpView::new(
                input.evb_iteration,
                input.ready_mask,
                ops,
                parts,
                payloads,
                inline_bytes,
            )
        }
        .with_adoption_ledger(&adopted);
        match catch_unwind(AssertUnwindSafe(move || host.pump_workers(pump_in))) {
            Ok(out) => {
                // SAFETY: `output` is non-null and writable for a `PumpOut`, as the caller
                // promises.
                unsafe { output.write(out) };
                0
            }
            Err(_) => {
                release_unadopted(host, payloads, &adopted);
                host.fail(|segments| {
                    for segment in segments.drain(..) {
                        // SAFETY: these tokens were made in the failed pump, or before it and
                        // never published, so no `PumpOut` handed them to C++.
                        unsafe { free_token(segment.token) };
                    }
                });
                -1
            }
        }
    })
}

/// Returns the owner of every payload of `payloads` whose flag in `adopted` is not set (a missing
/// flag counts as not set) through the host's `iobuf_release`: the owners of a pump that failed or
/// was refused, which no worker took.
fn release_unadopted(host: &EvbHost, payloads: &[Payload], adopted: &[Cell<bool>]) {
    let Some(release) = host.iobuf_release() else {
        return;
    };
    for (index, payload) in payloads.iter().enumerate() {
        let taken = adopted.get(index).is_some_and(Cell::get);
        if !taken && !payload.owner.is_null() {
            // SAFETY: the owner transferred to the crate with the pump, and no worker adopted it,
            // so nothing else returns it.
            unsafe { release(payload.owner) };
        }
    }
}

/// `len` records at `ptr`, or none when `len` is 0 or `ptr` is null.
///
/// # Safety
///
/// When `len` is not 0 and `ptr` is not null, `ptr` points to `len` initialized records that stay
/// valid and unchanged for `'a`.
unsafe fn raw_slice<'a, T>(ptr: *const T, len: usize) -> &'a [T] {
    if len == 0 || ptr.is_null() {
        return &[];
    }
    // SAFETY: as the caller promises.
    unsafe { std::slice::from_raw_parts(ptr, len) }
}

/// The C ABI's `moqx_mvfstr_worker`: a listener worker on its host.
pub type Worker = HostedWorker;

/// The C ABI's `moqx_mvfstr_steering`: mvfstr's steering group, shared by the workers of one
/// listener.
pub struct Steering(Arc<mvfstr_driver::Steering>);

/// Starts a listener worker on `host`, serving `udp_fd` with `*config`. The worker owns `udp_fd`
/// once the call returns non-null, and keeps it open until [`moqx_mvfstr_worker_free`], after a
/// failed pump too; on failure (null) the caller still owns it, and when `error` is non-null and
/// `error_capacity` is above 0 the reason is written there, NUL-terminated and cut at a UTF-8
/// boundary to fit (`"panic"` when the start panicked). Owner thread.
///
/// # Safety
///
/// `host` is null or a live host on its owner thread; `config` is null or a valid
/// `WorkerConfig` whose byte ranges are readable during the call; `udp_fd` is an open UDP
/// socket; `steering` is null or a live group; `error` is null or writable for `error_capacity`
/// bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_worker_new(
    host: *mut EvbHost,
    config: *const WorkerConfig,
    udp_fd: c_int,
    steering: *mut Steering,
    index: u32,
    workers: u32,
    error: *mut c_char,
    error_capacity: usize,
) -> *mut Worker {
    guard(std::ptr::null_mut(), || {
        let started = guard(Err(String::from("panic")), || {
            // SAFETY: as the caller promises for this call.
            unsafe { start_worker(host, config, udp_fd, steering, index, workers) }
        });
        started.unwrap_or_else(|reason| {
            // SAFETY: the caller passes null or a buffer writable for `error_capacity` bytes.
            unsafe { write_reason(error, error_capacity, &reason) };
            std::ptr::null_mut()
        })
    })
}

/// [`moqx_mvfstr_worker_new`]'s work: the started worker, or why it did not start.
///
/// # Safety
///
/// As [`moqx_mvfstr_worker_new`] for every argument it takes.
unsafe fn start_worker(
    host: *mut EvbHost,
    config: *const WorkerConfig,
    udp_fd: c_int,
    steering: *mut Steering,
    index: u32,
    workers: u32,
) -> Result<*mut Worker, String> {
    // SAFETY: the caller passes null or a live host, used on its owner thread, and null or a
    // valid config.
    let Some(host) = (unsafe { host.as_ref() }) else {
        return Err("no host".into());
    };
    // SAFETY: as above.
    let Some(config) = (unsafe { config.as_ref() }) else {
        return Err("no config".into());
    };
    let (Ok(index), Ok(workers)) = (u8::try_from(index), u16::try_from(workers)) else {
        return Err(format!("index {index} or workers {workers} out of range"));
    };
    // SAFETY: the config's byte ranges are readable during the call, as the caller promises.
    let settings = unsafe { Settings::from_ffi(config) }.map_err(|error| error.to_string())?;
    if udp_fd < 0 {
        return Err("no socket".into());
    }
    // SAFETY: `udp_fd` is an open socket, as the caller promises; the worker takes its own
    // descriptor of it, so `udp_fd` stays the caller's until the worker has started.
    let socket = match unsafe { BorrowedFd::borrow_raw(udp_fd) }.try_clone_to_owned() {
        Ok(fd) => UdpSocket::from(fd),
        Err(error) => return Err(format!("socket: {error}")),
    };
    // SAFETY: the caller passes null or a live group.
    let steering = unsafe { steering.as_ref() }.map(|group| Arc::clone(&group.0));
    let mut worker = host
        .start_worker(&settings, socket, steering, index, workers)
        .map_err(|error| error.to_string())?;
    // SAFETY: the worker started on its own descriptor, and the caller hands `udp_fd` over on
    // success, so nothing else uses or closes it; the worker keeps it open until it is freed.
    worker.keep_socket(unsafe { OwnedFd::from_raw_fd(udp_fd) });
    Ok(Box::into_raw(Box::new(worker)))
}

/// Writes `reason` to `error` as a NUL-terminated string, cut at a UTF-8 boundary so that it and
/// its NUL fit in `capacity` bytes. Writes nothing when `error` is null or `capacity` is 0.
///
/// # Safety
///
/// `error` is null or writable for `capacity` bytes.
pub(crate) unsafe fn write_reason(error: *mut c_char, capacity: usize, reason: &str) {
    if error.is_null() || capacity == 0 {
        return;
    }
    let mut len = reason.len().min(capacity - 1);
    while !reason.is_char_boundary(len) {
        len -= 1;
    }
    // SAFETY: `error` is writable for `capacity` bytes, and `len + 1 <= capacity`; `reason` is a
    // separate allocation.
    unsafe {
        std::ptr::copy_nonoverlapping(reason.as_ptr(), error.cast::<u8>(), len);
        error.add(len).write(0);
    }
}

/// The worker's tag on its host; `MOQX_MVFSTR_WORKER_NONE` for null.
///
/// # Safety
///
/// `worker` is null or a live worker.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_worker_tag(worker: *const Worker) -> u8 {
    guard(MOQX_MVFSTR_WORKER_NONE, || {
        // SAFETY: the caller passes null or a live worker.
        unsafe { worker.as_ref() }.map_or(MOQX_MVFSTR_WORKER_NONE, HostedWorker::tag)
    })
}

/// Starts a graceful shutdown of the worker. Owner thread; null is ignored.
///
/// # Safety
///
/// `worker` is null or a live worker, used on its host's owner thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_worker_quiesce(worker: *mut Worker, grace_ms: u64) {
    guard((), || {
        // SAFETY: the caller passes null or a live worker, on its owner thread.
        if let Some(worker) = unsafe { worker.as_ref() } {
            worker.quiesce(std::time::Duration::from_millis(grace_ms));
        }
    })
}

/// The worker's counter block, at a fixed address until the worker is freed; null for null.
///
/// # Safety
///
/// `worker` is null or a live worker, used on its host's owner thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_worker_counters(worker: *const Worker) -> *const Counters {
    guard(std::ptr::null(), || {
        // SAFETY: the caller passes null or a live worker, on its owner thread.
        unsafe { worker.as_ref() }.map_or(std::ptr::null(), HostedWorker::counters)
    })
}

/// What the worker's start found (its socket buffers and warnings), at a fixed address until the
/// worker is freed; null for null.
///
/// # Safety
///
/// `worker` is null or a live worker, used on its host's owner thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_worker_start(worker: *const Worker) -> *const WorkerStartInfo {
    guard(std::ptr::null(), || {
        // SAFETY: the caller passes null or a live worker, on its owner thread.
        unsafe { worker.as_ref() }.map_or(std::ptr::null(), HostedWorker::start_report)
    })
}

/// Starts a new span of the worker's waiting peaks (`Worker::reset_waiting_peaks`): its
/// endpoint's and its counter block's at once. Owner thread, outside pumps; null is ignored.
///
/// # Safety
///
/// `worker` is null or a live worker, used on its host's owner thread outside a pump.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_worker_reset_waiting_peaks(worker: *mut Worker) {
    guard((), || {
        // SAFETY: the caller passes null or a live worker, on its owner thread.
        if let Some(worker) = unsafe { worker.as_ref() } {
            worker.reset_waiting_peaks();
        }
    })
}

/// Frees the worker and closes the `udp_fd` it kept; its tag is free again. Owner thread; null is
/// ignored.
///
/// # Safety
///
/// `worker` is null, or came from [`moqx_mvfstr_worker_new`] and was not freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_worker_free(worker: *mut Worker) {
    guard((), || {
        if !worker.is_null() {
            // SAFETY: `worker` came from `Box::into_raw` in `moqx_mvfstr_worker_new` and is not
            // used again.
            drop(unsafe { Box::from_raw(worker) });
        }
    })
}

/// A steering group for `workers` workers of one listener; null when `workers` is 0 or above
/// 65,535. Any thread.
#[unsafe(no_mangle)]
pub extern "C" fn moqx_mvfstr_steering_new(workers: u32) -> *mut Steering {
    guard(std::ptr::null_mut(), || match u16::try_from(workers) {
        Ok(workers) if workers > 0 => {
            Box::into_raw(Box::new(Steering(mvfstr_driver::Steering::new(workers))))
        }
        _ => std::ptr::null_mut(),
    })
}

/// Frees the group; the workers that hold it keep their share. Null is ignored.
///
/// # Safety
///
/// `steering` is null, or came from [`moqx_mvfstr_steering_new`] and was not freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_steering_free(steering: *mut Steering) {
    guard((), || {
        if !steering.is_null() {
            // SAFETY: `steering` came from `Box::into_raw` in `moqx_mvfstr_steering_new` and is
            // not used again.
            drop(unsafe { Box::from_raw(steering) });
        }
    })
}

/// Frees the host and every task it still holds. Owner thread; null is ignored.
///
/// # Safety
///
/// `host` is null, or came from [`moqx_mvfstr_host_new`] and was not freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_host_free(host: *mut EvbHost) {
    guard((), || {
        if !host.is_null() {
            // SAFETY: `host` came from `Box::into_raw` in `moqx_mvfstr_host_new` and is not used
            // again.
            drop(unsafe { Box::from_raw(host) });
        }
    });
}

/// Test-only entries of the host probes (`crate::host::probe`), declared for C++ in
/// `test/transport/mvfstr/HostProbe.h`. Unless an entry says otherwise, it runs on the host's
/// owner thread; a null host or probe gives a null probe, zero counts and no effect.
#[cfg(feature = "host-probe")]
pub mod probe_entries {
    use std::os::fd::BorrowedFd;
    use std::ptr::null_mut;
    use std::sync::atomic::AtomicI64;
    use std::sync::atomic::Ordering;
    use std::time::Duration;

    use super::guard;
    use crate::host::EvbHost;
    use crate::host::probe::IoCounts;
    use crate::host::probe::IoWatch;
    use crate::host::probe::SleepSeries;
    use crate::host::probe::Storm;
    use crate::host::probe::StormCounts;
    use crate::host::probe::YieldCounts;
    use crate::host::probe::YieldRounds;

    const _: () = {
        assert!(size_of::<StormCounts>() == 48);
        assert!(size_of::<IoCounts>() == 16);
        assert!(size_of::<YieldCounts>() == 24);
    };

    /// Spawns `tasks` counting tasks on the host ([`Storm`]).
    ///
    /// # Safety
    ///
    /// `host` is null or a live host.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_storm_new(
        host: *const EvbHost,
        tasks: u64,
    ) -> *mut Storm {
        guard(null_mut(), || {
            // SAFETY: the caller passes null or a live host, used on its owner thread.
            let Some(host) = (unsafe { host.as_ref() }) else {
                return null_mut();
            };
            let Ok(tasks) = usize::try_from(tasks) else {
                return null_mut();
            };
            Box::into_raw(Box::new(Storm::new(host, tasks)))
        })
    }

    /// Wakes tasks `first..first + count` of the storm; any thread. Returns how many it woke.
    ///
    /// # Safety
    ///
    /// `storm` is null or a live storm.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_storm_wake(
        storm: *const Storm,
        first: u64,
        count: u64,
    ) -> u64 {
        guard(0, || {
            // SAFETY: the caller passes null or a live storm; `Storm` is `Sync`.
            let Some(storm) = (unsafe { storm.as_ref() }) else {
                return 0;
            };
            let first = usize::try_from(first).unwrap_or(usize::MAX);
            let count = usize::try_from(count).unwrap_or(usize::MAX);
            storm.wake(first, count) as u64
        })
    }

    /// The storm's counters; any thread.
    ///
    /// # Safety
    ///
    /// `storm` is null or a live storm.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_storm_counts(storm: *const Storm) -> StormCounts {
        guard(StormCounts::default(), || {
            // SAFETY: the caller passes null or a live storm; `Storm` is `Sync`.
            unsafe { storm.as_ref() }.map_or_else(StormCounts::default, Storm::counts)
        })
    }

    /// Frees the storm handle; its tasks stay with the host. Owner thread.
    ///
    /// # Safety
    ///
    /// `storm` is null or a live storm, not used again.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_storm_free(storm: *mut Storm) {
        guard((), || {
            if !storm.is_null() {
                // SAFETY: `storm` came from `Box::into_raw` in `moqx_mvfstr_probe_storm_new`.
                drop(unsafe { Box::from_raw(storm) });
            }
        });
    }

    /// Spawns a task that arms `arms` sleeps of `delay_ns` in sequence ([`SleepSeries`]).
    ///
    /// # Safety
    ///
    /// `host` is null or a live host.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_sleep_new(
        host: *const EvbHost,
        arms: u64,
        delay_ns: u64,
    ) -> *mut SleepSeries {
        guard(null_mut(), || {
            // SAFETY: the caller passes null or a live host, used on its owner thread.
            let Some(host) = (unsafe { host.as_ref() }) else {
                return null_mut();
            };
            let Ok(arms) = usize::try_from(arms) else {
                return null_mut();
            };
            let series = SleepSeries::new(host, arms, Duration::from_nanos(delay_ns));
            Box::into_raw(Box::new(series))
        })
    }

    /// Sleeps completed so far.
    ///
    /// # Safety
    ///
    /// `sleep` is null or a live probe.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_sleep_done(sleep: *const SleepSeries) -> u64 {
        guard(0, || {
            // SAFETY: the caller passes null or a live probe, on the owner thread.
            unsafe { sleep.as_ref() }.map_or(0, |sleep| sleep.done() as u64)
        })
    }

    /// Copies the lateness of up to `capacity` completed sleeps (ns, arming order) to `out`; returns
    /// how many it copied.
    ///
    /// # Safety
    ///
    /// `sleep` is null or a live probe; `out` is valid for `capacity` writes of `int64_t`.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_sleep_lateness(
        sleep: *const SleepSeries,
        out: *mut i64,
        capacity: u64,
    ) -> u64 {
        guard(0, || {
            // SAFETY: the caller passes null or a live probe, on the owner thread.
            let Some(sleep) = (unsafe { sleep.as_ref() }) else {
                return 0;
            };
            if out.is_null() {
                return 0;
            }
            let lateness = sleep.lateness_ns();
            let n = lateness
                .len()
                .min(usize::try_from(capacity).unwrap_or(usize::MAX));
            // SAFETY: `out` is valid for `capacity` writes and `n <= capacity`; the source is a
            // separate Rust allocation.
            unsafe { std::ptr::copy_nonoverlapping(lateness.as_ptr(), out, n) };
            n as u64
        })
    }

    /// Frees the probe; a sleep still armed stays with its task. Owner thread.
    ///
    /// # Safety
    ///
    /// `sleep` is null or a live probe, not used again.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_sleep_free(sleep: *mut SleepSeries) {
        guard((), || {
            if !sleep.is_null() {
                // SAFETY: `sleep` came from `Box::into_raw` in `moqx_mvfstr_probe_sleep_new`.
                drop(unsafe { Box::from_raw(sleep) });
            }
        });
    }

    /// Spawns a task that runs `rounds` rounds of `yield_to_io` ([`YieldRounds`]).
    ///
    /// # Safety
    ///
    /// `host` is null or a live host.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_yield_new(
        host: *const EvbHost,
        rounds: u32,
    ) -> *mut YieldRounds {
        guard(null_mut(), || {
            // SAFETY: the caller passes null or a live host, used on its owner thread.
            let Some(host) = (unsafe { host.as_ref() }) else {
                return null_mut();
            };
            Box::into_raw(Box::new(YieldRounds::new(host, rounds)))
        })
    }

    /// Records one epoll pass of the loop (called by the test's handler on an fd kept readable).
    ///
    /// # Safety
    ///
    /// `rounds` is null or a live probe.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_yield_mark(rounds: *const YieldRounds) {
        guard((), || {
            // SAFETY: the caller passes null or a live probe, on the owner thread.
            if let Some(rounds) = unsafe { rounds.as_ref() } {
                rounds.mark_epoll_pass();
            }
        });
    }

    /// The probe's counters.
    ///
    /// # Safety
    ///
    /// `rounds` is null or a live probe.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_yield_counts(
        rounds: *const YieldRounds,
    ) -> YieldCounts {
        guard(YieldCounts::default(), || {
            // SAFETY: the caller passes null or a live probe, on the owner thread.
            unsafe { rounds.as_ref() }.map_or_else(YieldCounts::default, YieldRounds::counts)
        })
    }

    /// Frees the probe; its task stays with the host. Owner thread.
    ///
    /// # Safety
    ///
    /// `rounds` is null or a live probe, not used again.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_yield_free(rounds: *mut YieldRounds) {
        guard((), || {
            if !rounds.is_null() {
                // SAFETY: `rounds` came from `Box::into_raw` in `moqx_mvfstr_probe_yield_new`.
                drop(unsafe { Box::from_raw(rounds) });
            }
        });
    }

    /// Registers `fd` with the host's `IoHost` and spawns a task that counts its readiness
    /// ([`IoWatch`]). Null if the host or the registration fails.
    ///
    /// # Safety
    ///
    /// `host` is null or a live host; `fd` is an open descriptor that outlives the probe.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_io_new(
        host: *const EvbHost,
        fd: std::ffi::c_int,
    ) -> *mut IoWatch {
        guard(null_mut(), || {
            // SAFETY: the caller passes null or a live host, used on its owner thread.
            let Some(host) = (unsafe { host.as_ref() }) else {
                return null_mut();
            };
            if fd < 0 {
                return null_mut();
            }
            // SAFETY: the caller keeps `fd` open for the probe's life, which bounds the
            // registration's.
            let fd = unsafe { BorrowedFd::borrow_raw(fd) };
            match IoWatch::new(host, fd) {
                Ok(watch) => Box::into_raw(Box::new(watch)),
                Err(_) => null_mut(),
            }
        })
    }

    /// Asks the host for one write-readiness report on the probe's fd. Returns 0, or a negative
    /// errno.
    ///
    /// # Safety
    ///
    /// `watch` is null or a live probe.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_io_watch_writable(
        watch: *const IoWatch,
    ) -> std::ffi::c_int {
        guard(-libc::EFAULT, || {
            // SAFETY: the caller passes null or a live probe, on the owner thread.
            let Some(watch) = (unsafe { watch.as_ref() }) else {
                return -libc::EINVAL;
            };
            match watch.watch_writable() {
                Ok(()) => 0,
                Err(error) => -error.raw_os_error().unwrap_or(libc::EIO),
            }
        })
    }

    /// The probe's counters.
    ///
    /// # Safety
    ///
    /// `watch` is null or a live probe.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_io_counts(watch: *const IoWatch) -> IoCounts {
        guard(IoCounts::default(), || {
            // SAFETY: the caller passes null or a live probe, on the owner thread.
            unsafe { watch.as_ref() }.map_or_else(IoCounts::default, IoWatch::counts)
        })
    }

    /// Frees the probe and drops its registration; its task stays with the host. Owner thread.
    ///
    /// # Safety
    ///
    /// `watch` is null or a live probe, not used again.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_io_free(watch: *mut IoWatch) {
        guard((), || {
            if !watch.is_null() {
                // SAFETY: `watch` came from `Box::into_raw` in `moqx_mvfstr_probe_io_new`.
                drop(unsafe { Box::from_raw(watch) });
            }
        });
    }

    /// The `PumpIn::evb_iteration` of the host's last pump (0 before the first, or for null).
    ///
    /// # Safety
    ///
    /// `host` is null or a live host.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_last_iteration(host: *const EvbHost) -> u64 {
        guard(0, || {
            // SAFETY: the caller passes null or a live host, on its owner thread.
            unsafe { host.as_ref() }.map_or(0, EvbHost::last_evb_iteration)
        })
    }

    /// Ingress tokens made by `segment` and not yet freed, across the process.
    pub(crate) static LIVE_TOKENS: AtomicI64 = AtomicI64::new(0);

    /// Ingress tokens made and not yet freed, across the process; any thread.
    #[unsafe(no_mangle)]
    pub extern "C" fn moqx_mvfstr_probe_live_tokens() -> i64 {
        guard(0, || LIVE_TOKENS.load(Ordering::Relaxed))
    }

    /// Makes the first later pump of the host that reaches `point` panic there, outside any task
    /// poll ([`PumpProbe::panic_at`](crate::host::probe::PumpProbe::panic_at)); 0 disarms.
    ///
    /// # Safety
    ///
    /// `host` is null or a live host.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_panic_pump(host: *const EvbHost, point: u32) {
        guard((), || {
            // SAFETY: the caller passes null or a live host, on its owner thread.
            if let Some(host) = unsafe { host.as_ref() } {
                host.pump_probe().panic_at(point);
            }
        });
    }

    /// Makes the next pump of every host in the process that reaches `point` panic there
    /// ([`panic_every_pump`](crate::host::probe::panic_every_pump)); 0 disarms. Any thread.
    #[unsafe(no_mangle)]
    pub extern "C" fn moqx_mvfstr_probe_panic_every_pump(point: u32) {
        guard((), || crate::host::probe::panic_every_pump(point));
    }

    /// Appends `*event` to the events of the host's next pump, after the workers' own
    /// ([`PumpProbe::inject`](crate::host::probe::PumpProbe::inject)).
    ///
    /// # Safety
    ///
    /// `host` is null or a live host; `event` is null or a valid `Event`.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_inject_event(
        host: *const EvbHost,
        event: *const super::Event,
    ) {
        guard((), || {
            // SAFETY: the caller passes null or a live host, on its owner thread, and null or a
            // valid event, copied here.
            if let (Some(host), Some(event)) = (unsafe { host.as_ref() }, unsafe { event.as_ref() })
            {
                host.pump_probe().inject(*event);
            }
        });
    }

    /// Appends `*event` to the events of the host's next pump, after the workers' own, with a new
    /// ingress segment that holds a copy of `data[..len]`; the segment's index replaces the event's
    /// `a` ([`PumpProbe::inject_with_segment`](crate::host::probe::PumpProbe::inject_with_segment)).
    ///
    /// # Safety
    ///
    /// `host` is null or a live host; `event` is null or a valid `Event`; `data` points to
    /// `len` readable bytes, or `len` is 0.
    #[unsafe(no_mangle)]
    pub unsafe extern "C" fn moqx_mvfstr_probe_inject_segment_event(
        host: *const EvbHost,
        event: *const super::Event,
        data: *const u8,
        len: usize,
    ) {
        guard((), || {
            // SAFETY: the caller passes null or a live host, on its owner thread, and null or a
            // valid event, copied here.
            if let (Some(host), Some(event)) = (unsafe { host.as_ref() }, unsafe { event.as_ref() })
            {
                let bytes = if len == 0 || data.is_null() {
                    super::Bytes::new()
                } else {
                    // SAFETY: the caller passes `len` readable bytes at `data`, copied here.
                    super::Bytes::copy_from_slice(unsafe { std::slice::from_raw_parts(data, len) })
                };
                host.pump_probe().inject_with_segment(*event, bytes);
            }
        });
    }
}

/// Frees an ingress segment's token once C++ has freed the `IOBuf` that wraps it. Callable from
/// any thread, once per token.
///
/// # Safety
///
/// `token` must be a `Segment::token` the crate handed out and not released before.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn moqx_mvfstr_bytes_release(token: u64) {
    guard((), || {
        // SAFETY: the caller passes a token the crate handed out, released once.
        unsafe { free_token(token) };
    })
}
