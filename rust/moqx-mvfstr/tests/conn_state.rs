// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Connection-state tests: predicted stream IDs, the stream-count credit wait, and the `ConnShared`
//! lifetime, with the worker against mvfstr client drivers over loopback UDP and a counting
//! allocator.

mod support;

use std::time::Duration;

use moqx_mvfstr::ffi::*;
use mvfstr_proto::CloseReason;
use mvfstr_proto::TransportErrorCode;
use support::alloc;
use support::client::ClientState;
use support::client::Cmd;
use support::lab::Lab;
use support::lab::LabOptions;
use support::lab::client_transport;
use support::lab::server_bidi;
use support::lab::server_uni;
use support::ops::Key;
use support::ops::Part;
use support::ops::Stage;
use support::ops::pattern;

const LONG: Duration = Duration::from_secs(30);

/// The client transport of the stream-count credit tests: small stream limits (2 uni, 1 bidi) and
/// three distinct initial per-stream windows.
fn small_limits() -> LabOptions {
    LabOptions {
        client: client_transport()
            .max_streams_uni(2)
            .max_streams_bidi(1)
            .max_stream_data_bidi_local(10_000)
            .max_stream_data_bidi_remote(20_000)
            .max_stream_data_uni(30_000)
            .build()
            .expect("client transport"),
        ..LabOptions::default()
    }
}

/// Opens each of `ids` (their predicted IDs) and writes 10 bytes with FIN, in one pump, then steps
/// until each write is reported and the client has seen each stream.
fn open_and_finish(lab: &mut Lab, key: Key, ids: &[u64], bidi: bool) {
    let mut stage = Stage::new();
    for &id in ids {
        stage.open(key, id, bidi);
        stage.write(key, id, &[Part::Inline(&pattern(0, 10))], true, true);
    }
    lab.pump(stage);
    let ids = ids.to_vec();
    assert!(
        lab.run_until(LONG, |lab| ids.iter().all(|&id| lab
            .stream_events(key, id, MOQX_MVFSTR_EVENT_BYTES_ACKED)
            .iter()
            .any(|e| e.ev.a == 10)
            && lab.clients[0].state.borrow().opened_by_peer.contains(&id))),
        "streams {ids:?} open at their predicted IDs and their writes are reported"
    );
}

/// The STREAMS_AVAILABLE events of connection `key`.
fn available(lab: &Lab, key: Key) -> Vec<Event> {
    lab.conn_events(key, MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE)
        .iter()
        .map(|e| e.ev)
        .collect()
}

/// Predicted stream IDs match `open_stream` across a stream-count credit wait (the refused open of
/// the wait consumes no ID).
#[test]
fn predicted_stream_ids_match_open_stream_across_a_stream_count_credit_wait() {
    let mut lab = Lab::with(small_limits());
    lab.connect_one(ClientState {
        hold: true,
        ..ClientState::default()
    });
    let key = lab.clients[0].key;
    open_and_finish(&mut lab, key, &[server_uni(0), server_uni(1)], false);
    let mut stage = Stage::new();
    stage.arm_streams(key, false, 2);
    lab.pump(stage);
    lab.clients[0].state.borrow_mut().hold = false;
    lab.clients[0]
        .handle
        .wake()
        .expect("the client driver runs");
    assert!(
        lab.run_until(LONG, |lab| !available(lab, key).is_empty()),
        "the client's MAX_STREAMS answers the wait"
    );
    // The open the arm refused took no ID: the next one is 11, not 15.
    open_and_finish(&mut lab, key, &[server_uni(2)], false);
    assert_eq!(lab.counters().id_mismatch, 0, "every prediction matched");
    assert!(
        lab.conn_events(key, MOQX_MVFSTR_EVENT_CONN_CLOSED)
            .is_empty(),
        "the connection stays open"
    );
    let state = lab.clients[0].state.borrow();
    assert_eq!(state.opened_by_peer, vec![3, 7, 11]);
    assert!(!state.closed);
}

/// Control of the test above: a prediction that `open_stream` does not match closes that
/// connection with INTERNAL_ERROR and counts `id_mismatch`, so that test would see a consumed ID.
#[test]
fn a_wrong_predicted_id_closes_the_connection_with_internal_error_and_counts_id_mismatch() {
    let mut lab = Lab::new();
    lab.connect(1);
    let key = lab.clients[0].key;
    let mut stage = Stage::new();
    // The first server unidirectional stream is 3; predict 7.
    stage.open(key, server_uni(1), false);
    stage.write(
        key,
        server_uni(1),
        &[Part::Inline(&pattern(0, 10))],
        true,
        true,
    );
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| !lab
            .conn_events(key, MOQX_MVFSTR_EVENT_CONN_CLOSED)
            .is_empty()
            && lab.clients[0].state.borrow().closed),
        "the connection closes"
    );
    assert_eq!(lab.counters().id_mismatch, 1, "one mismatch counted");
    let reason = lab.clients[0].state.borrow().close_reason.clone();
    assert!(
        matches!(
            reason,
            Some(CloseReason::Transport {
                code: TransportErrorCode::INTERNAL_ERROR,
                ..
            })
        ),
        "the client sees INTERNAL_ERROR: {reason:?}"
    );
}

/// A WRITE or DATAGRAM whose parts break the pump's record contract is not applied with fewer
/// bytes, which would leave Rust's stream offsets behind the callback offsets C++ derived: it
/// closes its connection with INTERNAL_ERROR, as a mispredicted ID does, and counts
/// `malformed_ops`. One connection per shape, all in one pump: an inline range past the arena, a
/// PAYLOAD part longer than its payload, a part range past the part array, an unknown part kind,
/// and a DATAGRAM naming a payload past the payload array. A sixth connection's valid write in the
/// same pump is applied and reported.
#[test]
fn a_write_or_datagram_with_a_malformed_part_closes_its_connection_and_counts_malformed_ops() {
    let mut lab = Lab::new();
    lab.connect(6);
    let keys: Vec<Key> = lab.clients.iter().map(|c| c.key).collect();
    let id = server_uni(0);
    let mut stage = Stage::new();
    let (payload, _owner) = stage.payload(pattern(0, 100));
    for &key in &keys {
        stage.open(key, id, false);
    }
    stage.write(keys[0], id, &[Part::Inline(&pattern(0, 10))], true, true);
    let last = stage.parts.len() - 1;
    stage.parts[last].offset_or_index = 1 << 20;
    stage.write(
        keys[1],
        id,
        &[Part::Inline(&pattern(0, 7)), Part::Payload(payload)],
        true,
        true,
    );
    let last = stage.parts.len() - 1;
    stage.parts[last].kind_and_len += 1;
    stage.write(keys[2], id, &[Part::Inline(&pattern(0, 10))], true, true);
    stage.ops.last_mut().expect("the write").parts_count = 1_000;
    stage.write(keys[3], id, &[Part::Inline(&pattern(0, 10))], true, true);
    let last = stage.parts.len() - 1;
    stage.parts[last].kind_and_len = (3 << MOQX_MVFSTR_PART_KIND_SHIFT) | 10;
    stage.datagram(keys[4], &[Part::Payload(payload)]);
    let last = stage.parts.len() - 1;
    stage.parts[last].offset_or_index = 7;
    stage.write(keys[5], id, &[Part::Inline(&pattern(0, 10))], true, true);
    lab.pump(stage);
    let bad = &keys[..5];
    assert!(
        lab.run_until(LONG, |lab| bad.iter().enumerate().all(|(i, &key)| {
            !lab.conn_events(key, MOQX_MVFSTR_EVENT_CONN_CLOSED)
                .is_empty()
                && lab.clients[i].state.borrow().closed
        }) && !lab
            .stream_events(keys[5], id, MOQX_MVFSTR_EVENT_BYTES_ACKED)
            .is_empty()),
        "the five connections close and the valid write is reported"
    );
    for (i, &key) in bad.iter().enumerate() {
        let closed = lab.conn_events(key, MOQX_MVFSTR_EVENT_CONN_CLOSED);
        assert_eq!(
            (closed[0].ev.a, closed[0].ev.b),
            (TransportErrorCode::INTERNAL_ERROR.into_inner(), 0x100),
            "connection {i}: CONN_CLOSED is INTERNAL_ERROR, local, a transport code"
        );
        let state = lab.clients[i].state.borrow();
        assert!(
            matches!(
                state.close_reason,
                Some(CloseReason::Transport {
                    code: TransportErrorCode::INTERNAL_ERROR,
                    ..
                })
            ),
            "connection {i}: the client sees INTERNAL_ERROR: {:?}",
            state.close_reason
        );
        assert!(
            state.streams.get(&id).is_none_or(|s| s.received.is_empty())
                && state.datagrams.is_empty(),
            "connection {i}: no byte of the malformed op reaches the client"
        );
        assert!(
            lab.stream_events(key, id, MOQX_MVFSTR_EVENT_BYTES_ACKED)
                .is_empty(),
            "connection {i}: nothing is reported acknowledged"
        );
    }
    assert_eq!(
        lab.stream_events(keys[5], id, MOQX_MVFSTR_EVENT_BYTES_ACKED)[0]
            .ev
            .a,
        10,
        "the valid write is reported at its callback offset"
    );
    assert!(
        lab.conn_events(keys[5], MOQX_MVFSTR_EVENT_CONN_CLOSED)
            .is_empty(),
        "the valid write's connection stays open"
    );
    let counters = lab.counters();
    assert_eq!(counters.malformed_ops, 5, "five malformed ops counted");
    assert_eq!(counters.id_mismatch, 0, "none counted as an ID mismatch");
}

/// `ConnShared` is freed only after `RELEASE_CONN`, never at `CONN_DRAINED`.
#[test]
fn conn_shared_is_freed_only_by_release_conn_never_at_conn_drained() {
    let mut lab = Lab::new();
    lab.connect(1);
    let key = lab.clients[0].key;
    let shared = lab.clients[0].shared;
    assert!(
        !shared.is_null(),
        "NEW_CONN carries the ConnShared pointer in a"
    );
    alloc::watch(shared.cast());
    lab.clients[0].command(Cmd::Close { code: 0 });
    assert!(
        lab.run_until(LONG, |lab| !lab
            .conn_events(key, MOQX_MVFSTR_EVENT_CONN_DRAINED)
            .is_empty()),
        "the connection closes and drains"
    );
    let first = |kind| {
        lab.events
            .iter()
            .position(|e| e.ev.kind == kind && Key::of(&e.ev) == key)
    };
    let (closed, drained) = (
        first(MOQX_MVFSTR_EVENT_CONN_CLOSED),
        first(MOQX_MVFSTR_EVENT_CONN_DRAINED),
    );
    assert!(
        matches!((closed, drained), (Some(c), Some(d)) if c < d),
        "CONN_CLOSED came first: event positions {closed:?} and {drained:?}"
    );
    assert!(
        !alloc::watched_freed(),
        "ConnShared is not freed at CONN_DRAINED"
    );
    let snapshot = lab.shared(0);
    assert!(
        snapshot.packets_received > 0 && snapshot.bytes_received > 0,
        "the final snapshot is readable after CONN_DRAINED: {snapshot:?}"
    );
    lab.run_for(Duration::from_millis(200));
    assert!(
        !alloc::watched_freed(),
        "nor later, while RELEASE_CONN is not staged"
    );
    let mut stage = Stage::new();
    stage.release_conn(key);
    lab.pump(stage);
    assert!(
        alloc::watched_freed(),
        "ConnShared is freed in the pump that applies RELEASE_CONN"
    );
}

/// Stream-count credit in one direction: against a client advertising 2 uni and 1 bidi streams
/// and windows of 10,000 (bidi_local), 20,000 (bidi_remote) and 30,000 (uni) bytes.
fn stream_count_credit(bidi: bool) {
    let mut lab = Lab::with(small_limits());
    lab.connect_one(ClientState {
        hold: true,
        finish_bidi_after_peer_fin: true,
        ..ClientState::default()
    });
    let key = lab.clients[0].key;
    let shared = lab.shared(0);
    assert_eq!(
        (shared.peer_max_streams_uni, shared.peer_max_streams_bidi),
        (2, 1),
        "ConnShared carries the client's stream limits at NEW_CONN"
    );
    assert_eq!(
        (
            shared.peer_initial_max_stream_data_bidi_local,
            shared.peer_initial_max_stream_data_bidi_remote,
            shared.peer_initial_max_stream_data_uni,
        ),
        (10_000, 20_000, 30_000),
        "and the client's three initial_max_stream_data values"
    );
    let dir = if bidi {
        MOQX_MVFSTR_DIR_BIDI
    } else {
        MOQX_MVFSTR_DIR_UNI
    };
    let id = |n: u64| if bidi { server_bidi(n) } else { server_uni(n) };
    let initial = if bidi { 1 } else { 2 };

    // Open up to the limit, then arm at it: the refused open gives no event.
    let first: Vec<u64> = (0..initial).map(id).collect();
    open_and_finish(&mut lab, key, &first, bidi);
    let mut stage = Stage::new();
    stage.arm_streams(key, bidi, initial);
    let range = lab.pump(stage);
    assert!(
        lab.events[range]
            .iter()
            .all(|e| e.ev.kind != MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE),
        "ARM_STREAMS at the initial limit gives no event in its pump"
    );
    lab.run_for(Duration::from_millis(100));
    assert!(
        available(&lab, key).is_empty(),
        "nor later, while the client holds its streams open"
    );

    // The client reads, finishes and reaps the streams; its first reap raises MAX_STREAMS, which
    // the next worker pump processes.
    lab.clients[0].state.borrow_mut().hold = false;
    lab.clients[0]
        .handle
        .wake()
        .expect("the client driver runs");
    let b = raise_reaches_worker(&mut lab, key, &first, dir);
    assert!(
        b > initial && b <= 2 * initial,
        "STREAMS_AVAILABLE b is the new limit: {b}, initial {initial}"
    );

    // The next OPEN gets the predicted ID; open up to the new limit.
    let seen = available(&lab, key).len();
    let second: Vec<u64> = (initial..b).map(id).collect();
    open_and_finish(&mut lab, key, &second, bidi);

    // A raise the client sends before the arm (no open refused) gives no event...
    assert!(
        lab.run_until(LONG, |lab| second.iter().all(|s| lab.clients[0]
            .state
            .borrow()
            .streams
            .get(s)
            .is_some_and(|st| st.closed))),
        "the client reaps the streams opened after the first raise"
    );
    lab.client_turn(Duration::from_millis(5));
    lab.pump(Stage::new());
    lab.pump(Stage::new());
    assert_eq!(
        available(&lab, key).len(),
        seen,
        "a raise with no refused open gives no STREAMS_AVAILABLE"
    );
    // ...until the arm, which answers in its own pump.
    let mut stage = Stage::new();
    stage.arm_streams(key, bidi, b);
    let range = lab.pump(stage);
    let here: Vec<Event> = lab.events[range]
        .iter()
        .filter(|e| e.ev.kind == MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE && Key::of(&e.ev) == key)
        .map(|e| e.ev)
        .collect();
    assert_eq!(
        here.len(),
        1,
        "STREAMS_AVAILABLE in the pump that applies the arm"
    );
    assert_eq!(here[0].a, dir, "for the armed direction");
    assert!(
        here[0].b > b,
        "with the raised limit: {} over {b}",
        here[0].b
    );

    // And the next OPEN gets the predicted ID.
    open_and_finish(&mut lab, key, &[id(b)], bidi);
    assert_eq!(lab.counters().id_mismatch, 0, "every prediction matched");
    assert!(
        lab.conn_events(key, MOQX_MVFSTR_EVENT_CONN_CLOSED)
            .is_empty()
    );
}

/// Alternates client turns and worker pumps until the client has reaped one of `streams`, with no
/// STREAMS_AVAILABLE before; then gives the client one more turn and pumps once. Returns the `b`
/// of the STREAMS_AVAILABLE that pump must carry.
fn raise_reaches_worker(lab: &mut Lab, key: Key, streams: &[u64], dir: u64) -> u64 {
    let reaped = |lab: &Lab| {
        streams.iter().any(|s| {
            lab.clients[0]
                .state
                .borrow()
                .streams
                .get(s)
                .is_some_and(|st| st.closed)
        })
    };
    let end = std::time::Instant::now() + LONG;
    loop {
        lab.client_turn(Duration::from_millis(1));
        if reaped(lab) {
            break;
        }
        assert!(std::time::Instant::now() < end, "the client reaps a stream");
        let range = lab.pump(Stage::new());
        assert!(
            lab.events[range]
                .iter()
                .all(|e| e.ev.kind != MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE),
            "no STREAMS_AVAILABLE before the client has reaped a stream"
        );
    }
    lab.client_turn(Duration::from_millis(5));
    let range = lab.pump(Stage::new());
    let here: Vec<Event> = lab.events[range]
        .iter()
        .filter(|e| e.ev.kind == MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE && Key::of(&e.ev) == key)
        .map(|e| e.ev)
        .collect();
    assert_eq!(
        here.len(),
        1,
        "STREAMS_AVAILABLE for the connection in the pump that processes the client's MAX_STREAMS"
    );
    assert_eq!(here[0].a, dir, "for the armed direction");
    here[0].b
}

/// Stream-count credit, unidirectional.
#[test]
fn uni_stream_count_credit_against_a_client_advertising_2_uni_streams() {
    stream_count_credit(false);
}

/// Stream-count credit, bidirectional.
#[test]
fn bidi_stream_count_credit_against_a_client_advertising_1_bidi_stream() {
    stream_count_credit(true);
}
