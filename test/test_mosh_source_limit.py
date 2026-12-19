#!/usr/bin/env python3
"""test_mosh_source_limit.py — more sources than a track merges, and the spare takes over.

    pub1 -> A <-+
    pub2 -> D <-+- C <- sub
    pub3 -> F <-+

C dials A, D and F, and merges at most two sources of a track (max_publishers_per_track's
default). All three publish one object every 50 ms. Two publishers stop in turn; the source
left over feeds the track, and the subscriber receives every object exactly once.

Usage: python3 test/test_mosh_source_limit.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import main

NAMESPACE = "moshlimit"
TRACK = "date"
TIMEOUT = 60  # seconds that the subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
SETTLE = 3  # seconds between steps


def run(h):
    for name in ("A", "D", "F"):
        h.relay(name)
    h.relay("C", upstreams=["A", "D", "F"])
    h.start()

    pubs = [
        h.actor(name, "publisher", relay=relay, ns=NAMESPACE, track=TRACK, flags=FAST)
        for name, relay in (("pub1", "A"), ("pub2", "D"), ("pub3", "F"))
    ]
    for pub in pubs:
        pub.start()
    h.wait_namespace("C", NAMESPACE)

    h.case("A subscriber on C receives the track")
    sub = h.actor(
        "sub", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 20)

    h.case("Two publishers stop in turn, and the third carries the track")
    for pub in pubs[:2]:
        time.sleep(SETTLE)
        pub.stop()
    time.sleep(SETTLE)
    before = h.received_count(sub)
    h.wait_received(sub, before + 20)

    h.case("The subscriber received every object exactly once")
    sub.stop()
    h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
    h.expect_no_errors(sub)
    for name in ("A", "C", "D", "F"):
        h.expect_relay_alive(name)
    pubs[2].stop()


main(run, base_port_key="mosh_source_limit", peering="mosh")
