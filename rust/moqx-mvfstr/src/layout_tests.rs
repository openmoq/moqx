// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Layout test of the 14 C ABI records: the size, the alignment, and the offset and width of every
//! field, as `include/moqx_mvfstr.h` declares them on an LP64 target (natural alignment, no packed
//! structs). The C++ mirror, `test/transport/mvfstr/AbiLayout.cpp`, asserts the same numbers
//! with `static_assert`, so a drift on either side of the ABI fails a build or this test. The
//! comment on each field is its C type.

use std::mem::{align_of, offset_of, size_of};

use crate::ffi::*;

/// Width of a field, taken from a projection `|r: &Record| &r.field`.
fn width<T, F>(_projection: fn(&T) -> &F) -> usize {
    size_of::<F>()
}

/// Collects every difference of one record, so a failure lists all of them at once.
struct Layout {
    record: &'static str,
    errors: Vec<String>,
}

impl Layout {
    fn of<T>(record: &'static str, size: usize, align: usize) -> Self {
        let mut layout = Self {
            record,
            errors: Vec::new(),
        };
        if size_of::<T>() != size {
            layout
                .errors
                .push(format!("size {} (expected {size})", size_of::<T>()));
        }
        if align_of::<T>() != align {
            layout
                .errors
                .push(format!("alignment {} (expected {align})", align_of::<T>()));
        }
        layout
    }

    fn field(&mut self, name: &str, actual: (usize, usize), expected: (usize, usize)) {
        if actual.0 != expected.0 {
            self.errors.push(format!(
                "{name}: offset {} (expected {})",
                actual.0, expected.0
            ));
        }
        if actual.1 != expected.1 {
            self.errors.push(format!(
                "{name}: width {} (expected {})",
                actual.1, expected.1
            ));
        }
    }

    fn check(self) {
        assert!(
            self.errors.is_empty(),
            "{} differs from the C ABI in {} place(s):\n  {}",
            self.record,
            self.errors.len(),
            self.errors.join("\n  ")
        );
    }
}

macro_rules! field {
    ($layout:ident, $t:ty, $f:ident, $offset:expr, $width:expr) => {
        $layout.field(
            stringify!($f),
            (offset_of!($t, $f), width(|r: &$t| &r.$f)),
            ($offset, $width),
        )
    };
}

#[test]
fn conn_key_layout() {
    let mut l = Layout::of::<ConnKey>("ConnKey", 8, 4);
    field!(l, ConnKey, index, 0, 4); // uint32_t
    field!(l, ConnKey, r#gen, 4, 4); // uint32_t
    l.check();
}

#[test]
fn host_callbacks_layout() {
    let mut l = Layout::of::<HostCallbacks>("HostCallbacks", 24, 8);
    field!(l, HostCallbacks, register_fd, 0, 8); // int (*)(void*, int, uint32_t)
    field!(l, HostCallbacks, watch_writable, 8, 8); // void (*)(void*, int)
    field!(l, HostCallbacks, iobuf_release, 16, 8); // void (*)(void*)
    l.check();
}

#[test]
fn addr_layout() {
    let mut l = Layout::of::<Addr>("Addr", 24, 4);
    field!(l, Addr, ip, 0, 16); // uint8_t[16]
    field!(l, Addr, scope_id, 16, 4); // uint32_t
    field!(l, Addr, port, 20, 2); // uint16_t
    field!(l, Addr, family, 22, 1); // uint8_t
    field!(l, Addr, _pad, 23, 1); // uint8_t
    l.check();
}

#[test]
fn pump_in_layout() {
    let mut l = Layout::of::<PumpIn>("PumpIn", 80, 8);
    field!(l, PumpIn, evb_iteration, 0, 8); // uint64_t
    field!(l, PumpIn, ready_mask, 8, 8); // uint64_t
    field!(l, PumpIn, ops, 16, 8); // const struct Op*
    field!(l, PumpIn, n_ops, 24, 8); // size_t
    field!(l, PumpIn, parts, 32, 8); // const struct Part*
    field!(l, PumpIn, n_parts, 40, 8); // size_t
    field!(l, PumpIn, payloads, 48, 8); // const struct Payload*
    field!(l, PumpIn, n_payloads, 56, 8); // size_t
    field!(l, PumpIn, inline_bytes, 64, 8); // const uint8_t*
    field!(l, PumpIn, n_inline, 72, 8); // size_t
    l.check();
}

#[test]
fn op_layout() {
    let mut l = Layout::of::<Op>("Op", 40, 8);
    field!(l, Op, kind, 0, 1); // uint8_t
    field!(l, Op, flags, 1, 1); // uint8_t
    field!(l, Op, urgency, 2, 1); // uint8_t
    field!(l, Op, worker, 3, 1); // uint8_t
    field!(l, Op, conn_index, 4, 4); // uint32_t
    field!(l, Op, conn_gen, 8, 4); // uint32_t
    field!(l, Op, order, 12, 4); // uint32_t
    field!(l, Op, parts_first, 16, 4); // uint32_t
    field!(l, Op, parts_count, 20, 4); // uint32_t
    field!(l, Op, stream, 24, 8); // uint64_t
    field!(l, Op, value, 32, 8); // uint64_t
    l.check();
}

#[test]
fn part_layout() {
    let mut l = Layout::of::<Part>("Part", 8, 4);
    field!(l, Part, kind_and_len, 0, 4); // uint32_t
    field!(l, Part, offset_or_index, 4, 4); // uint32_t
    l.check();
}

#[test]
fn payload_layout() {
    let mut l = Layout::of::<Payload>("Payload", 24, 8);
    field!(l, Payload, data, 0, 8); // const uint8_t*
    field!(l, Payload, len, 8, 4); // uint32_t
    field!(l, Payload, _pad, 12, 4); // uint32_t
    field!(l, Payload, owner, 16, 8); // void*
    l.check();
}

#[test]
fn pump_out_layout() {
    let mut l = Layout::of::<PumpOut>("PumpOut", 56, 8);
    field!(l, PumpOut, events, 0, 8); // const struct Event*
    field!(l, PumpOut, n_events, 8, 8); // size_t
    field!(l, PumpOut, segments, 16, 8); // const struct Segment*
    field!(l, PumpOut, n_segments, 24, 8); // size_t
    field!(l, PumpOut, addrs, 32, 8); // const struct Addr*
    field!(l, PumpOut, n_addrs, 40, 8); // size_t
    field!(l, PumpOut, more, 48, 1); // uint8_t
    l.check();
}

#[test]
fn event_layout() {
    let mut l = Layout::of::<Event>("Event", 40, 8);
    field!(l, Event, kind, 0, 1); // uint8_t
    field!(l, Event, flags, 1, 1); // uint8_t
    field!(l, Event, worker, 2, 1); // uint8_t
    field!(l, Event, _pad0, 3, 1); // uint8_t
    field!(l, Event, conn_index, 4, 4); // uint32_t
    field!(l, Event, conn_gen, 8, 4); // uint32_t
    field!(l, Event, _pad1, 12, 4); // uint32_t
    field!(l, Event, stream, 16, 8); // uint64_t
    field!(l, Event, a, 24, 8); // uint64_t
    field!(l, Event, b, 32, 8); // uint64_t
    l.check();
}

#[test]
fn segment_layout() {
    let mut l = Layout::of::<Segment>("Segment", 24, 8);
    field!(l, Segment, data, 0, 8); // const uint8_t*
    field!(l, Segment, len, 8, 8); // uint64_t
    field!(l, Segment, token, 16, 8); // uint64_t
    l.check();
}

/// Layout: the borrowed byte ranges first, then the moqx `QuicConfig` values, then the
/// `MvfstrConfig` fields widest first, then the enum and flag bytes, then the listener's stateless
/// reset secret. `release_hold_us` is the last 32-bit field, after `inline_copy_threshold`.
#[test]
fn worker_config_layout() {
    type W = WorkerConfig;
    let mut l = Layout::of::<W>("WorkerConfig", 200, 8);
    field!(l, W, cert_chain_pem, 0, 8); // const uint8_t*
    field!(l, W, cert_chain_pem_len, 8, 8); // size_t
    field!(l, W, private_key_pem, 16, 8); // const uint8_t*
    field!(l, W, private_key_pem_len, 24, 8); // size_t
    field!(l, W, alpn, 32, 8); // const uint8_t*
    field!(l, W, alpn_len, 40, 8); // size_t
    field!(l, W, initial_max_data, 48, 8); // uint64_t
    field!(l, W, initial_max_stream_data_bidi_local, 56, 8); // uint64_t
    field!(l, W, initial_max_stream_data_bidi_remote, 64, 8); // uint64_t
    field!(l, W, initial_max_stream_data_uni, 72, 8); // uint64_t
    field!(l, W, initial_max_streams_bidi, 80, 8); // uint64_t
    field!(l, W, initial_max_streams_uni, 88, 8); // uint64_t
    field!(l, W, idle_timeout_ms, 96, 8); // uint64_t
    field!(l, W, udp_socket_buffer_bytes, 104, 8); // uint64_t
    field!(l, W, max_cwnd_in_mss, 112, 8); // uint64_t
    field!(l, W, max_ack_delay_us, 120, 4); // uint32_t
    field!(l, W, build_horizon_us, 124, 4); // uint32_t
    field!(l, W, work_budget_us, 128, 4); // uint32_t
    field!(l, W, tx_batch, 132, 4); // uint32_t
    field!(l, W, tx_slots, 136, 4); // uint32_t
    field!(l, W, max_unsent_kb, 140, 4); // uint32_t
    field!(l, W, rx_batch, 144, 4); // uint32_t
    field!(l, W, inline_copy_threshold, 148, 4); // uint32_t
    field!(l, W, release_hold_us, 152, 4); // uint32_t
    field!(l, W, cc_algo, 156, 1); // uint8_t enum
    field!(l, W, txtime, 157, 1); // uint8_t enum
    field!(l, W, steering, 158, 1); // uint8_t enum
    field!(l, W, pacing, 159, 1); // uint8_t 0/1
    field!(l, W, ignore_path_mtu, 160, 1); // uint8_t 0/1
    field!(l, W, gso, 161, 1); // uint8_t 0/1
    field!(l, W, gro, 162, 1); // uint8_t 0/1
    field!(l, W, has_stateless_reset_secret, 163, 1); // uint8_t 0/1
    field!(l, W, stateless_reset_secret, 164, 32); // uint8_t[32]
    field!(l, W, _pad, 196, 4); // uint8_t[4]
    l.check();
}

/// Layout: the leading size word, the send, steering, datagram and staging counters, the harvest's
/// traffic sums, then 64 pump-duration buckets. New fields go at the end only: `malformed_ops`,
/// then the hand-off lateness and messages-per-call buckets, the release hold counters and the
/// waiting peaks.
#[test]
fn counters_layout() {
    let mut l = Layout::of::<Counters>("Counters", 904, 8);
    field!(l, Counters, size, 0, 4); // uint32_t
    field!(l, Counters, _pad0, 4, 4); // uint32_t
    field!(l, Counters, sendmmsg_calls, 8, 8); // uint64_t
    field!(l, Counters, sendmmsg_messages, 16, 8); // uint64_t
    field!(l, Counters, multi_connection_calls, 24, 8); // uint64_t
    field!(l, Counters, dropped_initials, 32, 8); // uint64_t
    field!(l, Counters, steered_in, 40, 8); // uint64_t
    field!(l, Counters, steered_out, 48, 8); // uint64_t
    field!(l, Counters, txtime_enabled, 56, 8); // uint64_t
    field!(l, Counters, tx_enobufs, 64, 8); // uint64_t
    field!(l, Counters, tx_partial, 72, 8); // uint64_t
    field!(l, Counters, datagram_size_short, 80, 8); // uint64_t
    field!(l, Counters, datagram_room_min, 88, 8); // uint64_t
    field!(l, Counters, id_mismatch, 96, 8); // uint64_t
    field!(l, Counters, pumps, 104, 8); // uint64_t
    field!(l, Counters, ops, 112, 8); // uint64_t
    field!(l, Counters, payload_parts, 120, 8); // uint64_t
    field!(l, Counters, payloads, 128, 8); // uint64_t
    field!(l, Counters, write_ops, 136, 8); // uint64_t
    field!(l, Counters, bytes_sent, 144, 8); // uint64_t
    field!(l, Counters, bytes_received, 152, 8); // uint64_t
    field!(l, Counters, packets_sent, 160, 8); // uint64_t
    field!(l, Counters, packets_received, 168, 8); // uint64_t
    field!(l, Counters, packets_lost, 176, 8); // uint64_t
    field!(l, Counters, pump_duration_hist, 184, 512); // uint64_t[64]
    field!(l, Counters, malformed_ops, 696, 8); // uint64_t
    field!(l, Counters, release_lateness, 704, 64); // uint64_t[8]
    field!(l, Counters, messages_per_call, 768, 64); // uint64_t[8]
    field!(l, Counters, hold_flushes_age, 832, 8); // uint64_t
    field!(l, Counters, hold_flushes_stamp, 840, 8); // uint64_t
    field!(l, Counters, hold_stop_flushes, 848, 8); // uint64_t
    field!(l, Counters, hold_late, 856, 8); // uint64_t
    field!(l, Counters, hold_blocked, 864, 8); // uint64_t
    field!(l, Counters, hold_carried_flushes, 872, 8); // uint64_t
    field!(l, Counters, waiting_peak_bytes, 880, 8); // uint64_t
    field!(l, Counters, waiting_peak_datagrams, 888, 8); // uint64_t
    field!(l, Counters, waiting_longest_us, 896, 8); // uint64_t
    l.check();
}

#[test]
fn conn_shared_layout() {
    let mut l = Layout::of::<ConnShared>("ConnShared", 128, 8);
    field!(l, ConnShared, srtt_us, 0, 8); // uint64_t
    field!(l, ConnShared, rttvar_us, 8, 8); // uint64_t
    field!(l, ConnShared, latest_rtt_us, 16, 8); // uint64_t
    field!(l, ConnShared, cwnd_bytes, 24, 8); // uint64_t
    field!(l, ConnShared, bytes_in_flight, 32, 8); // uint64_t
    field!(l, ConnShared, bytes_sent, 40, 8); // uint64_t
    field!(l, ConnShared, bytes_received, 48, 8); // uint64_t
    field!(l, ConnShared, packets_sent, 56, 8); // uint64_t
    field!(l, ConnShared, packets_received, 64, 8); // uint64_t
    field!(l, ConnShared, packets_lost, 72, 8); // uint64_t
    field!(l, ConnShared, peer_max_streams_bidi, 80, 8); // uint64_t
    field!(l, ConnShared, peer_max_streams_uni, 88, 8); // uint64_t
    field!(
        l,
        ConnShared,
        peer_initial_max_stream_data_bidi_local,
        96,
        8
    ); // uint64_t
    field!(
        l,
        ConnShared,
        peer_initial_max_stream_data_bidi_remote,
        104,
        8
    ); // uint64_t
    field!(l, ConnShared, peer_initial_max_stream_data_uni, 112, 8); // uint64_t
    field!(l, ConnShared, max_datagram_size, 120, 4); // uint32_t
    field!(l, ConnShared, alpn_index, 124, 4); // uint32_t
    l.check();
}

/// The worker's start report: the socket buffers read back at the start, then the warnings' text.
#[test]
fn worker_start_layout() {
    let mut l = Layout::of::<WorkerStartInfo>("WorkerStartInfo", 32, 8);
    field!(l, WorkerStartInfo, socket_send_buffer, 0, 8); // uint64_t
    field!(l, WorkerStartInfo, socket_recv_buffer, 8, 8); // uint64_t
    field!(l, WorkerStartInfo, warnings, 16, 8); // const uint8_t*
    field!(l, WorkerStartInfo, warnings_len, 24, 8); // size_t
    l.check();
}
