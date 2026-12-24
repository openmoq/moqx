# AGENTS.md

Instructions for coding agents working in this repository. Claude Code loads
this file through `CLAUDE.md` and Gemini through `GEMINI.md`.

## What moqx is

moqx is the OpenMOQ relay: a C++20 relay server for Media over QUIC Transport
(MoQT). It accepts MoQT over raw QUIC and WebTransport on mvfst (the
default) or picoquic, and over QMux on TCP with proxygen qmux. Each listener
picks one with `quic_stack`: `mvfst`, `picoquic` or `proxygen_qmux`. It caches
objects, chains to upstream relays, clusters, and authorizes clients
with CAT tokens. It is built on [moxygen](https://github.com/openmoq/moxygen)
and folly; `MoqxRelay` is a hard fork of moxygen's `MoQRelay`. License: Apache
2.0.

Its scaling mode is LocalForwarder: each subscriber is served from its own IO
thread, so fan-out to many subscribers spreads across cores instead of queuing
on one relay thread. `moqx-run.sh` and the Docker image run it (4 threads,
`use_local_forwarders: true`); the binary's defaults are 1 thread with it off.

The supported MoQT drafts and the default are stated in one place, the
`moqt_versions` entry under [Listeners in docs/config.md](docs/config.md#listeners).
Read it there when a question involves drafts. When editing docs, link to it
instead of restating the list.

## Layout

| Path | What |
|---|---|
| `src/` | The relay. `MoqxRelay*`: relay core and one server per QUIC stack. `MoqxCache`: object cache. `relay/`: forwarding, cross-executor plumbing, cluster routing. `config/`: parse, resolve, validate. `admin/`: admin HTTP server. Also `auth/`, `stats/`, `logging/`, `peering/`, `reload/`, `tls/` |
| `test/` | C++ unit and integration tests, and Python relay topology tests ([docs/dev/test-harness.md](docs/dev/test-harness.md)) |
| `docs/` | User docs: config reference, metrics, logging, tuning, clustering. `docs/dev/`: internals |
| `config.example.yaml`, `config.schema.json` | Annotated example config and the config's JSON Schema |
| `scripts/` | Configure, build, test, run a relay (`moqx-run.sh`); `dev/` for maintenance ([scripts/README.md](scripts/README.md)) |
| `docker/` | Dockerfile, image entrypoint, compose files |
| `changelog.d/` | Changelog entries for the next release |
| `cmake/dependencies.cmake` | Dependency pins |

Do not read `design/` (superseded notes), `build/`, `deps/` (links to
dependency sources) or `.scratch/`. `docs/ref/` holds vendored IETF drafts:
grep them for a normative rule instead of reading them whole.

## Build and test

```bash
scripts/install-system-deps.sh                         # once: toolchain and system libraries
scripts/configure.sh --moxygen prebuilt-with-fallback  # prebuilt moxygen; compiles it only if none fits
scripts/build.sh                                       # binary at build/default/moqx
scripts/test.sh                                        # all tests through ctest
scripts/test.sh default --gtest_filter='*Cache*'       # unit test cases matching a pattern
scripts/test.sh default -R relay_chain                 # topology and shell tests matching a pattern
```

`--moxygen` picks where moxygen comes from: `prebuilt` downloads it and never
compiles it, `prebuilt-with-fallback` compiles it only when no prebuilt fits,
and `from-source` always compiles it ([BUILD.md](BUILD.md#how-dependencies-work)).
The profiles `san` and `tsan` go first on each script's command line.

Before opening a PR, run `scripts/dev/format.sh` (clang-format 19 and ruff).
A bug fix includes a regression test.

## Running it

The published image starts a relay with a built-in development certificate.
MoQT runs over UDP, so the port mapping needs `/udp`:

```bash
docker run --rm -p 4433:4433/udp -e MOQX_INSECURE=true ghcr.io/openmoq/moqx
```

Real certificates, a mounted config and the image's other settings are in
[RUNNING.md](RUNNING.md#docker).

The admin server reports on a running relay. Its port is `admin.port` in a
config, or 8000 in the image (publish it with `-p 127.0.0.1:8000:8000`).
- `GET /info`: the version and uptime.
- `GET /config`: the running config, including each listener's
  `moqt_versions`, the drafts it offers.

All admin routes are under [Endpoints in docs/config.md](docs/config.md#endpoints).

## Writing a config

Start from `config.example.yaml`. Every field is described in
`config.schema.json` and [docs/config.md](docs/config.md). For a relay that
serves many subscribers, set `threads` above 1 and `use_local_forwarders: true`,
as the Docker image does (`docker/config.docker.yaml`).

A config is done only when `validate-config` accepts it. Use the first of these
that works:

```bash
build/default/moqx validate-config --config moqx.yaml   # after a build
moqx validate-config --config moqx.yaml                 # moqx on PATH: release tarball or the moqx image
docker run --rm --entrypoint moqx -v "$PWD:/work" ghcr.io/openmoq/moqx validate-config --config /work/moqx.yaml
```

If none of them works, report the config as not validated.
`moqx dump-config-schema` prints the schema the binary was built with.

## Code rules

**Lifetimes.** A coroutine or callback must not use its owner (`MoQSession`,
`MoqxRelay`, `MoQForwarder`, `MoqxCache` or `LocalForwarder`) after the owner
is destroyed, including on teardown and cancellation. Check every reference,
raw pointer and `this` held across a `co_await` or `co_yield`, and every
capture of a lambda scheduled on a `folly::Executor` or `EventBase`.

**Threading.** LocalForwarder is the primary delivery mode and the one that
scales; design and test data-path changes for it first. Read
[docs/dev/local-forwarder-flow.md](docs/dev/local-forwarder-flow.md) before
changing relay threading.
- Modes: `use_relay_thread: false` is SingleThread, `use_relay_thread: true`
  is RelayExec, and adding `use_local_forwarders: true` is LocalForwarder. All
  three must keep working.
- In `LocalForwarder` mode, per-subscriber delivery stays off `relayExec_`,
  which carries only one passive copy of each object (for the cache and
  ranking) and control events. In `RelayExec` mode, delivery runs on
  `relayExec_`.
- Access across executors goes through the `CrossExec*` wrappers.
- No new mutex, atomic, `std::shared_ptr` or `std::weak_ptr` unless the change
  requires it and says why: atomic refcounts contend across cores.

**Protocol.** Wire behavior must stay valid on every draft the relay
negotiates. Clustering follows `docs/ref/draft-lcurley-moq-cluster-01.txt` and
[docs/moq-cluster.md](docs/moq-cluster.md).

**Docs that change with the code.**
- New or renamed config fields: `docs/config.md` and `config.example.yaml`.
  Regenerate `config.schema.json` with `moqx dump-config-schema`; a test fails
  when it is stale. Changes to the config pipeline: `docs/dev/config.md`.
- Admin API or runtime behavior: `docs/config.md` or `RUNNING.md`.
- Renamed or dropped Prometheus metrics: `docs/metrics.md`.
- New log statements use `XLOG` with a category ([docs/logging.md](docs/logging.md)).
- A change an operator or client can observe adds a file under `changelog.d/`
  ([format](changelog.d/README.md), [what counts](CONTRIBUTING.md#changelog)).
- Every C/C++ source file starts with a license header from
  [CONTRIBUTING.md](CONTRIBUTING.md#security--license).

## Pull requests

One topic per PR, against `main`. PRs are squash-merged and the title becomes
the commit message. See [CONTRIBUTING.md](CONTRIBUTING.md).
