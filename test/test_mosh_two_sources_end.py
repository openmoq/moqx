#!/usr/bin/env python3
"""test_mosh_two_sources_end.py — a track published at two linked nodes ends after both stop.

    pub1 -> A <-> D <- pub2
            ^     ^
          subA  subD

A dials D. Each node merges its own publisher with the other node's copy, so each serves the
other a track that the other feeds. Once both publishers stop, both subscribers get PUBLISH_DONE:
the two nodes do not keep the track alive for each other.

Usage: python3 test/test_mosh_two_sources_end.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import HarnessError, main

NAMESPACE = "moshends"
TRACK = "date"
TIMEOUT = 40  # seconds that each subscriber may run


def run(h):
    h.relay("D")
    h.relay("A", upstream="D")
    h.start()

    pub1 = h.actor("pub1", "publisher", relay="A", ns=NAMESPACE, track=TRACK)
    pub2 = h.actor("pub2", "publisher", relay="D", ns=NAMESPACE, track=TRACK)
    pub1.start()
    pub2.start()
    h.wait_namespace("A", NAMESPACE)
    h.wait_namespace("D", NAMESPACE)

    h.case("Subscribers on A and D receive the track")
    sub_a = h.actor(
        "subA", "subscriber", relay="A", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub_d = h.actor(
        "subD", "subscriber", relay="D", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub_a.start()
    sub_d.start()
    h.wait_received(sub_a, 2)
    h.wait_received(sub_d, 2)

    h.case("The track ends at both nodes after both publishers stop")
    # Each node pulls the other's copy by now.
    time.sleep(3)
    pub1.stop()
    pub2.stop()
    for sub in (sub_a, sub_d):
        try:
            h.wait_actor_output(sub, r"onPublishDone")
            h._pass(f"[{sub.name}] got PUBLISH_DONE")
        except HarnessError:
            h._fail(f"[{sub.name}] still subscribed after both publishers stopped")
        sub.stop()
    for name in ("A", "D"):
        h.expect_relay_alive(name)


main(run, base_port_key="mosh_two_sources_end", peering="mosh")
