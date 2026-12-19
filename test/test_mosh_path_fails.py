#!/usr/bin/env python3
"""test_mosh_path_fails.py — the path to a source fails, and another path takes over.

    pub -> A <- C <-(1)--+
           ^             +- E <- sub
           +---- D <-(10)+

C and D dial A, and E dials C at cost 1 and D at cost 10. The subscriber on E reads the track
through C. C dies, with no other leg open: make-after-break. E subscribes again through D, and
the subscriber keeps its subscription. Objects during the switch may be missed; none repeat.

Usage: python3 test/test_mosh_path_fails.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "moshpathfails"
TRACK = "date"
TIMEOUT = 60  # seconds that the subscriber may run
FAST = ["--interval_ms=50", "--mode=spo"]


def run(h):
    h.relay("A")
    h.relay("C", upstream="A")
    h.relay("D", upstream="A")
    h.relay("E", upstreams=[("C", 1), ("D", 10)])
    h.start()

    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track=TRACK, flags=FAST)
    pub.start()
    h.wait_namespace("E", NAMESPACE)

    h.case("The subscriber on E receives the track through C")
    sub = h.actor(
        "sub", "subscriber", relay="E", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 20)

    h.case("C dies, and the subscriber keeps receiving through D")
    h.relay_kill("C")
    before = h.received_count(sub)
    h.wait_received(sub, before + 40)
    if sub.proc is not None and sub.proc.poll() is None:
        h._pass("[sub] still subscribed after the path failed")
    else:
        h._fail("[sub] lost its subscription when the path failed")
    sub.stop()
    h.expect_no_errors(sub)
    for name in ("A", "D", "E"):
        h.expect_relay_alive(name)
    pub.stop()


main(run, base_port_key="mosh_path_fails", peering="mosh")
