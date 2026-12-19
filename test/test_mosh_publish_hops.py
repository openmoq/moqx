#!/usr/bin/env python3
"""test_mosh_publish_hops.py — a PUBLISHed track crosses two MOSH hops.

Topology:
    A <- B <- C

The publisher PUBLISHes its track on A. A relay passes the track on only when it is asked
for. B and C do not hold a subscription to it until a subscriber shows up. A --publish
subscriber on C then gets a PUBLISH for it. It uses SUBSCRIBE_TRACKS, or SUBSCRIBE_NAMESPACE
before draft 18. A plain subscriber on C reaches the track through the Announcement. The B-A
link stays up throughout.

Usage: python3 test/test_mosh_publish_hops.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "mosh-push"
TRACK = "date"
TIMEOUT = 4


def run(h):
    h.relay("A")
    h.relay("B", upstream="A")
    h.relay("C", upstream="B")
    h.start()
    mark = h.relay_log_mark("B")

    h.case("The Announcement reaches C, and nothing subscribes to the track")
    pub = h.actor(
        "pub", "publisher", relay="A", ns=NAMESPACE, track=TRACK, flags="--publish"
    )
    pub.start()
    h.wait_namespace("C", NAMESPACE)
    h.expect_no_subscription("B", NAMESPACE, TRACK)
    h.expect_no_subscription("C", NAMESPACE, TRACK)

    h.case("A --publish subscriber on C receives the track two hops away")
    sub = h.actor(
        "sub",
        "subscriber",
        relay="C",
        ns=NAMESPACE,
        track=TRACK,
        flags="--publish",
        timeout=TIMEOUT,
    )
    sub.run()
    h.expect_received(sub)

    h.case("A plain subscriber on C receives the track two hops away")
    plain = h.actor(
        "plain", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    plain.run()
    h.expect_received(plain)

    h.case("B's link to A stayed up")
    h.expect_no_relay_log("B", "MOSH link down|TrackAlias already in use", since=mark)

    pub.stop()
    h.expect_relay_alive("A")
    h.expect_relay_alive("B")
    h.expect_relay_alive("C")


main(run, base_port_key="mosh_publish_hops", peering="mosh")
