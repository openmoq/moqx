# CI and Automation

This document describes the CI pipelines, upstream sync, dependency-revision
management, artifact publishing, and relay deployment across the openmoq
organization.

## Cross-Repo Dependency

```
┌─────────────────────────────────────────────────────────────┐
│  moxygen (library)                                          │
│                                                             │
│  ci main ──► snapshot-latest release (tarballs, all platforms)
│                         │                                   │
└─────────────────────────┼───────────────────────────────────┘
                          │  MOXYGEN_REV (cmake/dependencies.cmake) pins the rev
                          ▼
┌─────────────────────────────────────────────────────────────┐
│  moqx (application)                                        │
│                                                             │
│  ci main ──► Docker image (ghcr.io/openmoq/moqx)          │
│              + binary tarball                                │
│              + auto-deploy to moqx-main                      │
└─────────────────────────────────────────────────────────────┘
```

moqx pins a moxygen commit via `MOXYGEN_REV` in
[`cmake/dependencies.cmake`](/cmake/dependencies.cmake). At configure time CPM
fetches that moxygen source and [`cmake/FetchMoxygenPrebuilt.cmake`](/cmake/FetchMoxygenPrebuilt.cmake)
downloads the matching prebuilt install tarball from moxygen's release.

Build and test lanes run `configure.sh --moxygen prebuilt-with-fallback`, so a pin
with no published tarball costs a slow from-source lane rather than a red one. The
modes themselves are in [/BUILD.md](/BUILD.md#how-dependencies-work).

The images do the same, in [`docker/Dockerfile`](/docker/Dockerfile)'s `moxygen`
stage. That stage copies the pin and the build system but not `src/`, so its layer
key changes only on a `MOXYGEN_REV` bump, and a registry-backed buildx cache makes
a source-only push reuse it.

Both image targets, `relay` and `interop-client`, take their moxygen from that one
stage, so they cannot disagree about which moxygen they carry.

`version release` is the exception and stays strict: a versioned artifact must
ship a published, digest-verified dependency, not whatever a runner compiled.
Its `optimize` input is the one deliberate departure. PGO and LTO need moqx and
the stack compiled together, so the Linux lanes build both from source at
the pins. Each builds them instrumented, trains on moqx
([`scripts/pgo/train.sh`](/scripts/pgo/train.sh)), and rebuilds with the
profile plus LTO. The release image then ships the portable tarballs instead of
rebuilding.

## End-to-End Flow

```
facebookexperimental/moxygen  (upstream commit lands)
        │
        ▼  daily 07:00 UTC
   upstream sync creates sync/<sha> PR on openmoq/moxygen
        │
        ▼  ci pr runs (~28 min)
   sync auto-merge merges PR
        │
        ▼  push to main triggers ci main (~40 min)
   snapshot-latest updated with new tarballs
        │
        ▼  repository_dispatch (automatic)
   moxygen sync creates sync-moxygen/<sha> PR on moqx
        │
        ▼  ci pr runs (~5 min)
   moxygen auto-merge merges PR
        │
        ▼  push to main triggers ci main (~10 min)
   Docker image pushed to GHCR, binary tarball released
        │
        ▼  deploy job (automatic)
   moqx-main.ci.openmoq.org updated with new image
```

The full chain from upstream commit to deployed relay is fully automated.

Runs on `main` are parallel and can finish out of order, so the last two stages
are conditional: the snapshot, the rolling image tags and the deploy only happen
when the commit moves the snapshot forward. A run superseded by a newer commit
publishes its per-commit tags and manifests and then stops, showing deploy as
skipped. See [release.md](release.md#ordering).

---

## moxygen Workflows

### 1. `ci pr` — Pull request verification

**Trigger:** PR to main | **Time:** ~28 min

| Job | Runner | Purpose |
|-----|--------|---------|
| linux | ubuntu-22.04 | Build + test |
| pico (linux) | ubuntu-22.04 | Picoquic transport build |
| asan debug | ubuntu-22.04 | ASAN/UBSAN build + test |

Required checks: `linux`, `asan debug`.

### 2. `ci main` — Build, Publish, Release, Notify

**Trigger:** push to main | **Time:** ~40 min

```
build (5 jobs) ──► publish (4 platforms) ──► release ──► notify + dispatch to moqx
```

Publish produces per-platform tarballs (ubuntu, bookworm) + debug symbol archives.
Release creates/updates `snapshot-latest` pre-release.
Notify dispatches `moxygen-update` to moqx via `repository_dispatch`.

### 3. `upstream sync` — Daily upstream mirror

**Trigger:** daily 07:00 UTC + manual | **Time:** <1 min

- Scans last 20 upstream commits, picks newest with green CI
- Advances `origin/upstream` branch (fast-forward only)
- Creates `sync/<sha>` PR if upstream is ahead of main
- Blocks if an existing sync PR is open (one at a time)
- Notifies Slack/email on conflicts, failures, or all-red upstream

### 4. `sync auto-merge` — Merge green sync PRs

**Trigger:** `ci pr` completes on `sync/*` branch | **Time:** <1 min

Merges the sync PR if CI passed. Deletes the sync branch after merge.

### 5. `version release` — Manual tagged release

**Trigger:** manual (version input) | **Time:** <1 min

Promotes `snapshot-latest` artifacts to a versioned `vX.Y.Z` release (no rebuild).
Release notes open with the version's [CHANGELOG.md](/CHANGELOG.md) section; see [release.md](/docs/release.md#changelog).

---

## moqx Workflows

### 1. `ci pr` — Pull request verification

**Trigger:** PR to main | **Time:** ~5 min

| Job | Runner | Purpose |
|-----|--------|---------|
| check-format | ubuntu-latest (trixie) | clang-format-19 check; ruff lint + format check (via uv) |
| linux | ubuntu-22.04 | Build + test (prebuilt tarball, from-source fallback) |
| asan debug | self-hosted (build) | ASan/UBSan on moqx TUs, build + test |
| linux mvfstr | ubuntu-22.04 | Build + test with the optional mvfstr stack (`-DMOQX_WITH_MVFSTR=ON`, Rust 1.98.1); `cargo fmt --check` and clippy on `rust/moqx-mvfstr`; skips the `mvfstr_timing` tests |

Format check must pass before build runs. The asan lane sanitizes moqx's own
TUs over the uninstrumented prebuilt deps; instrumenting the full stack needs
a prebuilt instrumented moxygen
([#579](https://github.com/openmoq/moqx/issues/579)).

### 2. `ci main` — Build, Publish, Release, Deploy, Notify

**Trigger:** push to main | **Time:** ~10 min

```
check-format + build ──► publish (Docker) ──► release ──► deploy (moqx-main) ──► notify
```

- Publish builds a multi-stage Docker image (bookworm), runs smoke test, pushes to GHCR
- Release creates/updates `snapshot-latest` with binary tarball
- Deploy automatically updates moqx-main.ci.openmoq.org with the new image
- Notify sends Slack + email with per-job status

### 3. `moxygen sync` — Automated dependency-revision update

**Trigger:** `repository_dispatch` from moxygen + manual | **Time:** <1 min

- Checks for blocking `sync-moxygen/*` PR (one at a time)
- Bumps `MOXYGEN_REV` in `cmake/dependencies.cmake` to the dispatched SHA
- Moves the mvfstr crate's mvfst rev to the mvfst commit that moxygen pins, when
  that commit is newer, and regenerates its `Cargo.lock` (`scripts/dev/bump-mvfstr.py`)
- Creates PR with dual identity (bot creates, PAT approves)
- Notifies on block or failure

### 4. `moxygen auto-merge` — Merge green sync PRs

**Trigger:** `ci pr` completes on `sync-moxygen/*` branch | **Time:** <1 min

Merges the sync PR if CI passed. Deletes the branch after merge.

### 5. `deploy relay` — Manual deployment

**Trigger:** manual `workflow_dispatch` | **Runner:** self-hosted (relay, or moqx-001)

Deploys a specific image tag to a named instance. Handles TLS cert
provisioning/renewal via Route53, health check verification, Slack notification.

Both this workflow and the `ci main` deploy run compose from a copy of `docker/` in
`~/moqx-relay` on the host, not from the runner's workspace: other jobs on the runner
check out over the workspace, which deletes `.env` and replaces the files the relay mounts.

Hosts (input `host`):
- `moqx-main` — CI auto-deploy target (updated automatically by `ci main`). Runner label `relay`.
- `moqx-001` — manual deploys only, at moqx-001.ci.openmoq.org. Its runner carries the label
  `moqx-001`, added by an org admin, and must not carry `relay`, which `ci main` and the perf
  test use. The host also runs build jobs. Its relay's crash reports stay on the host instead of
  being filed as issues. Provision it once with `sudo bash docker/setup-host.sh --deploy-tools`.

---

## Two-Branch Architecture (moxygen)

openmoq/moxygen uses a two-branch model:

- **`upstream`** — Pure mirror of `facebookexperimental/moxygen`. Updated by the
  sync workflow. No openmoq files.
- **`main`** (default) — Working branch with all openmoq customizations.
  Developer PRs, artifacts, and releases come from here.

The sync workflow creates PRs from `upstream` → `main`. Git merge handles
conflict resolution: once a conflict is resolved, the merge base advances and
the same conflict doesn't recur.

### Dual Identity for Sync PRs

Both repos use two identities to satisfy required review rules:

- **GitHub App** (`omoq-sync-bot`): creates the PR and pushes the branch
- **PAT** (`OMOQ_SYNC_TOKEN`): approves the PR (different identity from author)

---

## Linkage Profile

The build uses a hybrid static/dynamic strategy. Meta's libraries are statically
linked; common system libraries stay dynamic.

**Static (all platforms):** folly, fizz, wangle, mvfst, proxygen, fmt, boost

**Static (Linux only):** sodium, zlib

**Dynamic (all platforms):** OpenSSL, glog, gflags, double-conversion, libevent,
zstd, libunwind, libc, libstdc++

---

## Cost Summary (GitHub-hosted minutes per event)

Based on recent runs (March 2026):

| Event | Wall clock | Approx billed minutes |
|-------|-----------|----------------------|
| moxygen PR | ~28 min | ~55 |
| moxygen main push | ~40 min | ~75 (3-platform publish) |
| moqx PR | ~5 min | ~10 |
| moqx main push | ~11 min | ~15 |

All build jobs use ccache:

- **~35-50%** hit rate after upstream sync (many changed files)
- **~65-80%** on incremental builds (typical PR or small change)
- Warm cache cuts moxygen build time roughly in half

Build jobs also cache `~/.cache/moqx` (CPM source clones + the prebuilt moxygen
install, ~680 MB of downloads per configure otherwise), keyed on the dependency
pins — a pin bump refetches once, every other run configures offline.

The from-source fallback prefix is not cached: it is multiple GB per lane against a
10 GB LRU budget, and `actions/cache` saves at job end, so the run that triggers the
fallback would miss anyway. ccache absorbs the repeat cost instead.
