# Building moqx

A standard CMake preset build. moqx links
[moxygen](https://github.com/openmoq/moxygen) as an installed package; everything
else is fetched at configure time by
[CPM](https://github.com/cpm-cmake/CPM.cmake). Pinned revisions live in
[/cmake/dependencies.cmake](/cmake/dependencies.cmake).

## Prerequisites

- **CMake 3.23+**, **Ninja**, a **C++20 compiler** (GCC 11+ / Clang 14+).
  [`scripts/install-system-deps.sh`](/scripts/install-system-deps.sh) fetches a
  current CMake from PyPI when the distro's is older (e.g. Ubuntu 22.04 ships
  3.22, but reflect-cpp needs 3.23).
- **System libraries** — [`scripts/install-system-deps.sh`](/scripts/install-system-deps.sh)
  (apt/dnf/brew), or install by hand: OpenSSL, boost, glog, gflags,
  double-conversion, libevent, sodium, zstd, fmt, c-ares, libunwind, zlib, brotli,
  gperf. Both modes need them: folly & co. resolve them from the system.
- **ccache** is used automatically when it's on `PATH`.

## How dependencies work

moqx doesn't compile moxygen in-tree; it `find_package`es an **installed** moxygen
and builds against it — into `build/<profile>` (`build/default`, `build/san`, …).
The only choice is where that install comes from:

- **Prebuilt with fallback** — the prebuilt when one is published, else the source
  build. The default choice, and what CI uses: moxygen decides what it publishes,
  so this is the only setting that always yields a build.
- **Prebuilt** — download the published tarball for the pinned `MOXYGEN_REV` and
  your platform. Fast, and errors rather than compiling when there is none — take
  it when a slow build is worse for you than a failure.
- **From source** — compile moxygen into an install prefix, then build moqx
  against it. Works for any revision or platform, and lets you develop moxygen and
  moqx together.

The moqx build is identical whichever it is; only the prefix differs.

moxygen is itself a superbuild: its `standalone/` tree compiles Meta's
folly/fizz/wangle/mvfst/proxygen plus the
[openmoq/picoquic](https://github.com/openmoq/picoquic) fork. Those revisions are
pinned inside moxygen, in its
[`build/deps/github_hashes/`](https://github.com/openmoq/moxygen/tree/main/build/deps/github_hashes),
not here. moqx's [/cmake/dependencies.cmake](/cmake/dependencies.cmake) pins the CPM
ones: moxygen, catapult, reflect-cpp, yaml-cpp.

The resolved dependencies live in a cache outside the repo. After a configure,
`deps/<name>` links to each dependency's source and `build/<profile>/moxygen` to
the moxygen install prefix — see [/deps/README.md](/deps/README.md).

## Build

Three scripts, each taking the profile (`default` | `san` | `tsan`, default
`default`) as its first argument, each shown below beside its raw cmake:

- [`scripts/configure.sh`](/scripts/configure.sh) — picks where moxygen comes from, configures
  `build/<profile>` from scratch. Run once per profile; that dir's CMake cache is
  the only state.
- [`scripts/build.sh`](/scripts/build.sh) — compiles.
- [`scripts/test.sh`](/scripts/test.sh) — runs the suite.

`configure.sh` and `build.sh` take `-j N` for compile parallelism, or `MOQX_BUILD_JOBS`
in the environment. Either overrides the default in both directions: go well above the
core count to farm out to distcc, below it on a host short on RAM.

**Prebuilt with fallback** — the default:

```bash
scripts/configure.sh --moxygen prebuilt-with-fallback
scripts/build.sh                                      # compile moqx
scripts/test.sh
```
Attempts the prebuilt and builds from source if that fails for any reason,
transient ones included.

Falling back on everything is deliberate: a slow build beats a failed one, and
re-running costs less than a guess about which failures are permanent.

No raw-cmake equivalent: the two paths are separate CMake projects, and choosing
between them is what the wrapper is for.

`MOQX_MOXYGEN_FALLBACK=off` reduces it to `--moxygen prebuilt`, for when a bad pin
would otherwise have every CI lane compiling folly.

**Prebuilt:**

```bash
scripts/configure.sh --moxygen prebuilt   # download prebuilt moxygen, configure
scripts/build.sh                          # compile moqx
scripts/test.sh
```
Raw equivalent — moqx downloads the prebuilt itself at configure time:
```bash
cmake --preset default && cmake --build build/default && ctest --test-dir build/default --output-on-failure
```
A moxygen install already on `CMAKE_PREFIX_PATH` is used as-is (tried before any
download). No prebuilt for your platform → configure errors and points here; force
a published tag with `-DMOQX_PLATFORM=<tag>`. Platform tags are
`ubuntu-<version_id>-<arch>` and `bookworm-<arch>` (Debian and its derivatives),
`<arch>` ∈ {`amd64`, `arm64`} — what is actually published is on
[openmoq/moxygen's releases](https://github.com/openmoq/moxygen/releases). macOS
has no prebuilt; build from source.

**From source:**

```bash
scripts/configure.sh --moxygen from-source   # build moxygen -> a prefix, configure moqx against it
scripts/build.sh                             # compile moqx
scripts/test.sh
```
Raw equivalent — the [superbuild](/superbuild) builds the moxygen prefix, then the
same moqx build consumes it:
```bash
cmake -S superbuild -B .scratch/moxygen-build -G Ninja   # [-DCPM_moxygen_SOURCE=/path]
cmake --build .scratch/moxygen-build                     # -> .scratch/moxygen-build/moxygen-install
cmake --preset default -DMOQX_MOXYGEN_PREBUILT=OFF \
      -DCMAKE_PREFIX_PATH=$PWD/.scratch/moxygen-build/moxygen-install
cmake --build build/default
```


## Developing moxygen + moqx together

Point `configure.sh` at a local moxygen checkout **once**, then iterate with
two builds:

```bash
scripts/configure.sh --moxygen from-source --moxygen-dir ~/src/moxygen   # once
# edit ~/src/moxygen/… then:
cmake --build .scratch/moxygen-build    # recompile + reinstall moxygen (incremental)
scripts/build.sh                        # relink moqx against the refreshed install
```

Only your changed moxygen files recompile, and moqx relinks against the refreshed
prefix. `--moxygen-dir` is the only flag you need: `configure.sh` passes both the
prefix and the matching find-modules to the moqx configure. By hand that is two
flags — `-DCMAKE_PREFIX_PATH` for the libraries **and**
`-DCPM_moxygen_SOURCE=/path` for moxygen's MODULE-mode find-modules.

Develop a local catapult instead with `-DCPM_catapult_SOURCE=/path` on the moqx
build — it compiles in-tree, no prefix needed.

## Sanitizers

```bash
scripts/configure.sh san --moxygen from-source    # or tsan
scripts/build.sh san
scripts/test.sh san
```

Sanitizers must instrument the dependencies too, so `san --moxygen from-source`
builds an instrumented moxygen as well; moqx lands in `build/san` (or
`build/tsan`).

The moqx configure measures the prefix's actual instrumentation (an `nm` probe
for `__asan_init`/`__tsan_init` in an installed moxygen archive) and refuses a
mismatch — for raw `cmake` invocations, downloaded prebuilts, and hand-built
prefixes alike.

`prebuilt` and `prebuilt-with-fallback` are refused for these profiles, since
neither can produce an instrumented moxygen. `MOQX_ALLOW_UNINSTRUMENTED_DEPS=1`
overrides that to sanitize moqx's own TUs only — what the per-PR asan lane does.
Its fallback builds the uninstrumented stack too, so a missing prebuilt cannot
quietly promote that lane to a full instrumented build.

Instrumented TUs peak over 2 GB each, enough for the core count to OOM the compiler
on a smaller host, so these profiles derate the default job count by free RAM. `-j` and
`MOQX_BUILD_JOBS` still win outright.

## PGO and LTO

```bash
scripts/configure.sh release-pgo --moxygen from-source                  # instrumented
scripts/build.sh release-pgo
scripts/pgo/train.sh                                                    # loopback training
scripts/configure.sh release-pgo --moxygen from-source -DMOQX_PGO=use
scripts/build.sh release-pgo                                            # profile-guided + LTO
```

`release-pgo` is a Release build of moqx and the whole stack from source, with
`MOQX_PGO=generate`, `MOQX_LTO=ON` and tests off.
[`scripts/pgo/train.sh`](/scripts/pgo/train.sh) runs the instrumented relay over
loopback the way it is deployed (jemalloc, local forwarders, 4 IO threads, mvfst
and picoquic) and leaves the profile in `build/pgo-profile` (`MOQX_PGO_DIR`). The
second configure applies it. GCC keys the profile on object paths, so both passes
use the same preset and build dirs. Only moqx's final link runs LTO; every object
also carries normal machine code, so the other links skip it.

Like sanitizers, PGO and LTO need `--moxygen from-source`. Compiles run with
ccache disabled (`CCACHE_DISABLE=1`), since a cache hit would ignore the profile.
The stack is built without moxygen's tests, so moqx's tests stay off too.
Training needs `libjemalloc2`. The `version release` workflow's `optimize` input
runs these steps for linux-amd64 and linux-arm64. arm64 builds with gcc-12, since
gcc-11 fails on the stack at `-O3` there; set `CC`, `CXX` and, for `train.sh`,
`GCOV_DUMP=gcov-dump-12` to match.

With the [mvfstr stack](#mvfstr-stack-optional) (`-DMOQX_WITH_MVFSTR=ON` on both
configures), both settings reach the Rust crate too. `MOQX_LTO=ON` builds it
with fat LTO in one codegen unit, so LLVM optimizes the crate, mvfstr, Roxygen
and Rust's standard library as one module. GCC cannot read LLVM bitcode, so no
LTO crosses between the C++ and the Rust code. `MOQX_PGO=generate` instruments
every crate cargo builds (`-Cprofile-generate`) and links Rust's profiler
runtime. `train.sh` then also trains on mvfstr over raw QUIC and merges the Rust
counters into `build/pgo-profile/rust/mvfstr.profdata`, which the use pass reads
with `-Cprofile-use`; its configure stops when the file is missing. The merge
needs `llvm-profdata` from the same toolchain: `rustup component add llvm-tools`,
or set `LLVM_PROFDATA`. The profile flags reach cargo in `CARGO_ENCODED_RUSTFLAGS`,
after any `RUSTFLAGS` from the environment, so these builds ignore the rustflags
of cargo config files and `CARGO_BUILD_RUSTFLAGS`: pass extra ones in `RUSTFLAGS`.
Both passes also run cargo with `RUSTC` set to the `rustc` configure found
(`RUSTC` or `CARGO_BUILD_RUSTC` from the environment, else the one beside
`cargo`), so a `build.rustc` in a cargo config file does not apply.

## mvfstr stack (optional)

`quic_stack: mvfstr` listeners ([docs/config.md](/docs/config.md#mvfstr-settings))
need a moqx built with `-DMOQX_WITH_MVFSTR=ON`. The option is off by default, and
a default build has no Rust code and needs no Rust toolchain.
[mvfstr](https://github.com/meta/mvfst/tree/main/mvfstr) is a QUIC
implementation in Rust from the mvfst repository, under the MIT license. Its
endpoint driver runs on the runtime of
[Roxygen](https://github.com/facebookincubator/roxygen), Meta's HTTP library for
Rust, also under the MIT license. cargo builds both, with moqx's own crate
(`moqx_mvfstr` in [`rust/moqx-mvfstr`](/rust/moqx-mvfstr), "the crate"
below), into a static library that moqx links.

The stack builds on Linux only (configure stops on other systems), and needs:

- **Rust** 1.95 or newer with cargo (edition 2024). CI pins 1.98.1, with rustfmt
  and clippy.
- **A C compiler and CMake** for `aws-lc-sys`, the TLS crypto library that
  rustls uses.
- **binutils** (`nm`, `ld`, `objcopy`, `ar`, `readelf`): the build makes every
  symbol of the library local except its C ABI, so the Rust runtime inside it
  cannot stand in for the libm and libgcc functions that the rest of moqx calls,
  and removes the LLVM bitcode that Rust's standard library embeds.

```bash
scripts/configure.sh --moxygen prebuilt-with-fallback -DMOQX_WITH_MVFSTR=ON
scripts/build.sh
scripts/test.sh
```

The crate takes the four mvfstr crates it uses from github.com/meta/mvfst at the
commit `rust/moqx-mvfstr/Cargo.toml` pins, Roxygen from GitHub at the commit
`Cargo.lock` pins, and every other crate from crates.io at its locked version,
and CMake runs cargo with `--locked`. The pinned mvfst commit follows the one
moxygen pins for the C++ stack: the daily moxygen sync runs
`scripts/dev/bump-mvfstr.py`, which moves the rev forward to moxygen's mvfst
commit and regenerates `Cargo.lock` from mvfstr's own lock, with Roxygen at the
commit exported together with that mvfst commit. To build with newer mvfstr than
moxygen pins, run `scripts/dev/bump-mvfstr.py --to <mvfst commit>`. cargo
fetches these sources during the build, so the build needs network access, or a
cargo cache that already holds them: point `CARGO_HOME` at it and set
`CARGO_NET_OFFLINE=true` to build offline. cargo's build output stays under the
build directory (`build/<profile>/cargo-target`). `MOQX_CARGO_JOBS` sets cargo's
job count (default: the environment's `CARGO_BUILD_JOBS`, else
`CMAKE_BUILD_PARALLEL_LEVEL`, else 8).

For development, `-DMOQX_MVFSTR_SOURCE=<mvfst checkout>` replaces the pinned
mvfstr crates with that checkout's `mvfstr/crates/`. The build then resolves
without `--locked`, into a copy of `Cargo.lock` in the build directory, so the
committed lock stays as it is. This override needs cargo 1.97 or newer, the
first release that honours `resolver.lockfile-path`, and configure stops on an
older one. `MOQX_MVFSTR_ROXYGEN_SOURCE` likewise replaces Roxygen's git source
with a checkout at the locked commit, to build against a Roxygen checkout; cargo
still reads Roxygen's git source while it resolves.

The crate names Roxygen exactly as mvfstr does, so cargo links one Roxygen
runtime for both; a test fails if the lock holds two. `bump-mvfstr.py` writes a
lock that follows mvfstr's own. For a lock edited by hand,
`cmake --build <dir> --target mvfstr_lock_sync` (in a build with tests on)
checks the crate's lock: both Roxygen packages are locked under mvfstr's source
spec at one commit, the mvfstr packages come from the URL and commit that
`Cargo.toml` names, and every package that mvfstr's own lock also holds matches
it, the mvfstr and Roxygen packages by version and every other one by version,
source and checksum. The check reads mvfstr's lock from
`MOQX_MVFSTR_REFERENCE_LOCK` (by default the one in `MOQX_MVFSTR_SOURCE`, else
the one at the pinned commit). Since a dependency update on either side alone
fails it, it is neither part of the default build nor a test.

With tests on (`MOQX_BUILD_TESTS`, the default), the build also makes a second
library with test-only code: the `host-probe` cargo feature adds the probes that
the EventBase host and WebTransport contract tests in `test/transport/mvfstr`
call, and only those test programs link it. moqx links the library without
probes, as it does in a build with tests off. The crate's own test programs are
built with the rest of the build, so the tests only run them.

The stack's wall-clock and long-running tests carry the ctest label
`mvfstr_timing`: the timer lateness bound on a pinned core, the bound on how
long a wake from another thread takes to end the host's blocked epoll wait (in
the gtest and in the crate), the ramp of 2096 connections from 8 client
threads, the bounds on how long a listener takes to stop, the crate's test that
the release hold batches connections due together, and the minute of cargo
checks that swaps each pair of adjacent fields in the crate's Rust mirror of
the C ABI. The wall-clock tests expect an otherwise idle machine. On a shared
one, leave them out as CI does, with
`scripts/test.sh default --label-exclude mvfstr_timing` (or
`ctest -LE mvfstr_timing`).

## Custom presets

Profiles are CMake presets. Add your own in `CMakeUserPresets.json`
(gitignored), inherit `default` (that keeps `binaryDir` at `build/<name>`,
which the scripts rely on), and the three scripts accept its name:
`scripts/configure.sh my-preset --moxygen prebuilt-with-fallback && scripts/build.sh my-preset`.
A preset that enables `MOQX_ENABLE_SANITIZERS` or `MOQX_ENABLE_TSAN` gets a
matching instrumented moxygen from `--moxygen from-source` — derived from the
preset's own cache variables, overridable with the `MOQX_MOXYGEN_PROFILE` env
var. Other presets build/link the default-flag moxygen, and `MOQX_MOXYGEN_PROFILE`
naming an instrumented one there is refused: moqx would carry no sanitizer flags
of its own, leaving the interceptors undefined at link.

## Docker, formatting, IDE, CI

- **Docker** — [`docker/Dockerfile`](/docker/Dockerfile) builds via the same
  `cmake --preset` flow, with targets `relay` (default) and `interop-client`, plus
  `relay-portable`, which wraps a release's portable tarball instead. Its
  `moxygen` stage resolves the prefix the same way `prebuilt-with-fallback` does,
  and is keyed on the pin rather than on `src/` so a source change reuses it.
- **Format / lint** — [`scripts/dev/format.sh`](/scripts/dev/format.sh)
  `[--check]` covers C++ (clang-format-19) and Python (ruff, configured in
  [`ruff.toml`](/ruff.toml)). Both versions are pinned; `uv` fetches the ruff
  pin. [`scripts/dev/lint.sh`](/scripts/dev/lint.sh) `build/default` is
  clang-tidy.
- **CLion** — point its CMake profile at `cmake --preset default`; for from-source,
  run `scripts/configure.sh --moxygen from-source` first, then add
  `-DMOQX_MOXYGEN_PREBUILT=OFF -DCMAKE_PREFIX_PATH=<prefix>` to the profile.
- **CI / automation** — [/docs/ci-architecture.md](/docs/ci-architecture.md).
