#!/usr/bin/env python3
"""test_relay_session_metrics.py — the session and connection gauges follow the
relay's clients the same way on every QUIC stack (moqx_moqActiveSessions behaves
as on the other stacks), and only the mvfstr stack exports moqx_mvfstr_* series.

Usage: python3 test/test_relay_session_metrics.py [path/to/moqx] [--save-logs [DIR]]
"""

from lib.moq_harness import main

NAMESPACE = "moq-date"
SUBSCRIBERS = 3
# The mvfstr counters reach /metrics at the stack's once-a-second harvest.
HARVEST_WAIT = 5.0


def run(h):
    stack = h.quic_stack
    h.relay("A")
    h.start()

    h.case("No client: no session and no QUIC connection")
    h.expect_metric("A", "moqActiveSessions", "eq", 0)
    h.expect_metric("A", "quicActiveConnections", "eq", 0)

    h.case("One session and one QUIC connection per client")
    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track="date")
    pub.start()
    h.wait_namespace("A", NAMESPACE)
    subs = [
        h.actor(f"sub{i}", "subscriber", relay="A", ns=NAMESPACE, track="date")
        for i in range(SUBSCRIBERS)
    ]
    for sub in subs:
        sub.start()
    h.wait_sessions_atleast("A", 1 + SUBSCRIBERS)
    h.wait_metric("A", "moqActiveSessions", "eq", 1 + SUBSCRIBERS)
    h.wait_metric("A", "quicActiveConnections", "eq", 1 + SUBSCRIBERS)

    if stack == "mvfstr":
        h.case("The mvfstr stack exports its counters as moqx_mvfstr_*")
        h.wait_metric_series("A", "moqx_mvfstr_", True, timeout=HARVEST_WAIT)
        h.wait_metric_series(
            "A", "moqx_mvfstr_pumps_total", True, timeout=HARVEST_WAIT, nonzero=True
        )
    else:
        h.case(f"{stack} exports no moqx_mvfstr_* series")
        h.wait_metric_series("A", "moqx_mvfstr_", False)

    h.case("A client that leaves ends its session and its QUIC connection")
    subs[0].stop()
    h.wait_metric("A", "moqActiveSessions", "eq", SUBSCRIBERS)
    h.wait_metric("A", "quicActiveConnections", "eq", SUBSCRIBERS)

    h.case("Both gauges return to zero when every client has left")
    for sub in subs[1:]:
        sub.stop()
    pub.stop()
    h.wait_metric("A", "moqActiveSessions", "eq", 0)
    h.wait_metric("A", "quicActiveConnections", "eq", 0)
    h.expect_relay_alive("A")


main(run, base_port_key="session_metrics")
