#!/usr/bin/env python3
"""test_relay_reopen_logs.py — SIGUSR1 and POST /reopen_logs reopen the access log.

Each case moves the access log aside, as logrotate does, and expects the relay to write
the next subscriber's lines to a new file at the configured path.

Usage: python3 test/test_relay_reopen_logs.py [path/to/moqx] [--save-logs [DIR]]
"""

import signal

from lib.moq_harness import main

NAMESPACE = "moq-date"
TIMEOUT = 2  # seconds to wait for data


def subscribe(h, name):
    sub = h.actor(
        name, "subscriber", relay="A", ns=NAMESPACE, track="date", timeout=TIMEOUT
    )
    sub.run()
    h.expect_received(sub)
    h.expect_no_errors(sub)


def rotate(h, suffix):
    path = h.access_log_path("A")
    path.rename(path.with_name(f"{path.name}.{suffix}"))


def run(h):
    h.relay("A")
    h.start()

    pub = h.actor("pub", "publisher", relay="A", ns=NAMESPACE, track="date")
    pub.start()
    h.wait_namespace("A", NAMESPACE)

    h.case("SIGUSR1 reopens a moved access log")
    rotate(h, 1)
    h.relay_signal("A", signal.SIGUSR1)
    h.wait_relay_log("A", "Received SIGUSR1, reopening the access log")
    subscribe(h, "sub1")
    h.wait_access_log("A", r"pop=A SUBSCRIBE ")

    h.case("POST /reopen_logs reopens a moved access log")
    rotate(h, 2)
    h.expect_admin_post("A", "reopen_logs")
    subscribe(h, "sub2")
    h.wait_access_log("A", r"pop=A SUBSCRIBE ")

    h.case("The relay keeps running")
    h.expect_relay_alive("A")

    pub.stop()
    h.expect_mvfstr_served("A")


main(run, base_port_key="reopen_logs")
