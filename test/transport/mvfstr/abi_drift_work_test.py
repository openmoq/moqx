#!/usr/bin/env python3
"""abi_drift_work_test.py — `abi_drift.py` leaves what the caller keeps in --work alone.

The directory given as --work may hold the caller's own files, so the drift script works in a
directory of its own under it and removes only that. Each case seeds --work with a file and with
`header/` and `crate/` directories that hold a file each, and runs one mode of the script:

  header  on the header, with the compilers given;
  rust    on the crate, with a stand-in cargo whose first check (the control) passes and whose
          later checks fail on a const evaluation error, as the real ones do.

The run must pass, and leave the seeded files with their contents and nothing else in --work.

Usage:
  abi_drift_work_test.py --drift abi_drift.py --header moqx_mvfstr.h --crate DIR --cxx CXX \
      [--cc CC] --work DIR
Exit status 0 when both cases behave as stated, 1 otherwise.
"""

from __future__ import annotations

import argparse
import os
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile

SEEDED = {
    "keep.txt": "a file of the caller\n",
    os.path.join("header", "keep.txt"): "a file of the caller under header/\n",
    os.path.join("crate", "keep.txt"): "a file of the caller under crate/\n",
}


def fail(message: str) -> None:
    print(f"FAIL [abi-drift-work]: {message}")


def tail(output: str, lines: int = 12) -> str:
    """The last `lines` lines of the drift script's output."""
    return "\n".join(output.splitlines()[-lines:])


def stand_in_cargo(base: str) -> str:
    """A cargo whose first call succeeds and whose later calls fail on a const evaluation error."""
    marker = shlex.quote(os.path.join(base, "cargo-called"))
    cargo = os.path.join(base, "cargo")
    with open(cargo, "w", encoding="utf-8") as f:
        f.write(
            "#!/bin/sh\n"
            f"if [ -e {marker} ]; then\n"
            "  echo 'error[E0080]: evaluation of constant value failed' >&2\n"
            "  exit 101\n"
            "fi\n"
            f": > {marker}\n"
        )
    os.chmod(cargo, os.stat(cargo).st_mode | stat.S_IXUSR)
    return cargo


def run_case(
    args: argparse.Namespace, base: str, label: str, mode_args: list[str]
) -> int:
    """Seeds a fresh --work, runs one mode of the drift script on it, and checks what is left."""
    work = os.path.join(base, label)
    for path, content in SEEDED.items():
        os.makedirs(os.path.dirname(os.path.join(work, path)), exist_ok=True)
        with open(os.path.join(work, path), "w", encoding="utf-8") as f:
            f.write(content)
    result = subprocess.run(
        [sys.executable, "-I", args.drift, *mode_args, "--work", work],
        capture_output=True,
        text=True,
    )
    output = result.stdout + result.stderr
    failures = 0
    if result.returncode != 0:
        failures += 1
        fail(f"{label}: exit {result.returncode}; output ends:\n{tail(output)}")
    for path, content in SEEDED.items():
        try:
            with open(os.path.join(work, path), encoding="utf-8") as f:
                kept = f.read() == content
        except OSError:
            kept = False
        if not kept:
            failures += 1
            fail(f"{label}: the caller's {path} in --work is gone or changed")
    left = sorted(os.listdir(work))
    seeded = sorted({path.split(os.sep)[0] for path in SEEDED})
    if left != seeded:
        failures += 1
        fail(
            f"{label}: --work holds {left} after the run, not only the caller's {seeded}"
        )
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--drift", required=True)
    parser.add_argument("--header", required=True)
    parser.add_argument("--crate", required=True)
    parser.add_argument("--cxx", required=True)
    parser.add_argument("--cc", default="")
    parser.add_argument("--work", required=True)
    args = parser.parse_args()
    os.makedirs(args.work, exist_ok=True)
    base = tempfile.mkdtemp(prefix="run-", dir=args.work)

    failures = run_case(
        args,
        base,
        "header",
        [
            "header",
            "--header",
            args.header,
            "--cxx",
            args.cxx,
            "--cc",
            args.cc or args.cxx,
        ],
    )
    failures += run_case(
        args,
        base,
        "rust",
        [
            "rust",
            "--header",
            args.header,
            "--crate",
            args.crate,
            "--cargo",
            stand_in_cargo(base),
            "--jobs",
            "1",
        ],
    )

    if failures:
        print(f"abi-drift-work: {failures} check(s) failed; their files are in {base}")
        return 1
    shutil.rmtree(base)
    print("PASS [abi-drift-work]")
    return 0


if __name__ == "__main__":
    sys.exit(main())
