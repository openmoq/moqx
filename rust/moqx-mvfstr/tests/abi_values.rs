// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The values of the ABI's enum and flag fields: each group is distinct, flags are single bits, the
//! part encoding leaves a 28-bit length, every value fits its field, and the header's `#define`s
//! equal the Rust mirror in `src/ffi.rs` name by name.

use std::collections::HashMap;
use std::collections::HashSet;
use std::fs;
use std::path::PathBuf;

use moqx_mvfstr::ffi::*;
use moqx_mvfstr::settings::CcAlgo;
use moqx_mvfstr::settings::MAX_UDP_SEND_PAYLOAD;
use moqx_mvfstr::settings::SteeringMode;
use moqx_mvfstr::settings::Txtime;
use moqx_mvfstr::settings::UDP_SEND_PACKET_LEN;

/// The header's integer `#define`s named `MOQX_MVFSTR_*`, by name.
fn header_values() -> HashMap<String, u64> {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("include/moqx_mvfstr.h");
    defines(&fs::read_to_string(&path).expect("the header"))
}

/// The object-like `MOQX_MVFSTR_*` `#define`s of `text` that carry a value, by name. Each value is
/// a decimal or `0x` literal, or the check fails.
fn defines(text: &str) -> HashMap<String, u64> {
    let mut values = HashMap::new();
    for line in text.lines() {
        let mut words = line.split_whitespace();
        if words.next() != Some("#define") {
            continue;
        }
        let (Some(name), Some(value)) = (words.next(), words.next()) else {
            continue;
        };
        if !name.starts_with("MOQX_MVFSTR_") || name.contains('(') {
            continue;
        }
        let digits = value.trim_end_matches(['u', 'U']);
        let parsed = match digits.strip_prefix("0x") {
            Some(hex) => u64::from_str_radix(hex, 16),
            None => digits.parse(),
        };
        let v = parsed.unwrap_or_else(|_| {
            panic!("{name} {value}: not a decimal or 0x literal, so abi_values.rs cannot check it")
        });
        values.insert(name.to_owned(), v);
    }
    values
}

/// Checks one group: the header defines exactly the names listed under `prefix` (excluding names
/// under any of `except`), each equal to its Rust mirror and at most `max`.
fn mirrored(prefix: &str, except: &[&str], group: &[(&str, u64)], max: u64) {
    let header = header_values();
    let listed: HashSet<&str> = group.iter().map(|(n, _)| *n).collect();
    let defined: HashSet<&str> = header
        .keys()
        .map(String::as_str)
        .filter(|n| n.starts_with(prefix) && !except.iter().any(|e| n.starts_with(e)))
        .collect();
    assert_eq!(
        defined, listed,
        "the header's {prefix}* names are the group's"
    );
    for (name, rust) in group {
        assert_eq!(
            header.get(*name),
            Some(rust),
            "{name}: the header's value equals the Rust mirror's"
        );
        assert!(
            *rust <= max,
            "{name} = {rust} fits its field (at most {max})"
        );
    }
}

/// A define whose value is not a plain literal fails the check: skipped, a name missing from a
/// group's list would go unnoticed.
#[test]
#[should_panic(expected = "MOQX_MVFSTR_OP_UNMIRRORED")]
fn a_define_whose_value_is_not_a_literal_fails_the_name_check() {
    defines("#define MOQX_MVFSTR_OP_UNMIRRORED (1u << 5)\n");
}

fn distinct(what: &str, group: &[(&str, u64)]) {
    let values: HashSet<u64> = group.iter().map(|(_, v)| *v).collect();
    assert_eq!(
        values.len(),
        group.len(),
        "{what} values are distinct: {group:?}"
    );
}

fn single_bits(what: &str, group: &[(&str, u64)]) {
    for (name, v) in group {
        assert!(v.is_power_of_two(), "{what}: {name} = {v:#x} is one bit");
    }
    distinct(what, group);
}

#[test]
fn op_kinds_are_distinct_bytes_mirrored_in_the_header() {
    let group = [
        ("MOQX_MVFSTR_OP_OPEN", u64::from(MOQX_MVFSTR_OP_OPEN)),
        ("MOQX_MVFSTR_OP_WRITE", u64::from(MOQX_MVFSTR_OP_WRITE)),
        (
            "MOQX_MVFSTR_OP_SET_ORDER",
            u64::from(MOQX_MVFSTR_OP_SET_ORDER),
        ),
        ("MOQX_MVFSTR_OP_RESET", u64::from(MOQX_MVFSTR_OP_RESET)),
        (
            "MOQX_MVFSTR_OP_STOP_SENDING",
            u64::from(MOQX_MVFSTR_OP_STOP_SENDING),
        ),
        ("MOQX_MVFSTR_OP_CONSUME", u64::from(MOQX_MVFSTR_OP_CONSUME)),
        (
            "MOQX_MVFSTR_OP_ARM_CREDIT",
            u64::from(MOQX_MVFSTR_OP_ARM_CREDIT),
        ),
        (
            "MOQX_MVFSTR_OP_ARM_STREAMS",
            u64::from(MOQX_MVFSTR_OP_ARM_STREAMS),
        ),
        (
            "MOQX_MVFSTR_OP_DATAGRAM",
            u64::from(MOQX_MVFSTR_OP_DATAGRAM),
        ),
        ("MOQX_MVFSTR_OP_CLOSE", u64::from(MOQX_MVFSTR_OP_CLOSE)),
        (
            "MOQX_MVFSTR_OP_RELEASE_CONN",
            u64::from(MOQX_MVFSTR_OP_RELEASE_CONN),
        ),
    ];
    distinct("Op.kind", &group);
    mirrored("MOQX_MVFSTR_OP_", &["MOQX_MVFSTR_OP_FLAG_"], &group, 0xff);
}

#[test]
fn op_flags_are_distinct_single_bits_mirrored_in_the_header() {
    let group = [
        (
            "MOQX_MVFSTR_OP_FLAG_FIN",
            u64::from(MOQX_MVFSTR_OP_FLAG_FIN),
        ),
        (
            "MOQX_MVFSTR_OP_FLAG_TRACK",
            u64::from(MOQX_MVFSTR_OP_FLAG_TRACK),
        ),
        (
            "MOQX_MVFSTR_OP_FLAG_BIDI",
            u64::from(MOQX_MVFSTR_OP_FLAG_BIDI),
        ),
        (
            "MOQX_MVFSTR_OP_FLAG_INCREMENTAL",
            u64::from(MOQX_MVFSTR_OP_FLAG_INCREMENTAL),
        ),
    ];
    single_bits("Op.flags", &group);
    mirrored("MOQX_MVFSTR_OP_FLAG_", &[], &group, 0xff);
}

#[test]
fn part_kinds_sit_above_a_28_bit_length_mirrored_in_the_header() {
    assert_eq!(
        MOQX_MVFSTR_PART_LEN_MASK,
        (1 << 28) - 1,
        "the length is the low 28 bits"
    );
    assert_eq!(
        MOQX_MVFSTR_PART_KIND_SHIFT, 28,
        "the kind takes the bits above it"
    );
    let kinds = [
        (
            "MOQX_MVFSTR_PART_INLINE",
            u64::from(MOQX_MVFSTR_PART_INLINE),
        ),
        (
            "MOQX_MVFSTR_PART_PAYLOAD",
            u64::from(MOQX_MVFSTR_PART_PAYLOAD),
        ),
    ];
    distinct("Part kinds", &kinds);
    let group = [
        kinds[0],
        kinds[1],
        (
            "MOQX_MVFSTR_PART_KIND_SHIFT",
            u64::from(MOQX_MVFSTR_PART_KIND_SHIFT),
        ),
        (
            "MOQX_MVFSTR_PART_LEN_MASK",
            u64::from(MOQX_MVFSTR_PART_LEN_MASK),
        ),
    ];
    mirrored("MOQX_MVFSTR_PART_", &[], &group, u64::from(u32::MAX));
    for (name, kind) in kinds {
        assert!(
            kind <= 0xf,
            "{name} = {kind} fits the 4 bits above the length"
        );
    }
}

#[test]
fn event_kinds_are_distinct_bytes_mirrored_in_the_header() {
    let group = [
        (
            "MOQX_MVFSTR_EVENT_NEW_CONN",
            u64::from(MOQX_MVFSTR_EVENT_NEW_CONN),
        ),
        (
            "MOQX_MVFSTR_EVENT_STREAM_OPENED",
            u64::from(MOQX_MVFSTR_EVENT_STREAM_OPENED),
        ),
        (
            "MOQX_MVFSTR_EVENT_STREAM_DATA",
            u64::from(MOQX_MVFSTR_EVENT_STREAM_DATA),
        ),
        (
            "MOQX_MVFSTR_EVENT_STREAM_RESET",
            u64::from(MOQX_MVFSTR_EVENT_STREAM_RESET),
        ),
        (
            "MOQX_MVFSTR_EVENT_STREAM_STOPPED",
            u64::from(MOQX_MVFSTR_EVENT_STREAM_STOPPED),
        ),
        (
            "MOQX_MVFSTR_EVENT_BYTES_ACKED",
            u64::from(MOQX_MVFSTR_EVENT_BYTES_ACKED),
        ),
        (
            "MOQX_MVFSTR_EVENT_WRITE_CANCELED",
            u64::from(MOQX_MVFSTR_EVENT_WRITE_CANCELED),
        ),
        (
            "MOQX_MVFSTR_EVENT_STREAM_CREDIT",
            u64::from(MOQX_MVFSTR_EVENT_STREAM_CREDIT),
        ),
        (
            "MOQX_MVFSTR_EVENT_STREAM_CLOSED",
            u64::from(MOQX_MVFSTR_EVENT_STREAM_CLOSED),
        ),
        (
            "MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE",
            u64::from(MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE),
        ),
        (
            "MOQX_MVFSTR_EVENT_DATAGRAM",
            u64::from(MOQX_MVFSTR_EVENT_DATAGRAM),
        ),
        (
            "MOQX_MVFSTR_EVENT_PATH_MIGRATED",
            u64::from(MOQX_MVFSTR_EVENT_PATH_MIGRATED),
        ),
        (
            "MOQX_MVFSTR_EVENT_CONN_CLOSED",
            u64::from(MOQX_MVFSTR_EVENT_CONN_CLOSED),
        ),
        (
            "MOQX_MVFSTR_EVENT_CONN_DRAINED",
            u64::from(MOQX_MVFSTR_EVENT_CONN_DRAINED),
        ),
    ];
    distinct("Event.kind", &group);
    mirrored(
        "MOQX_MVFSTR_EVENT_",
        &["MOQX_MVFSTR_EVENT_FLAG_"],
        &group,
        0xff,
    );
}

#[test]
fn event_flags_are_single_bits_mirrored_in_the_header() {
    let group = [(
        "MOQX_MVFSTR_EVENT_FLAG_FIN",
        u64::from(MOQX_MVFSTR_EVENT_FLAG_FIN),
    )];
    single_bits("Event.flags", &group);
    mirrored("MOQX_MVFSTR_EVENT_FLAG_", &[], &group, 0xff);
}

#[test]
fn stream_directions_are_distinct_mirrored_in_the_header() {
    let group = [
        ("MOQX_MVFSTR_DIR_BIDI", MOQX_MVFSTR_DIR_BIDI),
        ("MOQX_MVFSTR_DIR_UNI", MOQX_MVFSTR_DIR_UNI),
    ];
    distinct("stream directions", &group);
    mirrored("MOQX_MVFSTR_DIR_", &[], &group, u64::MAX);
}

/// The tag no worker has: C++ gives it to the ops of a freed worker that no pump has taken, so no
/// worker of the host applies them.
#[test]
fn the_no_worker_tag_is_mirrored_in_the_header() {
    let group = [(
        "MOQX_MVFSTR_WORKER_NONE",
        u64::from(MOQX_MVFSTR_WORKER_NONE),
    )];
    mirrored("MOQX_MVFSTR_WORKER_", &[], &group, 0xff);
}

/// A byte that is none of `values`.
fn other_than(values: &[u8]) -> u8 {
    (0..=u8::MAX)
        .find(|v| !values.contains(v))
        .expect("a free byte")
}

#[test]
fn cc_algos_are_distinct_mirrored_and_decoded() {
    let group = [
        ("MOQX_MVFSTR_CC_BBR3", u64::from(MOQX_MVFSTR_CC_BBR3)),
        ("MOQX_MVFSTR_CC_CUBIC", u64::from(MOQX_MVFSTR_CC_CUBIC)),
        ("MOQX_MVFSTR_CC_NEWRENO", u64::from(MOQX_MVFSTR_CC_NEWRENO)),
    ];
    distinct("WorkerConfig.cc_algo", &group);
    mirrored("MOQX_MVFSTR_CC_", &[], &group, 0xff);
    assert_eq!(CcAlgo::try_from(MOQX_MVFSTR_CC_BBR3), Ok(CcAlgo::Bbr3));
    assert_eq!(CcAlgo::try_from(MOQX_MVFSTR_CC_CUBIC), Ok(CcAlgo::Cubic));
    assert_eq!(
        CcAlgo::try_from(MOQX_MVFSTR_CC_NEWRENO),
        Ok(CcAlgo::NewReno)
    );
    let other = other_than(&[
        MOQX_MVFSTR_CC_BBR3,
        MOQX_MVFSTR_CC_CUBIC,
        MOQX_MVFSTR_CC_NEWRENO,
    ]);
    assert!(
        CcAlgo::try_from(other).is_err(),
        "{other} is no congestion controller"
    );
}

#[test]
fn txtime_modes_are_distinct_mirrored_and_decoded() {
    let group = [
        (
            "MOQX_MVFSTR_TXTIME_AUTO",
            u64::from(MOQX_MVFSTR_TXTIME_AUTO),
        ),
        ("MOQX_MVFSTR_TXTIME_ON", u64::from(MOQX_MVFSTR_TXTIME_ON)),
        ("MOQX_MVFSTR_TXTIME_OFF", u64::from(MOQX_MVFSTR_TXTIME_OFF)),
    ];
    distinct("WorkerConfig.txtime", &group);
    mirrored("MOQX_MVFSTR_TXTIME_", &[], &group, 0xff);
    assert_eq!(Txtime::try_from(MOQX_MVFSTR_TXTIME_AUTO), Ok(Txtime::Auto));
    assert_eq!(Txtime::try_from(MOQX_MVFSTR_TXTIME_ON), Ok(Txtime::On));
    assert_eq!(Txtime::try_from(MOQX_MVFSTR_TXTIME_OFF), Ok(Txtime::Off));
    let other = other_than(&[
        MOQX_MVFSTR_TXTIME_AUTO,
        MOQX_MVFSTR_TXTIME_ON,
        MOQX_MVFSTR_TXTIME_OFF,
    ]);
    assert!(
        Txtime::try_from(other).is_err(),
        "{other} is no txtime mode"
    );
}

#[test]
fn steering_modes_are_distinct_mirrored_and_decoded() {
    let group = [
        (
            "MOQX_MVFSTR_STEERING_CID",
            u64::from(MOQX_MVFSTR_STEERING_CID),
        ),
        (
            "MOQX_MVFSTR_STEERING_TUPLE",
            u64::from(MOQX_MVFSTR_STEERING_TUPLE),
        ),
    ];
    distinct("WorkerConfig.steering", &group);
    mirrored("MOQX_MVFSTR_STEERING_", &[], &group, 0xff);
    assert_eq!(
        SteeringMode::try_from(MOQX_MVFSTR_STEERING_CID),
        Ok(SteeringMode::Cid)
    );
    assert_eq!(
        SteeringMode::try_from(MOQX_MVFSTR_STEERING_TUPLE),
        Ok(SteeringMode::Tuple)
    );
    let other = other_than(&[MOQX_MVFSTR_STEERING_CID, MOQX_MVFSTR_STEERING_TUPLE]);
    assert!(
        SteeringMode::try_from(other).is_err(),
        "{other} is no steering mode"
    );
}

/// The datagram sizes the worker configures, which the C++ send-path line prints: the header's
/// values are `settings.rs`'s, so the line says what the worker sends.
#[test]
fn datagram_sizes_are_the_settings_mirrored_in_the_header() {
    for (name, rust) in [
        (
            "MOQX_MVFSTR_UDP_SEND_PACKET_LEN",
            u64::from(UDP_SEND_PACKET_LEN),
        ),
        (
            "MOQX_MVFSTR_MAX_UDP_SEND_PAYLOAD",
            u64::from(MAX_UDP_SEND_PAYLOAD),
        ),
    ] {
        mirrored(name, &[], &[(name, rust)], u64::from(u16::MAX));
    }
}
