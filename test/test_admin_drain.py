#!/usr/bin/env python3
"""Service admission drain: HTTP contract, continuing media and refused reconnects."""

import json
import time
import urllib.error
import urllib.request

from lib.moq_harness import HarnessError, main

OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def request(relay, method="GET", path="drain?service=default", body=None, want=200):
    req = urllib.request.Request(
        f"http://localhost:{relay.admin}/{path}",
        data=body.encode() if body is not None else None,
        headers={"Content-Type": "application/json"},
        method=method,
    )
    try:
        with OPENER.open(req, timeout=5) as response:
            status, data = response.status, response.read()
    except urllib.error.HTTPError as error:
        status, data = error.code, error.read()
    if status != want:
        raise HarnessError(f"{method} /{path}: HTTP {status}, want {want}: {data!r}")
    return json.loads(data) if status == 200 else None


def require(condition, message):
    if not condition:
        raise HarnessError(message)


def wait_until(predicate, message):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.1)
    raise HarnessError(message)


def objects(actor):
    return sum(
        line[:1].isdigit()
        for line in actor.out_path.read_text(
            encoding="utf-8", errors="replace"
        ).splitlines()
    )


def run(h):
    relay = h.relay(
        "A",
        listeners=["main", "other"],
        service_listeners=["main"],
        extra_services={"other": ["other"]},
    )
    singleton = h.relay("B")
    h.start()

    h.case("Validation cannot accidentally close admission")
    expected = {"service": "default", "state": "accepting", "admitted_sessions": 0}
    require(request(relay) == expected, "unexpected initial drain status")
    for body in (
        "not-json",
        "[]",
        "null",
        '"default"',
        '{"service":true}',
        '{"service":42}',
        '{"service":"default","timeout":1}',
    ):
        request(relay, "POST", "drain", body, want=400)
        require(request(relay) == expected, "invalid request changed admission")
    request(relay, "POST", "drain", "{}", want=400)
    request(relay, path="drain", want=400)
    request(relay, "POST", "drain", '{"service":"missing"}', want=404)
    request(relay, path="drain?service=missing", want=404)
    require(request(relay) == expected, "service selection error changed admission")

    h.case("Omitting service selects the only service")
    # Exercise a normal session before permanently closing the singleton's
    # admission, so the harness can validate its access log at teardown.
    singleton_pub = h.actor(
        "singleton-pub", "publisher", relay="B", ns="singleton", track="date"
    )
    singleton_pub.start()
    h.wait_namespace("B", "singleton")
    singleton_pub.stop()
    wait_until(
        lambda: request(singleton)["admitted_sessions"] == 0,
        "singleton session remains counted",
    )
    first = request(singleton, "POST", "drain", "")
    require(
        first == {"service": "default", "state": "draining", "admitted_sessions": 0},
        "singleton admission did not close",
    )
    require(
        request(singleton, path="drain") == first,
        "drain state was lost between HTTP clients",
    )

    h.case("Accepted media continues while new sessions are refused")
    pub = h.actor("pub", "publisher", relay="A", ns="moq-date", track="date")
    pub.start()
    h.wait_namespace("A", "moq-date")
    subscribers = []
    transports = [("wt", "")]
    # Native SETUP rejection on picoquic is currently excluded by the existing
    # listener-services test too: https://github.com/openmoq/moxygen/issues/583.
    if h.quic_stack != "picoquic":
        transports.append(("quic", "--quic_transport"))
    for transport, flags in transports:
        sub = h.actor(
            f"sub-{transport}",
            "subscriber",
            relay="A",
            ns="moq-date",
            track="date",
            flags=flags,
        )
        sub.start()
        subscribers.append(sub)
    wait_until(
        lambda: all(objects(sub) > 0 for sub in subscribers), "no media before drain"
    )
    before = [objects(sub) for sub in subscribers]
    first = request(relay, "POST", "drain", '{"service":"default"}')
    require(first["state"] == "draining", "admission stayed open")
    require(
        first["admitted_sessions"] == 1 + len(subscribers), "missing accepted sessions"
    )
    require(
        request(relay, "POST", "drain", '{"service":"default"}') == first,
        "duplicate drain changed its state",
    )
    wait_until(
        lambda: all(objects(sub) > count for sub, count in zip(subscribers, before)),
        "accepted media stopped during drain",
    )
    for transport, flags in transports:
        rejected = h.actor(
            f"reconnect-{transport}",
            "subscriber",
            relay="A",
            ns="moq-date",
            track="date",
            flags=flags,
            timeout=5,
        )
        rejected.run()
        h.expect_nothing_received(rejected)
        h.expect_exited(rejected)
    require(
        request(relay) == first, "rejected SETUP changed accepted-session accounting"
    )

    h.case("Another service still admits publishers and subscribers")
    other_pub = h.actor(
        "other-pub",
        "publisher",
        relay="A",
        ns="other-date",
        track="date",
        listener="other",
    )
    other_pub.start()
    h.wait_namespace("A", "other-date", service="other")
    other_sub = h.actor(
        "other-sub",
        "subscriber",
        relay="A",
        ns="other-date",
        track="date",
        listener="other",
        timeout=2,
    )
    other_sub.run()
    h.expect_received(other_sub)
    h.expect_no_errors(other_sub)
    require(
        request(relay, path="drain?service=other")["state"] == "accepting",
        "drain affected another service",
    )

    for sub in subscribers:
        sub.stop()
        h.expect_no_errors(sub)
    pub.stop()
    other_pub.stop()
    wait_until(
        lambda: request(relay)["admitted_sessions"] == 0,
        "closed sessions remain counted",
    )
    require(request(relay)["state"] == "draining", "zero sessions reopened admission")
    h.expect_relay_alive("A")
    h.expect_relay_alive("B")


main(run, base_port_key="admin_drain")
