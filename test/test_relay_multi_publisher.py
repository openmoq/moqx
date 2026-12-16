#!/usr/bin/env python3
"""test_relay_multi_publisher.py — two publishers of one track feed its subscribers as one.

Two moqdateservers publish the same track to one relay. Their objects carry the same IDs, so
the subscriber gets each second once while both publish, and keeps getting them when one leaves.
Each case runs with the publishers sending PUBLISH, and with them sending only PUBLISH_NAMESPACE
so the relay pulls the track from one and subscribes the other as a standby.

Usage: python3 test/test_relay_multi_publisher.py [path/to/moqx] [--save-logs [DIR]]
"""

import time

from lib.moq_harness import main

TRACK = "date"
# Time for a PUBLISH to follow its PUBLISH_NAMESPACE to the relay and join the track.
SETTLE = 2
STYLES = {"publish": "--publish", "namespace": ""}


def publishers(h, tag, ns, flags):
    return [
        h.actor(
            f"{tag}-pub{i}", "publisher", relay="A", ns=ns, track=TRACK, flags=flags
        )
        for i in (1, 2)
    ]


def subscriber(h, name, ns, timeout):
    return h.actor(name, "subscriber", relay="A", ns=ns, track=TRACK, timeout=timeout)


def start_in_order(h, ns, pubs):
    """Each publisher reaches the relay before the next starts."""
    for count, pub in enumerate(pubs, start=1):
        pub.start()
        h.wait_routes("A", ns, count)
    time.sleep(SETTLE)


def expect_seamless(h, sub):
    h.expect_received(sub)
    h.expect_each_second_once(sub)
    h.expect_no_errors(sub)
    h.expect_no_actor_output(sub, "onPublishDone")


def redundancy(h, style, flags):
    tag = f"{style}-redundant"
    ns = f"moq-date-{tag}"
    h.case(f"{style}: two publishers feed one subscriber, and the second can leave")
    pub1, pub2 = publishers(h, tag, ns, flags)
    start_in_order(h, ns, [pub1, pub2])
    sub = subscriber(h, f"{tag}-sub", ns, timeout=10)
    sub.start()
    h.wait_received(sub, 3)
    # A second publisher that replaced the first would end the track here.
    pub2.stop()
    sub.wait()
    expect_seamless(h, sub)
    pub1.stop()


def make_before_break(h, style, flags):
    tag = f"{style}-mbb"
    ns = f"moq-date-{tag}"
    h.case(f"{style}: a second publisher joins, then the first leaves")
    pub1, pub2 = publishers(h, tag, ns, flags)
    start_in_order(h, ns, [pub1])
    sub = subscriber(h, f"{tag}-sub", ns, timeout=10)
    sub.start()
    h.wait_received(sub, 2)
    pub2.start()
    h.wait_routes("A", ns, 2)
    time.sleep(SETTLE)
    pub1.stop()
    sub.wait()
    expect_seamless(h, sub)
    pub2.stop()


def make_after_break(h, style, flags):
    tag = f"{style}-mab"
    ns = f"moq-date-{tag}"
    h.case(f"{style}: the first publisher leaves before a second arrives")
    pub1, pub2 = publishers(h, tag, ns, flags)
    start_in_order(h, ns, [pub1])
    first = subscriber(h, f"{tag}-first", ns, timeout=10)
    first.start()
    h.wait_received(first, 2)
    pub1.stop()
    # The track ends with its last publisher, and a new one starts it again.
    h.wait_actor_output(first, "onPublishDone")
    first.wait()
    pub2.start()
    h.wait_routes("A", ns, 1)
    second = subscriber(h, f"{tag}-second", ns, timeout=4)
    second.run()
    h.expect_received(second)
    h.expect_each_second_once(second)
    h.expect_no_errors(second)
    pub2.stop()


def run(h):
    h.relay("A")
    h.start()
    for style, flags in STYLES.items():
        redundancy(h, style, flags)
        make_before_break(h, style, flags)
        make_after_break(h, style, flags)


main(run, base_port_key="multi_publisher")
