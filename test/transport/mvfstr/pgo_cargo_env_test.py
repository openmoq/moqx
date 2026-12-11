#!/usr/bin/env python3
"""pgo_cargo_env_test.py — MOQX_LTO and MOQX_PGO reach the mvfstr crate's cargo build.

cmake/MvfstrRust.cmake hands moqx's LTO and PGO settings (cmake/PgoFlags.cmake) to the cargo build
of the crate. Each case configures a small project that includes those two files, with a stand-in
cargo that records the arguments and environment it runs with and reports a small archive as the
crate's, where cargo puts it (under the target triple when CARGO_BUILD_TARGET is set), builds the
localized archive with the build's environment, and checks the record. The profile directory's
name has a space in it, and so has the directory the cases run in under --work, as when --work names
a directory with a space: the build directories, and the profiler runtime archive in them, have one
too.

  off               RUSTFLAGS as the environment gave it, no profile override, no RUSTC,
                    `cargo build`;
  lto               MOQX_LTO=ON: CARGO_PROFILE_RELEASE_LTO=fat and
                    CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1, and cargo is asked for the staticlib
                    alone, since cargo runs LTO only on a target whose crate types all allow it and
                    the crate's rlib does not;
  generate-lto      MOQX_PGO=generate with MOQX_LTO=ON, as the release-pgo preset sets them:
                    CARGO_ENCODED_RUSTFLAGS holds RUSTFLAGS split at its spaces, then
                    -Cprofile-generate=<MOQX_PGO_DIR>/rust and atomic counter updates, and
                    cargo runs with RUSTC set to the build's rustc, and moqx_mvfstr links that
                    rustc's profiler runtime (its InstrProfiling objects, without GCDAProfiling.o,
                    which defines libgcov's names) with __llvm_profile_runtime forced in. A rebuild
                    after a second configure leaves the runtime archive as it was, so nothing
                    relinks;
  generate-encoded  MOQX_PGO=generate with CARGO_ENCODED_RUSTFLAGS in the environment, which cargo
                    reads instead of RUSTFLAGS: the flags go after it. Configure sees RUSTC set to a
                    stand-in rustc; the build's environment sets RUSTC to the decoy beside cargo and
                    CARGO_BUILD_TARGET to a triple configure never saw, as a cargo config's
                    build.target would. cargo still runs the stand-in, and the runtime comes from
                    the stand-in's target libdir for the triple cargo built for;
  use-missing       MOQX_PGO=use without <MOQX_PGO_DIR>/rust/mvfstr.profdata: configure stops and
                    names the file;
  use-lto           MOQX_PGO=use with that file, and MOQX_LTO=ON, with neither RUSTFLAGS nor
                    CARGO_ENCODED_RUSTFLAGS in the environment: CARGO_ENCODED_RUSTFLAGS is exactly
                    -Cprofile-use=<the file> and -Cllvm-args=-pgso=false, beside the LTO override,
                    and cargo runs with RUSTC set to the rustc beside cargo, which configure found.

Every built case also checks the localized archive with symbols.py exports: the stand-in archive's
C ABI symbol and its profile symbols (__llvm_profile_*) stay global, and nothing else does.

Usage:
  pgo_cargo_env_test.py --cmake CMAKE --generator GEN [--make-program PROG] --cxx CXX \
      --source DIR --rustc RUSTC --ar AR --nm NM --work DIR
Exit status 0 when every case behaves as stated, 1 otherwise.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile

SEP = "\x1f"
ENV_FLAGS = "--cfg=moqx_env_a  --cfg=moqx_env_b"
ENV_SPLIT = f"--cfg=moqx_env_a{SEP}--cfg=moqx_env_b"
ENCODED_FLAGS = f"--cfg{SEP}moqx_encoded_flag"
ATOMIC = "-Cllvm-args=-instrprof-atomic-counter-update-all"
NO_PGSO = "-Cllvm-args=-pgso=false"
TRIPLE = "moqx-test-triple"
STAND_IN_MEMBERS = ["InstrProfiling.o", "InstrProfilingRuntime.o", "GCDAProfiling.o"]
RECORDED = [
    "RUSTC",
    "RUSTFLAGS",
    "CARGO_ENCODED_RUSTFLAGS",
    "CARGO_PROFILE_RELEASE_LTO",
    "CARGO_PROFILE_RELEASE_CODEGEN_UNITS",
]
BUILD = ["build"]
STATICLIB = ["rustc", "--lib", "--crate-type", "staticlib"]

PROJECT = """\
cmake_minimum_required(VERSION 3.23)
project(pgo_cargo_env LANGUAGES CXX)
set(PROJECT_SOURCE_DIR "{source}")
include("{source}/cmake/PgoFlags.cmake")
include("{source}/cmake/MvfstrRust.cmake")
get_target_property(_libs moqx_mvfstr INTERFACE_LINK_LIBRARIES)
message(STATUS "moqx_mvfstr interface: ${{_libs}}")
"""

# The crate's C ABI, one definition outside it, and the profile symbols an instrumented crate
# defines.
FIXTURE = """\
extern "C" {
int moqx_mvfstr_fixture() { return 1; }
int moqx_fixture_internal() { return 2; }
extern const char __llvm_profile_filename[] = "default_%m.profraw";
extern const unsigned long long __llvm_profile_raw_version = 10;
}
"""

STAND_IN = """\
#!{python} -I
import json, os, shutil, sys
base = {base!r}
args = sys.argv[1:]
with open(os.path.join(base, "cargo-record.json"), "w") as f:
    json.dump({{"args": args, "env": {{k: os.environ.get(k) for k in {keys!r}}}}}, f)
out = os.path.join(args[args.index("--target-dir") + 1], os.environ.get("CARGO_BUILD_TARGET", ""))
os.makedirs(os.path.join(out, "release"), exist_ok=True)
archive = os.path.join(out, "release", "libmoqx_mvfstr.a")
shutil.copyfile({fixture!r}, archive)
print(json.dumps({{"reason": "compiler-artifact", "filenames": [archive]}}))
"""

# A rustc whose target libdir holds a profiler_builtins rlib made of STAND_IN_MEMBERS.
STAND_IN_RUSTC = """\
#!{python} -I
import json, sys
with open({record!r}, "w") as f:
    json.dump(sys.argv[1:], f)
print({libdir!r})
"""

DECOY_RUSTC = "#!/bin/sh\necho 'the rustc beside cargo ran' >&2\nexit 1\n"


def fail(label: str, message: str) -> None:
    print(f"FAIL [pgo-cargo-env] {label}: {message}")


def tail(output: str, lines: int = 15) -> str:
    return "\n".join(output.splitlines()[-lines:])


def write_executable(path: str, text: str) -> None:
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)


def build_env(extra: dict[str, str]) -> dict[str, str]:
    """The test's environment without any variable that picks cargo's flags, compiler or target,
    plus `extra`."""
    env = {
        k: v
        for k, v in os.environ.items()
        if k
        not in (
            "RUSTFLAGS",
            "CARGO_ENCODED_RUSTFLAGS",
            "RUSTC",
            "CARGO_BUILD_RUSTC",
            "CARGO_BUILD_TARGET",
        )
        and not k.startswith("CARGO_PROFILE_")
    }
    env.update(extra)
    return env


def make_fixture(args: argparse.Namespace, base: str) -> str:
    """The archive the stand-in cargo reports, built from FIXTURE."""
    src, obj, lib = (
        os.path.join(base, n) for n in ("fixture.cpp", "fixture.o", "libfixture.a")
    )
    with open(src, "w", encoding="utf-8") as f:
        f.write(FIXTURE)
    subprocess.run([args.cxx, "-c", "-fPIC", src, "-o", obj], check=True)
    subprocess.run([args.ar, "crs", lib, obj], check=True)
    return lib


def stand_in_rustc(args: argparse.Namespace, case: str, fixture_obj: str) -> str:
    """A rustc in its own directory whose target libdir has a profiler_builtins rlib."""
    libdir = os.path.join(case, "sysroot", "lib", "rustlib", TRIPLE, "lib")
    os.makedirs(libdir)
    members = []
    for name in STAND_IN_MEMBERS:
        members.append(os.path.join(case, name))
        shutil.copyfile(fixture_obj, members[-1])
    subprocess.run(
        [
            args.ar,
            "crs",
            os.path.join(libdir, "libprofiler_builtins-0123.rlib"),
            *members,
        ],
        check=True,
    )
    rustc = os.path.join(case, "env-rustc", "rustc")
    os.makedirs(os.path.dirname(rustc))
    write_executable(
        rustc,
        STAND_IN_RUSTC.format(
            python=sys.executable,
            record=os.path.join(case, "rustc-record.json"),
            libdir=libdir,
        ),
    )
    return rustc


def run_case(
    args: argparse.Namespace,
    base: str,
    fixture: str,
    label: str,
    defines: list[str],
    build_vars: dict[str, str],
    configure_vars: dict[str, str] | None = None,
) -> tuple[subprocess.CompletedProcess, dict | None, str, str]:
    """Configures the project for one case and builds the localized archive; returns the
    configure result, cargo's record (None when configure or the build failed), the profile
    directory and the build directory. A failed configure is reported here, except in
    use-missing, which expects one."""
    case = os.path.join(base, label)
    src, bld, prof = (os.path.join(case, d) for d in ("src", "build", "pgo profile"))
    os.makedirs(src)
    os.makedirs(prof)
    with open(os.path.join(src, "CMakeLists.txt"), "w", encoding="utf-8") as f:
        f.write(PROJECT.format(source=args.source))
    cargo = os.path.join(case, "cargo")
    write_executable(
        cargo,
        STAND_IN.format(
            python=sys.executable, base=case, keys=RECORDED, fixture=fixture
        ),
    )
    write_executable(os.path.join(case, "rustc"), DECOY_RUSTC)
    if label == "use-lto":
        os.makedirs(os.path.join(prof, "rust"))
        open(os.path.join(prof, "rust", "mvfstr.profdata"), "wb").close()

    configure = [args.cmake, "-S", src, "-B", bld, "-G", args.generator]
    if args.make_program:
        configure.append(f"-DCMAKE_MAKE_PROGRAM={args.make_program}")
    configure += [
        f"-DCMAKE_CXX_COMPILER={args.cxx}",
        "-DMOQX_WITH_MVFSTR=ON",
        f"-DCARGO={cargo}",
        f"-DMOQX_PGO_DIR={prof}",
        *defines,
    ]
    configured = subprocess.run(
        configure, capture_output=True, text=True, env=build_env(configure_vars or {})
    )
    if configured.returncode != 0:
        if label != "use-missing":
            output = configured.stdout + configured.stderr
            fail(label, f"configure failed:\n{tail(output)}")
        return configured, None, prof, bld
    built = subprocess.run(
        [args.cmake, "--build", bld, "--target", "moqx_mvfstr_archive"],
        capture_output=True,
        text=True,
        env=build_env(build_vars),
    )
    if built.returncode != 0:
        fail(label, f"the archive targets failed:\n{tail(built.stdout + built.stderr)}")
        return configured, None, prof, bld
    with open(os.path.join(case, "cargo-record.json"), encoding="utf-8") as f:
        return configured, json.load(f), prof, bld


def interface_of(configured: subprocess.CompletedProcess) -> str:
    match = re.search(r"moqx_mvfstr interface: (.*)", configured.stdout)
    return match.group(1) if match else ""


def check_env(
    label: str, record: dict | None, want: dict[str, str], command: list[str]
) -> int:
    """cargo ran as `cargo <command> ...` with exactly the recorded variables of `want` set."""
    if record is None:
        return 1
    failures = 0
    for key in RECORDED:
        got = record["env"].get(key)
        if got != want.get(key):
            failures += 1
            fail(label, f"cargo ran with {key}={got!r}, want {want.get(key)!r}")
    args = record["args"]
    if args[: len(command)] != command or (command == BUILD and "--crate-type" in args):
        failures += 1
        fail(label, f"cargo ran as {args}, want {' '.join(command)} ...")
    return failures


def check_localized(
    label: str, args: argparse.Namespace, bld: str, fixture: str
) -> int:
    """The archive moqx links keeps the C ABI and the profile symbols global, and only those."""
    symbols = os.path.join(os.path.dirname(os.path.abspath(__file__)), "symbols.py")
    run = subprocess.run(
        [
            sys.executable,
            "-I",
            symbols,
            "exports",
            "--nm",
            args.nm,
            "--archive",
            os.path.join(bld, "moqx-mvfstr", "libmoqx_mvfstr.a"),
            "--cargo-archive",
            fixture,
        ],
        capture_output=True,
        text=True,
    )
    if run.returncode == 0:
        return 0
    fail(
        label,
        f"symbols.py exports on the localized archive:\n{tail(run.stdout + run.stderr)}",
    )
    return 1


def check_no_runtime(label: str, configured: subprocess.CompletedProcess) -> int:
    if "__llvm_profile_runtime" not in interface_of(configured):
        return 0
    fail(label, "moqx_mvfstr links the profiler runtime without MOQX_PGO=generate")
    return 1


def check_runtime(
    label: str, args: argparse.Namespace, interface: str, want: list[str] | None
) -> int:
    """moqx_mvfstr links a profiler runtime archive of InstrProfiling objects only, and forces
    __llvm_profile_runtime in. With `want`, the archive holds exactly those members."""
    failures = 0
    if "__llvm_profile_runtime" not in interface:
        failures += 1
        fail(
            label, f"moqx_mvfstr does not force __llvm_profile_runtime in: {interface}"
        )
    archives = [a for a in interface.split(";") if a.endswith(".a")]
    if len(archives) != 1 or not os.path.isfile(archives[0]):
        failures += 1
        fail(label, f"moqx_mvfstr links no one profiler runtime archive: {interface}")
        return failures
    members = subprocess.run(
        [args.ar, "t", archives[0]], capture_output=True, text=True
    ).stdout.split()
    if want is not None:
        if sorted(members) != sorted(want):
            failures += 1
            fail(label, f"{archives[0]} holds {members}, want {want}")
        return failures
    if not any("InstrProfilingRuntime" in m for m in members):
        failures += 1
        fail(label, f"{archives[0]} holds no InstrProfilingRuntime object: {members}")
    if any("GCDAProfiling" in m or not m.endswith(".o") for m in members):
        failures += 1
        fail(label, f"{archives[0]} holds more than InstrProfiling objects: {members}")
    return failures


def check_rebuild_keeps_runtime(
    label: str,
    args: argparse.Namespace,
    configured: subprocess.CompletedProcess,
    base: str,
    bld: str,
    build_vars: dict[str, str],
) -> int:
    """A second configure and build leave the profiler runtime archive untouched, so the
    executables that link it do not relink."""
    archives = [a for a in interface_of(configured).split(";") if a.endswith(".a")]
    if len(archives) != 1 or not os.path.isfile(archives[0]):
        return 0  # check_runtime has reported it
    st = os.stat(archives[0])
    before = (st.st_ino, st.st_mtime_ns)
    src = os.path.join(base, label, "src")
    for step, command in (
        ("configure", [args.cmake, "-S", src, "-B", bld]),
        ("build", [args.cmake, "--build", bld, "--target", "moqx_mvfstr_archive"]),
    ):
        run = subprocess.run(
            command, capture_output=True, text=True, env=build_env(build_vars)
        )
        if run.returncode != 0:
            fail(label, f"the second {step} failed:\n{tail(run.stdout + run.stderr)}")
            return 1
    st = os.stat(archives[0])
    if (st.st_ino, st.st_mtime_ns) == before:
        return 0
    fail(label, f"a second configure and build rewrote {archives[0]}")
    return 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    for name in (
        "--cmake",
        "--generator",
        "--cxx",
        "--source",
        "--rustc",
        "--ar",
        "--nm",
        "--work",
    ):
        parser.add_argument(name, required=True)
    parser.add_argument("--make-program", default="")
    args = parser.parse_args()
    os.makedirs(args.work, exist_ok=True)
    base = tempfile.mkdtemp(prefix="run ", dir=args.work)
    fixture = make_fixture(args, base)
    failures = 0

    env_only = {"RUSTFLAGS": ENV_FLAGS}
    lto = {
        "CARGO_PROFILE_RELEASE_LTO": "fat",
        "CARGO_PROFILE_RELEASE_CODEGEN_UNITS": "1",
    }

    def finish(label, configured, record, bld, want, command, runtime):
        """The checks every built case shares; `runtime` is None for a case without the
        profiler runtime, else the members it must hold (an empty list: the real rustc's)."""
        n = check_env(label, record, want, command)
        if record is None:
            return n
        n += check_localized(label, args, bld, fixture)
        if runtime is None:
            n += check_no_runtime(label, configured)
        else:
            n += check_runtime(label, args, interface_of(configured), runtime or None)
        return n

    configured, record, _, bld = run_case(args, base, fixture, "off", [], env_only)
    failures += finish("off", configured, record, bld, env_only, BUILD, None)

    configured, record, _, bld = run_case(
        args, base, fixture, "lto", ["-DMOQX_LTO=ON"], env_only
    )
    failures += finish(
        "lto", configured, record, bld, {**env_only, **lto}, STATICLIB, None
    )

    label = "generate-lto"
    configured, record, prof, bld = run_case(
        args,
        base,
        fixture,
        label,
        ["-DMOQX_PGO=generate", "-DMOQX_LTO=ON", f"-DRUSTC={args.rustc}"],
        env_only,
    )
    encoded = SEP.join([ENV_SPLIT, f"-Cprofile-generate={prof}/rust", ATOMIC])
    want = {
        **env_only,
        "RUSTC": args.rustc,
        "CARGO_ENCODED_RUSTFLAGS": encoded,
        **lto,
    }
    failures += finish(label, configured, record, bld, want, STATICLIB, [])
    if record is not None:
        failures += check_rebuild_keeps_runtime(
            label, args, configured, base, bld, env_only
        )

    label = "generate-encoded"
    case = os.path.join(base, label)
    os.makedirs(case)
    rustc = stand_in_rustc(args, case, os.path.join(base, "fixture.o"))
    build_vars = {
        **env_only,
        "CARGO_ENCODED_RUSTFLAGS": ENCODED_FLAGS,
        "RUSTC": os.path.join(case, "rustc"),
        "CARGO_BUILD_TARGET": TRIPLE,
    }
    configured, record, prof, bld = run_case(
        args,
        base,
        fixture,
        label,
        ["-DMOQX_PGO=generate"],
        build_vars,
        {"RUSTC": rustc},
    )
    encoded = SEP.join([ENCODED_FLAGS, f"-Cprofile-generate={prof}/rust", ATOMIC])
    want = {**build_vars, "RUSTC": rustc, "CARGO_ENCODED_RUSTFLAGS": encoded}
    failures += finish(
        label, configured, record, bld, want, BUILD, STAND_IN_MEMBERS[:2]
    )
    asked = os.path.join(case, "rustc-record.json")
    if record is not None:
        with open(asked, encoding="utf-8") as f:
            argv = json.load(f)
        if argv != ["--print", "target-libdir", "--target", TRIPLE]:
            failures += 1
            fail(
                label,
                f"the configured rustc was asked {argv}, want its target libdir for {TRIPLE}",
            )

    configured, _, prof, _ = run_case(
        args, base, fixture, "use-missing", ["-DMOQX_PGO=use"], env_only
    )
    output = " ".join((configured.stdout + configured.stderr).split())
    if configured.returncode == 0:
        failures += 1
        fail("use-missing", "configure passed without the Rust profile")
    elif f"{prof}/rust/mvfstr.profdata" not in output:
        failures += 1
        fail(
            "use-missing",
            f"configure stopped without naming the profile:\n{tail(configured.stderr)}",
        )

    label = "use-lto"
    configured, record, prof, bld = run_case(
        args, base, fixture, label, ["-DMOQX_PGO=use", "-DMOQX_LTO=ON"], {}
    )
    encoded = SEP.join([f"-Cprofile-use={prof}/rust/mvfstr.profdata", NO_PGSO])
    want = {
        "RUSTC": os.path.join(base, label, "rustc"),
        "CARGO_ENCODED_RUSTFLAGS": encoded,
        **lto,
    }
    failures += finish(label, configured, record, bld, want, STATICLIB, None)

    if failures:
        print(f"pgo-cargo-env: {failures} check(s) failed; the cases are in {base}")
        return 1
    shutil.rmtree(base)
    print("PASS [pgo-cargo-env]")
    return 0


if __name__ == "__main__":
    sys.exit(main())
