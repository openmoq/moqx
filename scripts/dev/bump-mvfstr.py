#!/usr/bin/env python3
"""bump-mvfstr.py — move the mvfstr crate's mvfst rev and regenerate its Cargo.lock.

Usage:
  bump-mvfstr.py --moxygen-rev SHA   set the rev to the mvfst commit that openmoq/moxygen SHA pins
                                     (its build/deps/github_hashes/facebook/mvfst-rev.txt), when
                                     that commit descends from the current rev. The moxygen sync
                                     (.github/workflows/moxygen-sync.yml) runs this.
  bump-mvfstr.py --to COMMIT         set the rev to COMMIT, forwards or backwards, by hand.
  --roxygen COMMIT                   take this Roxygen commit instead of the matched one. With
                                     --to at the current rev, only Roxygen moves.

With --moxygen-rev the rev stays when moxygen's rev file is missing or names no commit (moxygen
then builds mvfst main), when it names the current rev, and when its commit does not descend from
the current rev (it is older, or the two diverged).

The new Cargo.lock is mvfstr's own lock at the new rev: mvfstr's packages from meta/mvfst at that
rev, Roxygen at the commit exported together with it (the Roxygen main commit that carries the
same fbshipit-source-id trailer, else the newest Roxygen main commit no later than the mvfst
commit), every crates.io package at mvfstr's version, and any package of the committed lock that
mvfstr's lock lacks, kept as it is. One `cargo update --workspace` adds the crate's own package;
any other package it adds or changes is an error. On any error Cargo.toml and Cargo.lock stay as
they were and the exit status is 1. The last line of output says what happened.

Needs git, cargo ($CARGO, else the one on PATH) and network access to GitHub and crates.io: it
clones meta/mvfst and Roxygen bare and blobless into a temporary directory, unless --mvfst-git and
--roxygen-git name local repositories.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request
from pathlib import Path
from typing import NoReturn

MVFST_GIT = "https://github.com/meta/mvfst"
ROXYGEN_GIT = "https://github.com/facebookincubator/roxygen.git"
REV_FILE = "build/deps/github_hashes/facebook/mvfst-rev.txt"
MOXYGEN_RAW = "https://raw.githubusercontent.com/openmoq/moxygen/{rev}/" + REV_FILE
ROXYGEN_CRATES = {"ferroxygen_runtime", "ferroxygen_bufqueue"}
DEP = re.compile(
    r'^(mvfstr_(?:driver|io|proto|tls) = \{.*\brev = ")([0-9a-f]{40})(".*)$', re.M
)
DEFAULT_CRATE = Path(__file__).resolve().parent.parent.parent / "rust" / "moqx-mvfstr"


def die(message: str) -> NoReturn:
    sys.exit(f"bump-mvfstr: {message}")


def git(repo: str, *args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    p = subprocess.run(
        ["git", "-C", repo, *args],
        capture_output=True,
        text=True,
        env={**os.environ, "GIT_TERMINAL_PROMPT": "0"},
    )
    if check and p.returncode:
        die(f"git {' '.join(args)} in {repo}: {p.stderr.strip()}")
    return p


def commit(repo: str, name: str) -> str | None:
    """The full hash of commit `name` in `repo`, or None when the repository lacks it."""
    p = git(repo, "rev-parse", "--verify", "--quiet", f"{name}^{{commit}}", check=False)
    return p.stdout.strip() if p.returncode == 0 else None


def clone(url: str, into: str) -> str:
    git(os.path.dirname(into), "clone", "-q", "--bare", "--filter=blob:none", url, into)
    return into


def is_ancestor(repo: str, a: str, b: str) -> bool:
    rc = git(repo, "merge-base", "--is-ancestor", a, b, check=False).returncode
    if rc > 1:
        die(f"git merge-base --is-ancestor {a} {b} failed in {repo} (exit {rc})")
    return rc == 0


def moxygen_mvfst(rev: str, moxygen_git: str | None) -> str | None:
    """The mvfst commit moxygen `rev` pins, or None when it has no rev file or names none.

    Matched as moxygen's standalone build matches it: `Subproject commit <hex>`.
    """
    if moxygen_git:
        p = git(moxygen_git, "show", f"{rev}:{REV_FILE}", check=False)
        text = p.stdout if p.returncode == 0 else ""
    else:
        url = MOXYGEN_RAW.format(rev=rev)
        try:
            with urllib.request.urlopen(url, timeout=60) as r:
                text = r.read().decode()
        except urllib.error.HTTPError as e:
            if e.code != 404:
                die(f"{url}: HTTP {e.code}")
            text = ""
        except (urllib.error.URLError, OSError) as e:
            die(f"{url}: {e}")
    m = re.search(r"Subproject commit ([0-9a-fA-F]+)", text)
    return m.group(1) if m else None


def roxygen_for(mvfst: str, rox: str, x: str) -> tuple[str, str]:
    """The Roxygen commit exported together with mvfst commit `x`, and how it was chosen."""
    sid = git(
        mvfst, "log", "-1", "--format=%(trailers:key=fbshipit-source-id,valueonly)", x
    ).stdout.strip()
    when = git(mvfst, "log", "-1", "--format=%cI", x).stdout.strip()
    if sid:
        fmt = "--format=%H%x00%(trailers:key=fbshipit-source-id,valueonly)%x01"
        for entry in git(rox, "log", fmt, "main").stdout.split("\x01"):
            h, _, s = entry.strip().partition("\x00")
            if s.strip() == sid:
                return h, f"same fbshipit-source-id {sid[:12]}"
    r = git(
        rox, "rev-list", "-1", "--first-parent", f"--before={when}", "main"
    ).stdout.strip()
    if not r:
        die(f"no Roxygen main commit at or before {when}")
    return r, f"newest Roxygen main commit at or before {when}"


def packages(lock: str) -> tuple[str, list[str]]:
    """A lock's header and its [[package]] blocks."""
    head, *rest = lock.split("\n[[package]]\n")
    blocks = ["[[package]]\n" + p.strip("\n") + "\n" for p in rest]
    return head.rstrip("\n") + "\n", blocks


def field(block: str, name: str) -> str | None:
    m = re.search(rf'^{name} = "(.*)"$', block, re.M)
    return m.group(1) if m else None


def key(block: str) -> tuple[str | None, ...]:
    return tuple(field(block, k) for k in ("name", "version", "source", "checksum"))


def seed(mvfstr_lock: str, committed_lock: str, crate: str, x: str, r: str) -> str:
    """mvfstr's lock with sources for its path packages, plus the committed lock's extras."""
    head, pkgs = packages(mvfstr_lock)
    out, names = [], set()
    for b in pkgs:
        name = field(b, "name")
        names.add(name)
        if field(b, "source") is None:
            if name in ROXYGEN_CRATES:
                src = f"git+{ROXYGEN_GIT}?branch=main#{r}"
            else:
                src = f"git+{MVFST_GIT}?rev={x}#{x}"
            b = re.sub(
                r'^(version = ".*")$',
                lambda m, src=src: f'{m.group(1)}\nsource = "{src}"',
                b,
                count=1,
                flags=re.M,
            )
        out.append(b)
    names.add(crate)
    out += [b for b in packages(committed_lock)[1] if field(b, "name") not in names]
    return head + "\n" + "\n".join(out)


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    target = ap.add_mutually_exclusive_group(required=True)
    target.add_argument("--moxygen-rev", metavar="SHA")
    target.add_argument("--to", metavar="COMMIT")
    ap.add_argument("--roxygen", metavar="COMMIT")
    ap.add_argument("--crate", default=str(DEFAULT_CRATE), help="the crate directory")
    ap.add_argument("--mvfst-git", help="an mvfst repository instead of a clone")
    ap.add_argument("--roxygen-git", help="a Roxygen repository instead of a clone")
    ap.add_argument("--moxygen-git", help="read moxygen's rev file here, not GitHub")
    ap.add_argument("--offline", action="store_true", help="pass --offline to cargo")
    a = ap.parse_args()

    toml_path, lock_path = (Path(a.crate) / n for n in ("Cargo.toml", "Cargo.lock"))
    toml = toml_path.read_text(encoding="utf-8")
    lock = lock_path.read_text(encoding="utf-8")
    revs = [m.group(2) for m in DEP.finditer(toml)]
    if len(revs) != 4 or len(set(revs)) != 1:
        die(f"{toml_path}: expected the four mvfstr revs to be one, found {revs}")
    f = revs[0]
    crate = field(toml, "name")

    with tempfile.TemporaryDirectory() as tmp:
        mvfst = a.mvfst_git or clone(MVFST_GIT, f"{tmp}/mvfst.git")
        x = a.to
        if a.moxygen_rev:
            x = moxygen_mvfst(a.moxygen_rev, a.moxygen_git)
            if x is None:
                print(
                    f"moxygen {a.moxygen_rev[:12]} names no mvfst commit; "
                    f"the rev stays at {f[:12]}"
                )
                return 0
        name = x
        x = commit(mvfst, x)
        if x is None:
            die(f"{name} is not a commit of {MVFST_GIT}")
        if x == f and not a.roxygen:
            print(f"the rev is already {f[:12]}")
            return 0
        if a.moxygen_rev and not is_ancestor(mvfst, f, x):
            print(
                f"moxygen's mvfst {x[:12]} does not descend from the crate's {f[:12]}; "
                "the rev stays"
            )
            return 0
        rox = a.roxygen_git or clone(ROXYGEN_GIT, f"{tmp}/roxygen.git")
        if a.roxygen:
            r = commit(rox, a.roxygen)
            if r is None:
                die(f"{a.roxygen} is not a Roxygen commit")
            why = "given"
        else:
            r, why = roxygen_for(mvfst, rox, x)
        mvfstr_lock = git(mvfst, "show", f"{x}:mvfstr/Cargo.lock").stdout
        new_lock = seed(mvfstr_lock, lock, crate, x, r)

    want = {key(b) for b in packages(new_lock)[1]}
    try:
        toml_path.write_text(
            DEP.sub(lambda m: m.group(1) + x + m.group(3), toml), encoding="utf-8"
        )
        lock_path.write_text(new_lock, encoding="utf-8")
        cargo = [os.environ.get("CARGO", "cargo"), "update", "--workspace"]
        cargo += ["--manifest-path", str(toml_path)]
        cargo += ["--offline"] if a.offline else []
        subprocess.run(cargo, check=True)
        strays = [
            k
            for b in packages(lock_path.read_text(encoding="utf-8"))[1]
            if (k := key(b))[0] != crate and k not in want
        ]
        if strays:
            raise RuntimeError(
                "packages outside mvfstr's lock and the committed one: "
                + ", ".join(map(str, strays))
            )
    except (OSError, subprocess.CalledProcessError, RuntimeError) as e:
        toml_path.write_text(toml, encoding="utf-8")
        lock_path.write_text(lock, encoding="utf-8")
        failure = str(e)
        if isinstance(e, subprocess.CalledProcessError):
            failure = f"cargo update failed (exit {e.returncode})"
        die(f"{failure}; Cargo.toml and Cargo.lock left as they were")
    print(f"mvfstr {f[:12]} -> {x[:12]}; Roxygen {r[:12]} ({why})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
