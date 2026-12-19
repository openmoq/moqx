#!/usr/bin/env python3
"""test_mosh_shared_links.py — one MOSH link carries every service's Scope.

Relays A and B each run two services: "default" on listener "public" and "ops" on listener
"ops". Each service peers in its own Scope, and B dials A once. A publisher in each Scope on B
reaches a subscriber in the same Scope on A over that one link. A subscriber in the other Scope
does not see the name.

Usage: python3 test/test_mosh_shared_links.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "mosh-shared"
OPS_NAMESPACE = "mosh-shared-ops"
TIMEOUT = 3  # seconds to wait for data


def run(h):
    two_services = {
        "listeners": ["public", "ops"],
        "service_listeners": ["public"],
        "extra_services": {"ops": ["ops"]},
    }
    h.relay("A", **two_services)
    h.relay("B", upstream="A", **two_services)
    h.start()

    h.case("B holds one link to A for both services")
    h.expect_metric("A", "moqActiveSessions", "eq", 1)
    h.expect_peer_count("A", "eq", 1)

    h.case("Each Scope reaches its own publisher over the shared link")
    pub = h.actor(
        "pub", "publisher", relay="B", ns=NAMESPACE, track="date", listener="public"
    )
    ops_pub = h.actor(
        "ops-pub",
        "publisher",
        relay="B",
        ns=OPS_NAMESPACE,
        track="date",
        listener="ops",
    )
    pub.start()
    ops_pub.start()
    h.wait_namespace("A", NAMESPACE)
    h.wait_namespace("A", OPS_NAMESPACE, service="ops")
    sub = h.actor(
        "sub",
        "subscriber",
        relay="A",
        ns=NAMESPACE,
        track="date",
        timeout=TIMEOUT,
        listener="public",
    )
    ops_sub = h.actor(
        "ops-sub",
        "subscriber",
        relay="A",
        ns=OPS_NAMESPACE,
        track="date",
        timeout=TIMEOUT,
        listener="ops",
    )
    sub.run()
    h.expect_received(sub)
    ops_sub.run()
    h.expect_received(ops_sub)

    h.case("A name stays in its Scope")
    cross = h.actor(
        "cross",
        "subscriber",
        relay="A",
        ns=OPS_NAMESPACE,
        track="date",
        timeout=TIMEOUT,
        listener="public",
    )
    cross.run()
    h.expect_nothing_received(cross)
    h.expect_relay_alive("A")
    h.expect_relay_alive("B")


main(run, base_port_key="mosh_shared_links", peering="mosh")
