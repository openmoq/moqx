#!/usr/bin/env python3
"""test_admin_drain.py — POST /drain moves clients off one service, then off the whole relay.

Relay A has services "default" and "other" on listeners of the same name.
  1. "default" drains with a destination: its open subscriber and every new
     client get a GOAWAY with the new URI, and "other" keeps working.
  2. The whole relay drains without a destination: new connections to "other"
     are refused, and "default" keeps redirecting its clients.
  3. SIGTERM after that exits at once.

Relay B drains with two clients that do not respond, so its deadline closes them
(mvfst only).

Usage: python3 test/test_admin_drain.py [path/to/moqx] [--save-logs [DIR]]
"""

import signal

from lib.moq_harness import main

NAMESPACE = "moq-date"
OTHER_NAMESPACE = "moq-other"
TRACK = "date"
# An accepted subscription. One that is still being set up does not keep its
# sessions open during a drain.
SUBSCRIBED = r" SUBSCRIBE \S+ \S+ \S+ rx .* ok "
DESTINATION = "moqt://relay-b.test:4433"
# What a client prints when its QUIC connection is refused. Only the WebTransport
# client names the error: "Server busy" is mvfst's text for CONNECTION_REFUSED.
CONNECTION_REFUSED = r"Server busy|QuicTransportException: Client closed by peer"
# Far above what the test takes, so the deadline plays no part in it.
TIMEOUT_MS = 60000
# A client that leaves by itself does so at once, so a long window costs nothing.
LEAVE_TIMEOUT = 10


def run(h):
    h.relay(
        "A",
        listeners=["default", "other"],
        service_listeners=["default"],
        extra_services={"other": ["other"]},
    )
    # picoquic leaks a session that the relay closes while the client is unresponsive.
    deadline_case = h.quic_stack != "picoquic"
    if deadline_case:
        h.relay("B")
    h.start()

    def client(name, kind, listener, ns, flags="", timeout=LEAVE_TIMEOUT):
        return h.actor(
            name,
            kind,
            relay="A",
            ns=ns,
            track=TRACK,
            listener=listener,
            flags=flags,
            timeout=timeout,
        )

    h.case("An invalid request drains nothing")
    h.expect_drain("A", want=400, service="default", timeout_ms=0)
    h.expect_drain("A", want=400, service="default", destination="https://relay-b.test")
    h.expect_drain("A", want=404, service="missing", timeout_ms=TIMEOUT_MS)
    h.wait_drain("A", "default", state="accepting")
    h.wait_drain("A", "other", state="accepting")

    h.case("An open subscriber is sent to the destination")
    pub = client("pub", "publisher", "default", NAMESPACE)
    pub.start()
    h.wait_namespace("A", NAMESPACE)
    sub = client("sub", "subscriber", "default", NAMESPACE, timeout=30)
    sub.start()
    h.wait_access_log("A", SUBSCRIBED)
    h.expect_drain(
        "A", service="default", timeout_ms=TIMEOUT_MS, destination=DESTINATION
    )
    sub.wait()
    h.expect_exited(sub)
    uri = r"moqt://relay-b\.test:4433$"
    h.expect_actor_output(sub, rf"Goaway uri={uri}")
    h.wait_access_log("A", rf" GOAWAY \S+ \S+ tx {uri}")
    # Idle as soon as the subscriber leaves.
    if h.goaway_reaches_idle:
        h.wait_actor_output(pub, rf"Processing goaway uri={uri}")
    h.wait_drain("A", "default", state="drained", sessions=0, forced=0)
    pub.stop()

    h.case("A new client is sent to the destination and gets no data")
    late = client("late", "subscriber", "default", NAMESPACE)
    late.run()
    h.expect_exited(late)
    h.expect_nothing_received(late)
    if h.goaway_reaches_idle:
        h.expect_actor_output(late, rf"Goaway uri={uri}")
    # picoquic leaks a raw QUIC session that the relay closes.
    if h.quic_stack != "picoquic":
        late_quic = client(
            "late-quic", "subscriber", "default", NAMESPACE, flags="--quic_transport"
        )
        late_quic.run()
        h.expect_exited(late_quic)
        h.expect_nothing_received(late_quic)
        h.expect_actor_output(late_quic, rf"Goaway uri={uri}")

    h.case("The other service is unaffected")
    other_pub = client("other-pub", "publisher", "other", OTHER_NAMESPACE)
    other_pub.start()
    h.wait_namespace("A", OTHER_NAMESPACE, service="other")
    other_sub = client("other-sub", "subscriber", "other", OTHER_NAMESPACE, timeout=2)
    other_sub.run()
    h.expect_received(other_sub)
    h.expect_no_errors(other_sub)
    h.expect_no_actor_output(other_pub, "goaway")
    h.wait_drain("A", "other", state="accepting")

    h.case("The whole relay drains, and refuses new connections")
    h.expect_drain("A", timeout_ms=TIMEOUT_MS)
    h.wait_drain("A", "other", state="drained", sessions=0, forced=0)
    if h.goaway_reaches_idle:
        h.wait_actor_output(other_pub, r"Processing goaway uri=$")
    other_pub.stop()
    for flags in ["", "--quic_transport"]:
        refused = client(
            f"refused{flags}", "subscriber", "other", OTHER_NAMESPACE, flags=flags
        )
        refused.run()
        h.expect_exited(refused)
        h.expect_nothing_received(refused)
        h.expect_actor_output(refused, CONNECTION_REFUSED)

    h.case("A service with a destination keeps redirecting new clients")
    redirected = client("redirected", "subscriber", "default", NAMESPACE)
    redirected.run()
    h.expect_exited(redirected)
    h.expect_nothing_received(redirected)
    h.expect_no_actor_output(redirected, CONNECTION_REFUSED)
    if h.goaway_reaches_idle:
        h.expect_actor_output(redirected, rf"Goaway uri={uri}")

    h.case("SIGTERM after the drain exits at once")
    h.relay_stop("A", within=5)

    if not deadline_case:
        return
    h.case("The deadline closes clients that stay")
    stuck = [
        h.actor("stuck-pub", "publisher", relay="B", ns=NAMESPACE, track=TRACK),
        h.actor("stuck-sub", "subscriber", relay="B", ns=NAMESPACE, track=TRACK),
    ]
    stuck[0].start()
    h.wait_namespace("B", NAMESPACE)
    stuck[1].start()
    h.wait_access_log("B", SUBSCRIBED)
    for actor in stuck:
        actor.proc.send_signal(signal.SIGSTOP)
    h.expect_drain("B", service="default", timeout_ms=500)
    h.wait_drain("B", "default", state="drained", sessions=0)
    # The frozen publisher's connection can fail before the deadline, which is not forced.
    h.expect_drain_status("B", "default", "forced", "ge", 1)
    h.expect_drain_status("B", "default", "forced", "le", 2)
    for actor in stuck:
        actor.proc.send_signal(signal.SIGCONT)
        actor.stop()


main(run, base_port_key="admin_drain")
