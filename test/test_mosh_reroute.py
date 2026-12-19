#!/usr/bin/env python3
"""test_mosh_reroute.py — a live leg moves to a cheaper path, make-before-break.

    pub -> A <- C <-(1)--+
           ^             +- E <- sub
           +---- D <-(10)+

C and D dial A, and E dials C at cost 1 and D at cost 10. C is down at first, so E reaches A
through D. C then comes up, which makes the path through C cheaper: E subscribes along it, and
once that subscription joins, it ends the one through D. The subscriber receives every object
exactly once, at one object every 50 ms.

Usage: python3 test/test_mosh_reroute.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import main

NAMESPACE = "moshreroute"
TRACK = "date"
TIMEOUT = 60  # seconds that the subscriber may run
# Each object on its own stream, so objects can arrive out of order.
FAST = ["--interval_ms=50", "--mode=spo"]
TICKS_PER_MINUTE = 1200
SETTLE = 5  # seconds for links and Routes to settle


def run(h):
    h.relay("A")
    h.relay("C", upstream="A")
    h.relay("D", upstream="A")
    h.relay("E", upstreams=[("C", 1), ("D", 10)])
    h.start()
    h.relay_stop("C")

    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track=TRACK, flags=FAST)
    pub.start()
    h.wait_namespace("E", NAMESPACE)

    h.case("The subscriber on E receives the track through D")
    sub = h.actor(
        "sub", "subscriber", relay="E", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 20)

    h.case("C comes up, and the leg moves to the cheaper path through C")
    h.relay_restart("C")
    # E redials C on its backoff schedule, which a slow restart can stretch.
    h.wait_peer_count("C", 1, timeout=60)
    time.sleep(SETTLE)
    before = h.received_count(sub)
    h.wait_received(sub, before + 40)
    h.wait_access_log("C", rf" SUBSCRIBE \S+ \d+ \d+ rx \d+ {NAMESPACE}--{TRACK} - ok ")
    h._pass("[C] E subscribed through C")
    h.wait_access_log("D", rf" UNSUBSCRIBE \S+ \d+ \d+ rx \d+ {NAMESPACE}--{TRACK} ")
    h._pass("[D] E ended its subscription through D")

    sub.stop()
    h.expect_each_tick_once(sub, per_minute=TICKS_PER_MINUTE, ordered=False)
    h.expect_no_errors(sub)
    for name in ("A", "C", "D", "E"):
        h.expect_relay_alive(name)
    pub.stop()


main(run, base_port_key="mosh_reroute", peering="mosh")
