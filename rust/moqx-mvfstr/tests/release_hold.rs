// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Release hold tests of the worker: a non-zero `release_hold_us` reaches mvfstr's
//! `EndpointDriverBuilder::release_hold` and 0 leaves it unset, and a hold past 1 s fails the
//! start; with the hold on, kernel release and several paced connections due together, the worker's
//! `sendmmsg` calls carry more than one message each on average (a wall-clock test, which a plain
//! `cargo test` leaves out), and exactly one with it off; and
//! the waiting queue's peaks in the counter block start a new span at `reset_waiting_peaks`, the
//! hook the stats collector calls at each window.
//!
//! The builder keeps its hold to itself, so the tests read the hold from what mvfstr does with it,
//! through the counter block. The lab drives kernel release on loopback: `txtime: on` turns it on
//! without the fq check, and the kernel takes SO_TXTIME on loopback whatever its qdisc
//! (`tests/send_path.rs`).

mod support;

use std::net::UdpSocket;
use std::time::Duration;

use moqx_mvfstr::ffi::Counters;
use moqx_mvfstr::settings::Settings;
use moqx_mvfstr::settings::Txtime;
use moqx_mvfstr::worker::Error;
use moqx_mvfstr::worker::HostParts;
use moqx_mvfstr::worker::Placement;
use moqx_mvfstr::worker::Worker;
use mvfstr_driver::HostTimers;
use support::lab::Lab;
use support::lab::LabOptions;
use support::lab::base_settings;
use support::lab::server_uni;
use support::loop_host::LoopHost;
use support::loop_host::WHEEL_TICK;
use support::ops::Part;
use support::ops::Stage;
use support::ops::record_release;

const LONG: Duration = Duration::from_secs(30);

/// A loopback lab with kernel release on (`txtime: on`) and `settings` otherwise.
fn release_lab(settings: Settings) -> Lab {
    let lab = Lab::with(LabOptions {
        settings: Settings {
            txtime: Txtime::On,
            ..settings
        },
        ..LabOptions::default()
    });
    assert_eq!(lab.counters().txtime_enabled, 1, "kernel release is on");
    lab
}

/// Writes `bytes` with FIN on server uni stream 0 of every client in one pump, and steps until
/// every client has all of them.
fn send_to_every_client(lab: &mut Lab, bytes: usize) {
    let mut stage = Stage::new();
    for client in &lab.clients {
        let (payload, _) = stage.payload(vec![0x5a; bytes]);
        stage.open(client.key, server_uni(0), false);
        stage.write(
            client.key,
            server_uni(0),
            &[Part::Payload(payload)],
            true,
            false,
        );
    }
    lab.pump(stage);
    let delivered = lab.run_until(LONG, |lab| {
        lab.clients.iter().all(|client| {
            client
                .state
                .borrow()
                .streams
                .get(&server_uni(0))
                .is_some_and(|s| s.fin && s.received_len == bytes as u64)
        })
    });
    assert!(delivered, "every client receives its {bytes} bytes");
}

/// The block's release hold counters, in `EndpointStats` order.
fn hold_counters(c: &Counters) -> [u64; 6] {
    [
        c.hold_flushes_age,
        c.hold_flushes_stamp,
        c.hold_stop_flushes,
        c.hold_late,
        c.hold_blocked,
        c.hold_carried_flushes,
    ]
}

/// The block's waiting peaks: bytes, datagrams and the longest wait in microseconds.
fn waiting_peaks(c: &Counters) -> (u64, u64, u64) {
    (
        c.waiting_peak_bytes,
        c.waiting_peak_datagrams,
        c.waiting_longest_us,
    )
}

/// A non-zero `release_hold_us` reaches the endpoint builder, and 0 leaves the builder's hold
/// unset. Without GSO an attempt builds one datagram, so an attempt with more to send stops on a
/// full batch; on a server socket with kernel release mvfstr flushes after such an attempt either
/// way, but only a set hold counts the flush in `hold_stop_flushes`, so a 4-datagram transfer
/// counts some with a 50 us hold. At 0 every hold counter stays 0, as it does when the builder's
/// hold is unset (a hold set to zero would count those flushes too).
#[test]
fn a_nonzero_release_hold_reaches_the_builder_and_zero_leaves_it_unset() {
    for (us, set) in [(50, true), (0, false)] {
        let mut lab = release_lab(Settings {
            release_hold_us: us,
            ..base_settings()
        });
        lab.connect(1);
        send_to_every_client(&mut lab, 4 * 1_400);
        let c = lab.counters();
        if set {
            assert!(
                c.hold_stop_flushes > 0,
                "a {us} us hold counts the flushes after full-batch attempts: {:?}",
                hold_counters(&c)
            );
        } else {
            assert_eq!(
                hold_counters(&c),
                [0; 6],
                "a 0 hold leaves the builder's hold unset"
            );
        }
    }
}

/// A `release_hold_us` past 1 s fails the worker's start with a settings error, as a build horizon
/// past 1 s does.
#[test]
fn a_release_hold_past_1_s_fails_the_worker_start() {
    let host = LoopHost::new();
    let (_worker, context) = host.worker();
    for (us, starts) in [(1_000_000, true), (1_000_001, false)] {
        let socket = UdpSocket::bind("127.0.0.1:0").expect("the worker's socket binds");
        let started = Worker::spawn(
            &context,
            HostParts {
                io: host.io(),
                timers: HostTimers::new(WHEEL_TICK, None),
                budget: None,
                iobuf_release: Some(record_release),
            },
            &Settings {
                release_hold_us: us,
                ..base_settings()
            },
            socket,
            Placement {
                index: 0,
                workers: 1,
                steering: None,
            },
        );
        match (starts, started) {
            (true, Ok(worker)) => drop(worker),
            (false, Err(Error::Settings(_))) => {}
            (_, Ok(_)) => panic!("a {us} us release hold starts the worker"),
            (_, Err(error)) => panic!("a {us} us release hold fails the start: {error}"),
        }
    }
    host.close();
}

/// Connections the batching test sends to at once.
const CONNECTIONS: usize = 8;
/// What each of them gets: one datagram.
const OBJECT: usize = 1_000;

/// The growth of `sendmmsg_calls`, `sendmmsg_messages` and `multi_connection_calls` while every
/// one of [`CONNECTIONS`] paced connections on a worker with kernel release, GSO and a
/// `release_hold_us` hold gets a one-datagram object, all written in one pump. The handshakes'
/// last packets and delayed ACKs (`max_ack_delay` 25 ms) go out before the window.
fn batching_window(release_hold_us: u32) -> (u64, u64, u64) {
    let mut lab = release_lab(Settings {
        pacing: true,
        gso: true,
        release_hold_us,
        ..base_settings()
    });
    lab.connect(CONNECTIONS);
    lab.run_for(Duration::from_millis(100));
    let before = lab.counters();
    send_to_every_client(&mut lab, OBJECT);
    let after = lab.counters();
    (
        after.sendmmsg_calls - before.sendmmsg_calls,
        after.sendmmsg_messages - before.sendmmsg_messages,
        after.multi_connection_calls - before.multi_connection_calls,
    )
}

/// With a release hold, kernel release and several paced connections due together, the runs the
/// connections build in one transmit phase wait on the socket for one flush, so the worker's
/// `sendmmsg` calls carry more than one message each on average, some of them the runs of more than
/// one connection. The connections must reach the socket within one real 1,000 us hold, which a
/// preempted thread can miss, so this test is ignored in a plain `cargo test`: the
/// `mvfstr_cargo_timing_test` ctest runs it, under the ctest label `mvfstr_timing`, which a
/// run on a shared machine leaves out.
#[test]
#[ignore = "wall-clock: the mvfstr_cargo_timing_test ctest (label mvfstr_timing) runs it"]
fn a_release_hold_batches_paced_connections_due_together() {
    let (calls, messages, multi) = batching_window(1_000);
    assert!(
        calls > 0 && messages > calls,
        "with a 1,000 us hold, sendmmsg_messages / sendmmsg_calls = {messages} / {calls} is above 1"
    );
    assert!(
        multi > 0,
        "with a 1,000 us hold, some calls carry more than one connection ({multi})"
    );
}

/// Without a release hold every attempt is flushed on its own: exactly one message per call, at
/// least one call per connection, none carrying two connections.
#[test]
fn no_release_hold_sends_one_message_per_call() {
    let (calls, messages, multi) = batching_window(0);
    assert_eq!(
        messages, calls,
        "without a hold, sendmmsg_messages / sendmmsg_calls = {messages} / {calls} is exactly 1"
    );
    assert!(
        calls >= CONNECTIONS as u64,
        "without a hold, each connection's object goes in its own call ({calls} calls)"
    );
    assert_eq!(multi, 0, "without a hold, no call carries two connections");
}

/// Connections opened together: more than the 8 handshakes mvfstr admits per turn, so the rest of
/// their Initials wait for a later turn.
const BURST: usize = 24;

/// The waiting queue's peaks reach the counter block: a burst of Initials leaves non-zero peaks,
/// each waiting datagram charged at least 1,200 bytes. `reset_waiting_peaks` zeroes the block's
/// peaks at once, before any pump, and nothing else in the block; they stay 0 while nothing waits,
/// and the next burst raises them again.
#[test]
fn reset_waiting_peaks_zeroes_the_blocks_peaks_at_once_and_a_later_burst_raises_them_again() {
    let mut lab = Lab::new();
    let _first = lab.connect_together(BURST);
    let (bytes, datagrams, longest) = waiting_peaks(&lab.counters());
    assert!(
        datagrams > 0 && longest > 0,
        "{BURST} Initials at once leave some waiting: peaks {:?}",
        waiting_peaks(&lab.counters())
    );
    assert!(
        bytes >= 1_200 * datagrams,
        "each waiting datagram is charged at least 1,200 bytes: {bytes} bytes for {datagrams}"
    );

    let before = lab.counters();
    lab.worker.reset_waiting_peaks();
    let after = lab.counters();
    assert_eq!(
        waiting_peaks(&after),
        (0, 0, 0),
        "the block's peaks are zeroed at once"
    );
    assert_eq!(
        (after.sendmmsg_calls, after.pumps, after.packets_sent),
        (before.sendmmsg_calls, before.pumps, before.packets_sent),
        "the reset leaves the other counters alone"
    );

    lab.run_for(Duration::from_millis(20));
    assert_eq!(
        waiting_peaks(&lab.counters()),
        (0, 0, 0),
        "nothing has waited since the reset"
    );

    let _second = lab.connect_together(BURST);
    let (_, datagrams, longest) = waiting_peaks(&lab.counters());
    assert!(
        datagrams > 0 && longest > 0,
        "the next burst raises the peaks again: {:?}",
        waiting_peaks(&lab.counters())
    );
}
