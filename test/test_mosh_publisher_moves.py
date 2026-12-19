#!/usr/bin/env python3
"""test_mosh_publisher_moves.py — a live subscription follows its track to a new publisher.

    pub1 -> A <-+
                +- C <- sub
    pub2 -> D <-+

C dials A and D. A subscriber on C receives the track from pub1 on A. pub2 starts the same
track on D before pub1 stops: make-before-break. C holds a standby subscription toward D and
hands over to it, so the subscriber keeps its subscription and keeps receiving.

Usage: python3 test/test_mosh_publisher_moves.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import main

NAMESPACE = "mosh-moves"
TRACK = "date"
TIMEOUT = 40  # seconds that the subscriber runs, across both publishers


def run(h):
    h.relay("A")
    h.relay("D")
    h.relay("C", upstreams=["A", "D"])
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

    h.case("pub2 starts the track on D, then pub1 stops")
    pub2 = h.actor("pub2", "publisher", relay="D", ns=NAMESPACE, track=TRACK)
    pub2.start()
    # D's Announcement reaches C, and C opens a standby leg toward D.
    time.sleep(3)
    pub1.stop()
    # pub1's last objects arrive within a second or two. Objects after that come from pub2.
    time.sleep(2)
    before = h.received_count(sub)

    h.case("The subscriber keeps its subscription and receives from D")
    h.wait_received(sub, before + 3)
    if sub.proc is not None and sub.proc.poll() is None:
        h._pass("[sub] still subscribed after the move")
    else:
        h._fail("[sub] exited during the move")
    sub.stop()
    h.expect_no_errors(sub)

    for name in ("A", "C", "D"):
        h.expect_relay_alive(name)
    pub2.stop()


main(run, base_port_key="mosh_publisher_moves", peering="mosh")
