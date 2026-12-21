#!/usr/bin/env python3
"""test_fabric_metric_failover.py — fabric picks the cheaper path, then fails over.

    pub -> A -+- B -----+- D <- sub
              +- C -----+

B and C dial A. D dials both, with session metric 300 toward B and 150 toward C,
so D reaches A more cheaply through C. A subscriber on D must be served through
C: D's subscribe reaches both B and C, but only the session that carries data
opens a stream beyond the control stream. Once D removes its peer C through the
admin API, a new subscriber on D must be served through B. See
docs/moq-fabric.md.

Fails today: after the removal, A and C keep routing D through each other, so
the new subscription can follow the dead route through C (Quicr/moq-fabric#38).
The first path can also go through B.

Usage: python3 test/test_fabric_metric_failover.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "fabric-metric"
TRACK = "date"
TIMEOUT = 4  # seconds each subscriber runs


def run(h):
    h.relay("A", relay_id="A")
    h.relay("B", upstream="A", relay_id="B")
    h.relay("C", upstream="A", relay_id="C")
    h.relay("D", upstreams=[("B", 300), ("C", 150)], relay_id="D")
    h.start()

    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track=TRACK)
    pub.start()
    h.wait_namespace("D", NAMESPACE)

    h.case("A subscription on D takes the cheaper path through C")
    sub = h.actor(
        "sub", "subscriber", relay="D", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.start()
    h.wait_fabric_peer_field("C", "D", "active_streams", "ge", 2)
    h.expect_fabric_peer_field("B", "D", "active_streams", "eq", 1)
    sub.wait()
    h.expect_received(sub)
    h.expect_no_errors(sub)

    h.case("After D removes its peer C, a new subscription on D goes through B")
    c = h.relay_of("remove-peer", "C")
    h.expect_admin_post(
        "D", "fabric/remove-peer", body={"host": "127.0.0.1", "port": c.admin}
    )
    h.wait_fabric_peers("D", "dialed", 1)
    h.wait_namespace("D", NAMESPACE)
    sub2 = h.actor(
        "sub2", "subscriber", relay="D", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub2.start()
    h.wait_fabric_peer_field("B", "D", "active_streams", "ge", 2)
    sub2.wait()
    h.expect_received(sub2)
    h.expect_no_errors(sub2)

    for name in ("A", "B", "C", "D"):
        h.expect_relay_alive(name)
    pub.stop()


main(run, base_port_key="fabric_metric_failover", peering="fabric")
