// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Ingress tests: received segments, their tokens and read credit, with the worker against
//! mvfstr client drivers over loopback UDP and a counting allocator.

mod support;

use std::collections::HashMap;
use std::mem::size_of;
use std::sync::mpsc;
use std::thread;
use std::time::Duration;
use std::time::Instant;

use bytes::Bytes;
use moqx_mvfstr::ffi::*;
use mvfstr_proto::Dir;
use support::alloc;
use support::client::Cmd;
use support::lab::Lab;
use support::lab::LabOptions;
use support::lab::base_settings;
use support::ops::Key;
use support::ops::Stage;

const LONG: Duration = Duration::from_secs(30);

/// The size of a token's block: the boxed `Bytes` of 2.5.
const TOKEN: usize = size_of::<Bytes>();

/// The size of an mvfstr receive page (`PAGE_SIZE`, 16 KiB).
const PAGE: usize = 16 * 1024;

/// The first unidirectional stream a client opens.
const CLIENT_UNI: u64 = 2;

/// Releases `tokens` on a new thread, counting the token-sized blocks each release frees there.
/// Returns the number of tokens and the first token whose release did not free exactly one block,
/// with the blocks it freed.
fn release_on_another_thread(tokens: Vec<u64>) -> (u64, Option<(u64, u64)>) {
    thread::spawn(move || {
        let mut odd = None;
        for &token in &tokens {
            alloc::arm(TOKEN);
            // SAFETY: tokens the worker handed out, each released once.
            unsafe { moqx_mvfstr_bytes_release(token) };
            let frees = alloc::disarm().frees;
            if frees != 1 {
                odd.get_or_insert((token, frees));
            }
        }
        (tokens.len() as u64, odd)
    })
    .join()
    .expect("the releasing thread")
}

/// A received segment freed from another thread through `bytes_release` is reclaimed.
///
/// Each round the client sends 48 KiB (3 receive pages) on one stream; the lab holds every token,
/// a helper thread releases them all, and only then does the lab stage `CONSUME` for the round.
/// Released segments are reclaimed when the worker keeps no clone: each release frees its token on
/// the helper thread, and the consumed pages go back to mvfstr's page pool, so steady-state rounds
/// allocate no new pages on the owner thread.
#[test]
fn a_segment_released_from_another_thread_is_freed_there_and_its_page_reclaimed() {
    const ROUND: usize = 48 * 1024;
    const ROUNDS: usize = 8;
    const WARMUP: usize = 2;
    let mut settings = base_settings();
    settings.initial_max_stream_data_uni = 64 * 1024;
    let mut lab = Lab::with(LabOptions {
        settings,
        ..LabOptions::default()
    });
    lab.connect(1);
    lab.hold_tokens = true;
    let key = lab.clients[0].key;
    for round in 0..ROUNDS {
        if round == 0 {
            lab.clients[0].command(Cmd::Open {
                dir: Dir::Uni,
                len: ROUND,
                fin: false,
            });
        } else {
            lab.clients[0].command(Cmd::Send {
                id: CLIENT_UNI,
                len: ROUND,
            });
        }
        if round == WARMUP {
            alloc::arm(PAGE);
        }
        let want = ((round + 1) * ROUND) as u64;
        assert!(
            lab.run_until(LONG, |lab| lab
                .ingress
                .get(&(key, CLIENT_UNI))
                .is_some_and(|i| i.len >= want)),
            "round {round}: the worker delivers the round's 48 KiB"
        );
        let tokens = std::mem::take(&mut lab.held);
        let (released, odd) = release_on_another_thread(tokens);
        assert!(released > 0, "round {round} delivered segments");
        assert_eq!(
            odd, None,
            "round {round}: each bytes_release frees its token on the releasing thread (the first \
             that did not: token, blocks freed)"
        );
        let mut stage = Stage::new();
        stage.consume(key, CLIENT_UNI, ROUND as u64);
        lab.pump(stage);
    }
    let pages = alloc::disarm().allocs;
    assert!(
        pages <= 2,
        "{pages} new 16 KiB receive pages allocated on the owner thread over {} rounds of 3 pages \
         each: released pages are not reclaimed",
        ROUNDS - WARMUP
    );
    let ingress = &lab.ingress[&(key, CLIENT_UNI)];
    assert_eq!(ingress.len, (ROUNDS * ROUND) as u64);
    assert!(ingress.pattern_ok, "every delivered byte is the client's");
}

/// The bytes of `stream` delivered so far.
fn delivered(lab: &Lab, key: Key, stream: u64) -> u64 {
    lab.ingress.get(&(key, stream)).map_or(0, |i| i.len)
}

/// Steps for `period` and returns whether delivery on `stream` stayed at one value throughout.
fn stalls(lab: &mut Lab, key: Key, stream: u64, period: Duration) -> bool {
    let at = delivered(lab, key, stream);
    lab.run_for(period);
    delivered(lab, key, stream) == at
}

/// Credit returns only after `CONSUME`: a client stream stalls at its window until the test
/// consumes.
#[test]
fn credit_returns_only_after_consume() {
    let mut settings = base_settings();
    settings.initial_max_stream_data_uni = 4_000;
    let mut lab = Lab::with(LabOptions {
        settings,
        ..LabOptions::default()
    });
    lab.connect(1);
    let key = lab.clients[0].key;
    lab.clients[0].command(Cmd::Open {
        dir: Dir::Uni,
        len: 20_000,
        fin: true,
    });
    assert!(
        lab.run_until(LONG, |lab| delivered(lab, key, CLIENT_UNI) >= 4_000),
        "the first window arrives"
    );
    assert!(
        stalls(&mut lab, key, CLIENT_UNI, Duration::from_millis(300)),
        "the stream stalls"
    );
    assert_eq!(
        delivered(&lab, key, CLIENT_UNI),
        4_000,
        "at the 4,000-byte window, though every token was released at once and nothing consumed"
    );
    let mut consumed = 0;
    while !lab.ingress[&(key, CLIENT_UNI)].fin {
        let at = delivered(&lab, key, CLIENT_UNI);
        let mut stage = Stage::new();
        stage.consume(key, CLIENT_UNI, at - consumed);
        consumed = at;
        lab.pump(stage);
        assert!(
            lab.run_until(LONG, |lab| delivered(lab, key, CLIENT_UNI) > at
                || lab.ingress[&(key, CLIENT_UNI)].fin),
            "more data after CONSUME at {at}"
        );
        if delivered(&lab, key, CLIENT_UNI) < 20_000 {
            assert!(
                stalls(&mut lab, key, CLIENT_UNI, Duration::from_millis(200)),
                "the stream stalls again until the next CONSUME (at {})",
                delivered(&lab, key, CLIENT_UNI)
            );
        } else {
            lab.run_until(LONG, |lab| lab.ingress[&(key, CLIENT_UNI)].fin);
        }
    }
    assert_eq!(delivered(&lab, key, CLIENT_UNI), 20_000);
    assert!(lab.ingress[&(key, CLIENT_UNI)].pattern_ok);
}

/// Cross-thread release stress: 8 threads call `bytes_release` on 1,000,000 ingress tokens while
/// the owner thread pumps; every token is freed exactly once (counting allocator). Run in debug
/// (`debug_assertions`) and release (`cargo test --release`).
#[test]
fn eight_threads_release_1_000_000_ingress_tokens_while_the_owner_pumps_each_freed_once() {
    const TOKENS: u64 = 1_000_000;
    const THREADS: usize = 8;
    // 100 streams, not more: in debug builds mvfstr hashes every stream's state at each transmit
    // attempt (its empty-attempt digest), so the time per packet grows with the stream count.
    const STREAMS: usize = 100;
    let mut settings = base_settings();
    settings.initial_max_streams_uni = STREAMS as u64;
    settings.initial_max_stream_data_uni = 64 * 1024;
    settings.initial_max_data = 256 << 20;
    let mut lab = Lab::with(LabOptions {
        settings,
        ..LabOptions::default()
    });
    lab.connect(1);
    lab.hold_tokens = true;
    let key = lab.clients[0].key;
    let mut senders = Vec::new();
    let mut threads = Vec::new();
    for _ in 0..THREADS {
        let (tx, rx) = mpsc::channel::<u64>();
        senders.push(tx);
        threads.push(thread::spawn(move || {
            let (mut count, mut odd) = (0u64, None);
            for token in rx {
                alloc::arm(TOKEN);
                // SAFETY: tokens the worker handed out, each sent to one thread once.
                unsafe { moqx_mvfstr_bytes_release(token) };
                let frees = alloc::disarm().frees;
                if frees != 1 {
                    odd.get_or_insert((token, frees));
                }
                count += 1;
            }
            (count, odd)
        }));
    }
    // 16-byte chunks on 100 streams, one per stream for each `WakeDrips`, so packets carry many
    // small STREAM frames and the worker hands out a segment for each.
    lab.clients[0].command(Cmd::OpenDrips {
        count: STREAMS,
        chunk: 16,
    });
    let mut next = 0;
    let mut consumed: HashMap<u64, u64> = HashMap::new();
    let mut stage = Stage::new();
    let end = Instant::now() + Duration::from_secs(600);
    while lab.tokens < TOKENS {
        assert!(
            Instant::now() < end,
            "{} of {TOKENS} tokens in 600 s",
            lab.tokens
        );
        lab.clients[0].command(Cmd::WakeDrips);
        lab.client_turn(Duration::ZERO);
        let range = lab.pump(std::mem::take(&mut stage));
        for token in lab.held.drain(..) {
            senders[next % THREADS]
                .send(token)
                .expect("a releasing thread");
            next += 1;
        }
        let streams: Vec<u64> = lab.events[range]
            .iter()
            .filter(|e| e.ev.kind == MOQX_MVFSTR_EVENT_STREAM_DATA)
            .map(|e| e.ev.stream)
            .collect();
        for id in streams {
            let total = lab.ingress[&(key, id)].len;
            let done = consumed.entry(id).or_default();
            if total > *done {
                stage.consume(key, id, total - *done);
                *done = total;
            }
        }
    }
    lab.clients[0].command(Cmd::StopDrips);
    let quiet_end = Instant::now() + Duration::from_millis(300);
    while Instant::now() < quiet_end {
        lab.client_turn(Duration::from_millis(1));
        lab.pump(std::mem::take(&mut stage));
        for token in lab.held.drain(..) {
            senders[next % THREADS]
                .send(token)
                .expect("a releasing thread");
            next += 1;
        }
    }
    drop(senders);
    let mut released = 0;
    for (i, thread) in threads.into_iter().enumerate() {
        let (count, odd) = thread.join().expect("a releasing thread");
        assert_eq!(
            odd, None,
            "thread {i}: each of its {count} releases freed one token (the first that did not: \
             token, blocks freed)"
        );
        released += count;
    }
    assert_eq!(released, lab.tokens, "every token delivered was released");
    assert!(released >= TOKENS, "{released} tokens, at least {TOKENS}");
    let (bytes, segments) = lab
        .ingress
        .values()
        .fold((0, 0), |(b, s), i| (b + i.len, s + i.segments));
    assert!(
        bytes <= 32 * segments,
        "{bytes} bytes in {segments} segments: at most two 16-byte chunks a segment on average"
    );
    println!(
        "debug_assertions: {}; tokens: {released}; bytes: {bytes}",
        cfg!(debug_assertions)
    );
}
