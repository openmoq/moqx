#!/usr/bin/env python3
"""test_mosh_two_publishes.py — one track PUBLISHed at two nodes, merged at a third.

    pub1 --publish -> A <-+
                          +- C <- sub
    pub2 --publish -> D <-+

C dials A and D. Both publishers PUBLISH the track, one object every 50 ms, each on its own
stream. A subscriber on C receives it from both. pub1 stops, and the subscriber receives every
object exactly once.

Usage: python3 test/test_mosh_two_publishes.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import main

NAMESPACE = "moshtwopub"
TRACK = "date"
TIMEOUT = 60  # seconds that the subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--publish", "--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
SETTLE = 3  # seconds between steps


def run(h):
    h.relay("A")
    h.relay("D")
    h.relay("C", upstreams=["A", "D"])
    h.start()

    pubs = [
        h.actor(name, "publisher", relay=relay, ns=NAMESPACE, track=TRACK, flags=FAST)
        for name, relay in (("pub1", "A"), ("pub2", "D"))
    ]
    for pub in pubs:
        pub.start()
    h.wait_namespace("C", NAMESPACE)
    time.sleep(SETTLE)

    h.case("A subscriber on C receives the track")
    sub = h.actor(
        "sub", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 20)

    h.case("pub1 stops, and the subscriber receives every object once")
    time.sleep(SETTLE)
    pubs[0].stop()
    time.sleep(SETTLE)
    before = h.received_count(sub)
    h.wait_received(sub, before + 20)
    sub.stop()
    h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
    h.expect_no_errors(sub)
    for name in ("A", "C", "D"):
        h.expect_relay_alive(name)
    pubs[1].stop()


main(run, base_port_key="mosh_two_publishes", peering="mosh")
