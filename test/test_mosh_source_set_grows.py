#!/usr/bin/env python3
"""test_mosh_source_set_grows.py — a second source behind a neighbour joins a live track.

    sub -> A -> B -> C <- pub1
                +--> D <- pub2 (later)

A dials B, and B dials C and D. Only pub1 publishes when the subscriber on A starts, so A asks
B for C alone. pub2 then starts on D: A asks B for both sources in a new request, and ends the
first once the new one joins. pub1 then stops, and the subscriber receives every object exactly
once, at one object every 50 ms.

Usage: python3 test/test_mosh_source_set_grows.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import main

NAMESPACE = "moshgrows"
TRACK = "date"
TIMEOUT = 60  # seconds that the subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
SETTLE = 4  # seconds between steps


def run(h):
    h.relay("C")
    h.relay("D")
    h.relay("B", upstreams=["C", "D"])
    h.relay("A", upstream="B")
    h.start()

    def publisher(name, relay):
        return h.actor(
            name, "publisher", relay=relay, ns=NAMESPACE, track=TRACK, flags=FAST
        )

    pub1 = publisher("pub1", "C")
    pub1.start()
    h.wait_namespace("A", NAMESPACE)

    h.case("The subscriber on A receives the track from C")
    sub = h.actor(
        "sub", "subscriber", relay="A", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 20)

    h.case("pub2 starts on D, then pub1 stops, and every object arrives once")
    pub2 = publisher("pub2", "D")
    pub2.start()
    time.sleep(SETTLE)
    h.wait_access_log("D", rf" SUBSCRIBE \S+ \d+ \d+ rx \d+ {NAMESPACE}--{TRACK} - ok ")
    h._pass("[D] B subscribed toward pub2")
    pub1.stop()
    time.sleep(SETTLE)
    before = h.received_count(sub)
    h.wait_received(sub, before + 20)

    sub.stop()
    h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
    h.expect_no_errors(sub)
    for name in ("A", "B", "C", "D"):
        h.expect_relay_alive(name)
    pub2.stop()


main(run, base_port_key="mosh_source_set_grows", peering="mosh")
