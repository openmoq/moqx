#!/usr/bin/env python3
"""test_fabric_publisher_moves.py — a subscriber follows a track to a new publisher.

    pub1 -> A -+
               +- H <- C <- sub
    pub2 -> D -+

A, C and D dial the hub H. A subscriber on C receives the track from pub1 on A.
pub1 stops and pub2 starts the same track on D. The subscriber keeps receiving
without subscribing again. See docs/moq-fabric.md.

Usage: python3 test/test_fabric_publisher_moves.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "fabric-moves"
TRACK = "date"
TIMEOUT = 12  # seconds the subscriber runs, across both publishers


def run(h):
    h.relay("H")
    h.relay("A", upstream="H")
    h.relay("C", upstream="H")
    h.relay("D", upstream="H")
    h.start()

    pub1 = h.actor("pub1", "publisher", relay="A", ns=NAMESPACE, track=TRACK)
    pub1.start()
    h.wait_namespace("C", NAMESPACE)

    h.case("A subscriber on C receives the track from A")
    sub = h.actor(
        "sub", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_received(sub, 1)

    h.case("After the publisher moves to D, the subscriber keeps receiving")
    pub1.stop()
    pub2 = h.actor("pub2", "publisher", relay="D", ns=NAMESPACE, track=TRACK)
    pub2.start()
    before = h.received_count(sub)
    h.wait_received(sub, before + 2)
    sub.stop()
    h.expect_no_errors(sub)

    for name in ("H", "A", "C", "D"):
        h.expect_relay_alive(name)
    pub2.stop()


main(run, base_port_key="fabric_publisher_moves", peering="fabric")
