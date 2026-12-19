#!/usr/bin/env python3
"""test_fabric_restart.py — a fabric or MOSH path heals after its middle node restarts.

    pub -> A <- B <- C <- sub

B dials A and C dials B. B is killed and started again with the same config.
B dials A again. C notices the dead session after an idle timeout (moq-fabric's 20s,
or QUIC's under MOSH) and dials B again, the namespace reaches C again, and a new
subscriber on C is served through the restarted B. See docs/moq-fabric.md.

Usage: python3 test/test_fabric_restart.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "fabric-restart"
TRACK = "date"
TIMEOUT = 4  # seconds each subscriber runs


def run(h):
    h.relay("A")
    h.relay("B", upstream="A")
    h.relay("C", upstream="B")
    h.start()

    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track=TRACK)
    pub.start()
    h.wait_namespace("C", NAMESPACE)

    h.case("A subscriber on C is served across two fabric hops")
    sub = h.actor(
        "sub", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub.run()
    h.expect_received(sub)
    h.expect_no_errors(sub)

    h.case("After B restarts, a new subscriber on C is served through it")
    h.relay_kill("B")
    h.relay_restart("B")
    if h.fabric:
        h.wait_fabric_peers("B", "dialed", 1)
        h.wait_fabric_peers("B", "accepted", 1, timeout=30)
    else:
        # C keeps its session to the old B until the QUIC idle timeout ends it.
        h.wait_upstream_state("B", "connected")
        h.wait_peer_count("B", 1, timeout=60)
    h.wait_namespace("C", NAMESPACE)
    sub2 = h.actor(
        "sub2", "subscriber", relay="C", ns=NAMESPACE, track=TRACK, timeout=TIMEOUT
    )
    sub2.run()
    h.expect_received(sub2)
    h.expect_no_errors(sub2)

    for name in ("A", "B", "C"):
        h.expect_relay_alive(name)
    pub.stop()


main(run, base_port_key="fabric_restart")
