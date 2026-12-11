<div align="center">
  <img src="docs/banner.png" alt="moqx — Media Over QUIC Relay" />
</div>

<div align="center">

[![ci main](https://github.com/openmoq/moqx/actions/workflows/ci-main.yml/badge.svg)](https://github.com/openmoq/moqx/actions/workflows/ci-main.yml)
[![Latest release](https://img.shields.io/github/v/release/openmoq/moqx?display_name=tag&sort=semver&logo=github)](https://github.com/openmoq/moqx/releases/latest)
[![License](https://img.shields.io/github/license/openmoq/moqx)](/LICENSE)
[![Last commit](https://img.shields.io/github/last-commit/openmoq/moqx)](https://github.com/openmoq/moqx/commits/main)
[![Open issues](https://img.shields.io/github/issues/openmoq/moqx)](https://github.com/openmoq/moqx/issues)
[![Open PRs](https://img.shields.io/github/issues-pr/openmoq/moqx)](https://github.com/openmoq/moqx/pulls)
[![MOQT](https://img.shields.io/badge/MOQT-drafts%2016%20%C2%B7%2018%20%C2%B7%2022-blue)](/docs/config.md#listeners)

</div>

# moqx

The OpenMOQ Relay — a MoQT relay server based on
[moxygen](https://github.com/openmoq/moxygen)
(upstream: [facebookexperimental/moxygen](https://github.com/facebookexperimental/moxygen)).

moqx relays [Media over QUIC Transport](https://datatracker.ietf.org/doc/draft-ietf-moq-transport/)
(MoQT), a draft standard under the IETF MoQ WG, supporting both raw QUIC and
H3/WebTransport; it fans each object out to every subscriber, caches recent
objects, and links with other relays into one network. MoQT is payload
agnostic: besides live media, moqx can deliver any data, real-time or not, from
publishers to many subscribers.

Not to be confused with [`moqx` on Hex](https://hexdocs.pm/moqx), an unrelated
Elixir MoQT client.

## Features

| Area | What moqx does |
|------|----------------|
| MoQT drafts | Several drafts, negotiated per connection; the list and the default are under `moqt_versions` in [/docs/config.md](/docs/config.md#listeners) |
| Transports | Raw QUIC and WebTransport over HTTP/3, on mvfst or picoquic; raw QUIC on mvfstr (optional, [BUILD.md](/BUILD.md#mvfstr-stack-optional)); QMux over TCP |
| Scaling | LocalForwarder mode serves each subscriber from its own IO thread, so fan-out spreads across cores ([/docs/tuning.md](/docs/tuning.md#relay-config)) |
| Cache | Per-service object cache with track, size and age limits ([/docs/config.md](/docs/config.md#cache)) |
| Relay networks | Upstream relays, and relay meshes with [MoQ Cluster](/docs/moq-cluster.md) |
| Auth | CAT tokens per service; `moqx-issuer` mints them ([/docs/config.md](/docs/config.md#authentication-and-authorization)) |
| Operations | Admin HTTP API, Prometheus [metrics](/docs/metrics.md), qlog capture, config reload, `moqx validate-config` |

## Architecture

`MoqxRelay` is a hard fork of moxygen's
[`MoQRelay`](https://github.com/openmoq/moxygen/blob/main/moxygen/relay/MoQRelay.h),
so the relay core can evolve independently while the lower-level moxygen pieces
stay libraries:

- **MoQForwarder** — fan-out engine
- **MoqxCache** — object cache
- **MoQSession / MoQServer / MoQRelaySession** — session/server infrastructure.

`MoqxRelayServer` extends `MoQServer` to wire `MoqxRelay` in as the
publish/subscribe handler. For moxygen's own architecture, see its
[ARCHITECTURE.md](https://github.com/openmoq/moxygen/blob/main/ARCHITECTURE.md).

In LocalForwarder mode, the primary delivery mode, each subscriber is served
from its own IO thread, and one relay thread per service keeps the shared
state: [/docs/dev/local-forwarder-flow.md](/docs/dev/local-forwarder-flow.md).

## Quick Start

### Run the container

Start the published image with its built-in development certificate, for local
testing, and connect a test client that skips certificate checks:

```bash
docker network create moq
docker run -d --rm --name moqx --network moq -p 4433:4433/udp -e MOQX_INSECURE=true ghcr.io/openmoq/moqx
docker run --rm --network moq -e RELAY_URL=moqt://moqx:4433 -e TLS_DISABLE_VERIFY=1 -e TESTCASE=announce-subscribe ghcr.io/openmoq/moqx-interop-client
```

The client prints `ok 1 - announce-subscribe`. The image runs 4 IO threads in
LocalForwarder mode; TLS, config files and the other settings are in
[/RUNNING.md](/RUNNING.md#docker).

### Build from source

Standard CMake preset build (CMake 3.23+, C++20, Ninja).

```bash
scripts/install-system-deps.sh                         # toolchain + system libs
scripts/configure.sh --moxygen prebuilt-with-fallback  # get a moxygen, configure
scripts/build.sh                                       # cmake --build build/default
scripts/test.sh                                        # ctest over build/default
```

`build.sh` and `test.sh` are thin wrappers that add a job count derived from
cores and free RAM ([/scripts/lib/jobs.sh](/scripts/lib/jobs.sh)).

Profiles (`default` | `san` | `tsan`) are each script's first argument and map to
`build/<profile>`. `--moxygen` picks where moxygen comes from:

| Goal | Command |
|------|---------|
| Build it | `scripts/configure.sh --moxygen prebuilt-with-fallback && scripts/build.sh` |
| Download only, never compile moxygen | `scripts/configure.sh --moxygen prebuilt && scripts/build.sh` |
| Compile moxygen / any rev or platform | `scripts/configure.sh --moxygen from-source && scripts/build.sh` |
| Local moxygen checkout | `scripts/configure.sh --moxygen from-source --moxygen-dir /path && scripts/build.sh` |

The three modes, the raw-cmake equivalents, and how to pick:
[/BUILD.md](/BUILD.md#how-dependencies-work).

Pins live in [/cmake/dependencies.cmake](/cmake/dependencies.cmake).

`ccache` is used automatically when it is on `PATH`.

## Docs

- Build [/BUILD.md](/BUILD.md) · Run [/RUNNING.md](/RUNNING.md) · Config [/docs/config.md](/docs/config.md) · Tuning [/docs/tuning.md](/docs/tuning.md) · Metrics [/docs/metrics.md](/docs/metrics.md)
- Internals: [/docs/dev/](/docs/dev)

## License

Apache 2.0 — see [/LICENSE](/LICENSE).
