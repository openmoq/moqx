#!/usr/bin/env python3
"""symbols.py — symbol checks of the mvfstr crate's archives.

Subcommands, each one ctest:

  openssl  cargo's archive carries no global unprefixed `SSL_`, `EVP_` or `CRYPTO_` symbol,
           defined or referenced: folly and fizz link OpenSSL 3, so one would clash with
           OpenSSL's or bind to it. aws-lc-rs prefixes its own symbols; the check also requires
           prefixed aws-lc definitions, so that it is not passing on an archive without the TLS
           stack.
  exports  the archive moqx links defines no global symbol outside the C ABI (`moqx_mvfstr_*`)
           and, in an instrumented build, LLVM's profile symbols (`__llvm_profile_*`, which the
           profiler runtime reads), and defines every such symbol cargo's archive does. Rust's
           runtime (compiler_builtins' weak `cbrt`, `fma`, `__udivti3`, ...) would otherwise
           resolve references from moqx, mvfst and folly ahead of libm and libgcc, changing what
           the other stacks run.
  probes   the moqx executable defines no test probe entry (`moqx_mvfstr_probe_*`) in its symbol
           table or its dynamic symbol table: the probes, which panic a pump or inject events on
           demand, are linked into the test executables only. A binary without a symbol table
           (stripped) fails, since it could hide them.

Usage:
  symbols.py openssl --nm NM --archive CARGO_ARCHIVE
  symbols.py exports --nm NM --archive LINKED_ARCHIVE --cargo-archive CARGO_ARCHIVE
  symbols.py probes --nm NM --binary MOQX
Exit status 0 when every assertion holds, 1 otherwise.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys

UNPREFIXED = re.compile(r"^(SSL|EVP|CRYPTO)_")
AWS_LC = re.compile(r"^aws_lc_[0-9_]+_(SSL|EVP|CRYPTO)_")
ABI_PREFIX = "moqx_mvfstr_"
PROFILE_PREFIX = "__llvm_profile_"
PROBE_PREFIX = "moqx_mvfstr_probe_"
UNDEFINED = ("U", "w", "v")


def global_symbols(nm: str, archive: str) -> list[tuple[str, str, str]] | None:
    """(member, type, name) of every global symbol in `archive`, defined or undefined, as
    `nm -g` lists them: weak, unique and indirect-function symbols included, whose types are
    lowercase too, and local symbols, which take no part in linking, left out."""
    run = subprocess.run([nm, "-P", "-g", archive], capture_output=True, text=True)
    if run.returncode != 0:
        print(
            f"FAIL: `{nm} -P -g {archive}` exited {run.returncode}: {run.stderr.strip()}"
        )
        return None
    member = ""
    symbols = []
    for line in run.stdout.splitlines():
        if line.endswith(":"):
            member = line[:-1]
            continue
        fields = line.split()
        if len(fields) < 2:
            continue
        symbols.append((member, fields[1], fields[0]))
    return symbols


def openssl(args: argparse.Namespace) -> int:
    symbols = global_symbols(args.nm, args.archive)
    if symbols is None:
        return 1
    bad = [f"{m}: {k} {n}" for m, k, n in symbols if UNPREFIXED.match(n)]
    aws_lc = sum(1 for _, k, n in symbols if AWS_LC.match(n) and k not in UNDEFINED)
    failed = False
    if bad:
        failed = True
        print(
            f"FAIL: {len(bad)} unprefixed SSL_/EVP_/CRYPTO_ symbol(s) in {args.archive}:"
        )
        for entry in bad[:50]:
            print(f"  {entry}")
    if aws_lc == 0:
        failed = True
        print(
            f"FAIL: no prefixed aws-lc SSL_/EVP_/CRYPTO_ definition in {args.archive}"
        )
    if failed:
        return 1
    print(f"PASS: 0 unprefixed symbols; {aws_lc} prefixed aws-lc definitions")
    return 0


def exports(args: argparse.Namespace) -> int:
    linked = global_symbols(args.nm, args.archive)
    cargo = global_symbols(args.nm, args.cargo_archive)
    if linked is None or cargo is None:
        return 1
    kept = (ABI_PREFIX, PROFILE_PREFIX)
    defined = {n for _, k, n in linked if k not in UNDEFINED}
    outside = sorted(n for n in defined if not n.startswith(kept))
    cargo_kept = {n for _, k, n in cargo if k not in UNDEFINED and n.startswith(kept)}
    missing = sorted(cargo_kept - defined)
    failed = False
    if outside:
        failed = True
        print(
            f"FAIL: {len(outside)} global definition(s) outside {ABI_PREFIX}* and "
            f"{PROFILE_PREFIX}* in {args.archive}:"
        )
        for name in outside[:50]:
            print(f"  {name}")
    if not any(n.startswith(ABI_PREFIX) for n in cargo_kept):
        failed = True
        print(f"FAIL: no {ABI_PREFIX}* definition in {args.cargo_archive}")
    if missing:
        failed = True
        print(
            f"FAIL: C ABI or profile symbol(s) of {args.cargo_archive} missing from {args.archive}:"
        )
        for name in missing:
            print(f"  {name}")
    if failed:
        return 1
    print(
        f"PASS: {len(defined)} global definition(s), all C ABI or profile: "
        f"{', '.join(sorted(defined))}"
    )
    return 0


def probes(args: argparse.Namespace) -> int:
    found: set[str] = set()
    for table in ([], ["-D"]):
        run = subprocess.run(
            [args.nm, "-P", *table, args.binary], capture_output=True, text=True
        )
        # An executable without a dynamic symbol table makes `nm -D` say "no symbols".
        if run.returncode != 0 and not (table and "no symbols" in run.stderr):
            print(
                f"FAIL: `{args.nm} -P {' '.join(table)} {args.binary}` exited "
                f"{run.returncode}: {run.stderr.strip()}"
            )
            return 1
        if not table and ("no symbols" in run.stderr or not run.stdout.strip()):
            print(
                f"FAIL: {args.binary} has no symbol table (stripped?); the probe check needs "
                "an unstripped binary"
            )
            return 1
        for line in run.stdout.splitlines():
            fields = line.split()
            if (
                len(fields) >= 2
                and fields[0].startswith(PROBE_PREFIX)
                and fields[1] not in UNDEFINED
            ):
                found.add(fields[0])
    if found:
        print(f"FAIL: {args.binary} defines {len(found)} test probe symbol(s):")
        for name in sorted(found):
            print(f"  {name}")
        return 1
    print(f"PASS: {args.binary} defines no {PROBE_PREFIX}* symbol")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("openssl")
    p.add_argument("--nm", required=True)
    p.add_argument("--archive", required=True)
    p = sub.add_parser("exports")
    p.add_argument("--nm", required=True)
    p.add_argument("--archive", required=True)
    p.add_argument("--cargo-archive", required=True)
    p = sub.add_parser("probes")
    p.add_argument("--nm", required=True)
    p.add_argument("--binary", required=True)
    args = parser.parse_args()
    if args.command == "openssl":
        return openssl(args)
    if args.command == "probes":
        return probes(args)
    return exports(args)


if __name__ == "__main__":
    sys.exit(main())
