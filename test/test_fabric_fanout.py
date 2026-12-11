#!/usr/bin/env python3
"""test_fabric_fanout.py — one fabric hub serves the same track to several edges.

              +- B <- sub_B
    pub -> A -+- C <- sub_C
              +- D <- sub_D

B, C and D dial A. Subscribers on B and C take the track at the same time and
both receive it. Once they leave, a subscriber on D joins the group that is still
open and receives it on a new stream.

A peer that joins while another peer is receiving an open subgroup waits for the
next subgroup (openmoq/moqx#1163), so sub_D starts only after B and C leave.
See docs/moq-fabric.md.

Usage: python3 test/test_fabric_fanout.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "fabric-fanout"
TRACK = "date"
TIMEOUT = 4  # seconds each subscriber runs


def run(h):
    h.relay("A")
    for name in ("B", "C", "D"):
        h.relay(name, upstream="A")
    h.start()

    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track=TRACK)
    pub.start()
    for name in ("B", "C", "D"):
        h.wait_namespace(name, NAMESPACE)

    h.case("Two edges subscribe at once and both receive the track")
    subs = [
        h.actor(
            "sub_" + name,
            "subscriber",
            relay=name,
            ns=NAMESPACE,
            track=TRACK,
            timeout=TIMEOUT,
        )
        for name in ("B", "C")
    ]
    for sub in subs:
        sub.start()
    for sub in subs:
        sub.wait()
        h.expect_received(sub)
        h.expect_no_errors(sub)

    h.case("After they leave, a third edge joins the open group")
    sub_d = h.actor(
        "sub_D", "subscriber", relay="D", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub_d.run()
    h.expect_received(sub_d)
    h.expect_no_errors(sub_d)

    h.expect_peer_count("A", "eq", 3)
    for name in ("A", "B", "C", "D"):
        h.expect_relay_alive(name)
    pub.stop()


main(run, base_port_key="fabric_fanout", peering="fabric")
