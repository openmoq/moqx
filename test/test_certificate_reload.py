#!/usr/bin/env python3
"""Live certificate reload through POST and SIGHUP, with ongoing MoQ traffic.

Runs secure mvfst and QMUX listeners in one process. Both keep a publisher and
subscriber alive throughout PEM and PKCS#12 rotation and rejected candidates.
Fresh QMUX TLS handshakes independently check the served leaf fingerprint;
CertificateReloadHandshake covers the mvfst peer certificate and real resumption.
Only local loopback endpoints and generated, temporary test credentials are used.
"""

from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from lib.shellvars import read_shell_vars


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def wait_for(probe, description, timeout=15):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if probe():
            return
        time.sleep(0.1)
    raise AssertionError(f"timed out waiting for {description}")


class LiveReload:
    def __init__(self, binary, moqbin, directory, base_port):
        self.binary = binary
        self.moqbin = moqbin
        self.directory = directory
        self.base = base_port
        self.relay = None
        self.actors = []
        self.subscribers = []
        self.config = directory / "config.yaml"
        self.logs = []
        self.tls_context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        self.tls_context.check_hostname = False
        self.tls_context.verify_mode = ssl.CERT_NONE
        self.tls_context.minimum_version = ssl.TLSVersion.TLSv1_3
        self.tls_context.set_alpn_protocols(["moqt-18"])

    def launch(self, name, args):
        path = self.directory / f"{name}.log"
        self.logs.append(path)
        with path.open("wb") as output:
            process = subprocess.Popen(args, stdout=output, stderr=subprocess.STDOUT)
        return process, path

    def request(self, method="GET", path="/config/reload"):
        connection = http.client.HTTPConnection("127.0.0.1", self.base + 2, timeout=5)
        try:
            connection.request(method, path)
            response = connection.getresponse()
            return response.status, json.loads(response.read())
        finally:
            connection.close()

    def ready(self):
        if self.relay.poll() is not None:
            raise AssertionError(f"relay exited early: {self.relay.returncode}")
        try:
            # Admin starts before the reloader is attached. Wait for the reload
            # endpoint itself so a fast /info cannot race the first POST.
            status, _ = self.request()
            return status == 200
        except (OSError, http.client.HTTPException):
            return False

    def generate(self, name):
        cert, key = self.directory / f"{name}.pem", self.directory / f"{name}.key"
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
        der = ssl.PEM_cert_to_DER_cert(cert.read_text())
        return hashlib.sha256(der).hexdigest()

    def set_pem(self, listener, cert, key=None):
        for source, destination in (
            (f"{cert}.pem", f"{listener}.pem"),
            (f"{key or cert}.key", f"{listener}.key"),
        ):
            pending = self.directory / f"{destination}.next"
            shutil.copyfile(self.directory / source, pending)
            pending.replace(self.directory / destination)

    def write_config(self, pkcs12=False):
        listeners = []
        for index, (name, stack) in enumerate(
            (("mvfst", "mvfst"), ("qmux", "proxygen_qmux"))
        ):
            if pkcs12:
                tls = f'      pkcs12_file: "{self.directory / "active.p12"}"\n      pkcs12_password: "test-password"\n'
            else:
                tls = (
                    f'      cert_file: "{self.directory / (name + ".pem")}"\n'
                    f'      key_file: "{self.directory / (name + ".key")}"\n'
                )
            listeners.append(
                f"  {name}:\n    quic_stack: {stack}\n"
                f'    udp:\n      socket:\n        address: "127.0.0.1"\n        port: {self.base + index}\n'
                f"    tls:\n      insecure: false\n{tls}    moqt_versions: [18]\n"
            )
        pending = self.config.with_suffix(".next")
        pending.write_text(
            'relay_id: "certificate-reload-test"\nthreads: 2\nlisteners:\n'
            + "".join(listeners)
            + "services:\n  default:\n    match:\n"
            '      - authority: {any: true}\n        path: {prefix: "/"}\n'
            "    cache:\n      enabled: false\n      max_tracks: 100\n      max_groups_per_track: 3\n"
            "    max_subscription_buffer_kb: 51200\n"
            + f'admin:\n  address: "127.0.0.1"\n  port: {self.base + 2}\n  plaintext: true\n'
        )
        pending.replace(self.config)

    def peer_fingerprint(self):
        with socket.create_connection(("127.0.0.1", self.base + 1), timeout=5) as sock:
            with self.tls_context.wrap_socket(
                sock, server_hostname="localhost"
            ) as secured:
                require(
                    not secured.session_reused,
                    "identity probe unexpectedly resumed a session",
                )
                require(
                    secured.selected_alpn_protocol() == "moqt-18",
                    "QMUX TLS did not negotiate MoQ",
                )
                return hashlib.sha256(secured.getpeercert(binary_form=True)).hexdigest()

    def capture_ticket(self):
        with socket.create_connection(("127.0.0.1", self.base + 1), timeout=5) as sock:
            with self.tls_context.wrap_socket(
                sock, server_hostname="localhost"
            ) as secured:
                # NewSessionTicket is post-handshake TLS data. Read until OpenSSL
                # processes it; no QMUX application session is needed for this probe.
                secured.settimeout(0.1)
                deadline = time.monotonic() + 3
                while not secured.session.has_ticket and time.monotonic() < deadline:
                    try:
                        secured.recv(1)
                    except socket.timeout:
                        pass
                require(
                    secured.session.has_ticket,
                    "QMUX did not issue a TLS session ticket",
                )
                return secured.session

    def assert_resumption(self, session):
        with socket.create_connection(("127.0.0.1", self.base + 1), timeout=5) as sock:
            with self.tls_context.wrap_socket(
                sock, server_hostname="localhost", session=session
            ) as secured:
                require(
                    secured.session_reused,
                    "QMUX discarded the ticket during same-identity rotation",
                )
        print("PASS: QMUX TLS resumed with a ticket issued before rotation", flush=True)

    def assert_result(self, result, fingerprint, generation, statuses):
        report = result["certificates"]
        rows = {row["listener"]: row for row in report["listeners"]}
        require(set(rows) == {"mvfst", "qmux"}, f"unexpected listener results: {rows}")
        for name, row in rows.items():
            require(row["status"] in statuses, f"{name}: unexpected result {row}")
            applied = row["applied"]
            require(applied is not None, f"{name}: no applied certificate metadata")
            require(
                applied["generation"] == generation,
                f"{name}: wrong applied generation {applied}",
            )
            require(
                applied["fingerprint_sha256"] == fingerprint,
                f"{name}: wrong applied fingerprint {applied}",
            )
            require(applied["expires_at"].endswith("Z"), f"{name}: expiry is not UTC")
        require(
            self.peer_fingerprint() == fingerprint,
            "fresh QMUX handshake serves wrong certificate",
        )
        return report["attempt"]

    def post(self):
        status, result = self.request("POST")
        require(status == 200, f"POST reload returned HTTP {status}: {result}")
        return result

    @staticmethod
    def objects(path):
        return sum(
            line[:1].isdigit() for line in path.read_text(errors="replace").splitlines()
        )

    def media_grows(self, label):
        baseline = [self.objects(path) for _, path in self.subscribers]

        def grew():
            for process, path in self.actors:
                require(
                    process.poll() is None, f"actor {path.name} exited during {label}"
                )
            return all(
                self.objects(path) > before
                for (_, path), before in zip(self.subscribers, baseline)
            )

        wait_for(grew, f"continued media on both original subscribers after {label}")
        print(
            f"PASS: both original subscribers received new objects after {label}",
            flush=True,
        )

    def start_media(self):
        for index, name in enumerate(("mvfst", "qmux")):
            transport = ["--qmux", "--quic=false"] if name == "qmux" else []
            publisher = self.launch(
                name + "-publisher",
                [
                    str(self.moqbin / "moqdateserver"),
                    f"--relay_url=https://127.0.0.1:{self.base + index}/moq-relay",
                    f"--ns=reload-{name}",
                    f"--port={self.base + 3 + index}",
                    "--versions=18",
                    "--insecure",
                    *transport,
                ],
            )
            self.actors.append(publisher)

            def published(name=name):
                status, state = self.request(path="/state")
                require(status == 200, "cannot read relay state")
                children = (
                    state.get("services", {})
                    .get("default", {})
                    .get("namespace_tree", {})
                    .get("children", {})
                )
                return f"reload-{name}" in children

            wait_for(published, f"{name} namespace publication")
            subscriber = self.launch(
                name + "-subscriber",
                [
                    str(self.moqbin / "moqtextclient"),
                    f"--connect_url=https://127.0.0.1:{self.base + index}/moq-relay",
                    f"--track_namespace=reload-{name}",
                    "--track_name=date",
                    "--versions=18",
                    "--insecure",
                    *(["--qmux"] if name == "qmux" else []),
                ],
            )
            self.actors.append(subscriber)
            self.subscribers.append(subscriber)
        self.media_grows("initial connection")

    def run(self):
        a = self.generate("a")
        b = self.generate("b")
        for name in ("mvfst", "qmux"):
            self.set_pem(name, "a")
        self.write_config()
        self.relay, _ = self.launch(
            "relay", [str(self.binary), f"--config={self.config}"]
        )
        wait_for(self.ready, "relay readiness")
        self.assert_result(self.post(), a, 1, {"unchanged"})
        ticket = self.capture_ticket()
        self.start_media()

        for name in ("mvfst", "qmux"):
            self.set_pem(name, "b")
        applied = self.post()
        require(
            applied["certificates"]["status"] == "applied",
            "valid rotation was not applied",
        )
        self.assert_result(applied, b, 2, {"applied"})
        self.assert_resumption(ticket)
        self.media_grows("PEM rotation A to B")

        # One valid new candidate and one wrong key must not partially install.
        self.set_pem("mvfst", "a")
        self.set_pem("qmux", "b", "a")
        rejected = self.post()
        require(
            rejected["certificates"]["status"] == "rejected",
            "invalid candidate not rejected",
        )
        attempt = self.assert_result(rejected, b, 2, {"rejected", "not_applied"})
        self.media_grows("rejected mismatched key")

        for name in ("mvfst", "qmux"):
            self.set_pem(name, "a")
        self.relay.send_signal(signal.SIGHUP)

        def signal_finished():
            status, body = self.request()
            last = body.get("last_result")
            return (
                status == 200
                and last
                and last.get("certificates", {}).get("attempt", 0) > attempt
            )

        wait_for(signal_finished, "persisted SIGHUP result")
        _, observed = self.request()
        self.assert_result(observed["last_result"], a, 3, {"applied"})
        self.media_grows("SIGHUP rotation B to A")

        subprocess.run(
            [
                "openssl",
                "pkcs12",
                "-export",
                "-in",
                str(self.directory / "b.pem"),
                "-inkey",
                str(self.directory / "b.key"),
                "-out",
                str(self.directory / "active.p12"),
                "-passout",
                "pass:test-password",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self.write_config(pkcs12=True)
        self.assert_result(self.post(), b, 4, {"applied"})
        self.media_grows("PKCS#12 rotation")

        (self.directory / "active.p12").write_bytes(b"invalid-test-pkcs12")
        status, failed = self.request("POST")
        require(status == 400, f"invalid PKCS#12 returned HTTP {status}")
        self.assert_result(failed, b, 4, {"rejected", "not_applied"})
        self.media_grows("rejected PKCS#12 config load")
        print(
            "PASS: POST/SIGHUP metadata, fresh QMUX identity, and held mvfst/QMUX media",
            flush=True,
        )

    def cleanup(self):
        for process, _ in self.actors:
            if process.poll() is None:
                process.terminate()
        for process, _ in self.actors:
            try:
                process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        if self.relay:
            if self.relay.poll() is None:
                self.relay.terminate()
            try:
                result = self.relay.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.relay.kill()
                self.relay.wait()
                raise AssertionError("relay did not terminate gracefully") from None
            require(result == 0, f"relay exited with {result}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--moqbin", type=Path, default=None)
    parser.add_argument("--base-port", type=int, default=None)
    args = parser.parse_args()
    if args.base_port is None:
        ports = read_shell_vars(Path(__file__).with_name("test_ports.sh"))
        args.base_port = int(ports["TEST_CERTIFICATE_RELOAD_BASE"])
    if args.moqbin is None:
        tools_file = args.binary.resolve().parent / "moqx-tools.env"
        tools = read_shell_vars(tools_file) if tools_file.exists() else {}
        args.moqbin = Path(os.environ.get("MOQBIN") or tools.get("MOQBIN", ""))
    for binary in (
        args.binary,
        args.moqbin / "moqdateserver",
        args.moqbin / "moqtextclient",
    ):
        require(
            os.access(binary, os.X_OK), f"binary not found or not executable: {binary}"
        )

    def interrupted(signum, _frame):
        signal.signal(signum, signal.SIG_DFL)
        raise RuntimeError(f"test interrupted by signal {signum}")

    signal.signal(signal.SIGTERM, interrupted)
    signal.signal(signal.SIGINT, interrupted)
    with tempfile.TemporaryDirectory(prefix="moqx-certificate-reload-") as temporary:
        test = LiveReload(args.binary, args.moqbin, Path(temporary), args.base_port)
        failed = False
        try:
            test.run()
        except Exception as error:
            failed = True
            print(f"FAIL: {error}", file=sys.stderr)
        finally:
            try:
                test.cleanup()
            except Exception as error:
                failed = True
                print(f"FAIL: cleanup: {error}", file=sys.stderr)
            if failed:
                for path in test.logs:
                    print(f"Last lines of {path.name}:", file=sys.stderr)
                    print(
                        "\n".join(path.read_text(errors="replace").splitlines()[-30:]),
                        file=sys.stderr,
                    )
        return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
