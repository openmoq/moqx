// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Stats test (a scripted 100 MB transfer's `quicBytesWritten` equals the sum of
//! `ConnStats::sent_bytes` exactly), its Rust half: after the transfer, the worker's counter block,
//! whose harvest sums C++ adds into `quicBytesWritten` and the other STATS_QUIC_* sums, holds the
//! sum of the connections' final `ConnStats` exactly. The worker runs against mvfstr client
//! drivers over loopback UDP; each connection's final `ConnStats` is the snapshot the worker writes
//! at `CONN_DRAINED` (the copy C++ keeps). The C++ half is
//! `MvfstrStatsCollectorTest.HundredMegabyteTransferWritesEverySentByte`.
//!
//! It covers how the worker calls `stats.rs` (each connection's refreshes up to its drain,
//! `fill_counters` at the end of each pump, packets sent from `EndpointStats`), which the unit
//! tests in `stats.rs` do not.

mod support;

use std::time::Duration;

use moqx_mvfstr::ffi::*;
use support::client::Cmd;
use support::lab::Lab;
use support::lab::server_uni;
use support::ops::Part;
use support::ops::Stage;
use support::ops::pattern;

/// Payload bytes of the transfer, over [`CONNECTIONS`] connections.
const TRANSFER: u64 = 100_000_000;
const CONNECTIONS: usize = 4;
/// Payload bytes per write; each write also carries a 5-byte inline header, as a MoQ object does.
const OBJECT: usize = 1_000_000;
const HEADER: [u8; 5] = [0x04, 0x00, 0x01, 0x02, 0x03];
/// Bound on the transfer and on the drain; passing runs take a small part of it.
const LONG: Duration = Duration::from_secs(180);

#[test]
fn a_scripted_100_mb_transfer_leaves_the_sum_of_the_connections_conn_stats_in_the_counter_block() {
    let mut lab = Lab::new();
    lab.connect(CONNECTIONS);
    let id = server_uni(0);
    let objects = TRANSFER / CONNECTIONS as u64 / OBJECT as u64;
    let stream_len = objects * (HEADER.len() + OBJECT) as u64;

    // Each connection gets 25 MB on one unidirectional stream: 25 writes of one shared 1 MB
    // payload, the last with FIN and a byte callback.
    let mut stage = Stage::new();
    let (payload, _) = stage.payload(pattern(0, OBJECT));
    let keys: Vec<_> = lab.clients.iter().map(|c| c.key).collect();
    for &key in &keys {
        stage.open(key, id, false);
        for object in 0..objects {
            let last = object + 1 == objects;
            stage.write(
                key,
                id,
                &[Part::Inline(&HEADER), Part::Payload(payload)],
                last,
                last,
            );
        }
    }
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| {
            keys.iter().enumerate().all(|(i, &key)| {
                let delivered = lab.clients[i]
                    .state
                    .borrow()
                    .streams
                    .get(&id)
                    .is_some_and(|s| s.fin && s.received.len() as u64 == stream_len);
                delivered
                    && lab
                        .stream_events(key, id, MOQX_MVFSTR_EVENT_BYTES_ACKED)
                        .iter()
                        .any(|e| e.ev.a == stream_len)
            })
        }),
        "every connection's {stream_len} bytes and FIN are delivered and acknowledged"
    );

    for client in &lab.clients {
        client.command(Cmd::Close { code: 0 });
    }
    assert!(
        lab.run_until(LONG, |lab| keys.iter().all(|&key| !lab
            .conn_events(key, MOQX_MVFSTR_EVENT_CONN_DRAINED)
            .is_empty())),
        "every connection closes and drains"
    );

    let finals: Vec<ConnShared> = (0..CONNECTIONS).map(|i| lab.shared(i)).collect();
    let sum = |field: fn(&ConnShared) -> u64| finals.iter().map(field).sum::<u64>();
    let counters = lab.counters();
    assert!(
        sum(|s| s.bytes_sent) > TRANSFER,
        "the connections sent the payload and its packet overhead: {}",
        sum(|s| s.bytes_sent)
    );
    assert_eq!(
        counters.bytes_sent,
        sum(|s| s.bytes_sent),
        "bytes sent: the sum of the connections' final ConnStats::sent_bytes"
    );
    assert_eq!(
        counters.bytes_received,
        sum(|s| s.bytes_received),
        "bytes received: the sum of ConnStats::recv_bytes"
    );
    assert_eq!(
        counters.packets_sent,
        sum(|s| s.packets_sent),
        "packets sent: EndpointStats::sent_packets, the sum of ConnStats::sent_packets"
    );
    assert_eq!(
        counters.packets_received,
        sum(|s| s.packets_received),
        "packets received: the sum of ConnStats::recv_packets"
    );
    assert_eq!(
        counters.packets_lost,
        sum(|s| s.packets_lost),
        "packets lost: the sum of ConnStats::lost_packets"
    );
}
