#!/usr/bin/env python3
"""abi_drift_names_test.py — `abi_drift.py rust` pairs fields by name, in order.

A Rust mirror whose fields were reordered or renamed together with their const asserts is
consistent with itself, so `cargo check` passes it, yet it no longer matches the header. The drift
script must reject such a mirror when it pairs the Rust fields with the header's, before it runs
cargo. Each case runs the script on a copy of the crate with a stand-in cargo that records
each call and succeeds:

  control  the unchanged copy passes the pairing (`r#gen` pairs with `gen`), so cargo is called;
  swap     moqx_mvfstr_conn_key's `index` and `r#gen` trade places, struct and offsets both: exit 1,
           a FAIL line naming moqx_mvfstr_conn_key, and no cargo call;
  rename   moqx_mvfstr_conn_shared's `srtt_us` is `smoothed_rtt_us` in the struct, its assert and
           every use in the crate: exit 1, a FAIL line naming moqx_mvfstr_conn_shared, and no
           cargo call.

Usage:
  abi_drift_names_test.py --drift abi_drift.py --header moqx_mvfstr.h --crate DIR \
      --work DIR
Exit status 0 when every case behaves as stated, 1 otherwise.
"""

from __future__ import annotations

import argparse
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys


def fail(message: str) -> None:
    print(f"FAIL [abi-drift-names]: {message}")


def tail(output: str, lines: int = 12) -> str:
    """The last `lines` lines of the drift script's output."""
    return "\n".join(output.splitlines()[-lines:])


def run_case(args: argparse.Namespace, label: str, edit) -> tuple[int, str, bool]:
    """Copies the crate, applies `edit` to each .rs file under its src/, runs the drift script
    with a recording cargo, and returns (exit status, output, whether cargo was called)."""
    base = os.path.join(args.work, label)
    shutil.rmtree(base, ignore_errors=True)
    crate = os.path.join(base, "crate")
    shutil.copytree(args.crate, crate, ignore=shutil.ignore_patterns("target"))
    applied = False
    for directory, _, files in os.walk(os.path.join(crate, "src")):
        for name in (n for n in files if n.endswith(".rs")):
            path = os.path.join(directory, name)
            with open(path, encoding="utf-8") as f:
                text = f.read()
            changed = edit(text)
            if changed != text:
                applied = True
                with open(path, "w", encoding="utf-8") as f:
                    f.write(changed)
    if not applied and label != "control":
        raise SystemExit(f"case {label}: the edit did not apply under {crate}/src")
    marker = os.path.join(base, "cargo-calls")
    cargo = os.path.join(base, "cargo")
    with open(cargo, "w", encoding="utf-8") as f:
        f.write(f'#!/bin/sh\necho "$@" >> {shlex.quote(marker)}\n')
    os.chmod(cargo, os.stat(cargo).st_mode | stat.S_IXUSR)
    result = subprocess.run(
        [
            sys.executable,
            "-I",
            args.drift,
            "rust",
            "--header",
            args.header,
            "--crate",
            crate,
            "--cargo",
            cargo,
            "--work",
            os.path.join(base, "work"),
            "--jobs",
            "1",
        ],
        capture_output=True,
        text=True,
    )
    return result.returncode, result.stdout + result.stderr, os.path.exists(marker)


def swap_conn_key(text: str) -> str:
    """moqx_mvfstr_conn_key with `r#gen` first, and offsets asserted to match."""
    struct = re.compile(
        r"(pub struct ConnKey \{\n)(    /// Slot index\.\n    pub index: u32,\n)"
        r"(    /// Slot generation[^\n]*\n    pub r#gen: u32,\n)"
    )
    text = struct.sub(lambda m: m.group(1) + m.group(3) + m.group(2), text)
    text = text.replace(
        "field!(ConnKey, index, 0, 4);", "field!(ConnKey, index, 4, 4);"
    )
    return text.replace(
        "field!(ConnKey, r#gen, 4, 4);", "field!(ConnKey, r#gen, 0, 4);"
    )


def rename_srtt(text: str) -> str:
    """moqx_mvfstr_conn_shared's `srtt_us` renamed in the struct, its assert and its uses."""
    return re.sub(r"\bsrtt_us\b", "smoothed_rtt_us", text)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--drift", required=True)
    parser.add_argument("--header", required=True)
    parser.add_argument("--crate", required=True)
    parser.add_argument("--work", required=True)
    args = parser.parse_args()
    failures = 0

    _, output, called = run_case(args, "control", lambda text: text)
    if not called:
        failures += 1
        fail(
            f"control: the unchanged mirror does not pass the pairing (no cargo call):\n{tail(output)}"
        )

    for label, edit, record in (
        ("swap", swap_conn_key, "moqx_mvfstr_conn_key"),
        ("rename", rename_srtt, "moqx_mvfstr_conn_shared"),
    ):
        status, output, called = run_case(args, label, edit)
        named = any(
            line.startswith("FAIL [abi-drift-rust]:") and record in line
            for line in output.splitlines()
        )
        if status != 1 or not named or called:
            failures += 1
            fail(
                f"{label}: expected exit 1, a FAIL line naming {record} and no cargo call; got "
                f"exit {status}, named {named}, cargo called {called}; output ends:\n{tail(output)}"
            )

    if failures:
        print(f"abi-drift-names: {failures} case(s) failed")
        return 1
    print("PASS [abi-drift-names]")
    return 0


if __name__ == "__main__":
    sys.exit(main())
