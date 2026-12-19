#!/usr/bin/env python3
"""test_mosh_redundancy.py — two live sources of one track, through a node that passes it on.

    pub1 -> A <-+
                +- C <- E
    pub2 -> D <-+  ^    ^
                  subC subE

C dials A and D, and E dials C. Both publishers send the track, one object every 50 ms, each on
its own stream. C merges its legs toward A and D. E merges its own two legs, which both pass
through C. The publishers take turns stopping and starting, with one always running, and both
subscribers receive every object exactly once.

Usage: python3 test/test_mosh_redundancy.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import main

NAMESPACE = "moshredundant"
TRACK = "date"
TIMEOUT = 60  # seconds that each subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
OVERLAP = 3  # seconds that both publishers run before one stops


def publisher(h, name, relay):
    return h.actor(
        name, "publisher", relay=relay, ns=NAMESPACE, track=TRACK, flags=FAST
    )


def run(h):
    h.relay("A")
    h.relay("D")
    h.relay("C", upstreams=["A", "D"])
    h.relay("E", upstream="C")
    h.start()

    pub1 = publisher(h, "pub1", "A")
    pub2 = publisher(h, "pub2", "D")
    pub1.start()
    pub2.start()
    h.wait_namespace("E", NAMESPACE)

    h.case("Subscribers on C and E receive the track from both sources")
    subs = [
        h.actor(
            name, "subscriber", relay=relay, ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
        )
        for name, relay in (("subC", "C"), ("subE", "E"))
    ]
    for sub in subs:
        sub.start()
    for sub in subs:
        h.wait_received(sub, 20)

    h.case("The publishers take turns stopping, one always running")
    time.sleep(OVERLAP)
    pub1.stop()
    time.sleep(OVERLAP)
    pub1_again = publisher(h, "pub1-again", "A")
    pub1_again.start()
    time.sleep(OVERLAP)
    pub2.stop()
    time.sleep(OVERLAP)
    for sub in subs:
        before = h.received_count(sub)
        h.wait_received(sub, before + 20)

    h.case("Each subscriber received every object exactly once")
    for sub in subs:
        sub.stop()
        h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
        h.expect_no_errors(sub)
    for name in ("A", "C", "D", "E"):
        h.expect_relay_alive(name)
    pub1_again.stop()


main(run, base_port_key="mosh_redundancy", peering="mosh")
