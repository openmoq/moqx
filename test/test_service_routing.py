#!/usr/bin/env python3
"""test_service_routing.py — WebTransport sessions pick a service by authority and path.

Relay A has one listener and three services:

- default: any authority, prefix "/"
- live: any authority, prefix "/live/"
- host: authority 127.0.0.1:<port>, prefix "/"

- A publisher on /live/pub and a subscriber on /live/sub share "live"; a
  subscriber on /moq-relay lands in "default" and does not see the namespace.
- A publisher that connects to 127.0.0.1 lands in "host"; a subscriber on
  localhost lands in "default" and does not see the namespace.

Usage: python3 test/test_service_routing.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

LIVE_NAMESPACE = "moq-live"
HOST_NAMESPACE = "moq-host"
TIMEOUT = 2  # seconds to wait for data
NO_NAMESPACE = r"SubscribeError .*no such namespace"


def run(h):
    h.relay(
        "A",
        relay_id="routing-test",
        extra_services={"live": None, "host": None},
        service_matches={
            "live": [("{any: true}", '{prefix: "/live/"}')],
            "host": [('{exact: "127.0.0.1:{port}"}', '{prefix: "/"}')],
        },
    )
    h.start()

    h.case("Prefix path routes WebTransport sessions on any path")
    live_pub = h.actor(
        "live-pub",
        "publisher",
        relay="A",
        ns=LIVE_NAMESPACE,
        track="date",
        path="/live/pub",
    )
    live_sub = h.actor(
        "live-sub",
        "subscriber",
        relay="A",
        ns=LIVE_NAMESPACE,
        track="date",
        timeout=TIMEOUT,
        path="/live/sub",
    )
    default_sub = h.actor(
        "default-sub",
        "subscriber",
        relay="A",
        ns=LIVE_NAMESPACE,
        track="date",
        timeout=TIMEOUT,
    )
    live_pub.start()
    h.wait_namespace("A", LIVE_NAMESPACE, service="live")
    live_sub.run(until_received=True)
    h.expect_received(live_sub)
    h.expect_no_errors(live_sub)
    default_sub.run()
    h.expect_nothing_received(default_sub)
    h.expect_actor_output(default_sub, NO_NAMESPACE)

    h.case("Exact authority routes WebTransport sessions by host")
    host_pub = h.actor(
        "host-pub",
        "publisher",
        relay="A",
        ns=HOST_NAMESPACE,
        track="date",
        host="127.0.0.1",
    )
    host_sub = h.actor(
        "host-sub",
        "subscriber",
        relay="A",
        ns=HOST_NAMESPACE,
        track="date",
        timeout=TIMEOUT,
        host="127.0.0.1",
    )
    localhost_sub = h.actor(
        "localhost-sub",
        "subscriber",
        relay="A",
        ns=HOST_NAMESPACE,
        track="date",
        timeout=TIMEOUT,
    )
    host_pub.start()
    h.wait_namespace("A", HOST_NAMESPACE, service="host")
    host_sub.run(until_received=True)
    h.expect_received(host_sub)
    h.expect_no_errors(host_sub)
    localhost_sub.run()
    h.expect_nothing_received(localhost_sub)
    h.expect_actor_output(localhost_sub, NO_NAMESPACE)

    host_pub.stop()
    live_pub.stop()
    h.expect_relay_alive("A")


main(run, base_port_key="service_routing")
