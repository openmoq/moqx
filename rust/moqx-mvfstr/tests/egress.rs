// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Egress tests: payload owners, byte events, cancellation and stream credit, with the worker
//! against mvfstr client drivers over loopback UDP.

mod support;

use std::collections::HashMap;
use std::collections::HashSet;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use moqx_mvfstr::ffi::*;
use mvfstr_proto::Dir;
use support::client::ClientState;
use support::client::Cmd;
use support::lab::Lab;
use support::lab::LabOptions;
use support::lab::client_transport;
use support::lab::server_uni;
use support::ops::Key;
use support::ops::Part;
use support::ops::Stage;
use support::ops::pattern;
use support::ops::releases_of;

/// Bound on any wait for traffic over loopback; passing runs take a small part of it.
const LONG: Duration = Duration::from_secs(30);

/// The BYTES_ACKED values of `stream` on `key`, in order.
fn acked(lab: &Lab, key: Key, stream: u64) -> Vec<u64> {
    lab.stream_events(key, stream, MOQX_MVFSTR_EVENT_BYTES_ACKED)
        .iter()
        .map(|e| e.ev.a)
        .collect()
}

/// Pumps `n` times, `gap` apart, without a client turn: nothing the client would send in reply
/// can reach the worker.
fn pumps_without_client(lab: &mut Lab, n: usize, gap: Duration) {
    for _ in 0..n {
        thread::sleep(gap);
        lab.pump(Stage::new());
    }
}

/// One payload written to 1,000 streams on 100 connections creates exactly 1 owner, released after
/// the last ACK and not before.
#[test]
fn one_payload_on_1000_streams_of_100_connections_is_one_owner_released_after_the_last_ack() {
    let mut lab = Lab::new();
    lab.connect(100);
    let header = [0x10, 0x01, 0x02, 0x03, 0x04];
    let payload = pattern(0, 1_000);
    let mut stage = Stage::new();
    let (index, owner) = stage.payload(payload.clone());
    let mut streams = Vec::new();
    for client in &lab.clients {
        for i in 0..10 {
            let id = server_uni(i);
            stage.open(client.key, id, false);
            stage.write(
                client.key,
                id,
                &[Part::Inline(&header), Part::Payload(index)],
                true,
                true,
            );
            streams.push((client.key, id));
        }
    }
    let before = lab.counters();
    lab.pump(stage);
    let after = lab.counters();
    assert_eq!(
        after.write_ops - before.write_ops,
        1_000,
        "1,000 WRITE ops staged"
    );
    assert_eq!(
        after.payloads - before.payloads,
        1,
        "the one payload referenced by 1,000 writes is adopted once"
    );
    assert!(
        releases_of(owner).is_empty(),
        "the owner is not released in the pump that stages it"
    );

    // A data+FIN write of 5 + 1,000 bytes from offset 0: callback offset 1,004 + 1 for the FIN.
    let expected = (header.len() + payload.len()) as u64;
    let tracked: HashSet<(Key, u64)> = streams.iter().copied().collect();
    let mut done: HashSet<(Key, u64)> = HashSet::new();
    let end = Instant::now() + LONG;
    while done.len() < streams.len() {
        assert!(
            Instant::now() < end,
            "only {} of 1,000 streams reported BYTES_ACKED",
            done.len()
        );
        lab.client_turn(Duration::from_millis(1));
        let range = lab.pump(Stage::new());
        for e in &lab.events[range] {
            if e.ev.kind == MOQX_MVFSTR_EVENT_BYTES_ACKED {
                let id = (Key::of(&e.ev), e.ev.stream);
                assert!(
                    tracked.contains(&id),
                    "BYTES_ACKED for {id:?}, which no tracked write staged"
                );
                assert_eq!(e.ev.a, expected, "BYTES_ACKED of the one tracked write");
                done.insert(id);
            }
        }
        if done.len() < streams.len() {
            assert!(
                releases_of(owner).is_empty(),
                "the owner was released at pump {} while {} of 1,000 streams were unacknowledged",
                lab.pumps,
                streams.len() - done.len()
            );
        }
    }
    assert!(
        lab.run_until(LONG, |_| !releases_of(owner).is_empty()),
        "the owner is released once every stream is acknowledged"
    );
    lab.run_for(Duration::from_millis(100));
    assert_eq!(
        releases_of(owner),
        vec![thread::current().id()],
        "exactly one iobuf_release for the one owner, on the owner thread"
    );
    let mut wire = header.to_vec();
    wire.extend_from_slice(&payload);
    for client in &lab.clients {
        let state = client.state.borrow();
        for i in 0..10 {
            let stream = &state.streams[&server_uni(i)];
            assert!(
                stream.fin,
                "the client has the FIN of stream {}",
                server_uni(i)
            );
            assert_eq!(
                stream.received,
                wire,
                "stream {} carries header and payload",
                server_uni(i)
            );
        }
    }
}

/// `BYTES_ACKED.satisfied_through` is non-decreasing per stream.
#[test]
fn bytes_acked_is_non_decreasing_per_stream() {
    let mut lab = Lab::new();
    lab.connect(1);
    let key = lab.clients[0].key;
    let id = server_uni(0);
    // Five 2,000-byte tracked writes, one per pump with a client turn between, so ACKs arrive
    // while later writes are outstanding; then a tracked FIN-only write.
    for w in 0..5u64 {
        let mut stage = Stage::new();
        if w == 0 {
            stage.open(key, id, false);
        }
        stage.write(
            key,
            id,
            &[Part::Inline(&pattern(w * 2_000, 2_000))],
            false,
            true,
        );
        lab.pump(stage);
        lab.client_turn(Duration::from_millis(1));
    }
    let mut stage = Stage::new();
    stage.write(key, id, &[], true, true);
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| acked(lab, key, id).last() == Some(&10_000)),
        "the FIN-only write is reported at the final size, 10,000"
    );
    let values = acked(&lab, key, id);
    let allowed = [1_999, 3_999, 5_999, 7_999, 9_999, 10_000];
    for v in &values {
        assert!(
            allowed.contains(v),
            "{v} is the callback offset of one of the writes: {values:?}"
        );
    }
    assert!(
        values.windows(2).all(|w| w[0] <= w[1]),
        "BYTES_ACKED values are non-decreasing: {values:?}"
    );
    let mut per_pump: HashMap<u64, usize> = HashMap::new();
    for e in lab.stream_events(key, id, MOQX_MVFSTR_EVENT_BYTES_ACKED) {
        *per_pump.entry(e.pump).or_default() += 1;
    }
    assert!(
        per_pump.values().all(|n| *n == 1),
        "at most one BYTES_ACKED per stream per pump: {per_pump:?}"
    );
}

/// A data+FIN write is reported only after the FIN is acknowledged.
#[test]
fn a_data_and_fin_write_is_reported_only_after_its_fin_is_acknowledged() {
    let mut lab = Lab::new();
    lab.connect(1);
    let key = lab.clients[0].key;
    let id = server_uni(0);
    let mut stage = Stage::new();
    stage.open(key, id, false);
    stage.write(key, id, &[Part::Inline(&pattern(0, 300))], true, true);
    let range = lab.pump(stage);
    assert!(
        lab.events[range]
            .iter()
            .all(|e| e.ev.kind != MOQX_MVFSTR_EVENT_BYTES_ACKED),
        "nothing is acknowledged in the pump that stages the write"
    );
    pumps_without_client(&mut lab, 5, Duration::from_millis(5));
    assert!(
        acked(&lab, key, id).is_empty(),
        "no BYTES_ACKED while the client has not run, so has acknowledged nothing"
    );
    assert!(
        lab.run_until(LONG, |lab| !acked(lab, key, id).is_empty()),
        "BYTES_ACKED once the client acknowledges"
    );
    assert_eq!(
        acked(&lab, key, id),
        vec![300],
        "one event, at the FIN's offset 300 (299 + 1), not the data's 299"
    );
    assert!(
        lab.clients[0].state.borrow().streams[&id].fin,
        "the client has the FIN"
    );
}

/// A FIN-only write is reported only after the FIN is acknowledged, and earlier data progress
/// followed by FIN progress gives two events in order.
#[test]
fn data_progress_then_a_fin_only_write_give_two_events_in_order_the_second_after_the_fin_ack() {
    let mut lab = Lab::new();
    lab.connect(1);
    let key = lab.clients[0].key;
    let id = server_uni(0);
    let mut stage = Stage::new();
    stage.open(key, id, false);
    stage.write(key, id, &[Part::Inline(&pattern(0, 100))], false, true);
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| acked(lab, key, id) == vec![99]),
        "the 100-byte data write is reported at 99"
    );
    let data_pump = lab.stream_events(key, id, MOQX_MVFSTR_EVENT_BYTES_ACKED)[0].pump;
    let mut stage = Stage::new();
    stage.write(key, id, &[], true, true);
    let range = lab.pump(stage);
    assert!(
        lab.events[range]
            .iter()
            .all(|e| e.ev.kind != MOQX_MVFSTR_EVENT_BYTES_ACKED),
        "the FIN-only write is not reported in its staging pump, though every data byte is acked"
    );
    pumps_without_client(&mut lab, 5, Duration::from_millis(5));
    assert_eq!(
        acked(&lab, key, id),
        vec![99],
        "no FIN event while the client has not run"
    );
    assert!(
        lab.run_until(LONG, |lab| acked(lab, key, id).len() == 2),
        "the FIN-only write is reported once the client acknowledges the FIN"
    );
    let events = lab.stream_events(key, id, MOQX_MVFSTR_EVENT_BYTES_ACKED);
    assert_eq!(
        acked(&lab, key, id),
        vec![99, 100],
        "two events, data then FIN"
    );
    assert!(events[1].pump > data_pump, "in order, in separate pumps");
    assert!(
        lab.clients[0].state.borrow().streams[&id].fin,
        "the client has the FIN"
    );
}

/// Bidi send completion is reported while the peer keeps its send half open.
#[test]
fn bidi_send_completion_is_reported_while_the_peer_keeps_its_send_half_open() {
    let mut lab = Lab::new();
    lab.connect(1);
    let key = lab.clients[0].key;
    lab.clients[0].command(Cmd::Open {
        dir: Dir::Bi,
        len: 50,
        fin: false,
    });
    let id = 0;
    assert!(
        lab.run_until(LONG, |lab| lab
            .ingress
            .get(&(key, id))
            .is_some_and(|i| i.len == 50)),
        "the worker receives the client's 50 bytes on bidi stream 0"
    );
    let mut stage = Stage::new();
    stage.write(key, id, &[Part::Inline(&pattern(0, 500))], true, true);
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| acked(lab, key, id) == vec![500]),
        "the worker's data+FIN write on the bidi stream is reported at 500"
    );
    let state = lab.clients[0].state.borrow();
    assert!(state.streams[&id].fin, "the client has the worker's FIN");
    assert!(
        !state.streams[&id].finished,
        "the client's send half is still open"
    );
    assert!(
        !lab.ingress[&(key, id)].fin,
        "the worker has seen no FIN from the client"
    );
    assert!(
        lab.stream_events(key, id, MOQX_MVFSTR_EVENT_STREAM_CLOSED)
            .is_empty(),
        "the stream is not closed: the client's half is open"
    );
}

/// A write staged in the same pump as a peer STOP_SENDING gives `WRITE_CANCELED` and no
/// `BYTES_ACKED`.
#[test]
fn a_write_staged_in_the_pump_of_a_peer_stop_sending_is_canceled_and_never_acknowledged() {
    let mut lab = Lab::new();
    lab.connect(1);
    let key = lab.clients[0].key;
    let id = server_uni(0);
    let mut stage = Stage::new();
    stage.open(key, id, false);
    stage.write(key, id, &[Part::Inline(&pattern(0, 100))], false, true);
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| acked(lab, key, id) == vec![99]
            && lab.clients[0]
                .state
                .borrow()
                .streams
                .get(&id)
                .is_some_and(|s| s.received.len() == 100)),
        "the first write is delivered and reported"
    );
    // The client's STOP_SENDING leaves in client turns only, so it waits in the worker's socket.
    lab.clients[0].command(Cmd::StopSending { id, code: 7 });
    for _ in 0..3 {
        lab.client_turn(Duration::from_millis(2));
    }
    assert!(
        lab.clients[0].state.borrow().stop_sent.contains(&id),
        "the client sent it"
    );
    let mut stage = Stage::new();
    stage.write(key, id, &[Part::Inline(&pattern(100, 200))], true, true);
    let range = lab.pump(stage);
    let pump = lab.pumps;
    let here: Vec<Event> = lab.events[range].iter().map(|e| e.ev).collect();
    assert!(
        here.iter()
            .any(|e| e.kind == MOQX_MVFSTR_EVENT_STREAM_STOPPED && e.stream == id && e.a == 7),
        "the STOP_SENDING (code 7) is processed in the pump that stages the write: {here:?}"
    );
    let canceled: Vec<Event> = here
        .iter()
        .filter(|e| e.kind == MOQX_MVFSTR_EVENT_WRITE_CANCELED && e.stream == id)
        .copied()
        .collect();
    assert_eq!(
        canceled.len(),
        1,
        "one WRITE_CANCELED in pump {pump}: {here:?}"
    );
    assert!(
        (100..=300).contains(&canceled[0].a),
        "WRITE_CANCELED covers the new write (offsets 100..=300) and not the acknowledged one \
         (99): a = {}",
        canceled[0].a
    );
    lab.run_for(Duration::from_millis(300));
    assert_eq!(
        acked(&lab, key, id),
        vec![99],
        "no BYTES_ACKED for the canceled write"
    );
}

/// Takes the `BYTES_ACKED` events of `range` into `highest` (by stream, the latest offset), then
/// checks each of `owners` released since the last call: by the pump that released it, every
/// stream has reported its segment acknowledged (through `ends`, the segment's last byte).
fn observe_releases(
    lab: &Lab,
    range: std::ops::Range<usize>,
    streams: &[(Key, u64)],
    owners: &[u64],
    ends: &[u64],
    highest: &mut HashMap<(Key, u64), u64>,
    released_at: &mut [Option<u64>],
) {
    for e in &lab.events[range] {
        if e.ev.kind == MOQX_MVFSTR_EVENT_BYTES_ACKED {
            assert!(
                ends.contains(&e.ev.a),
                "BYTES_ACKED at a write's callback offset"
            );
            highest.insert((Key::of(&e.ev), e.ev.stream), e.ev.a);
        }
    }
    for (s, owner) in owners.iter().enumerate() {
        if released_at[s].is_some() || releases_of(*owner).is_empty() {
            continue;
        }
        released_at[s] = Some(lab.pumps);
        for stream in streams {
            assert!(
                highest.get(stream).is_some_and(|h| *h >= ends[s]),
                "segment {s}'s owner was released at pump {} before stream {stream:?} reported \
                 its bytes (through {}) acknowledged",
                lab.pumps,
                ends[s]
            );
        }
    }
}

/// A 3-write object (the 26,516-byte first object split as MoQ splits it) gives 3 ops and 1 owner
/// per unique segment.
#[test]
fn a_three_write_object_gives_three_ops_per_subscriber_and_one_owner_per_unique_segment() {
    let mut lab = Lab::new();
    lab.connect(2);
    let header: Vec<u8> = (0..14).map(|i| 0xa0 + i).collect();
    let sizes = [8_000usize, 10_000, 8_516];
    let streams: Vec<(Key, u64)> = lab
        .clients
        .iter()
        .flat_map(|c| [(c.key, server_uni(0)), (c.key, server_uni(1))])
        .collect();
    let before = lab.counters();
    let mut owners = Vec::new();
    let mut ends = Vec::new();
    let mut highest: HashMap<(Key, u64), u64> = HashMap::new();
    let mut released_at: Vec<Option<u64>> = vec![None; 3];
    let mut offset = header.len() as u64;
    let mut object = Vec::new();
    for (w, size) in sizes.iter().enumerate() {
        let segment = pattern(offset, *size);
        object.extend_from_slice(&segment);
        let mut stage = Stage::new();
        let (index, owner) = stage.payload(segment);
        for &(key, id) in &streams {
            if w == 0 {
                stage.open(key, id, false);
                stage.write(
                    key,
                    id,
                    &[Part::Inline(&header), Part::Payload(index)],
                    false,
                    true,
                );
            } else {
                stage.write(key, id, &[Part::Payload(index)], false, true);
            }
        }
        let range = lab.pump(stage);
        offset += *size as u64;
        owners.push(owner);
        ends.push(offset - 1);
        // ACKs that reach the worker between the three staging pumps are reported in those pumps,
        // and an owner released there is checked there.
        observe_releases(
            &lab,
            range,
            &streams,
            &owners,
            &ends,
            &mut highest,
            &mut released_at,
        );
        lab.client_turn(Duration::from_millis(1));
    }
    let after = lab.counters();
    assert_eq!(
        after.write_ops - before.write_ops,
        12,
        "3 WRITE ops per subscriber stream, 4 streams"
    );
    assert_eq!(
        after.payloads - before.payloads,
        3,
        "1 owner per unique segment"
    );
    assert_eq!(ends, vec![8_013, 18_013, 26_529]);

    let end = Instant::now() + LONG;
    while !(released_at.iter().all(Option::is_some)
        && streams.iter().all(|s| highest.get(s) == Some(&26_529)))
    {
        assert!(Instant::now() < end, "owners released: {released_at:?}");
        lab.client_turn(Duration::from_millis(1));
        let range = lab.pump(Stage::new());
        observe_releases(
            &lab,
            range,
            &streams,
            &owners,
            &ends,
            &mut highest,
            &mut released_at,
        );
    }
    lab.run_for(Duration::from_millis(100));
    for owner in &owners {
        assert_eq!(
            releases_of(*owner),
            vec![thread::current().id()],
            "each segment's owner is released once, on the owner thread"
        );
    }
    let mut wire = header.clone();
    wire.extend_from_slice(&object);
    for client in &lab.clients {
        let state = client.state.borrow();
        for i in 0..2 {
            assert_eq!(
                state.streams[&server_uni(i)].received,
                wire,
                "the object arrives whole"
            );
        }
    }
}

/// A lab whose client grants 1,000 bytes of credit per unidirectional stream and holds what it
/// receives; the worker's stream 3 has spent all of it and the client acknowledged it all.
fn exhausted_stream() -> (Lab, Key, u64) {
    let mut lab = Lab::with(LabOptions {
        client: client_transport()
            .max_stream_data_uni(1_000)
            .build()
            .expect("client transport"),
        ..LabOptions::default()
    });
    lab.connect_one(ClientState {
        hold: true,
        ..ClientState::default()
    });
    let key = lab.clients[0].key;
    let id = server_uni(0);
    let mut stage = Stage::new();
    stage.open(key, id, false);
    stage.write(key, id, &[Part::Inline(&pattern(0, 1_000))], false, true);
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| acked(lab, key, id) == vec![999]),
        "the 1,000 bytes of credit are spent and acknowledged"
    );
    (lab, key, id)
}

/// Lets the held client read everything, which returns credit to the worker.
fn release_hold(lab: &Lab) {
    lab.clients[0].state.borrow_mut().hold = false;
    lab.clients[0]
        .handle
        .wake()
        .expect("the client driver runs");
}

/// With mvfstr's absolute stream send credit, a stream blocked at exhaustion gets `STREAM_CREDIT`
/// with the new absolute limit.
#[test]
fn a_stream_blocked_at_exhaustion_gets_stream_credit_with_the_new_absolute_limit() {
    let (mut lab, key, id) = exhausted_stream();
    let mut stage = Stage::new();
    stage.arm_credit(key, id, 1_000);
    lab.pump(stage);
    lab.run_for(Duration::from_millis(100));
    assert!(
        lab.stream_events(key, id, MOQX_MVFSTR_EVENT_STREAM_CREDIT)
            .is_empty(),
        "no STREAM_CREDIT while the client holds its credit"
    );
    release_hold(&lab);
    assert!(
        lab.run_until(LONG, |lab| !lab
            .stream_events(key, id, MOQX_MVFSTR_EVENT_STREAM_CREDIT)
            .is_empty()),
        "STREAM_CREDIT once the client's MAX_STREAM_DATA arrives"
    );
    lab.run_for(Duration::from_millis(50));
    let credit = lab.stream_events(key, id, MOQX_MVFSTR_EVENT_STREAM_CREDIT);
    assert_eq!(credit.len(), 1, "one STREAM_CREDIT per arm");
    assert_eq!(
        credit[0].ev.a, 2_000,
        "the new absolute limit: 1,000 consumed + the 1,000-byte window"
    );
}

/// An `ARM_CREDIT` whose value is below a limit the peer already raised (MAX_STREAM_DATA applied in
/// an earlier turn, no later frame) gets `STREAM_CREDIT` in the same pump.
#[test]
fn an_arm_credit_below_a_limit_already_raised_gets_stream_credit_in_the_same_pump() {
    let (mut lab, key, id) = exhausted_stream();
    release_hold(&lab);
    // The client's MAX_STREAM_DATA (limit 2,000) reaches the worker in these steps.
    lab.run_for(Duration::from_millis(100));
    assert_eq!(
        lab.clients[0].state.borrow().streams[&id].received.len(),
        1_000,
        "the client consumed the 1,000 bytes"
    );
    // Drain anything still in flight, with no client turn, so no frame arrives with the arm.
    pumps_without_client(&mut lab, 2, Duration::from_millis(2));
    assert!(
        lab.stream_events(key, id, MOQX_MVFSTR_EVENT_STREAM_CREDIT)
            .is_empty(),
        "no STREAM_CREDIT before an arm"
    );
    let mut stage = Stage::new();
    stage.arm_credit(key, id, 1_000);
    let range = lab.pump(stage);
    let credit: Vec<Event> = lab.events[range]
        .iter()
        .filter(|e| e.ev.kind == MOQX_MVFSTR_EVENT_STREAM_CREDIT && e.ev.stream == id)
        .map(|e| e.ev)
        .collect();
    assert_eq!(
        credit.len(),
        1,
        "STREAM_CREDIT in the pump that applies the arm at a stale value"
    );
    assert_eq!(
        credit[0].a, 2_000,
        "with the absolute limit the peer raised"
    );
}
