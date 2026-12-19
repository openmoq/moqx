#!/usr/bin/env python3
"""moq_harness.py — declarative topology harness for moqx integration tests.

Import it, declare a topology, start it, act, assert:

    from lib.moq_harness import main

    def run(h):
        h.relay("A")
        h.relay("B", upstream="A")
        h.start()
        pub = h.actor("pub", "publisher",  relay="A", ns="moq-date", track="date")
        sub = h.actor("sub", "subscriber", relay="B", ns="moq-date", track="date",
                      timeout=2)
        pub.start()
        h.wait_sessions_atleast("A", "+1")
        sub.run()
        h.expect_received(sub)

    main(run, base_port_key="chain")

Relays may form a cycle: `upstream` may name a relay declared later, and start()
brings every relay up before waiting for any of them to peer. See
docs/moq-cluster.md.

Assertions are soft — they tally into Harness.failures and main() decides the
exit status, so one failure does not hide the rest of the run.

Usage: python3 test/test_relay_<name>.py [path/to/moqx] [--save-logs [DIR]]
"""

from __future__ import annotations

import argparse
import contextlib
import http.client
import json
import operator
import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path
from string import Template

from .shellvars import read_shell_vars

_LIB_DIR = Path(__file__).resolve().parent
_TEST_DIR = _LIB_DIR.parent
_REPO = _TEST_DIR.parent

READY_TIMEOUT = 15.0
POLL_INTERVAL = 0.1
# /state streams as the walk produces it, so a big topology under a sanitizer
# can take a while to finish a response that started promptly.
ADMIN_TIMEOUT = 5.0
ACTOR_GRACE = 2.0
# How long wait() polls for a subscriber to log that it is running.
STARTUP_TIMEOUT = 5.0
# Longer than the relay's own 10s teardown watchdog, so a relay that trips the
# watchdog reports its _Exit(1) rather than being SIGKILLed here and blamed for
# a hang it already diagnosed. The watchdog starts only after the drain, so a
# relay's own wait is this plus its drain timeout (see _term_timeout).
RELAY_TERM_TIMEOUT = 15.0
# The block each ctest variant takes from its test's span in test_ports.sh.
PORTS_PER_TEST = 10
PORT_SLOTS = 20

# urllib honours $http_proxy and does not exempt loopback, so a proxied dev box
# or CI runner would send every admin call to the proxy and see it time out.
_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))

_OPS = {
    "ge": operator.ge,
    "gt": operator.gt,
    "eq": operator.eq,
    "lt": operator.lt,
    "le": operator.le,
}


class HarnessError(Exception):
    """A setup or usage error. Aborts the run; assertions do not."""


_ACTOR_ERROR = re.compile(r"SubscribeError|Fetch.*failed", re.IGNORECASE)
# moqtextclient logs this once it has started, before it connects.
_SUBSCRIBER_RUNNING = re.compile(r"MoQTextClient\.cpp:\d+\] run$")


def _lines(path):
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return []


def _peers(service):
    """A /state service's downstream_peers, or [] when absent or malformed."""
    peers = _dig(service, "downstream_peers")
    return peers if isinstance(peers, list) else []


def _data_lines(lines):
    """Subscriber output lines carrying an object; each starts with a digit."""
    return [line for line in lines if line[:1].isdigit()]


_SANITIZER_REPORT = re.compile(r"(ERROR|WARNING): \w+Sanitizer")


def _tail(path, count):
    return _lines(path)[-count:]


def _dig(obj, *path):
    # obj["a"]["b"]["c"] for _dig(obj, "a", "b", "c"), but None instead of
    # raising when any level is missing or is not a dict.
    for key in path:
        if not isinstance(obj, dict) or key not in obj:
            return None
        obj = obj[key]
    return obj


def _canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"))


def _as_flags(flags):
    if flags is None:
        return []
    if isinstance(flags, str):
        return shlex.split(flags)
    return list(flags)


# "+n" is relative to the post-start() baseline, a bare n is absolute. Negative
# targets are excluded by construction: the wait is a floor, so ">= -1" is
# satisfied before it starts and would pass without waiting for anything.
_SESSION_TARGET = re.compile(r"^(\+)?([0-9]+)$")


def _session_target(context, baseline, want):
    """Resolve a session-count wait target to an absolute count."""
    if isinstance(want, int) and not isinstance(want, bool) and want >= 0:
        return want
    match = _SESSION_TARGET.match(want) if isinstance(want, str) else None
    if match is None:
        raise HarnessError(
            f'{context}: want must be a non-negative count or "+n" relative '
            f"to the baseline, not {want!r}"
        )
    value = int(match.group(2))
    return baseline + value if match.group(1) else value


def _cmp(lhs, op, rhs):
    try:
        compare = _OPS[op]
    except KeyError:
        raise HarnessError(f"unknown comparison operator: {op}") from None
    return compare(float(lhs), float(rhs))


def _reap(proc, timeout):
    """Wait for a terminating process, SIGKILLing it if it outlasts <timeout>."""
    try:
        return proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        return proc.wait()


def _until(timeout):
    """Yield once per poll attempt until <timeout> elapses.

    Pairs with for/else: break or return on success, and the else clause runs
    exactly when the wait ran out of time.
    """
    deadline = time.monotonic() + timeout
    while True:
        yield
        if time.monotonic() >= deadline:
            return
        time.sleep(POLL_INTERVAL)


def _port_free(port, socktype):
    """True if nothing holds <port> on ::.

    Replaces `ss -uln`/`ss -tln`, which does not exist on macOS or BSD — there
    the shell harness's `2>/dev/null` turned the whole check into a no-op.

    SO_REUSEPORT is deliberately never set: it only takes effect when *every*
    socket on the address sets it, so a plain bind still gets EADDRINUSE against
    an mvfst listener. SO_REUSEADDR is set for TCP only, matching what the admin
    server itself does — without it a previous run's TIME_WAIT sockets would
    read as "in use", and with it an actively listening socket still does.
    """
    try:
        sock = socket.socket(socket.AF_INET6, socktype)
    except OSError as error:
        raise HarnessError(
            f"cannot open an IPv6 socket for the port pre-flight check ({error}) "
            "— these tests need IPv6 loopback"
        ) from error
    with sock:
        with contextlib.suppress(OSError):
            sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
        if socktype == socket.SOCK_STREAM:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock.bind(("::", port))
        except OSError:
            return False
        return True


# $-substitution rather than str.format: the config is YAML full of literal
# braces, which .format() would need doubled throughout.
_CONFIG_HEAD = Template(
    """\
relay_id: "$relay_id"
threads: 2
use_relay_thread: true
use_local_forwarders: true
listeners:
"""
)

_CONFIG_LISTENER = Template(
    """\
  $name:
$quic_stack_line
    udp:
      socket:
        address: "::"
        port: $listen
$tls_block
    moqt_versions: $moqt_versions
"""
)

_CONFIG_SERVICE = Template(
    """\
  $service:
$service_listeners_line
    match:
$match_lines
    cache:
      enabled: false
      max_tracks: 100
      max_groups_per_track: 3
    max_subscription_buffer_kb: 51200
"""
)

# Override to exercise the picoquic listener stack instead of the mvfst
# default: MOQ_HARNESS_QUIC_STACK=picoquic. Picoquic rejects `insecure: true`
# (openmoq/moxygen#176), so this also switches the listener to a real,
# harness-generated cert.
_QUIC_STACK = os.environ.get("MOQ_HARNESS_QUIC_STACK", "mvfst")
# drain.timeout_ms for relays that set none: short, so the SIGTERM at
# every test's teardown does not sit out the relay's 5s default. 0 on
# picoquic, which leaks a raw QUIC session that the relay closes, as a drain
# does to its relay links.
DEFAULT_DRAIN_TIMEOUT_MS = 1000 if _QUIC_STACK != "picoquic" else 0


_DEFAULT_MATCH = '      - authority: {any: true}\n        path: {prefix: "/"}\n'


# MOQ_HARNESS_PEERING=fabric makes each upstream link a fabric peer that the downstream relay dials.
# MOQ_HARNESS_PEERING=mosh makes each upstream link a MOSH peer that the downstream relay dials.
_PEERING = os.environ.get("MOQ_HARNESS_PEERING", "cluster")


def _harness_cert(tmpdir: Path) -> tuple[Path, Path]:
    cert = tmpdir / "harness-cert.pem"
    key = tmpdir / "harness-key.pem"
    if not cert.exists():
        subprocess.run(
            [
                "openssl",
                "req",
                "-x509",
                "-newkey",
                "rsa:2048",
                "-nodes",
                "-keyout",
                str(key),
                "-out",
                str(cert),
                "-days",
                "1",
                "-subj",
                "/CN=localhost",
                "-addext",
                "subjectAltName=DNS:localhost",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    return cert, key


def _tls_config(tmpdir: Path) -> tuple[str, str]:
    if _QUIC_STACK != "picoquic":
        return "", "    tls:\n      insecure: true\n"
    cert, key = _harness_cert(tmpdir)
    return (
        "    quic_stack: picoquic\n",
        f'    tls:\n      insecure: false\n      cert_file: "{cert}"\n      key_file: "{key}"\n',
    )


_CONFIG_UPSTREAM = Template(
    """\
    upstream:
      url: "moqt://localhost:$port/moq-relay"
      tls:
        insecure: true
      idle_timeout_ms: 60000
"""
)

_CONFIG_UPSTREAMS_ENTRY = Template(
    """\
      - url: "moqt://localhost:$port/moq-relay"
        tls:
          insecure: true
        idle_timeout_ms: 60000
        relay_cost: $relay_cost
"""
)

_CONFIG_MOSH_PEER = Template(
    """\
    - url: "moqt://localhost:$port/moq-relay"
      tls:
        insecure: true
      idle_timeout_ms: 60000
      cost: $cost
"""
)

# Fabric binds the admin port number on UDP. The admin server holds it only on TCP.
_CONFIG_FABRIC = Template(
    """\
fabric:
  listen_port: $port
  check_interval_ms: 2000
  tls:
    cert_file: "$cert"
    key_file: "$key"
"""
)

_CONFIG_FABRIC_PEER = Template(
    """\
    - host: "127.0.0.1"
      port: $port
$metric_line"""
)

_CONFIG_ADMIN = Template(
    """\
admin:
  port: $port
  address: "::"
  plaintext: true
"""
)

# Every relay writes an access log next to its config. --save-logs keeps it, along with
# the relay's other logs.
_CONFIG_ACCESS_LOG = Template(
    """\
logging:
  access_log:
    vars: { pop: $pop }
    sinks:
      - name: harness
        file: "$path"
        format:
          session: "$$schema $$time pop=$$pop $$event $$relay_id $$session $$opened $$peer $$local $$peer_class $$service $$authority $$path $$upstream $$version $$status $$latency_ms $$error_class $$error_code $$reason $$duration_ms $$requests"
          request: "$$schema $$time pop=$$pop $$event $$relay_id $$session $$version $$dir $$req $$ftn $$alias $$status $$latency_ms $$error_class $$error_code $$reason $$end_reason $$age_ms $$largest $$objects $$bytes $$groups $$ttfo_ms"
          periodic: "$$schema $$time pop=$$pop $$event $$relay_id $$session $$dir $$req $$ftn $$interval_start $$interval_ms $$d_objects $$d_bytes $$d_groups $$d_subgroups $$d_datagrams $$objects $$bytes $$groups $$age_ms"
          event:
            FETCH: "$$schema $$time pop=$$pop $$event $$relay_id $$session $$version $$dir $$req $$ftn $$fetch_type $$start $$end $$status $$latency_ms $$error_code $$reason $$end_reason $$fetch_ms $$objects $$bytes $$ttfo_ms"
            GOAWAY: "$$schema $$time pop=$$pop $$event $$relay_id $$session $$dir $$goaway_uri"
service_defaults:
  access_log:
    periodic_interval_ms: 1000
    sinks:
      - { name: harness, events: [session, request, periodic, messages] }
"""
)


@dataclass
class Relay:
    name: str
    listen: int
    admin: int
    upstream: str | None
    upstreams: list[str]
    relay_id: str
    # Listener name -> port; the first entry listens on `listen`.
    listeners: dict[str, int]
    # Listener names the default service is bound to; None leaves it on all.
    service_listeners: list[str] | None = None
    # Further service name -> the listeners it is bound to (None = all).
    extra_services: dict[str, list[str] | None] = field(default_factory=dict)
    # Service name -> its (authority, path) match rules; absent = the default rule.
    service_matches: dict[str, list[tuple[str, str]]] = field(default_factory=dict)
    # The config's drain section; timeout_ms defaults to DEFAULT_DRAIN_TIMEOUT_MS.
    drain: dict = field(default_factory=dict)
    proc: subprocess.Popen | None = None
    config_path: Path | None = None
    log_path: Path | None = None
    baseline: int = 0
    killed: bool = False
    stopped: bool = False


@dataclass
class Actor:
    harness: Harness
    name: str
    kind: str
    relay: str
    ns: str
    track: str
    flags: list[str]
    timeout: float
    out_path: Path
    listener: str | None = None  # None = the relay's first listener
    host: str = "localhost"
    path: str = "/moq-relay"
    proc: subprocess.Popen | None = None
    deadline: float | None = None
    # None until wait() or stop() ends the actor; False when either had to terminate it.
    exited: bool | None = None

    def argv(self):
        relay = self.harness.relay_of(f"actor {self.name}", self.relay)
        port = relay.listeners[self.listener] if self.listener else relay.listen
        url = f"https://{self.host}:{port}{self.path}"
        moqbin = self.harness.moqbin
        if self.kind == "publisher":
            argv = [
                str(moqbin / "moqdateserver"),
                f"--relay_url={url}",
                f"--ns={self.ns}",
                f"--versions={self.harness.client_version}",
                "--insecure",
            ]
        else:
            argv = [
                str(moqbin / "moqtextclient"),
                f"--connect_url={url}",
                f"--track_namespace={self.ns}",
                f"--track_name={self.track}",
                f"--versions={self.harness.client_version}",
                "--insecure",
            ]
        return argv + self.flags

    def start(self):
        if self.proc is not None:
            raise HarnessError(f"actor_start: '{self.name}' already started")
        self.exited = None
        with open(self.out_path, "wb") as out:
            self.proc = subprocess.Popen(
                self.argv(), stdout=out, stderr=subprocess.STDOUT
            )
        # Stamped at spawn, not in wait(), so an actor started early and waited
        # on late gets the window the test declared rather than a fresh one.
        #
        # Unlike `timeout N cmd &`, nothing signals the child at N: the deadline
        # only bounds how long wait() blocks, so an actor whose wait() is
        # deferred past its deadline lives until wait() runs. expect_exited counts
        # an actor that ended on its own before a late wait() as exited.
        self.deadline = time.monotonic() + self.timeout if self.timeout > 0 else None

    def wait(self):
        """Wait for a started actor.

        The status is not an assertion — an actor with a timeout is expected to
        be killed at its deadline, the way `timeout` reaps one at 124. Use
        expect_received; for an actor that should end on its own, expect_exited.
        """
        if self.proc is None:
            raise HarnessError(f"actor_wait: '{self.name}' was never started")
        if self.deadline is None:
            self.proc.wait()
            self.exited = True
        else:
            self._extend_past_startup()
            try:
                self.proc.wait(timeout=max(0.0, self.deadline - time.monotonic()))
                self.exited = True
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                _reap(self.proc, ACTOR_GRACE)
                self.exited = False
        self.proc = None
        self.deadline = None

    def _extend_past_startup(self):
        """Restart a subscriber's window once it logs that it is running.

        Sanitizer startup under load can take most of a short window. A subscriber that is already
        running when wait() starts keeps its spawn deadline.
        """

        def running():
            return any(
                _SUBSCRIBER_RUNNING.search(line) for line in _lines(self.out_path)
            )

        if self.kind == "publisher" or running():
            return
        for _ in _until(STARTUP_TIMEOUT):
            if self.proc.poll() is not None:
                return
            if running():
                self.deadline = max(self.deadline, time.monotonic() + self.timeout)
                return

    def run(self):
        self.start()
        self.wait()

    def stop(self):
        if self.proc is None:
            return
        self.exited = self.proc.poll() is not None
        self.proc.terminate()
        _reap(self.proc, ACTOR_GRACE)
        self.proc = None
        self.deadline = None


class Harness:
    def __init__(self, binary, moqbin, base_port, tmpdir, relay_log_args, peering):
        self.binary = binary
        self.moqbin = moqbin
        self.base_port = base_port
        self.tmpdir = tmpdir
        self.relay_log_args = list(relay_log_args)
        versions = read_shell_vars(_TEST_DIR / "test_versions.sh")
        if "MOQT_TEST_VERSIONS" not in versions:
            raise HarnessError(
                "MOQT_TEST_VERSIONS is not declared in test/test_versions.sh"
            )
        self.moqt_versions = versions["MOQT_TEST_VERSIONS"]
        self.client_version = os.environ.get(
            "MOQ_HARNESS_MOQT_VERSION"
        ) or versions.get("MOQT_CLIENT_VERSION", "")
        if not self.client_version:
            raise HarnessError(
                "MOQT_CLIENT_VERSION is not declared in test/test_versions.sh"
            )
        self.quic_stack = _QUIC_STACK
        if peering not in ("cluster", "fabric", "mosh"):
            raise HarnessError(
                f"MOQ_HARNESS_PEERING={peering}: want cluster, fabric or mosh"
            )
        self.fabric = peering == "fabric"
        self.mosh = peering == "mosh"
        # picoquic does not report acks, so a relay closes a session with no open
        # requests without waiting for the client to receive its GOAWAY.
        self.goaway_reaches_idle = self.quic_stack != "picoquic"
        # Every relay gives a service name the same scope_id.
        self._scope_ids: dict[str, int] = {}
        self.relays: dict[str, Relay] = {}
        self.actors: dict[str, Actor] = {}
        self.failures = 0
        self.started = False
        self._port_counter = 0
        self._cleaned = False
        self._admin_error = None

    # ── Reporting ──────────────────────────────────────────────────────────────
    def _fail(self, message):
        print("FAIL: " + message, file=sys.stderr)
        self.failures += 1

    def _pass(self, message):
        print("PASS: " + message)

    def case(self, title):
        print()
        print(f"── {title} ──")

    # ── Lookup ─────────────────────────────────────────────────────────────────
    def relay_of(self, context, name):
        relay = self.relays.get(name)
        if relay is None:
            raise HarnessError(f"{context}: unknown relay '{name}'")
        return relay

    @staticmethod
    def _link_name(link):
        return link[0] if isinstance(link, tuple) else link

    @staticmethod
    def _link_and_cost(link, default):
        """A link is a relay name, or a (name, cost) tuple."""
        return link if isinstance(link, tuple) else (link, default)

    @classmethod
    def _links(cls, relay):
        if relay.upstream:
            return [relay.upstream]
        return [cls._link_name(link) for link in relay.upstreams]

    def _expected_peers(self, target):
        return sum(self._links(r).count(target) for r in self.relays.values())

    # ── Topology declaration ───────────────────────────────────────────────────
    def relay(
        self,
        name,
        *,
        upstream=None,
        upstreams=None,
        relay_id=None,
        listeners=None,
        service_listeners=None,
        extra_services=None,
        service_matches=None,
        drain=None,
    ):
        """Declare a relay.

        - upstream: writes the single-upstream form; upstreams: writes a list.
          An `upstreams` entry is a relay name, or (name, relay_cost). Under
          fabric the number is the peer's session metric.
        - listeners: listener names. Default: one, named after the relay.
        - Peers, and actors without a listener, connect to the first listener.
        - Extra listeners take the ports after the admin port.
        - service_listeners: binds the default service to these listeners only.
        - extra_services: service name -> listeners, or None for all of them.
          Each gets the default service's match rule unless service_matches
          gives it its own.
        - service_matches: service name -> (authority, path) YAML flow
          mappings, such as ('{exact: "127.0.0.1:{port}"}', '{prefix: "/"}').
          "{port}" becomes the relay's first listener port.
        - drain: the config's drain section. timeout_ms defaults to
          DEFAULT_DRAIN_TIMEOUT_MS.
        """
        if self.started:
            raise HarnessError(f"relay {name}: declared after start()")
        if name in self.relays:
            raise HarnessError(f"relay: duplicate relay '{name}'")
        if upstream and upstreams:
            raise HarnessError(f"relay {name}: upstream and upstreams are exclusive")
        names = list(listeners) if listeners else [name]
        if len(set(names)) != len(names):
            raise HarnessError(f"relay {name}: duplicate listener name")
        bound = list(service_listeners or [])
        extra = {
            svc: None if on is None else list(on)
            for svc, on in (extra_services or {}).items()
        }
        if "default" in extra:
            raise HarnessError(f"relay {name}: extra_services may not name default")
        matches = {svc: list(rules) for svc, rules in (service_matches or {}).items()}
        unknown_matches = set(matches) - {"default"} - set(extra)
        if unknown_matches:
            raise HarnessError(
                f"relay {name}: service_matches names unknown services "
                f"{sorted(unknown_matches)}"
            )
        for label, on in [("service_listeners", bound)] + [
            (f"extra_services[{svc}]", on)
            for svc, on in extra.items()
            if on is not None
        ]:
            if len(set(on)) != len(on):
                raise HarnessError(f"relay {name}: duplicate {label} name")
            unknown = set(on) - set(names)
            if unknown:
                raise HarnessError(f"relay {name}: unknown {label} {sorted(unknown)}")
        # Services on the default match rule collide when they share a listener.
        owner = {}
        default_on = names if service_listeners is None else bound
        for svc, on in [("default", default_on)] + list(extra.items()):
            if svc in matches:
                continue
            for listener in names if on is None else on:
                if listener in owner:
                    raise HarnessError(
                        f"relay {name}: services {owner[listener]} and {svc} share "
                        f"listener '{listener}'; their identical match rules collide"
                    )
                owner[listener] = svc
        if self._port_counter + 1 + len(names) > PORTS_PER_TEST:
            raise HarnessError(
                f"relay {name}: the topology needs more than the "
                f"{PORTS_PER_TEST} ports claimed in test_ports.sh"
            )
        listen = self.base_port + self._port_counter
        ports = [listen] + [listen + 1 + i for i in range(1, len(names))]
        self._port_counter += 1 + len(names)
        entry = Relay(
            name=name,
            listen=listen,
            admin=listen + 1,
            upstream=upstream,
            upstreams=list(upstreams or []),
            relay_id=relay_id if relay_id else f"{name}-test",
            listeners=dict(zip(names, ports)),
            service_listeners=bound if service_listeners is not None else None,
            extra_services=extra,
            service_matches=matches,
            drain={"timeout_ms": DEFAULT_DRAIN_TIMEOUT_MS, **(drain or {})},
        )
        self.relays[name] = entry
        return entry

    def actor(
        self,
        name,
        kind,
        relay,
        ns,
        track,
        flags=None,
        timeout=0,
        listener=None,
        host="localhost",
        path="/moq-relay",
    ):
        if name in self.actors:
            raise HarnessError(f"actor: duplicate actor '{name}'")
        if kind not in ("publisher", "subscriber"):
            raise HarnessError(f"actor {name}: kind must be publisher or subscriber")
        target = self.relay_of(f"actor {name}", relay)
        if listener is not None and listener not in target.listeners:
            raise HarnessError(
                f"actor {name}: relay {relay} has no listener '{listener}'"
            )
        if not ns:
            raise HarnessError(f"actor {name}: ns required")
        # Required for publishers too, though only the subscriber's argv uses it
        # today: moqdateserver takes just --ns, but the publisher that replaces
        # it will name a full track. Declaring it now keeps that a one-line
        # change instead of a signature change across every test.
        if not track:
            raise HarnessError(f"actor {name}: track required")
        entry = Actor(
            harness=self,
            name=name,
            kind=kind,
            relay=relay,
            ns=ns,
            track=track,
            flags=_as_flags(flags),
            timeout=float(timeout),
            out_path=self.tmpdir / f"actor-{name}.out",
            listener=listener,
            host=host,
            path=path,
        )
        self.actors[name] = entry
        return entry

    # ── Startup ────────────────────────────────────────────────────────────────
    def _write_config(self, relay):
        quic_stack_line, tls_block = _tls_config(self.tmpdir)
        parts = [_CONFIG_HEAD.substitute(relay_id=relay.relay_id)]
        for listener_name, port in relay.listeners.items():
            parts.append(
                _CONFIG_LISTENER.substitute(
                    name=json.dumps(listener_name),
                    listen=port,
                    moqt_versions=self.moqt_versions,
                    quic_stack_line=quic_stack_line,
                    tls_block=tls_block,
                )
            )

        def service(name, listeners):
            line = ""
            if listeners is not None:
                line = f"    listeners: {json.dumps(listeners)}\n"
            # Fabric and MOSH give each service on a relay its own scope.
            if self.fabric or self.mosh:
                scope = self._scope_ids.setdefault(name, len(self._scope_ids) + 1)
                line += f"    scope_id: {scope}\n"
            rules = relay.service_matches.get(name)
            if rules is None:
                match_lines = _DEFAULT_MATCH
            else:
                port = str(relay.listen)
                match_lines = "".join(
                    f"      - authority: {authority.replace('{port}', port)}\n"
                    f"        path: {path.replace('{port}', port)}\n"
                    for authority, path in rules
                )
            return _CONFIG_SERVICE.substitute(
                service=json.dumps(name),
                service_listeners_line=line,
                match_lines=match_lines.rstrip("\n"),
            )

        parts.append("services:\n")
        parts.append(service("default", relay.service_listeners))
        peered = self.fabric or self.mosh
        if relay.upstream and not peered:
            upstream = self.relay_of(f"relay {relay.name}", relay.upstream)
            parts.append(_CONFIG_UPSTREAM.substitute(port=upstream.listen))
        elif relay.upstreams and not peered:
            parts.append("    upstreams:\n")
            for link in relay.upstreams:
                name, cost = self._link_and_cost(link, 1)
                upstream = self.relay_of(f"relay {relay.name}", name)
                parts.append(
                    _CONFIG_UPSTREAMS_ENTRY.substitute(
                        port=upstream.listen, relay_cost=cost
                    )
                )
        for name, listeners in relay.extra_services.items():
            parts.append(service(name, listeners))
        if self.fabric:
            cert, key = _harness_cert(self.tmpdir)
            parts.append(
                _CONFIG_FABRIC.substitute(port=relay.admin, cert=cert, key=key)
            )
            links = self._links(relay)
            if links:
                parts.append("  peers:\n")
            for link in relay.upstreams or links:
                name, metric = self._link_and_cost(link, None)
                peer = self.relay_of(f"relay {relay.name}", name)
                metric_line = f"      metric: {metric}\n" if metric else ""
                parts.append(
                    _CONFIG_FABRIC_PEER.substitute(
                        port=peer.admin, metric_line=metric_line
                    )
                )
        if self.mosh:
            node_id = list(self.relays).index(relay.name) + 1
            parts.append(f"mosh:\n  node_id: {node_id}\n")
            links = relay.upstreams or self._links(relay)
            if links:
                parts.append("  peers:\n")
            for link in links:
                name, cost = self._link_and_cost(link, 1)
                peer = self.relay_of(f"relay {relay.name}", name)
                parts.append(_CONFIG_MOSH_PEER.substitute(port=peer.listen, cost=cost))
        parts.append(_CONFIG_ADMIN.substitute(port=relay.admin))
        parts.append(
            _CONFIG_ACCESS_LOG.substitute(
                path=self.access_log_path(relay.name), pop=relay.name
            )
        )
        parts.append("drain:\n")
        for key, value in relay.drain.items():
            parts.append(f"  {key}: {json.dumps(value)}\n")
        path = self.tmpdir / f"{relay.name}.yaml"
        path.write_text("".join(parts), encoding="utf-8")
        relay.config_path = path

    def _check_ports_free(self):
        for relay in self.relays.values():
            checks = [
                (port, socket.SOCK_DGRAM, "udp") for port in relay.listeners.values()
            ]
            checks.append((relay.admin, socket.SOCK_STREAM, "tcp"))
            if self.fabric:
                checks.append((relay.admin, socket.SOCK_DGRAM, "udp"))
            for port, socktype, kind in checks:
                if not _port_free(port, socktype):
                    print(
                        f"ERROR: {kind} port {port} already in use "
                        "(stale relay process?)",
                        file=sys.stderr,
                    )
                    raise HarnessError(f"relay {relay.name}: port {port} unavailable")

    def start(self):
        """Bring the whole topology up, then wait for it to converge.

        Every relay starts before any peering wait, so a cycle works: a relay
        whose upstream is not listening yet simply reconnects with backoff.
        """
        if self.started:
            raise HarnessError("start() called twice")
        if not self.relays:
            raise HarnessError("start(): no relays declared")
        self.started = True

        for relay in self.relays.values():
            for link in self._links(relay):
                if link not in self.relays:
                    raise HarnessError(
                        f"relay {relay.name}: upstream names undeclared relay '{link}'"
                    )
                if link == relay.name:
                    raise HarnessError(
                        f"relay {relay.name}: cannot be its own upstream"
                    )
                upstream = self.relays[link]
                first = next(iter(upstream.listeners))
                if upstream.service_listeners is not None and (
                    first not in upstream.service_listeners
                ):
                    raise HarnessError(
                        f"relay {relay.name}: peers connect to {link}'s first "
                        f"listener '{first}', which its service is not bound to"
                    )

        self._check_ports_free()

        for relay in self.relays.values():
            self._write_config(relay)
            # Always a real file, never devnull: the log tail is the only
            # evidence on five different failure paths, and the tmpdir is
            # deleted on exit anyway.
            relay.log_path = self.tmpdir / f"relay-{relay.name}.log"
            print(
                f"Starting relay {relay.name} "
                f"(listen {relay.listen}, admin {relay.admin})..."
            )
            argv = [str(self.binary), f"--config={relay.config_path}"]
            argv += self.relay_log_args
            with open(relay.log_path, "wb") as log:
                relay.proc = subprocess.Popen(
                    argv, stdout=log, stderr=subprocess.STDOUT
                )

        for relay in self.relays.values():
            self.wait_relay_ready(relay.name)

        for relay in self.relays.values():
            expected = self._expected_peers(relay.name)
            if self.fabric:
                self.wait_fabric_peers(relay.name, "dialed", len(self._links(relay)))
                self.wait_fabric_peers(relay.name, "accepted", expected)
            elif expected:
                self.wait_sessions_atleast(relay.name, expected)
                # A peer's session counts at connect; it joins downstream_peers
                # only once its namespace subscription completes.
                self.wait_peer_count(relay.name, expected)

        for relay in self.relays.values():
            relay.baseline = self._sessions(relay.name)

        print(f"Topology up: {len(self.relays)} relay(s) converged.")

    # ── Admin plumbing ─────────────────────────────────────────────────────────
    def _admin(self, name, path):
        """GET an admin endpoint, or None with the reason in self._admin_error."""
        relay = self.relay_of("admin", name)
        url = f"http://localhost:{relay.admin}/{path}"
        try:
            with _OPENER.open(url, timeout=ADMIN_TIMEOUT) as response:
                body = response.read().decode("utf-8", "replace")
        except (OSError, http.client.HTTPException) as error:
            self._admin_error = f"{type(error).__name__}: {error}"
            return None
        self._admin_error = None
        return body

    def _state(self, name):
        body = self._admin(name, "state")
        if body is None:
            return None
        try:
            return json.loads(body)
        except ValueError:
            return None

    def _metric(self, name, metric):
        body = self._admin(name, "metrics")
        if body is None:
            return None
        prefix = f"moqx_{metric} "
        for line in body.splitlines():
            if line.startswith(prefix):
                return line[len(prefix) :].strip()
        return None

    def _sessions(self, name):
        value = self._metric(name, "moqActiveSessions")
        try:
            return int(float(value))
        except (TypeError, ValueError):
            return 0

    # ── Failure context ────────────────────────────────────────────────────────
    def _dump_relay_log(self, name):
        relay = self.relays.get(name)
        if relay is None or relay.log_path is None:
            return
        lines = _lines(relay.log_path)
        # A leak report runs past any fixed tail, and its first frames matter.
        start = next(
            (i for i, line in enumerate(lines) if _SANITIZER_REPORT.search(line)),
            None,
        )
        if start is None:
            lines, label = lines[-40:], "tail"
        else:
            lines, label = lines[start : start + 400], "sanitizer report"
        if not lines:
            return
        print(f"--- relay {name} log ({label}) ---", file=sys.stderr)
        print("\n".join(lines), file=sys.stderr)

    def _dump_publishers(self, ns):
        """Dump every publisher on that namespace.

        The dominant failure is "the subscriber got nothing because the
        publisher never announced", so the publisher's output is the evidence
        that matters.
        """
        for actor in self.actors.values():
            if actor.kind != "publisher":
                continue
            if ns and actor.ns != ns:
                continue
            lines = _tail(actor.out_path, 20)
            if not lines:
                continue
            print(
                f"--- publisher {actor.name} (ns={actor.ns}) output ---",
                file=sys.stderr,
            )
            print("\n".join(lines), file=sys.stderr)

    # ── Wait primitives ────────────────────────────────────────────────────────
    def wait_relay_ready(self, name):
        relay = self.relay_of("wait_relay_ready", name)
        for _ in _until(READY_TIMEOUT):
            if self._admin(name, "info") is not None:
                break
            # A dead relay can still "pass" this check if something else is
            # listening on its admin port — another test sharing the port block,
            # or a stale process. Fail on the corpse rather than converge
            # against a stranger.
            if relay.proc is not None and relay.proc.poll() is not None:
                self._dump_relay_log(name)
                raise HarnessError(
                    f"relay {name} died during startup "
                    f"(port {relay.listen} already in use?)"
                )
        else:
            self._dump_relay_log(name)
            raise HarnessError(
                f"relay {name} not ready after {READY_TIMEOUT:g}s ({self._admin_error})"
            )
        if relay.proc is not None and relay.proc.poll() is not None:
            raise HarnessError(
                f"relay {name} is not running, but its admin port answered "
                "— port conflict"
            )

    def wait_sessions_atleast(self, name, want):
        """Wait for moqActiveSessions >= want.

        The relative form ("+n") is measured against the post-start() baseline,
        which is what a test means by "one more session than the settled
        topology".
        """
        relay = self.relay_of("wait_sessions_atleast", name)
        want = _session_target(f"wait_sessions_atleast {name}", relay.baseline, want)
        value = 0
        for _ in _until(READY_TIMEOUT):
            value = self._sessions(name)
            if value >= want:
                return
        self._dump_relay_log(name)
        raise HarnessError(
            f"relay {name}: moqActiveSessions={value} < {want} after {READY_TIMEOUT:g}s"
        )

    def wait_namespace(self, name, ns, service="default"):
        self.relay_of("wait_namespace", name)
        for _ in _until(READY_TIMEOUT):
            children = _dig(
                self._state(name), "services", service, "namespace_tree", "children"
            )
            if isinstance(children, dict) and ns in children:
                return
        body = self._admin(name, "state")
        if body is not None:
            print(body, file=sys.stderr)
        self._dump_relay_log(name)
        raise HarnessError(
            f"namespace '{ns}' did not reach relay {name} service {service} after {READY_TIMEOUT:g}s"
        )

    def wait_relay_log(self, name, text):
        relay = self.relay_of("wait_relay_log", name)
        for _ in _until(READY_TIMEOUT):
            # Polled before the read, so a line logged just before exit still counts.
            exited = relay.proc is not None and relay.proc.poll() is not None
            if any(text in line for line in _lines(relay.log_path)):
                return
            if exited:
                self._dump_relay_log(name)
                raise HarnessError(f"relay {name} exited before logging {text!r}")
        self._dump_relay_log(name)
        raise HarnessError(
            f"relay {name} did not log {text!r} after {READY_TIMEOUT:g}s"
        )

    @staticmethod
    def _has_subscription(service, ns, track):
        subs = _dig(service, "subscriptions")
        return isinstance(subs, list) and any(
            sub.get("namespace") == [ns] and sub.get("track_name") == track
            for sub in subs
        )

    def wait_subscription(self, name, ns, track):
        """Wait until relay `name` carries a subscription to ns/track."""
        self.relay_of("wait_subscription", name)
        for _ in _until(READY_TIMEOUT):
            service = _dig(self._state(name), "services", "default")
            if self._has_subscription(service, ns, track):
                self._pass(f"[{name} /state] subscription to {ns}/{track}")
                return
        self._dump_relay_log(name)
        raise HarnessError(
            f"relay {name}: no subscription to {ns}/{track} after {READY_TIMEOUT:g}s"
        )

    def wait_namespace_route(self, name, ns, via):
        """Wait until relay `name` routes ns through relay `via`."""
        self.relay_of("wait_namespace_route", name)
        want = self.relay_of("wait_namespace_route", via).relay_id
        got = None
        for _ in _until(READY_TIMEOUT):
            node = _dig(
                self._state(name),
                "services",
                "default",
                "namespace_tree",
                "children",
                ns,
            )
            got = node.get("peer_id") if isinstance(node, dict) else None
            if got == want:
                return
        self._dump_relay_log(name)
        raise HarnessError(
            f"relay {name}: namespace '{ns}' routes via peer_id={got}, want {want}"
        )

    def wait_routes(self, name, ns, want):
        """Wait until relay `name` holds exactly `want` routes for ns."""
        self.relay_of("wait_routes", name)
        got = None
        for _ in _until(READY_TIMEOUT):
            node = _dig(
                self._state(name),
                "services",
                "default",
                "namespace_tree",
                "children",
                ns,
            )
            if not isinstance(node, dict):
                continue
            # A node without routes omits the field.
            routes = node.get("routes", [])
            if not isinstance(routes, list):
                continue
            got = len(routes)
            if got == want:
                return
        self._dump_relay_log(name)
        raise HarnessError(
            f"relay {name}: namespace '{ns}' has {got} routes, want {want}"
        )

    # ── Relay lifecycle ────────────────────────────────────────────────────────
    def relay_kill(self, name):
        """SIGKILL a relay and flag it, exempting it from the clean-exit check.

        Death by signal is expected and not checked, so this asserts nothing —
        assert on the survivors instead.

        Peers do not observe this until idle_timeout_ms, so nothing downstream
        of it is assertable within a test. Use relay_stop when the test needs
        the peers to react.
        """
        relay = self.relay_of("relay_kill", name)
        if relay.proc is None or relay.killed or relay.stopped:
            return
        relay.proc.kill()
        relay.proc.wait()
        relay.killed = True

    @staticmethod
    def _term_timeout(relay):
        """How long a SIGTERMed relay may take: its drain, then the teardown watchdog."""
        return relay.drain["timeout_ms"] / 1000 + RELAY_TERM_TIMEOUT

    def relay_stop(self, name, within=None):
        """SIGTERM a relay, wait for it, and assert it exited cleanly.

        The graceful counterpart to relay_kill: the relay sends GOAWAY, drains
        for up to its drain.timeout_ms, then closes the remaining sessions, so
        peers notice at once rather than waiting out idle_timeout_ms. The exit
        status is the assertion — a clean shutdown path is the thing being
        tested. `within`: seconds the relay must exit in, also asserted.
        Returns the seconds it took, or None if it was not running.
        """
        relay = self.relay_of("relay_stop", name)
        if relay.proc is None or relay.killed or relay.stopped:
            return None
        started = time.monotonic()
        relay.proc.terminate()
        try:
            status = relay.proc.wait(timeout=self._term_timeout(relay))
        except subprocess.TimeoutExpired:
            # Not routed through _reap: it folds a hang into the same -9 a crash
            # would produce, and "hung in teardown" is the whole finding.
            relay.proc.kill()
            relay.proc.wait()
            relay.stopped = True
            self._fail(
                f"[{name}] relay did not exit within {self._term_timeout(relay):g}s "
                "of SIGTERM — hung in drain or teardown"
            )
            self._dump_relay_log(name)
            return None
        elapsed = time.monotonic() - started
        relay.stopped = True
        if status == 0:
            self._pass(f"[{name}] relay exited cleanly on SIGTERM after {elapsed:.1f}s")
        else:
            self._fail(
                f"[{name}] relay exited {status} on SIGTERM — crash or sanitizer leak"
            )
            self._dump_relay_log(name)
        if within is not None:
            if elapsed <= within:
                self._pass(f"[{name}] exited within {within:g}s of SIGTERM")
            else:
                self._fail(
                    f"[{name}] took {elapsed:.1f}s to exit after SIGTERM, "
                    f"more than {within:g}s"
                )
                self._dump_relay_log(name)
        return elapsed

    def relay_restart(self, name):
        """Start a killed or stopped relay again with its config, and wait until it is ready."""
        relay = self.relay_of("relay_restart", name)
        if not (relay.killed or relay.stopped):
            raise HarnessError(f"relay_restart: relay {name} is still running")
        argv = [str(self.binary), f"--config={relay.config_path}"]
        argv += self.relay_log_args
        with open(relay.log_path, "ab") as log:
            relay.proc = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        relay.killed = relay.stopped = False
        self.wait_relay_ready(name)

    def relay_signal(self, name, signum):
        """Send a running relay <signum>. Asserts nothing: assert on what follows."""
        relay = self.relay_of("relay_signal", name)
        if signum in (signal.SIGKILL, signal.SIGTERM, signal.SIGINT):
            raise HarnessError(
                f"relay_signal: use relay_kill or relay_stop, not signal {signum}"
            )
        if relay.proc is None or relay.proc.poll() is not None:
            raise HarnessError(f"relay_signal: relay {name} is not running")
        relay.proc.send_signal(signum)

    def expect_admin_post(self, name, path, want=200, body=None):
        """POST `body` as JSON (default: empty) to an admin endpoint and expect HTTP status <want>."""
        relay = self.relay_of("expect_admin_post", name)
        request = urllib.request.Request(
            f"http://localhost:{relay.admin}/{path}",
            data=b"" if body is None else json.dumps(body).encode("utf-8"),
            method="POST",
        )
        if body is not None:
            request.add_header("Content-Type", "application/json")
        try:
            with _OPENER.open(request, timeout=ADMIN_TIMEOUT) as response:
                got = response.status
        except urllib.error.HTTPError as error:
            got = error.code
        except (OSError, http.client.HTTPException) as error:
            self._fail(f"[{name}] POST /{path} failed: {type(error).__name__}: {error}")
            return
        if got == want:
            self._pass(f"[{name}] POST /{path} returned {got}")
        else:
            self._fail(f"[{name}] POST /{path} returned {got}, want {want}")

    def expect_drain(self, name, want=200, **body):
        """POST <body> to /drain and expect HTTP status <want>."""
        relay = self.relay_of("expect_drain", name)
        request = urllib.request.Request(
            f"http://localhost:{relay.admin}/drain",
            data=json.dumps(body).encode(),
            method="POST",
        )
        try:
            with _OPENER.open(request, timeout=ADMIN_TIMEOUT) as response:
                got = response.status
        except urllib.error.HTTPError as error:
            got = error.code
        except (OSError, http.client.HTTPException) as error:
            self._fail(f"[{name}] POST /drain failed: {type(error).__name__}: {error}")
            return
        if got == want:
            self._pass(f"[{name}] POST /drain {body} returned {got}")
        else:
            self._fail(f"[{name}] POST /drain {body} returned {got}, want {want}")

    def expect_drain_status(self, name, service, field, op, want):
        """Compare <field> of <service> in GET /drain with <want>."""
        body = self._admin(name, "drain")
        if body is None:
            self._fail(f"[{name} /drain] request failed: {self._admin_error}")
            return
        try:
            got = _dig(json.loads(body), "services", service, field)
        except ValueError:
            self._fail(f"[{name} /drain] not valid JSON")
            print(body, file=sys.stderr)
            return
        if isinstance(got, bool) or not isinstance(got, (int, float)):
            self._fail(f"[{name} /drain] {service}.{field}={got!r}, want a number")
            print(body, file=sys.stderr)
        elif _cmp(got, op, want):
            self._pass(f"[{name} /drain] {service}.{field}={got} ({op} {want})")
        else:
            self._fail(f"[{name} /drain] {service}.{field}={got}, want {op} {want}")

    def wait_actor_output(self, actor, pattern):
        """Wait until a line of the actor's output matches the regex."""
        regex = re.compile(pattern)
        for _ in _until(READY_TIMEOUT):
            if any(regex.search(line) for line in _lines(actor.out_path)):
                return
        print("\n".join(_tail(actor.out_path, 20)), file=sys.stderr)
        raise HarnessError(f"[{actor.name}] no output line matches /{pattern}/")

    def wait_drain(self, name, service, **want):
        """Wait until GET /drain reports <want> for <service>, and return the status."""
        status = None
        for _ in _until(READY_TIMEOUT):
            body = self._admin(name, "drain")
            try:
                status = _dig(json.loads(body or "{}"), "services", service)
            except ValueError:
                self._fail(f"[{name} /drain] not valid JSON")
                print(body, file=sys.stderr)
                raise HarnessError(
                    f"relay {name}: cannot read the drain status"
                ) from None
            if status is not None and not isinstance(status, dict):
                self._fail(f"[{name} /drain] {service} is not an object")
                print(body, file=sys.stderr)
                raise HarnessError(f"relay {name}: cannot read the drain status")
            if status and want.items() <= status.items():
                return status
        self._dump_relay_log(name)
        raise HarnessError(f"relay {name}: {service} drain is {status}, want {want}")

    def access_log_path(self, name):
        relay = self.relay_of("access_log_path", name)
        return self.tmpdir / f"{relay.name}-access.log"

    def wait_access_log(self, name, pattern):
        """Wait until a line of relay `name`'s access log file matches pattern."""
        path = self.access_log_path(name)
        regex = re.compile(pattern)
        # A sink writes a batch at most flush_ms after its first record.
        for _ in _until(READY_TIMEOUT):
            if any(regex.search(line) for line in _lines(path)):
                return
        self._dump_relay_log(name)
        raise HarnessError(
            f"relay {name}: no access log line matches /{pattern}/ in {path}"
        )

    # ── Assertions ─────────────────────────────────────────────────────────────
    def expect_received(self, actor):
        out = _lines(actor.out_path)
        data = _data_lines(out)
        if data:
            self._pass(f"[{actor.name}] received: {data[0]}")
        else:
            self._fail(f"[{actor.name}] no data received")
            print("\n".join(out), file=sys.stderr)
            self._dump_publishers(actor.ns)
            self._dump_relay_log(actor.relay)

    def expect_each_second_once(self, actor):
        """moqdateserver's seconds reached the subscriber in order, each exactly once."""
        self.expect_each_tick_once(actor, per_minute=60)

    def expect_each_tick_once(self, actor, per_minute, ordered=True):
        """moqdateserver's ticks reached the subscriber, each exactly once.

        Each object's payload is its tick in the minute, so ticks wrap at per_minute. With
        ordered=False, ticks may arrive out of order, as objects on separate streams can.
        """
        ticks = [
            int(line) for line in _data_lines(_lines(actor.out_path)) if line.isdigit()
        ]
        if len(ticks) < 2:
            self._fail(f"[{actor.name}] received {len(ticks)} ticks, want a run")
            return
        # Unwrap the minute: each tick is taken as the one nearest the tick before it.
        absolute = [ticks[0]]
        for tick in ticks[1:]:
            base = absolute[-1] - absolute[-1] % per_minute
            absolute.append(
                min(
                    (base + tick + d for d in (-per_minute, 0, per_minute)),
                    key=lambda a: abs(a - absolute[-1]),
                )
            )
        if ordered:
            breaks = [
                (prev, cur)
                for prev, cur in zip(absolute, absolute[1:])
                if cur - prev != 1
            ]
        else:
            seen = sorted(absolute)
            breaks = [
                (prev, cur) for prev, cur in zip(seen, seen[1:]) if cur - prev != 1
            ]
        if breaks:
            prev, cur = (t % per_minute for t in breaks[0])
            self._fail(
                f"[{actor.name}] tick {cur} followed {prev} ({len(breaks)} breaks)"
            )
            print("\n".join(_tail(actor.out_path, 40)), file=sys.stderr)
            self._dump_relay_log(actor.relay)
        else:
            order = "in order" if ordered else "in any order"
            self._pass(f"[{actor.name}] {len(ticks)} ticks {order}, each exactly once")

    def expect_nothing_received(self, actor):
        out = _lines(actor.out_path)
        data = _data_lines(out)
        if data:
            self._fail(f"[{actor.name}] received data, want none: {data[0]}")
            self._dump_relay_log(actor.relay)
        else:
            self._pass(f"[{actor.name}] received nothing")

    def received_count(self, actor):
        return len(_data_lines(_lines(actor.out_path)))

    def wait_received(self, actor, want, timeout=READY_TIMEOUT):
        """Wait until `actor` has received at least `want` data lines."""
        got = 0
        for _ in _until(timeout):
            got = self.received_count(actor)
            if got >= want:
                self._pass(f"[{actor.name}] received {got} (want {want})")
                return
        self._fail(f"[{actor.name}] received {got}, want {want}")
        self._dump_publishers(actor.ns)
        self._dump_relay_log(actor.relay)

    def expect_exited(self, actor):
        if actor.exited is None:
            raise HarnessError(f"expect_exited: '{actor.name}' was not waited on")
        if actor.exited:
            self._pass(f"[{actor.name}] exited by itself")
        else:
            self._fail(f"[{actor.name}] was terminated, not exited by itself")
            print("\n".join(_tail(actor.out_path, 20)), file=sys.stderr)

    def expect_actor_output(self, actor, pattern):
        regex = re.compile(pattern)
        if any(regex.search(line) for line in _lines(actor.out_path)):
            self._pass(f"[{actor.name}] output matches /{pattern}/")
        else:
            self._fail(f"[{actor.name}] output does not match /{pattern}/")
            print("\n".join(_tail(actor.out_path, 20)), file=sys.stderr)

    def expect_no_actor_output(self, actor, pattern):
        regex = re.compile(pattern)
        bad = [line for line in _lines(actor.out_path) if regex.search(line)]
        if bad:
            self._fail(f"[{actor.name}] output matches /{pattern}/: {bad[0]}")
        else:
            self._pass(f"[{actor.name}] output does not match /{pattern}/")

    def relay_log_mark(self, name):
        """A position in the relay's log, for expect_relay_log(since=...)."""
        relay = self.relay_of("relay_log_mark", name)
        return len(_lines(relay.log_path)) if relay.log_path else 0

    def expect_relay_log(self, name, pattern, since=0):
        """`since`: a relay_log_mark(); only lines logged after it count."""
        # Lines below WARN are written asynchronously and may not be there yet.
        relay = self.relay_of("expect_relay_log", name)
        regex = re.compile(pattern)
        if relay.log_path and any(
            regex.search(line) for line in _lines(relay.log_path)[since:]
        ):
            self._pass(f"[{name} log] matches /{pattern}/")
        else:
            self._fail(f"[{name} log] no line matches /{pattern}/")
            self._dump_relay_log(name)

    def expect_no_relay_log(self, name, pattern, since=0):
        """`since`: a relay_log_mark(); only lines logged after it count."""
        relay = self.relay_of("expect_no_relay_log", name)
        regex = re.compile(pattern)
        hits = (
            [line for line in _lines(relay.log_path)[since:] if regex.search(line)]
            if relay.log_path
            else []
        )
        if hits:
            self._fail(
                f"[{name} log] unexpected line matches /{pattern}/: {hits[0].strip()}"
            )
        else:
            self._pass(f"[{name} log] no line matches /{pattern}/")

    def expect_no_errors(self, actor):
        bad = [line for line in _lines(actor.out_path) if _ACTOR_ERROR.search(line)]
        if bad:
            self._fail(f"[{actor.name}] error in output")
            print("\n".join(bad), file=sys.stderr)
            self._dump_publishers(actor.ns)
            self._dump_relay_log(actor.relay)
        else:
            self._pass(f"[{actor.name}] no subscribe/fetch errors")

    def _fetch_state(self, context, name):
        """Return (state, services.default) for an assertion, or (None, None).

        Records the failure itself, so a caller that gets None just returns.
        """
        self.relay_of(context, name)
        body = self._admin(name, "state")
        if body is None:
            self._fail(f"[{name} /state] request failed: {self._admin_error}")
            return None, None
        try:
            state = json.loads(body)
        except ValueError:
            self._fail(f"[{name} /state] not valid JSON")
            print(body, file=sys.stderr)
            return None, None
        return state, _dig(state, "services", "default")

    def expect_namespace_present(self, name, ns):
        # Bails on state, not service: a /state without services.default is a
        # finding to report, not a reason to skip the assertion.
        state, service = self._fetch_state("expect_namespace_present", name)
        if state is None:
            return
        children = _dig(service, "namespace_tree", "children")
        if isinstance(children, dict) and ns in children:
            self._pass(f"[{name} /state] namespace_tree contains {ns}")
        else:
            self._fail(f"[{name} /state] namespace_tree missing {ns}")

    def wait_peer_count(self, name, want, timeout=READY_TIMEOUT):
        """Wait until relay `name` lists exactly `want` downstream peers."""
        self.relay_of("wait_peer_count", name)
        got = None
        for _ in _until(timeout):
            # A failed fetch is None, not 0: want=0 must not pass on it.
            peers = _dig(self._state(name), "services", "default", "downstream_peers")
            got = len(peers) if isinstance(peers, list) else None
            if got == want:
                return
        self._dump_relay_log(name)
        raise HarnessError(f"relay {name}: downstream_peers={got}, want {want}")

    def _fabric_peers(self, name, origin):
        """Connected fabric sessions of that origin, or None if /fabric failed."""
        body = self._admin(name, "fabric")
        try:
            peers = json.loads(body).get("peers") if body is not None else None
        except ValueError:
            return None
        if not isinstance(peers, list):
            return None
        return [
            p
            for p in peers
            if p.get("origin") == origin and p.get("status") == "connected"
        ]

    def wait_fabric_peers(self, name, origin, want, timeout=READY_TIMEOUT):
        self.relay_of("wait_fabric_peers", name)
        got = None
        for _ in _until(timeout):
            peers = self._fabric_peers(name, origin)
            got = None if peers is None else len(peers)
            if got == want:
                return
        self._dump_relay_log(name)
        raise HarnessError(
            f"relay {name}: {origin} fabric peers={got}, want {want} after {timeout:g}s"
        )

    def _fabric_peer_field(self, name, contact, field):
        """`field` of relay `name`'s connected session with `contact`, or None."""
        body = self._admin(name, "fabric")
        try:
            peers = json.loads(body).get("peers") if body is not None else None
        except ValueError:
            return None
        for peer in peers if isinstance(peers, list) else []:
            if peer.get("contact") == contact and peer.get("status") == "connected":
                return peer.get(field)
        return None

    def expect_fabric_peer_field(self, name, contact, field, op, want):
        self.relay_of("expect_fabric_peer_field", name)
        got = self._fabric_peer_field(name, contact, field)
        label = f"[{name} /fabric] peer {contact} {field}={got}"
        if got is not None and _cmp(got, op, want):
            self._pass(f"{label} ({op} {want})")
        else:
            self._fail(f"{label}, want {op} {want}")

    def wait_fabric_peer_field(self, name, contact, field, op, want):
        self.relay_of("wait_fabric_peer_field", name)
        got = None
        for _ in _until(READY_TIMEOUT):
            got = self._fabric_peer_field(name, contact, field)
            if got is not None and _cmp(got, op, want):
                self._pass(
                    f"[{name} /fabric] peer {contact} {field}={got} ({op} {want})"
                )
                return
        self._fail(f"[{name} /fabric] peer {contact} {field}={got}, want {op} {want}")
        self._dump_relay_log(name)

    def peer_sessions(self, count):
        """Fabric peers are not MoQ sessions, so they add none."""
        return 0 if self.fabric else count

    def expect_no_subscription(self, name, ns, track):
        state, service = self._fetch_state("expect_no_subscription", name)
        if state is None:
            return
        if self._has_subscription(service, ns, track):
            self._fail(f"[{name} /state] unexpected subscription to {ns}/{track}")
        else:
            self._pass(f"[{name} /state] no subscription to {ns}/{track}")

    def expect_peer_count(self, name, op, want):
        if self.fabric:
            self.relay_of("expect_peer_count", name)
            peers = self._fabric_peers(name, "accepted")
            if peers is None:
                self._fail(f"[{name} /fabric] peers missing or malformed")
            elif _cmp(len(peers), op, want):
                self._pass(
                    f"[{name} /fabric] accepted peers={len(peers)} ({op} {want})"
                )
            else:
                self._fail(
                    f"[{name} /fabric] accepted peers={len(peers)}, want {op} {want}"
                )
            return
        state, service = self._fetch_state("expect_peer_count", name)
        if state is None:
            return
        peers = _dig(service, "downstream_peers")
        if not isinstance(peers, list):
            self._fail(f"[{name} /state] downstream_peers missing or malformed")
            return
        got = len(peers)
        if _cmp(got, op, want):
            self._pass(f"[{name} /state] downstream_peers={got} ({op} {want})")
        else:
            self._fail(f"[{name} /state] downstream_peers={got}, want {op} {want}")

    @staticmethod
    def _upstream_state(service, index):
        if index is None:
            return "upstream", _dig(service, "upstream", "state") or "none"
        links = _dig(service, "upstreams")
        got = (
            links[index].get("state")
            if isinstance(links, list) and index < len(links)
            else None
        )
        return f"upstreams[{index}]", got or "none"

    def expect_peer_listener(self, name, want):
        state, service = self._fetch_state("expect_peer_listener", name)
        if state is None:
            return
        got = [p.get("listener") for p in _peers(service)]
        if want in got:
            self._pass(f"[{name} /state] downstream peer on listener {want}")
        else:
            self._fail(f"[{name} /state] downstream peer listeners={got}, want {want}")

    def expect_service_listeners(self, name, want):
        self.relay_of("expect_service_listeners", name)
        body = self._admin(name, "config")
        if body is None:
            self._fail(f"[{name} /config] request failed: {self._admin_error}")
            return
        try:
            got = _dig(json.loads(body), "services", "default", "listeners")
        except ValueError:
            self._fail(f"[{name} /config] not valid JSON")
            return
        if got == want:
            self._pass(f"[{name} /config] services.default.listeners={got}")
        else:
            self._fail(
                f"[{name} /config] services.default.listeners={got}, want {want}"
            )

    def expect_upstream_state(self, name, want, index=None):
        """`index` selects an entry of an `upstreams` list."""
        if self.fabric:
            relay = self.relay_of("expect_upstream_state", name)
            links = self._links(relay)
            want_up = len(links) if index is None else 1
            peers = self._fabric_peers(name, "dialed")
            got = "connected" if peers is not None and len(peers) >= want_up else "none"
            if got == want:
                self._pass(f"[{name} /fabric] dialed peers {got}")
            else:
                self._fail(f"[{name} /fabric] dialed peers {got}, want {want}")
            return
        state, service = self._fetch_state("expect_upstream_state", name)
        if state is None:
            return
        label, got = self._upstream_state(service, index)
        if got == want:
            self._pass(f"[{name} /state] {label}.state={got}")
        else:
            self._fail(f"[{name} /state] {label}.state={got}, want {want}")

    def wait_upstream_state(self, name, want, index=None):
        """expect_upstream_state, polling: a peer can see the link before it is connected."""
        self.relay_of("wait_upstream_state", name)
        label, got = "upstream", "none"
        for _ in _until(READY_TIMEOUT):
            service = _dig(self._state(name), "services", "default")
            label, got = self._upstream_state(service, index)
            if got == want:
                self._pass(f"[{name} /state] {label}.state={got}")
                return
        self._fail(f"[{name} /state] {label}.state={got}, want {want}")

    def expect_relay_id(self, name, want):
        state, _ = self._fetch_state("expect_relay_id", name)
        if state is None:
            return
        got = _dig(state, "relay_id")
        if got == want:
            self._pass(f"[{name} /state] relay_id={got}")
        else:
            self._fail(f"[{name} /state] relay_id={got}, want {want}")

    def expect_metric(self, name, metric, op, want):
        self.relay_of("expect_metric", name)
        got = self._metric(name, metric)
        if got is None:
            if self._admin_error:
                self._fail(f"[{name} /metrics] request failed: {self._admin_error}")
            else:
                self._fail(f"[{name} /metrics] moqx_{metric} not present")
            return
        if _cmp(got, op, want):
            self._pass(f"[{name} /metrics] moqx_{metric}={got} ({op} {want})")
        else:
            self._fail(f"[{name} /metrics] moqx_{metric}={got}, want {op} {want}")

    def expect_relay_alive(self, name):
        relay = self.relay_of("expect_relay_alive", name)
        if relay.killed or relay.stopped:
            self._fail(f"[{name}] relay was shut down by the test")
        elif relay.proc is not None and relay.proc.poll() is None:
            self._pass(f"[{name}] relay alive")
        else:
            self._fail(f"[{name}] relay is not running")
            self._dump_relay_log(name)

    def expect_settled(self, settle, *names):
        """Snapshot each relay's whole namespace_tree, settle, re-snapshot, compare.

        This is the observable for MoQ Cluster loop suppression: /state exposes
        no hop_id or hop_path, so a tree that stops changing is the available
        signal. The comparison spans the entire tree, not one namespace —
        circulation shows up as churn anywhere in it.

        Defaults to every relay still up, which is what the assertion means: an
        unlisted relay is exactly where circulation would hide. Relays the test
        killed or stopped are excluded rather than failing on an admin port
        that is gone.
        """
        if not names:
            names = [n for n, r in self.relays.items() if not (r.killed or r.stopped)]
        if not names:
            raise HarnessError("expect_settled: no relays still up")
        before = {}
        for name in names:
            self.relay_of("expect_settled", name)
            state = self._state(name)
            if state is None:
                self._fail(
                    f"[{name}] /state unreadable for the stability baseline: "
                    f"{self._admin_error}"
                )
                self._dump_relay_log(name)
                continue
            before[name] = _canonical(
                _dig(state, "services", "default", "namespace_tree")
            )

        time.sleep(settle)

        for name, baseline in before.items():
            state = self._state(name)
            if state is None:
                self._fail(
                    f"[{name}] /state unreadable for the stability re-check: "
                    f"{self._admin_error}"
                )
                self._dump_relay_log(name)
                continue
            after = _canonical(_dig(state, "services", "default", "namespace_tree"))
            if after == baseline:
                self._pass(f"[{name}] namespace_tree stable over {settle:g}s")
            else:
                self._fail(f"[{name}] namespace_tree changed over {settle:g}s")
                print("  before: " + baseline, file=sys.stderr)
                print("  after:  " + after, file=sys.stderr)

    # ── Teardown ───────────────────────────────────────────────────────────────
    def cleanup(self):
        """Stop everything. Returns True if any relay exited badly."""
        if self._cleaned:
            return False
        self._cleaned = True

        actors = [a for a in self.actors.values() if a.proc is not None]
        relays = [
            r
            for r in self.relays.values()
            if r.proc is not None and not r.killed and not r.stopped
        ]

        for proc in [a.proc for a in actors] + [r.proc for r in relays]:
            with contextlib.suppress(OSError):
                proc.terminate()

        # Actors get a short grace, then SIGKILL. Their status is not
        # meaningful — most are killed at their deadline by design.
        deadline = time.monotonic() + ACTOR_GRACE
        for actor in actors:
            _reap(actor.proc, max(0.0, deadline - time.monotonic()))

        relay_failed = False
        for relay in relays:
            status = _reap(relay.proc, self._term_timeout(relay))
            if status != 0:
                print(
                    f"FAIL: relay {relay.name} exited {status} — crash, hang, "
                    "or sanitizer leak",
                    file=sys.stderr,
                )
                self._dump_relay_log(relay.name)
                relay_failed = True

        for relay in self.relays.values():
            if relay.proc is not None and not relay.killed:
                self._check_access_log(relay)
        return relay_failed

    def _check_access_log(self, relay):
        """Each line of a relay's access log carries that relay's pop=<name>."""
        path = self.access_log_path(relay.name)
        lines = path.read_text(encoding="utf-8").splitlines() if path.exists() else []
        if not lines:
            # A fabric peer is not a MoQ session, so a relay without clients logs none.
            if not self.fabric:
                self._fail(f"[{relay.name}] access log is empty or missing")
            return
        expected = f"pop={relay.name}"
        wrong = [line for line in lines if line.split(" ")[2:3] != [expected]]
        if wrong:
            self._fail(
                f"[{relay.name}] {len(wrong)} access log lines lack {expected}: {wrong[0]}"
            )


def _resolve_moqbin(binary):
    """Resolve the moxygen install's bin/ (moqdateserver, moqtextclient).

    An MOQBIN already in the environment wins (ctest sets it per test);
    otherwise it comes from the tool-paths file the configure writes next to
    the binary. Mirrored in test/test_moqbin.sh for the bash tests.
    """
    from_env = os.environ.get("MOQBIN")
    if from_env:
        return Path(from_env)
    tools_env = Path(binary).resolve().parent / "moqx-tools.env"
    if tools_env.is_file():
        return Path(read_shell_vars(tools_env).get("MOQBIN", ""))
    return Path("")


def _resolve_base_port(key):
    """Resolve this test's port base.

    Every harness test must claim its own base in test_ports.sh: ctest runs
    these in parallel, and a shared base means concurrent tests collide.
    """
    name = f"TEST_HARNESS_{key.upper()}_BASE"
    from_env = os.environ.get("HARNESS_BASE_PORT")
    if from_env:
        raw, source = from_env, "HARNESS_BASE_PORT"
    else:
        ports = read_shell_vars(_TEST_DIR / "test_ports.sh")
        if name not in ports:
            raise HarnessError(
                f"{name} is not declared in test/test_ports.sh — claim a base "
                "there before running this test"
            )
        raw, source = ports[name], f"{name} in test/test_ports.sh"
    try:
        base = int(raw)
    except ValueError:
        raise HarnessError(f"{source} is not a number: {raw!r}") from None
    slot = int(os.environ.get("MOQ_HARNESS_PORT_SLOT", "0"))
    if not 0 <= slot < PORT_SLOTS:
        raise HarnessError(f"MOQ_HARNESS_PORT_SLOT={slot}: want 0 to {PORT_SLOTS - 1}")
    return base + slot * PORTS_PER_TEST


def _parse_args(argv):
    parser = argparse.ArgumentParser(description="moqx relay topology integration test")
    parser.add_argument(
        "binary", nargs="?", default=None, help="path to the moqx binary"
    )
    parser.add_argument(
        "--save-logs",
        nargs="?",
        const=True,
        default=None,
        metavar="DIR",
        help="save relay DBG4 logs, configs and actor output to DIR",
    )
    # ctest passes the binary positionally; a bare "" from a shell caller is
    # not a path.
    return parser.parse_args([a for a in argv if a != ""])


def main(run, base_port_key, peering=None):
    """`peering` fixes the interconnect for a test that runs over only one."""
    peering = peering or _PEERING
    sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    sys.stderr.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)

    args = _parse_args(sys.argv[1:])
    script_stem = Path(sys.argv[0]).stem
    # Per-test, per-draft, per-stack and per-peering, like the ctest names: concurrent tests all
    # produce relay-A.log and A.yaml, and would otherwise clobber each other.
    draft = os.environ.get("MOQ_HARNESS_MOQT_VERSION", "16")
    stack_suffix = "" if draft in ("", "16") else f"_d{draft}"
    if _QUIC_STACK != "mvfst":
        stack_suffix += f"_{_QUIC_STACK}"
    if peering != "cluster":
        stack_suffix += f"_{peering}"
    default_log_dir = _REPO / ".scratch/moq_harness_logs" / (script_stem + stack_suffix)

    # ctest's TIMEOUT sends SIGTERM, and Python's default handler exits without
    # running `finally` — leaving relays bound to this test's ports and failing
    # every later run. Restoring the default handler first means a second signal
    # is fatal, so cleanup cannot be re-entered.
    def on_signal(signum, _frame):
        signal.signal(signal.SIGTERM, signal.SIG_DFL)
        signal.signal(signal.SIGINT, signal.SIG_DFL)
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)

    harness = None
    tmpdir = None
    log_dir = None
    relay_failed = False
    rc = 0
    try:
        binary = Path(args.binary) if args.binary else _REPO / "build/default/moqx"
        moqbin = _resolve_moqbin(binary)
        base_port = _resolve_base_port(base_port_key)

        relay_log_args = []
        if args.save_logs is not None:
            log_dir = (
                Path(args.save_logs)
                if isinstance(args.save_logs, str)
                else default_log_dir
            )
            # Deliberately NOT applied to actors: expect_received looks for a
            # leading digit, and a DBG4 line starting with one would false-PASS.
            relay_log_args = ["--logging=DBG4"]

        for path in (binary, moqbin / "moqdateserver", moqbin / "moqtextclient"):
            if not os.access(path, os.X_OK):
                raise HarnessError(f"not found or not executable: {path}")

        # Scratch under the repo's .scratch (a gitignored symlink) rather than
        # /tmp: DBG4 relay logs get large and /tmp is tmpfs on some hosts.
        scratch = _REPO / ".scratch"
        tmpdir = Path(
            tempfile.mkdtemp(
                prefix="moq_harness.", dir=scratch if scratch.is_dir() else None
            )
        )

        harness = Harness(binary, moqbin, base_port, tmpdir, relay_log_args, peering)
        run(harness)
    except HarnessError as error:
        print(f"HARNESS ERROR: {error}", file=sys.stderr)
        rc = 1
    except SystemExit as error:
        rc = error.code if isinstance(error.code, int) else 1
    finally:
        relay_failed = harness.cleanup() if harness is not None else False
        failed = rc != 0 or relay_failed or (harness is not None and harness.failures)
        if log_dir is None and failed:
            log_dir = default_log_dir
        if tmpdir is not None:
            if log_dir is not None:
                log_dir.mkdir(parents=True, exist_ok=True)
                for pattern in ("*.log", "*.out", "*.yaml"):
                    for path in tmpdir.glob(pattern):
                        shutil.copy2(path, log_dir / path.name)
                print(f"Logs saved to {log_dir}")
            shutil.rmtree(tmpdir, ignore_errors=True)

    if rc == 0:
        print()
        if harness is not None and harness.failures:
            print(f"{harness.failures} assertion(s) failed.", file=sys.stderr)
            rc = 1
        elif relay_failed:
            print("All assertions passed, but a relay exited badly.", file=sys.stderr)
            rc = 1
        else:
            print("All assertions passed.")
    sys.exit(rc)
