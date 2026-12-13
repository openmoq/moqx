// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Send-path tests on loopback: `txtime: on` and `txtime: off` decide kernel release without the
//! fq check and warn about nothing, and the worker reads its socket's buffers back at start,
//! warning once when they hold less than `udp_socket_buffer_bytes` asks for. The fq check of
//! `txtime: auto` is covered in `src/rtnetlink.rs`.

mod support;

use std::time::Duration;

use moqx_mvfstr::ffi::WorkerStartInfo;
use moqx_mvfstr::settings::DEFAULT_UDP_SOCKET_BUFFER_BYTES;
use moqx_mvfstr::settings::Settings;
use moqx_mvfstr::settings::SocketBuffers;
use moqx_mvfstr::settings::Txtime;
use support::lab::Lab;
use support::lab::LabOptions;
use support::lab::LabRig;
use support::lab::base_settings;
use support::lab::server_uni;
use support::ops::Part;
use support::ops::Stage;

const LONG: Duration = Duration::from_secs(30);

/// SO_SNDBUF and SO_RCVBUF the tests set on the worker's socket: small enough for any
/// `net.core.{w,r}mem_max`, so the kernel grants it whole.
const BUFFER: usize = 64 << 10;

/// The lab's settings with `txtime`, asking for the buffers the lab's socket gets.
fn settings(txtime: Txtime) -> Settings {
    Settings {
        txtime,
        udp_socket_buffer_bytes: BUFFER as u64,
        ..base_settings()
    }
}

/// A loopback lab whose worker socket has `BUFFER`-byte buffers.
fn small_buffer_lab(settings: Settings) -> Lab {
    Lab::with_rig(
        LabOptions {
            settings,
            ..LabOptions::default()
        },
        LabRig {
            worker_socket_buffer: Some(BUFFER),
            ..LabRig::default()
        },
    )
}

/// One client gets `bytes` with FIN from the worker.
fn transfer(lab: &mut Lab, bytes: usize) {
    lab.connect(1);
    let key = lab.clients[0].key;
    let mut stage = Stage::new();
    let (payload, _) = stage.payload(vec![0x5a; bytes]);
    stage.open(key, server_uni(0), false);
    stage.write(key, server_uni(0), &[Part::Payload(payload)], true, false);
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| {
            let state = lab.clients[0].state.borrow();
            state
                .streams
                .get(&server_uni(0))
                .is_some_and(|s| s.fin && s.received_len == bytes as u64)
        }),
        "the client receives the {bytes} bytes"
    );
}

/// `txtime: on` turns kernel release on whatever qdisc the routed devices have (it fails the start
/// only if the socket refuses SO_TXTIME), with nothing to warn about, and the worker serves.
#[test]
fn txtime_on_turns_kernel_release_on_without_the_fq_check() {
    let mut lab = small_buffer_lab(settings(Txtime::On));
    assert_eq!(lab.counters().txtime_enabled, 1, "kernel release is on");
    assert!(
        lab.worker.warnings().is_empty(),
        "nothing to warn about: {:?}",
        lab.worker.warnings()
    );
    transfer(&mut lab, 100_000);
}

/// `txtime: off` keeps kernel release off (userspace pacing), with nothing to warn about, and the
/// worker serves.
#[test]
fn txtime_off_keeps_kernel_release_off_without_the_fq_check() {
    let mut lab = small_buffer_lab(Settings {
        pacing: true,
        ..settings(Txtime::Off)
    });
    assert_eq!(lab.counters().txtime_enabled, 0, "kernel release is off");
    assert!(
        lab.worker.warnings().is_empty(),
        "nothing to warn about: {:?}",
        lab.worker.warnings()
    );
    transfer(&mut lab, 100_000);
}

/// The worker reads SO_SNDBUF and SO_RCVBUF back at start, for the host to log. The kernel reports
/// twice what a setsockopt was granted. Buffers that hold what `udp_socket_buffer_bytes` asks for
/// give no warning; buffers short of it (here of the 16 MiB a 0 asks for) give one line naming
/// both sizes and what was asked for.
#[test]
fn the_socket_buffers_are_read_back_at_start_and_short_ones_give_one_warning() {
    let lab = small_buffer_lab(settings(Txtime::Off));
    assert_eq!(
        lab.worker.socket_buffers(),
        SocketBuffers {
            send: 2 * BUFFER,
            recv: 2 * BUFFER
        },
        "the buffers as the kernel reports them"
    );
    assert!(
        lab.worker.warnings().is_empty(),
        "buffers that hold what was asked for: {:?}",
        lab.worker.warnings()
    );
    drop(lab);

    let lab = small_buffer_lab(Settings {
        udp_socket_buffer_bytes: 0,
        ..settings(Txtime::Off)
    });
    let warnings = lab.worker.warnings();
    assert_eq!(warnings.len(), 1, "one WARN: {warnings:?}");
    let warning = &warnings[0];
    assert!(!warning.contains('\n'), "one line: {warning:?}");
    for part in [
        "SO_SNDBUF".to_string(),
        "SO_RCVBUF".to_string(),
        (2 * BUFFER).to_string(),
        DEFAULT_UDP_SOCKET_BUFFER_BYTES.to_string(),
    ] {
        assert!(
            warning.contains(&part),
            "the WARN names {part}: {warning:?}"
        );
    }
}

/// The warnings' text of a start report.
fn report_text(report: &WorkerStartInfo) -> String {
    if report.warnings.is_null() {
        assert_eq!(report.warnings_len, 0, "no text has no length");
        return String::new();
    }
    // SAFETY: the record points to `warnings_len` bytes that live as long as the worker.
    let bytes = unsafe { std::slice::from_raw_parts(report.warnings, report.warnings_len) };
    String::from_utf8(bytes.to_vec()).expect("UTF-8")
}

/// The start report C++ reads through `moqx_mvfstr_worker_start` to log once per listener: the
/// buffers as the worker read them back, and its warnings as one text, each line ending in a
/// newline, or no text when there is no warning. The record stays at one address.
#[test]
fn the_start_report_carries_the_read_back_buffers_and_the_warnings() {
    let lab = small_buffer_lab(settings(Txtime::Off));
    let report = lab.worker.start_report();
    assert_eq!(
        (report.socket_send_buffer, report.socket_recv_buffer),
        (2 * BUFFER as u64, 2 * BUFFER as u64),
        "the buffers as the kernel reports them"
    );
    assert!(report.warnings.is_null(), "no warning, no text");
    assert!(
        std::ptr::eq(report, lab.worker.start_report()),
        "one address"
    );
    drop(lab);

    let lab = small_buffer_lab(Settings {
        udp_socket_buffer_bytes: 0,
        ..settings(Txtime::Off)
    });
    let report = lab.worker.start_report();
    assert_eq!(
        (report.socket_send_buffer, report.socket_recv_buffer),
        (2 * BUFFER as u64, 2 * BUFFER as u64)
    );
    let warnings = lab.worker.warnings();
    assert_eq!(warnings.len(), 1, "one WARN: {warnings:?}");
    assert_eq!(report_text(report), format!("{}\n", warnings[0]));
}
