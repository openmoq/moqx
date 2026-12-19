#!/usr/bin/env python3
"""test_mosh_source_set.py — one request names both sources behind a neighbour.

    sub -> A -> B -> C <- pub1
                +--> D <- pub2

A dials B, and B dials C and D. Both publishers send the track, one object every 50 ms, each
on its own stream. A reaches both sources through B, so it asks B once for both, and B asks C
and D for one each and merges them. pub1 stops; the subscriber receives every object exactly
once.

Usage: python3 test/test_mosh_source_set.py [path/to/moqx] [--save-logs [DIR]]
"""

import re
import time

from lib.moq_harness import _lines, main

NAMESPACE = "moshset"
TRACK = "date"
TIMEOUT = 60  # seconds that the subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
SETTLE = 3  # seconds between steps


def subscribes(h, relay, direction):
    pattern = re.compile(
        rf" SUBSCRIBE \S+ \d+ \d+ {direction} \d+ {NAMESPACE}--{TRACK} - ok "
    )
    return sum(1 for line in _lines(h.access_log_path(relay)) if pattern.search(line))


def expect_count(h, relay, direction, want):
    got = subscribes(h, relay, direction)
    if got == want:
        h._pass(f"[{relay}] {got} SUBSCRIBE {direction} for the track")
    else:
        h._fail(f"[{relay}] {got} SUBSCRIBE {direction} for the track, want {want}")


def run(h):
    h.relay("C")
    h.relay("D")
    h.relay("B", upstreams=["C", "D"])
    h.relay("A", upstream="B")
    h.start()

    pubs = [
        h.actor(name, "publisher", relay=relay, ns=NAMESPACE, track=TRACK, flags=FAST)
        for name, relay in (("pub1", "C"), ("pub2", "D"))
    ]
    for pub in pubs:
        pub.start()
    h.wait_namespace("A", NAMESPACE)
    # A learns of both sources before the subscriber asks.
    time.sleep(SETTLE)

    h.case("A asks B once for both sources")
    sub = h.actor(
        "sub", "subscriber", relay="A", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 20)
    # Access logs flush in batches.
    time.sleep(2)
    expect_count(h, "A", "tx", 1)
    expect_count(h, "B", "rx", 1)
    expect_count(h, "B", "tx", 2)

    h.case("pub1 stops, and the subscriber receives every object exactly once")
    pubs[0].stop()
    time.sleep(SETTLE)
    before = h.received_count(sub)
    h.wait_received(sub, before + 20)
    sub.stop()
    h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
    h.expect_no_errors(sub)
    for name in ("A", "B", "C", "D"):
        h.expect_relay_alive(name)
    pubs[1].stop()


main(run, base_port_key="mosh_source_set", peering="mosh")
