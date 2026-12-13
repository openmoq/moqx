#!/usr/bin/env python3
"""test_fabric_fanout.py — one fabric hub serves the same track to several edges.

              +- B <- sub_B
    pub -> A -+- C <- sub_C
              +- D <- sub_D

B, C and D dial A. A subscriber on each edge in turn takes the track after the
previous one has left, joins the group that is still open, and receives it on a
new stream.

The subscribers do not overlap: a peer that joins while another peer is
receiving an open subgroup waits for the next subgroup (openmoq/moqx#1163).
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

    for name in ("B", "C", "D"):
        h.case(f"A subscriber on {name} joins the open group after the last one left")
        sub = h.actor(
            "sub_" + name,
            "subscriber",
            relay=name,
            ns=NAMESPACE,
            track=TRACK,
            timeout=TIMEOUT,
        )
        sub.run()
        h.expect_received(sub)
        h.expect_no_errors(sub)

    h.expect_peer_count("A", "eq", 3)
    for name in ("A", "B", "C", "D"):
        h.expect_relay_alive(name)
    for name in ("A", "B", "C", "D"):
        h.expect_mvfstr_served(name)
    pub.stop()


main(run, base_port_key="fabric_fanout", peering="fabric")
