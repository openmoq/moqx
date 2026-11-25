#!/usr/bin/env python3
# Copyright (c) OpenMOQ contributors.
# Licensed under the Apache 2.0 license in the root LICENSE file.

import subprocess
import sys
import tempfile
from pathlib import Path

issuer = str(Path(sys.argv[1]).resolve())
openssl = sys.argv[2]
fixtures = Path(__file__).resolve().parent
public = fixtures / "c4m_es256_public.pem"
private = fixtures / "c4m_es256_private.pem"


def decode_cbor(data, pos=0):
    """Decode the definite-length subset of CBOR that an issued token uses."""
    major, info = data[pos] >> 5, data[pos] & 0x1F
    pos += 1
    value = info
    if info >= 24:
        size = 1 << (info - 24)
        value = int.from_bytes(data[pos : pos + size], "big")
        pos += size
    if major == 0:
        return value, pos
    if major == 1:
        return -1 - value, pos
    if major in (2, 3):
        raw = data[pos : pos + value]
        return (raw if major == 2 else raw.decode()), pos + value
    if major == 4:
        items = []
        for _ in range(value):
            item, pos = decode_cbor(data, pos)
            items.append(item)
        return items, pos
    if major == 5:
        entries = {}
        for _ in range(value):
            key, pos = decode_cbor(data, pos)
            item, pos = decode_cbor(data, pos)
            # The moqt claim nests arrays as values only, so keys are always hashable.
            entries[key] = item
        return entries, pos
    if major == 6:
        return decode_cbor(data, pos)
    return value, pos


def audiences(token):
    """Return the aud claim of a COSE_Sign1/Mac0 token as a list."""
    envelope, _ = decode_cbor(token)
    claims, _ = decode_cbor(envelope[2])
    aud = claims.get(3, [])
    return [aud] if isinstance(aud, str) else aud


with tempfile.TemporaryDirectory(prefix="moqx-971-cli-") as work:
    root = Path(work)
    config = root / "relay.yaml"
    config.write_text(
        '''listeners:
  main:
    udp: {socket: {address: "127.0.0.1", port: 9668}}
    tls: {insecure: true}
    endpoint: "/moq"
service_defaults:
  max_subscription_buffer_kb: 51200
services:
  live:
    match: [{authority: {any: true}, path: {prefix: "/"}}]
    cache: {enabled: true, max_tracks: 100, max_groups_per_track: 3}
    auth:
      enabled: true
      es256_keys: [{id: "es-key", public_key_file: "'''
        + str(public)
        + """"}]
      audiences: ["relay-a"]
      min_revalidation_interval_seconds: 1
      max_tokens_per_message: 4
"""
    )
    base = [
        "--auth_actions=setup,publish",
        "--auth_namespace=live",
        "--auth_track=video",
        "--auth_output=hex",
    ]

    def run(name, args, good):
        result = subprocess.run(
            [issuer, *base, *args],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=15,
        )
        assert (result.returncode == 0) == good, (
            name,
            result.returncode,
            result.stderr[-1500:],
        )
        if good:
            data = bytes.fromhex(result.stdout.strip())
            assert data[0] == (0xD1 if name == "hmac" else 0xD2), name
        else:
            assert not result.stdout.strip(), (name, "stdout is not empty on error")
            assert "local-test-secret" not in result.stdout + result.stderr, (
                name,
                "secret leaked",
            )
        print(name + ": PASS")
        return data if good else None

    run(
        "es256-direct",
        ["--auth_private_key_file=" + str(private), "--auth_key_id=es-key"],
        True,
    )
    configured = ["--config=" + str(config), "--auth_service=live"]
    run(
        "es256-public-only-config",
        [*configured, "--auth_private_key_file=" + str(private)],
        True,
    )
    run("public-only-cannot-mint-without-private-key", configured, False)
    run(
        "mutually-exclusive-signing-options",
        ["--auth_private_key_file=" + str(private), "--auth_secret=local-test-secret"],
        False,
    )
    run(
        "unknown-configured-key",
        [
            *configured,
            "--auth_private_key_file=" + str(private),
            "--auth_key_id=unknown",
        ],
        False,
    )
    wrong = root / "wrong-private.pem"
    subprocess.run(
        [
            openssl,
            "genpkey",
            "-algorithm",
            "EC",
            "-pkeyopt",
            "ec_paramgen_curve:P-256",
            "-out",
            str(wrong),
        ],
        check=True,
        capture_output=True,
    )
    run(
        "mismatched-private-public-key",
        [*configured, "--auth_private_key_file=" + str(wrong)],
        False,
    )
    encrypted = root / "encrypted-private.pem"
    subprocess.run(
        [
            openssl,
            "pkey",
            "-in",
            str(private),
            "-aes-256-cbc",
            "-passout",
            "pass:test",
            "-out",
            str(encrypted),
        ],
        check=True,
        capture_output=True,
    )
    run(
        "encrypted-private-key-does-not-prompt",
        ["--auth_private_key_file=" + str(encrypted)],
        False,
    )
    # The key-consistency check must accept the claims the token was issued with.
    token = run(
        "es256-config-with-audience",
        [
            *configured,
            "--auth_private_key_file=" + str(private),
            "--auth_audience=relay-a",
        ],
        True,
    )
    assert audiences(token) == ["relay-a"], audiences(token)
    run(
        "es256-config-with-revalidation",
        [
            *configured,
            "--auth_private_key_file=" + str(private),
            "--auth_revalidate_seconds=30",
        ],
        True,
    )
    # A bad signature is still reported as a key mismatch when claims are present.
    run(
        "mismatched-key-with-audience",
        [
            *configured,
            "--auth_private_key_file=" + str(wrong),
            "--auth_audience=relay-a",
        ],
        False,
    )
    # The relay accepts DPoP windows of 1 to 86400 seconds; the issuer must not mint others.
    for window in ("0", "86401"):
        run(
            "dpop-window-" + window + "-is-refused",
            [
                "--auth_secret=local-validation-only",
                "--auth_key_id=hmac-key",
                "--auth_dpop_key_file=" + str(private),
                "--auth_dpop_window_seconds=" + window,
            ],
            False,
        )
    run("hmac", ["--auth_secret=local-validation-only", "--auth_key_id=hmac-key"], True)
