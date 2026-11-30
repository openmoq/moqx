#!/usr/bin/env python3
"""cargo_checks.py — Cargo dependency checks of the mvfstr crate.

The crate names mvfstr by git (its four mvfstr dependencies on one URL at one rev) and Roxygen by
mvfstr's own git source spec, and the committed Cargo.lock is the resolution of those sources, so
a build without a source override runs cargo with --locked. A source override
(MOQX_MVFSTR_SOURCE, MOQX_MVFSTR_ROXYGEN_SOURCE) adds `--config patch...` arguments, drops
--locked and resolves into a copy of the lock in the build tree, so the committed lock is the same
in every mode, and these checks read it as it is.

The Roxygen commit is the one the committed lock pins; nothing else names it.

Subcommands: single-roxygen is a ctest; roxygen-pin and compare-lock run from the build target
mvfstr_lock_sync, by hand, since a dependency bump on one side only fails them.
scripts/dev/bump-mvfstr.py, which moves the mvfst pin, writes a lock that passes both; they are
for checking a lock edited by hand.

  single-roxygen  `cargo tree -d` on the crate's graph the build uses lists no duplicate Roxygen
                  crate, and the graph holds exactly one `ferroxygen_runtime`, the one both the
                  crate and `mvfstr_driver` depend on: the driver from Cargo.toml's git URL and rev,
                  or with --mvfstr-source from that checkout. cargo runs with the arguments after
                  `--`, which carry --locked exactly when there is no source override. With
                  --roxygen-path, the clone is checked out at the commit the committed lock pins.
  roxygen-pin     both Roxygen entries of the crate's committed lock carry mvfstr's exact source
                  spec at one commit; with --roxygen-path, the clone is checked out at it.
  compare-lock    every mvfstr package of the crate's committed lock carries the source cargo writes
                  for Cargo.toml's mvfstr URL and rev, and every package of the crate's lock that
                  mvfstr's own lock also has is the same there: the mvfstr and Roxygen packages by
                  version, every other one by version, source and checksum. mvfstr's lock is
                  --reference when given; otherwise it is mvfstr/Cargo.lock in the checkout of the
                  `mvfstr_driver` that `cargo metadata --offline` (on the host's graph, run with
                  the arguments after `--`, which carry --locked exactly when neither
                  --mvfstr-source nor --roxygen-path is given) resolves.

Usage:
  cargo_checks.py single-roxygen --cargo CARGO --manifest Cargo.toml \
      [--mvfstr-source DIR] [--roxygen-path DIR] [-- CARGO_ARGS...]
  cargo_checks.py roxygen-pin --lock Cargo.lock [--roxygen-path DIR]
  cargo_checks.py compare-lock --lock Cargo.lock --manifest Cargo.toml \
      [--reference MVFSTR_LOCK] [--cargo CARGO] [--mvfstr-source DIR] [--roxygen-path DIR] \
      [-- CARGO_ARGS...]

Exit status 0 when every assertion holds, 1 otherwise; each failed assertion prints one FAIL line.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys

ROXYGEN_GIT = "https://github.com/facebookincubator/roxygen.git"
# mvfstr's spec, `{ git = ROXYGEN_GIT, branch = "main" }`, as a lock records it: with the commit it
# resolved to.
ROXYGEN_SOURCE = re.compile(
    r"^git\+" + re.escape(ROXYGEN_GIT) + r"\?branch=main#([0-9a-f]{40})$"
)
ROXYGEN_CRATES = ("ferroxygen_runtime", "ferroxygen_bufqueue")
CRATE_PACKAGE = "moqx_mvfstr"
# The crate's mvfstr dependencies, all named in Cargo.toml by one git URL at one rev.
MVFSTR_DEPENDENCIES = ("mvfstr_driver", "mvfstr_io", "mvfstr_proto", "mvfstr_tls")
# The mvfstr packages of the crate's graph: those four and the two they build on.
MVFSTR_CRATES = (
    "mvfstr_crypto",
    "mvfstr_driver",
    "mvfstr_io",
    "mvfstr_proto",
    "mvfstr_tls",
    "mvfstr_wire",
)
# The crate's dependencies, the mvfstr crates under them and ferroxygen_bufqueue (which moves with
# the Roxygen pin): the comparison is only meaningful if each is in both locks.
SHARED_REQUIRED = (
    *MVFSTR_CRATES,
    *ROXYGEN_CRATES,
    "bytes",
    "rustls",
    "libc",
)
LOCKED = "--locked"

_FIELD = re.compile(r'^(name|version|source|checksum) = "(.*)"$')
_DEPENDENCY = re.compile(r"^(\w+)\s*=\s*\{(.*)\}\s*(?:#.*)?$")
_INLINE_STRING = re.compile(r'(\w+)\s*=\s*"([^"]*)"')


class Report:
    def __init__(self, check: str) -> None:
        self.check = check
        self.failures: list[str] = []

    def fail(self, message: str) -> None:
        self.failures.append(message)
        print(f"FAIL [{self.check}]: {message}")

    def info(self, message: str) -> None:
        print(f"info [{self.check}]: {message}")

    def finish(self) -> int:
        if self.failures:
            print(f"{self.check}: {len(self.failures)} assertion(s) failed")
            return 1
        print(f"PASS [{self.check}]")
        return 0


def parse_lock(path: str) -> list[dict[str, str]]:
    """The [[package]] tables of a Cargo.lock: name, version and, when present, source and
    checksum. Cargo writes one `key = "value"` per line, so no TOML parser is needed."""
    packages: list[dict[str, str]] = []
    current: dict[str, str] | None = None
    with open(path, encoding="utf-8") as f:
        for raw in f:
            line = raw.strip()
            if line == "[[package]]":
                current = {}
                packages.append(current)
            elif line.startswith("["):
                current = None
            elif current is not None:
                m = _FIELD.match(line)
                if m:
                    current[m.group(1)] = m.group(2)
    return packages


def git_head(repo: str) -> str | None:
    """Commit checked out in `repo`, read from its .git files (no git process)."""
    dot_git = os.path.join(repo, ".git")
    if os.path.isfile(dot_git):
        with open(dot_git, encoding="utf-8") as f:
            git_dir = f.read().strip().removeprefix("gitdir:").strip()
        git_dir = os.path.join(repo, git_dir)
    else:
        git_dir = dot_git
    common = git_dir
    commondir_file = os.path.join(git_dir, "commondir")
    if os.path.isfile(commondir_file):
        with open(commondir_file, encoding="utf-8") as f:
            common = os.path.join(git_dir, f.read().strip())
    try:
        with open(os.path.join(git_dir, "HEAD"), encoding="utf-8") as f:
            head = f.read().strip()
    except OSError:
        return None
    if not head.startswith("ref:"):
        return head
    ref = head.removeprefix("ref:").strip()
    for base in (git_dir, common):
        path = os.path.join(base, ref)
        if os.path.isfile(path):
            with open(path, encoding="utf-8") as f:
                return f.read().strip()
    packed = os.path.join(common, "packed-refs")
    if os.path.isfile(packed):
        with open(packed, encoding="utf-8") as f:
            for line in f:
                parts = line.split()
                if len(parts) == 2 and parts[1] == ref:
                    return parts[0]
    return None


def locked_roxygen(report: Report, lock: str) -> str | None:
    """The Roxygen commit the lock pins: both Roxygen packages, once each, with mvfstr's source
    spec at one commit. None, after FAIL lines, otherwise."""
    if not os.path.isfile(lock):
        report.fail(f"no committed lock of the crate at {lock}")
        return None
    packages = parse_lock(lock)
    commits: set[str] = set()
    ok = True
    for name in ROXYGEN_CRATES:
        entries = [p for p in packages if p.get("name") == name]
        if len(entries) != 1:
            report.fail(
                f"{name}: {len(entries)} entries in the crate's lock, expected 1"
            )
            ok = False
            continue
        source = entries[0].get("source", "")
        m = ROXYGEN_SOURCE.match(source)
        if not m:
            report.fail(
                f"{name}: source {source!r}, expected mvfstr's spec "
                f"'git+{ROXYGEN_GIT}?branch=main#<commit>'"
            )
            ok = False
            continue
        commits.add(m.group(1))
    if ok and len(commits) != 1:
        report.fail(
            f"the Roxygen packages are locked at different commits: {sorted(commits)}"
        )
        ok = False
    return commits.pop() if ok else None


def check_roxygen_clone(report: Report, roxygen_path: str, lock: str) -> None:
    pin = locked_roxygen(report, lock)
    if pin is None:
        return
    head = git_head(roxygen_path)
    if head is None:
        # A layout the file read does not cover, such as the reftable ref format.
        run = subprocess.run(
            ["git", "-C", roxygen_path, "rev-parse", "--verify", "HEAD"],
            capture_output=True,
            text=True,
        )
        head = run.stdout.strip() or None
    if head != pin:
        report.fail(
            f"Roxygen path clone {roxygen_path} is at {head}; {lock} pins {pin}"
        )


def mvfstr_git(report: Report, manifest: str) -> tuple[str, str] | None:
    """The git URL and rev that Cargo.toml names for the crate's four mvfstr dependencies, which
    must be one URL at one rev; None, after FAIL lines, otherwise."""
    try:
        with open(manifest, encoding="utf-8") as f:
            lines = f.read().splitlines()
    except OSError as e:
        report.fail(f"cannot read the crate's manifest {manifest}: {e}")
        return None
    specs: dict[str, dict[str, str]] = {}
    section = ""
    for raw in lines:
        line = raw.strip()
        if line.startswith("["):
            section = line
            continue
        m = _DEPENDENCY.match(line)
        if section == "[dependencies]" and m and m.group(1) in MVFSTR_DEPENDENCIES:
            specs[m.group(1)] = dict(_INLINE_STRING.findall(m.group(2)))
    found: set[tuple[str, str]] = set()
    ok = True
    for name in MVFSTR_DEPENDENCIES:
        spec = specs.get(name)
        if spec is None:
            report.fail(
                f"{manifest}: no one-line {name} = {{ ... }} under [dependencies]"
            )
            ok = False
        elif not spec.get("git") or not spec.get("rev"):
            report.fail(f"{manifest}: {name} is not a git dependency at a rev: {spec}")
            ok = False
        else:
            found.add((spec["git"], spec["rev"]))
    if ok and len(found) != 1:
        report.fail(
            f"{manifest}: the mvfstr dependencies name more than one source: {sorted(found)}"
        )
        ok = False
    return found.pop() if ok else None


def check_lock_flag(report: Report, cargo_args: list[str], override: bool) -> None:
    """--locked is among the cargo arguments exactly when there is no source override."""
    locked = LOCKED in cargo_args
    if override and locked:
        report.fail(
            "--locked with a source override: the override resolves without it, into the build "
            "tree's copy of the lock"
        )
    elif not override and not locked:
        report.fail(
            "no --locked without a source override: a build from the git sources must take the "
            "committed lock as it is"
        )


def usable_cargo(report: Report, cargo: str) -> bool:
    if not cargo or cargo.endswith("NOTFOUND") or not os.path.exists(cargo):
        report.fail(f"cargo not found ({cargo!r})")
        return False
    return True


def single_roxygen(args: argparse.Namespace) -> int:
    report = Report("single-roxygen")
    if not usable_cargo(report, args.cargo):
        return report.finish()
    check_lock_flag(
        report, args.cargo_args, bool(args.mvfstr_source or args.roxygen_path)
    )
    # What `cargo tree` prints in parentheses after the driver's version, and how to say it.
    driver_mark = driver_from = None
    if args.mvfstr_source:
        driver_dir = os.path.realpath(
            os.path.join(args.mvfstr_source, "mvfstr", "crates", "driver")
        )
        driver_mark = f"({driver_dir})"
        driver_from = f"{driver_dir} (the MOQX_MVFSTR_SOURCE override)"
    else:
        git = mvfstr_git(report, args.manifest)
        if git is not None:
            driver_mark = f"({git[0]}?rev={git[1]}#"
            driver_from = f"{git[0]} at {git[1]} (Cargo.toml's git source)"
    base = [
        args.cargo,
        "tree",
        "--manifest-path",
        args.manifest,
        *args.cargo_args,
    ]

    dup = subprocess.run([*base, "-d"], capture_output=True, text=True)
    if dup.returncode != 0:
        report.fail(f"`cargo tree -d` exited {dup.returncode}: {dup.stderr.strip()}")
    else:
        # Only the root lines name a duplicated crate; a Roxygen crate on a branch below one is
        # a dependent of some other duplicate.
        lines = [
            x
            for x in dup.stdout.splitlines()
            if any(x.startswith(f"{c} v") for c in ROXYGEN_CRATES)
        ]
        if lines:
            report.fail(
                "`cargo tree -d` lists a duplicate Roxygen crate:\n  "
                + "\n  ".join(lines)
            )

    inv = subprocess.run(
        [
            *base,
            "-i",
            "ferroxygen_runtime",
            "-e",
            "normal",
            "--depth",
            "1",
            "--prefix",
            "none",
        ],
        capture_output=True,
        text=True,
    )
    if inv.returncode != 0:
        report.fail(
            "the crate's graph does not hold exactly one ferroxygen_runtime package "
            f"(`cargo tree -i ferroxygen_runtime` exited {inv.returncode}: {inv.stderr.strip()})"
        )
        return report.finish()
    lines = [x.strip() for x in inv.stdout.splitlines() if x.strip()]
    report.info(
        "ferroxygen_runtime and its direct dependents:\n  " + "\n  ".join(lines)
    )
    dependents = lines[1:]
    if not any(x.startswith(f"{CRATE_PACKAGE} v") for x in dependents):
        report.fail(f"{CRATE_PACKAGE} does not depend on ferroxygen_runtime directly")
    if driver_mark is not None and not any(
        x.startswith("mvfstr_driver v") and driver_mark in x for x in dependents
    ):
        report.fail(
            "the ferroxygen_runtime the crate uses is not the one of mvfstr_driver from "
            f"{driver_from}"
        )
    if args.roxygen_path:
        lock = os.path.join(
            os.path.dirname(os.path.abspath(args.manifest)), "Cargo.lock"
        )
        check_roxygen_clone(report, args.roxygen_path, lock)
    return report.finish()


def roxygen_pin(args: argparse.Namespace) -> int:
    report = Report("roxygen-pin")
    pin = locked_roxygen(report, args.lock)
    if pin is not None:
        report.info(f"the crate's lock pins Roxygen at {pin}")
    if args.roxygen_path:
        check_roxygen_clone(report, args.roxygen_path, args.lock)
    return report.finish()


def find_reference(report: Report, args: argparse.Namespace) -> str | None:
    """mvfstr's lock beside the `mvfstr_driver` the crate resolves: `cargo metadata` gives the
    driver's manifest (mvfstr/crates/driver/Cargo.toml in cargo's git checkout, or in the
    override's checkout), and the lock is mvfstr/Cargo.lock, two directories above the crate.
    The graph is filtered to the host, whose packages the build has fetched: unfiltered,
    `cargo metadata --offline` also needs every other platform's packages, which a build does
    not download."""
    if not usable_cargo(report, args.cargo):
        report.fail("no --reference, and no cargo to find mvfstr's lock with")
        return None
    check_lock_flag(
        report, args.cargo_args, bool(args.roxygen_path or args.mvfstr_source)
    )
    version = subprocess.run([args.cargo, "-vV"], capture_output=True, text=True)
    hosts = [
        x.split(":", 1)[1].strip()
        for x in version.stdout.splitlines()
        if x.startswith("host:")
    ]
    if version.returncode != 0 or len(hosts) != 1:
        report.fail(f"`cargo -vV` names no host ({version.stderr.strip()})")
        return None
    run = subprocess.run(
        [
            args.cargo,
            "metadata",
            "--offline",
            "--format-version",
            "1",
            "--filter-platform",
            hosts[0],
            "--manifest-path",
            args.manifest,
            *args.cargo_args,
        ],
        capture_output=True,
        text=True,
    )
    if run.returncode != 0:
        report.fail(f"`cargo metadata` exited {run.returncode}: {run.stderr.strip()}")
        return None
    try:
        packages = json.loads(run.stdout).get("packages", [])
    except ValueError as e:
        report.fail(f"`cargo metadata` printed no JSON: {e}")
        return None
    drivers = [p for p in packages if p.get("name") == "mvfstr_driver"]
    if len(drivers) != 1:
        report.fail(
            f"`cargo metadata` lists {len(drivers)} mvfstr_driver packages, expected 1"
        )
        return None
    crate = os.path.dirname(drivers[0].get("manifest_path", ""))
    return os.path.join(os.path.dirname(os.path.dirname(crate)), "Cargo.lock")


def compare_lock(args: argparse.Namespace) -> int:
    report = Report("compare-lock")
    ours = ref = None
    if os.path.isfile(args.lock):
        ours = parse_lock(args.lock)
    else:
        report.fail(f"no committed lock of the crate at {args.lock}")
    git = mvfstr_git(report, args.manifest)
    reference = args.reference or find_reference(report, args)
    if reference:
        if os.path.isfile(reference):
            ref = parse_lock(reference)
            report.info(f"mvfstr's lock: {reference}")
        else:
            report.fail(f"no mvfstr lock at {reference}")

    if ours is not None and git is not None:
        # What cargo writes for `{ git = URL, rev = REV }` with REV a full commit.
        source = f"git+{git[0]}?rev={git[1]}#{git[1]}"
        mvfstr = [p for p in ours if p.get("name", "").startswith("mvfstr_")]
        names = [p.get("name") for p in mvfstr]
        for name in MVFSTR_CRATES:
            if names.count(name) != 1:
                report.fail(
                    f"{name}: {names.count(name)} entries in the crate's lock, expected 1"
                )
        for p in mvfstr:
            if p.get("source") != source:
                report.fail(
                    f"{p.get('name')}: source {p.get('source')!r} in the crate's lock, expected "
                    f"{source!r} (the URL and rev of Cargo.toml's mvfstr dependencies)"
                )
    if ours is None or ref is None:
        return report.finish()

    ours_names = {p.get("name") for p in ours}
    ref_by_name: dict[str, list[dict[str, str]]] = {}
    for p in ref:
        ref_by_name.setdefault(p.get("name", ""), []).append(p)
    if CRATE_PACKAGE not in ours_names:
        report.fail(f"the crate's lock has no {CRATE_PACKAGE} package")
    for name in SHARED_REQUIRED:
        if name not in ours_names:
            report.fail(f"the crate's lock has no {name} package")
        if name not in ref_by_name:
            report.fail(f"{reference} has no {name} package")

    # mvfstr's lock lists its own crates as workspace members and Roxygen's with or without a
    # source line, so those compare by version; everything else must be the same package.
    def key(p: dict[str, str]) -> tuple[str | None, ...]:
        name = p.get("name", "")
        if name in ROXYGEN_CRATES or name.startswith("mvfstr_"):
            return (p.get("version"),)
        return (p.get("version"), p.get("source"), p.get("checksum"))

    shared = 0
    ours_only = []
    for p in ours:
        name = p.get("name", "")
        if name not in ref_by_name:
            ours_only.append(f"{name} {p.get('version')}")
            continue
        shared += 1
        if key(p) not in [key(r) for r in ref_by_name[name]]:
            have = ", ".join(
                f"{r.get('version')} {r.get('source')}" for r in ref_by_name[name]
            )
            report.fail(
                f"{name}: crate's lock has {p.get('version')} {p.get('source')}, "
                f"mvfstr's lock has {have}"
            )
    report.info(
        f"{shared} package(s) in both locks; only in the crate's lock: {ours_only}"
    )
    return report.finish()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("single-roxygen")
    p.add_argument("--cargo", required=True)
    p.add_argument("--manifest", required=True)
    p.add_argument("--mvfstr-source", default="")
    p.add_argument("--roxygen-path", default="")
    p.add_argument("cargo_args", nargs="*")

    p = sub.add_parser("roxygen-pin")
    p.add_argument("--lock", required=True)
    p.add_argument("--roxygen-path", default="")

    p = sub.add_parser("compare-lock")
    p.add_argument("--lock", required=True)
    p.add_argument("--manifest", required=True)
    p.add_argument("--reference", default="")
    p.add_argument("--cargo", default="")
    p.add_argument("--mvfstr-source", default="")
    p.add_argument("--roxygen-path", default="")
    p.add_argument("cargo_args", nargs="*")

    args = parser.parse_args()
    if args.command == "single-roxygen":
        return single_roxygen(args)
    if args.command == "roxygen-pin":
        return roxygen_pin(args)
    return compare_lock(args)


if __name__ == "__main__":
    sys.exit(main())
