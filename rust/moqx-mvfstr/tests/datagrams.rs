// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Datagram tests: datagrams both ways through the worker, the send queue of 500 that drops the
//! oldest, and the smallest DATAGRAM room in the counter block, with the worker against mvfstr
//! client drivers over loopback UDP.

mod support;

use std::thread;
use std::time::Duration;

use moqx_mvfstr::ffi::*;
use support::client::Cmd;
use support::lab::Lab;
use support::lab::LabOptions;
use support::lab::base_settings;
use support::lab::client_transport;
use support::ops::Part;
use support::ops::Stage;
use support::ops::pattern;
use support::ops::releases_of;

const LONG: Duration = Duration::from_secs(30);

/// A lab whose clients take DATAGRAM frames, with `ignore_path_mtu` as given.
fn datagram_lab(ignore_path_mtu: bool) -> Lab {
    let mut settings = base_settings();
    settings.ignore_path_mtu = ignore_path_mtu;
    Lab::with(LabOptions {
        settings,
        client: client_transport()
            .max_datagram_frame_size(65_535)
            .build()
            .expect("client transport"),
        relay: false,
    })
}

/// The transport config takes DATAGRAM frames up to mvfst's 65,535 bytes, queues 500 to send
/// (dropping the oldest) and 1,024 received.
#[test]
fn the_transport_config_takes_datagrams_with_a_send_queue_of_500() {
    let transport = base_settings()
        .transport_config()
        .expect("the settings translate");
    assert_eq!(transport.max_datagram_frame_size(), 65_535);
    assert_eq!(transport.datagram_send_queue(), 500);
    assert_eq!(transport.datagram_recv_queue(), 1_024);
}

/// A client datagram reaches the worker as one `DATAGRAM` event whose segment holds its bytes.
#[test]
fn a_client_datagram_reaches_the_worker_as_one_segment() {
    let mut lab = datagram_lab(true);
    lab.connect(1);
    let key = lab.clients[0].key;
    lab.clients[0].command(Cmd::Datagram {
        data: pattern(0, 700),
    });
    assert!(
        lab.run_until(LONG, |lab| !lab.datagrams.is_empty()),
        "the worker delivers the datagram"
    );
    lab.run_for(Duration::from_millis(50));
    assert_eq!(lab.datagrams, vec![(key, pattern(0, 700))]);
    assert_eq!(lab.conn_events(key, MOQX_MVFSTR_EVENT_DATAGRAM).len(), 1);
}

/// A staged `DATAGRAM` of an inline header and a payload reaches the client as one datagram, and
/// the payload's owner is released once, on the owner thread.
#[test]
fn a_staged_datagram_reaches_the_client_and_its_payload_owner_is_released() {
    let mut lab = datagram_lab(true);
    lab.connect(1);
    let key = lab.clients[0].key;
    let header = [0x30, 0x01, 0x02];
    let mut stage = Stage::new();
    let (index, owner) = stage.payload(pattern(3, 500));
    stage.datagram(key, &[Part::Inline(&header), Part::Payload(index)]);
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| !lab.clients[0]
            .state
            .borrow()
            .datagrams
            .is_empty()),
        "the client receives the datagram"
    );
    assert!(
        lab.run_until(LONG, |_| !releases_of(owner).is_empty()),
        "the payload's owner is released once the datagram is sent"
    );
    lab.run_for(Duration::from_millis(50));
    let mut wire = header.to_vec();
    wire.extend_from_slice(&pattern(3, 500));
    let received: Vec<Vec<u8>> = lab.clients[0]
        .state
        .borrow()
        .datagrams
        .iter()
        .map(|d| d.to_vec())
        .collect();
    assert_eq!(received, vec![wire], "header and payload in one datagram");
    assert_eq!(releases_of(owner), vec![thread::current().id()]);
}

/// 600 datagrams staged in one pump leave the newest 500 queued; the client receives those, in
/// order.
#[test]
fn the_send_queue_keeps_the_newest_500_datagrams() {
    let mut lab = datagram_lab(true);
    lab.connect(1);
    let key = lab.clients[0].key;
    let mut stage = Stage::new();
    let bodies: Vec<Vec<u8>> = (0..600u32)
        .map(|i| {
            let mut body = i.to_be_bytes().to_vec();
            body.resize(100, 0xee);
            body
        })
        .collect();
    for body in &bodies {
        stage.datagram(key, &[Part::Inline(body)]);
    }
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| lab.clients[0].state.borrow().datagrams.len()
            >= 500),
        "the client receives 500 datagrams"
    );
    lab.run_for(Duration::from_millis(100));
    let received: Vec<u32> = lab.clients[0]
        .state
        .borrow()
        .datagrams
        .iter()
        .map(|d| u32::from_be_bytes(d[..4].try_into().expect("an index")))
        .collect();
    assert_eq!(
        received,
        (100..600).collect::<Vec<u32>>(),
        "the 100 oldest were dropped"
    );
}

/// `datagram_room_min` is the smallest DATAGRAM room at `Connected`: above 1,200 bytes at
/// 1,452-byte packets (`ignore_path_mtu`), at most 1,200 at 1,232-byte packets (without it).
#[test]
fn datagram_room_min_is_the_smallest_room_at_connected() {
    let mut lab = datagram_lab(true);
    assert_eq!(
        lab.counters().datagram_room_min,
        0,
        "0 before the first connection"
    );
    lab.connect(2);
    let counters = lab.counters();
    let room = counters.datagram_room_min;
    assert!(
        room > 1_200 && room < 1_452,
        "the room of a 1,452-byte packet: {room}"
    );
    assert_eq!(counters.datagram_size_short, 0);
    assert_eq!(u64::from(lab.shared(0).max_datagram_size), room);

    let mut lab = datagram_lab(false);
    lab.connect(2);
    let counters = lab.counters();
    let room = counters.datagram_room_min;
    assert!(
        room > 0 && room <= 1_200,
        "the room of a 1,232-byte packet: {room}"
    );
    assert_eq!(counters.datagram_size_short, 2);
}

/// 2.5: the snapshot is refreshed at each application visit, so a connection that only receives
/// datagrams (nothing staged for it, no tracked writes) still has current traffic totals in its
/// `ConnShared` and in the worker's counter block before it closes.
#[test]
fn receive_only_datagrams_keep_the_snapshot_and_the_worker_traffic_counters_current() {
    const DATAGRAMS: usize = 20;
    const LEN: usize = 1_000;
    let mut lab = datagram_lab(true);
    lab.connect(1);
    lab.run_for(Duration::from_millis(50));
    let shared = lab.shared(0);
    let counters = lab.counters();
    for i in 0..DATAGRAMS {
        lab.clients[0].command(Cmd::Datagram {
            data: pattern(i as u64, LEN),
        });
    }
    assert!(
        lab.run_until(LONG, |lab| lab.datagrams.len() == DATAGRAMS),
        "the worker delivers the {DATAGRAMS} datagrams"
    );
    // Each 1,000-byte datagram fills most of a 1,200-byte client packet, so each is its own packet.
    let now = lab.shared(0);
    assert!(
        now.packets_received >= shared.packets_received + DATAGRAMS as u64,
        "the snapshot counts the datagram packets: {} then {}",
        shared.packets_received,
        now.packets_received
    );
    assert!(
        now.bytes_received >= shared.bytes_received + (DATAGRAMS * LEN) as u64,
        "the snapshot counts the datagram bytes: {} then {}",
        shared.bytes_received,
        now.bytes_received
    );
    let now = lab.counters();
    assert!(
        now.packets_received >= counters.packets_received + DATAGRAMS as u64,
        "the counter block counts the datagram packets: {} then {}",
        counters.packets_received,
        now.packets_received
    );
    assert!(
        now.bytes_received >= counters.bytes_received + (DATAGRAMS * LEN) as u64,
        "the counter block counts the datagram bytes: {} then {}",
        counters.bytes_received,
        now.bytes_received
    );
}
