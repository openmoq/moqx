#!/usr/bin/env python3
"""test_mosh_ring.py — sources in a ring of three nodes, and the track ends after both stop.

    A -> B -> C -> A (each dials the next)
    pub1 on A, pub2 on B; a subscriber on each node

Every node merges both sources, so copies travel both ways around the ring. Each subscriber
receives every object exactly once, at one object every 50 ms. Once both publishers stop, every
subscriber gets PUBLISH_DONE: the ring does not keep the track alive.

Usage: python3 test/test_mosh_ring.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import HarnessError, main

NAMESPACE = "moshring"
TRACK = "date"
TIMEOUT = 60  # seconds that each subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
SETTLE = 3  # seconds between steps


def run(h):
    h.relay("A", upstream="B")
    h.relay("B", upstream="C")
    h.relay("C", upstream="A")
    h.start()

    pubs = [
        h.actor(name, "publisher", relay=relay, ns=NAMESPACE, track=TRACK, flags=FAST)
        for name, relay in (("pub1", "A"), ("pub2", "B"))
    ]
    for pub in pubs:
        pub.start()
    for name in ("A", "B", "C"):
        h.wait_namespace(name, NAMESPACE)
    time.sleep(SETTLE)

    h.case("A subscriber on each node receives every object once")
    subs = [
        h.actor(
            f"sub{name}",
            "subscriber",
            relay=name,
            ns=NAMESPACE,
            track=TRACK,
            timeout=TIMEOUT,
        )
        for name in ("A", "B", "C")
    ]
    for sub in subs:
        sub.start()
    for sub in subs:
        h.wait_received(sub, 40)

    h.case("Both publishers stop, and every subscriber gets PUBLISH_DONE")
    for pub in pubs:
        pub.stop()
    for sub in subs:
        try:
            h.wait_actor_output(sub, r"onPublishDone")
            h._pass(f"[{sub.name}] got PUBLISH_DONE")
        except HarnessError:
            h._fail(f"[{sub.name}] still subscribed after both publishers stopped")
        sub.stop()
        h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
    for name in ("A", "B", "C"):
        h.expect_relay_alive(name)


main(run, base_port_key="mosh_ring", peering="mosh")
