#!/usr/bin/env python3
"""test_mosh_source_cost.py — a cheaper source replaces the costliest one.

    pub1 -> A <-(50)-+
    pub2 -> D <-(1)--+- C <- sub
    pub3 -> F <-(1)--+

C dials A at cost 50, and D and F at cost 1, and merges at most two sources of a track. pub1
and pub2 publish first, so C takes both. pub3 then starts on F, which is cheaper than A: C
subscribes toward F, and once that subscription joins, it ends the one toward A. The subscriber
receives every object exactly once, at one object every 50 ms.

Usage: python3 test/test_mosh_source_cost.py [path/to/moqx] [--save-logs [DIR]]
"""

import re
import time

from lib.moq_harness import _lines, main

NAMESPACE = "moshcost"
TRACK = "date"
TIMEOUT = 60  # seconds that the subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
SETTLE = 3  # seconds between steps


def requests(h, relay, message):
    pattern = re.compile(rf" {message} \S+ \d+ \d+ rx \d+ {NAMESPACE}--{TRACK} ")
    return sum(1 for line in _lines(h.access_log_path(relay)) if pattern.search(line))


def run(h):
    for name in ("A", "D", "F"):
        h.relay(name)
    h.relay("C", upstreams=[("A", 50), ("D", 1), ("F", 1)])
    h.start()

    def publisher(name, relay):
        return h.actor(
            name, "publisher", relay=relay, ns=NAMESPACE, track=TRACK, flags=FAST
        )

    pub1 = publisher("pub1", "A")
    pub2 = publisher("pub2", "D")
    pub1.start()
    pub2.start()
    h.wait_namespace("C", NAMESPACE)
    time.sleep(SETTLE)

    h.case("C takes both sources while only two publish")
    sub = h.actor(
        "sub", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 20)
    time.sleep(2)
    for relay in ("A", "D"):
        got = requests(h, relay, "SUBSCRIBE")
        if got == 1:
            h._pass(f"[{relay}] one SUBSCRIBE for the track")
        else:
            h._fail(f"[{relay}] {got} SUBSCRIBEs for the track, want 1")

    h.case("A cheaper source on F replaces the one on A")
    pub3 = publisher("pub3", "F")
    pub3.start()
    time.sleep(SETTLE * 2)
    if requests(h, "F", "SUBSCRIBE") == 1:
        h._pass("[F] one SUBSCRIBE for the track")
    else:
        h._fail(f"[F] {requests(h, 'F', 'SUBSCRIBE')} SUBSCRIBEs for the track, want 1")
    if requests(h, "A", "UNSUBSCRIBE") == 1:
        h._pass("[A] C ended its subscription")
    else:
        h._fail("[A] C did not end its subscription")

    before = h.received_count(sub)
    h.wait_received(sub, before + 20)
    sub.stop()
    h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
    h.expect_no_errors(sub)
    for name in ("A", "C", "D", "F"):
        h.expect_relay_alive(name)
    for pub in (pub1, pub2, pub3):
        pub.stop()


main(run, base_port_key="mosh_source_cost", peering="mosh")
