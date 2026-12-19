#!/usr/bin/env python3
"""test_mosh_pass_through.py — a node shares its leg toward a source with the nodes past it.

    pub -> A <- C <- E
               ^    ^
             subC  subE

C dials A, and E dials C. A subscriber on C and one on E both receive the track from A. Both
read it through C's one subscription toward A.

Usage: python3 test/test_mosh_pass_through.py [path/to/moqx] [--save-logs [DIR]]
"""

import re
import time

from lib.moq_harness import _lines, main

NAMESPACE = "moshpass"
TRACK = "date"
TIMEOUT = 20  # seconds that each subscriber runs


def subscribes_for_track(h, relay, direction):
    pattern = re.compile(
        rf" SUBSCRIBE \S+ \d+ \d+ {direction} \d+ {NAMESPACE}--{TRACK} "
    )
    return sum(1 for line in _lines(h.access_log_path(relay)) if pattern.search(line))


def run(h):
    h.relay("A")
    h.relay("C", upstream="A")
    h.relay("E", upstream="C")
    h.start()

    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track=TRACK)
    pub.start()
    h.wait_namespace("E", NAMESPACE)

    h.case("Subscribers on C and E receive the track from A")
    sub_c = h.actor(
        "subC", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub_e = h.actor(
        "subE", "subscriber", relay="E", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub_c.start()
    h.wait_received(sub_c, 1)
    sub_e.start()
    h.wait_received(sub_e, 1)

    h.case("A serves the track to C once")
    # Access logs flush in batches.
    time.sleep(2)
    count = subscribes_for_track(h, "A", "rx")
    if count == 1:
        h._pass("[A] one SUBSCRIBE for the track")
    else:
        h._fail(f"[A] {count} SUBSCRIBEs for the track, want 1")

    sub_c.stop()
    sub_e.stop()
    h.expect_no_errors(sub_c)
    h.expect_no_errors(sub_e)
    for name in ("A", "C", "E"):
        h.expect_relay_alive(name)
    pub.stop()


main(run, base_port_key="mosh_pass_through", peering="mosh")
