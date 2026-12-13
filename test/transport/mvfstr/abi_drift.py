#!/usr/bin/env python3
"""abi_drift.py — a field reordering in the mvfstr crate's C ABI fails an ordinary build.

Each mutant swaps two adjacent fields of one record, a change that can leave the record's size
and alignment as they were. Every record with a body in include/moqx_mvfstr.h, and every adjacent
pair of its fields, is tried. Subcommands:

  header  every mutant header fails to compile on a static assertion, as C11 and as C++20, in a
          translation unit that only includes it; the unmutated header, rewritten the same way,
          compiles in both languages. The ctest mvfstr_abi_drift_header runs it.
  rust    a copy of the crate with the same swap in its Rust mirror (src/ffi.rs:
          moqx_mvfstr_conn_key's mirror is ConnKey) fails `cargo check` on a const evaluation error
          (E0080); the unmutated copy passes. cargo runs --offline with the arguments after `--`,
          the build's lock flag (--locked without a source override) and its source override
          arguments, so this is the crate the build compiles, in its own target directory. It takes
          about a minute of cargo checks, so the ctest mvfstr_abi_drift_rust that runs it carries
          the label mvfstr_timing, which a run on a shared machine leaves out. The ctest
          mvfstr_abi_drift_rust_names runs its field pairing in every test run.

Usage:
  abi_drift.py header --header moqx_mvfstr.h --cxx CXX [--cc CC] --work DIR
  abi_drift.py rust --header moqx_mvfstr.h --crate DIR --cargo CARGO --work DIR \
      [--jobs N] [-- CARGO_ARGS...]
Each run works in a new directory that it makes under --work and removes when it ends, so other
files in --work are left alone (the ctest mvfstr_abi_drift_work checks both modes); rust mode
keeps its cargo target directory, --work/cargo-target, from one run to the next.
Exit status 0 when the control builds and every mutant fails as required, 1 otherwise.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

_C_RECORD = re.compile(r"typedef struct (\w+) \{(.*?)\} \1;", re.S)
_C_COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
_C_DECLARATOR = re.compile(r"(.*?)(\w+(?:\[[^\]]*\])?)$")
_C_NAME = re.compile(r"\(\*(\w+)\)|(\w+)(?:\[[^\]]*\])?;$")
_RUST_RECORD = re.compile(
    r"^#\[repr\(C\)\]\n(?:#\[[^\n]*\]\n)*pub struct (\w+) \{\n(.*?)^\}", re.S | re.M
)
_RUST_NAME = re.compile(r"^\s*pub ((?:r#)?\w+):", re.M)
_STATIC_ASSERT = re.compile(r"static.assert", re.I)
_CONST_EVAL = "error[E0080]"


class Report:
    def __init__(self, check: str) -> None:
        self.check = check
        self.failures = 0

    def fail(self, message: str) -> None:
        self.failures += 1
        print(f"FAIL [{self.check}]: {message}")

    def info(self, message: str) -> None:
        print(f"info [{self.check}]: {message}")

    def finish(self) -> int:
        if self.failures:
            print(f"{self.check}: {self.failures} assertion(s) failed")
            return 1
        print(f"PASS [{self.check}]")
        return 0


def c_fields(body: str) -> list[str]:
    """The fields of a C record body, one standalone declaration each, in order."""
    fields = []
    for decl in _C_COMMENT.sub("", body).split(";"):
        decl = " ".join(decl.split())
        if not decl:
            continue
        if "(*" in decl:
            fields.append(decl + ";")
            continue
        first, *rest = [d.strip() for d in decl.split(",")]
        m = _C_DECLARATOR.match(first)
        base = m.group(1).rstrip().rstrip("*").rstrip() if m else first
        fields.append(first + ";")
        fields.extend(f"{base} {d};" for d in rest)
    return fields


def c_name(field: str) -> str:
    m = _C_NAME.search(field)
    return (m.group(1) or m.group(2)) if m else field


def rust_name(record: str) -> str:
    """The name of a header record's Rust mirror: moqx_mvfstr_conn_key is ConnKey."""
    return "".join(
        w.capitalize() for w in record.removeprefix("moqx_mvfstr_").split("_")
    )


def c_records(text: str) -> list[tuple[str, re.Match[str], list[str]]]:
    return [(m.group(1), m, c_fields(m.group(2))) for m in _C_RECORD.finditer(text)]


def c_rewrite(text: str, records, target: str | None = None, swap: int = -1) -> str:
    """`text` with each record body rewritten one field per line; in record `target` (every
    record when None), fields `swap` and `swap + 1` trade places."""
    out, last = [], 0
    for name, m, fields in records:
        if target is not None and name != target:
            continue
        fields = list(fields)
        if name == target and swap >= 0:
            fields[swap], fields[swap + 1] = fields[swap + 1], fields[swap]
        out.append(text[last : m.start(2)])
        out.append("\n  " + "\n  ".join(fields) + "\n")
        last = m.end(2)
    out.append(text[last:])
    return "".join(out)


def rust_fields(body: str) -> tuple[list[str], str]:
    """The fields of a Rust record body, each with its doc comments and attributes, and the
    text after the last field."""
    units: list[str] = []
    current: list[str] = []
    depth = 0
    for line in body.splitlines(keepends=True):
        current.append(line)
        s = line.strip()
        if depth == 0 and (not s or s.startswith(("//", "#["))):
            continue
        t = s.replace("->", "")
        depth += sum(t.count(c) for c in "([{<") - sum(t.count(c) for c in ")]}>")
        if depth == 0 and s.endswith(","):
            units.append("".join(current))
            current = []
    return units, "".join(current)


def mutants(records: list[tuple[str, list[str]]]):
    """(record, index, first field, second field) for every adjacent pair of fields."""
    for name, names in records:
        for i in range(len(names) - 1):
            yield name, i, names[i], names[i + 1]


def header(args: argparse.Namespace, scratch: str) -> int:
    report = Report("abi-drift-header")
    with open(args.header, encoding="utf-8") as f:
        text = f.read()
    records = c_records(text)
    if not records:
        report.fail(f"no record found in {args.header}")
        return report.finish()
    languages = [("c", "c11", args.cc or args.cxx), ("c++", "c++20", args.cxx)]

    def compile_all(label: str, content: str) -> list[subprocess.CompletedProcess[str]]:
        directory = os.path.join(scratch, label)
        os.makedirs(directory)
        with open(os.path.join(directory, "moqx_mvfstr.h"), "w", encoding="utf-8") as f:
            f.write(content)
        return [
            subprocess.run(
                [
                    compiler,
                    "-x",
                    lang,
                    f"-std={std}",
                    "-fsyntax-only",
                    "-Wall",
                    "-Wextra",
                    "-Wpedantic",
                    "-I",
                    directory,
                    "-",
                ],
                input='#include "moqx_mvfstr.h"\n',
                capture_output=True,
                text=True,
            )
            for lang, std, compiler in languages
        ]

    for (lang, _, _), run in zip(
        languages, compile_all("control", c_rewrite(text, records))
    ):
        if run.returncode != 0:
            report.fail(
                f"the unmutated header does not compile as {lang}:\n{run.stderr.strip()}"
            )
    if report.failures:
        return report.finish()

    cases = list(
        mutants([(name, [c_name(f) for f in fields]) for name, _, fields in records])
    )
    jobs = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for n, (record, i, a, b) in enumerate(cases):
            content = c_rewrite(text, records, target=record, swap=i)
            jobs[pool.submit(compile_all, f"mutant-{n}", content)] = (record, a, b)
        for future in concurrent.futures.as_completed(jobs):
            record, a, b = jobs[future]
            for (lang, _, _), run in zip(languages, future.result()):
                if run.returncode == 0:
                    report.fail(f"{record}: swapping {a} and {b} compiles as {lang}")
                elif not _STATIC_ASSERT.search(run.stderr):
                    report.fail(
                        f"{record}: swapping {a} and {b} fails as {lang}, but not on a static "
                        f"assertion:\n{run.stderr.strip()}"
                    )
    report.info(
        f"{len(cases)} mutant(s) of {len(records)} record(s), each compiled as C and C++"
    )
    return report.finish()


def rust(args: argparse.Namespace, scratch: str) -> int:
    report = Report("abi-drift-rust")
    with open(args.header, encoding="utf-8") as f:
        wanted = [
            (name, [c_name(f) for f in fields])
            for name, _, fields in c_records(f.read())
        ]
    if not wanted:
        report.fail(f"no record found in {args.header}")
        return report.finish()
    ffi_path = os.path.join(args.crate, "src", "ffi.rs")
    with open(ffi_path, encoding="utf-8") as f:
        text = f.read()
    found = {m.group(1): m for m in _RUST_RECORD.finditer(text)}
    records = []
    for name, c_names in wanted:
        if rust_name(name) not in found:
            report.fail(
                f"{name} has a body in the header but no #[repr(C)] mirror "
                f"{rust_name(name)} in {ffi_path}"
            )
            continue
        units, _ = rust_fields(found[rust_name(name)].group(2))
        names = [
            _RUST_NAME.search(u).group(1) if _RUST_NAME.search(u) else "?"
            for u in units
        ]
        # Rust spells C's `gen` as `r#gen` (a reserved word in Rust 2024).
        bare = [n.removeprefix("r#") for n in names]
        if bare != c_names:
            report.fail(
                f"{name}: Rust fields {bare} do not pair, name by name in order, with the "
                f"header's {c_names}"
            )
        records.append((name, names))
    if report.failures:
        return report.finish()

    copy = os.path.join(scratch, "crate")
    shutil.copytree(args.crate, copy, ignore=shutil.ignore_patterns("target"))
    copy_ffi = os.path.join(copy, "src", "ffi.rs")
    check = [
        args.cargo,
        "check",
        "--offline",
        "-j",
        str(args.jobs),
        "--manifest-path",
        os.path.join(copy, "Cargo.toml"),
        "--target-dir",
        os.path.join(args.work, "cargo-target"),
        *args.cargo_args,
    ]

    def run(content: str) -> subprocess.CompletedProcess[str]:
        with open(copy_ffi, "w", encoding="utf-8") as f:
            f.write(content)
        return subprocess.run(check, capture_output=True, text=True)

    control = run(text)
    if control.returncode != 0:
        report.fail(
            f"the unmutated crate fails `cargo check`:\n{control.stderr.strip()}"
        )
        return report.finish()

    cases = list(mutants(records))
    for record, i, a, b in cases:
        m = found[rust_name(record)]
        units, rest = rust_fields(m.group(2))
        units[i], units[i + 1] = units[i + 1], units[i]
        result = run(text[: m.start(2)] + "".join(units) + rest + text[m.end(2) :])
        if result.returncode == 0:
            report.fail(f"{record}: swapping {a} and {b} passes `cargo check`")
        elif _CONST_EVAL not in result.stderr:
            report.fail(
                f"{record}: swapping {a} and {b} fails `cargo check`, but not on a const "
                f"assertion:\n{result.stderr.strip()}"
            )
    run(text)
    report.info(
        f"{len(cases)} mutant(s) of {len(records)} record(s), each checked by cargo"
    )
    return report.finish()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("header")
    p.add_argument("--header", required=True)
    p.add_argument("--cxx", required=True)
    p.add_argument("--cc", default="")
    p.add_argument("--work", required=True)
    p.add_argument("--jobs", type=int, default=8)

    p = sub.add_parser("rust")
    p.add_argument("--header", required=True)
    p.add_argument("--crate", required=True)
    p.add_argument("--cargo", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--jobs", type=int, default=8)
    p.add_argument("cargo_args", nargs="*")

    args = parser.parse_args()
    os.makedirs(args.work, exist_ok=True)
    scratch = tempfile.mkdtemp(prefix=f"abi-drift-{args.command}-", dir=args.work)
    try:
        return (
            header(args, scratch) if args.command == "header" else rust(args, scratch)
        )
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
