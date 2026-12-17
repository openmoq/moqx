# Performance Regression Tracking

This document describes the standalone performance testing and regression
tracking workflow for moqx.

## Overview

Performance tests run on dedicated hardware via a standalone GitHub workflow.
The canonical trend comes from a nightly run against `main` HEAD; members and
maintainers can also trigger ad-hoc runs against any branch. Results are
surfaced via:

- **GitHub Pages dashboard** — time-series charts for all tracked metrics (nightly trend)
- **CI step summaries** — inline results in the Actions run view
- **PR comments** — comparison table, optionally posted to a PR when a run sets
  the `pr` input (otherwise the same report lives in the step summary)

Primary workflow: [`.github/workflows/perf-test.yml`](/.github/workflows/perf-test.yml)

## Triggering

The perf workflow is intentionally decoupled from per-push/per-PR CI so it never
competes with PR builds on the shared self-hosted VMs and never auto-runs
untrusted PR code.

- **Nightly schedule:** `cron: '0 5 * * *'` (05:00 UTC) against `main` HEAD.
  It always publishes to GitHub Pages.
- **Manual run:** Actions tab → `perf test` (`workflow_dispatch`). Pick the
  branch/tag under test in the native **"Use workflow from"** selector, then
  choose a `profile`, `target_cpu_pct`, duration, and stack selection.
  Set `subscribers` only to override the profile-derived count for a smoke run.
  Manual runs upload artifacts, and publish to the dashboard only with
  `publish` on a run of `main`.
- **Reusable call:** from another workflow via `workflow_call` (this form takes
  an explicit `ref` input for the commit/branch/tag to test).

Supported `workflow_dispatch` inputs (schedule runs use the defaults below):

| Input | Default | Description |
|---|---:|---|
| `duration` | `120` | Test duration in seconds |
| `profile` | `all` | Run all profiles or one of `1mbps`, `4mbps`, `16mbps` |
| `target_cpu_pct` | `300` | CPU calibration target; 300% is 75% of four cores |
| `subscribers` | `0` | Optional override shared by both stacks; zero uses the scaled profile count |
| `quic_stack` | `both` | Run `both`, `mvfst`, or `picoquic` |
| `mvfst_cc` | `native` | mvfst CC override: `native` (`bbr2`), `bbr`, or `bbr2` |
| `compare` | `true` | Compare against the published baseline and render a report into the step summary |
| `pr` | _(blank)_ | PR number to also post the report to; blank = report stays in the step summary only |
| `release` | _(blank)_ | Release tag whose `moqx-linux-amd64.tar.gz` is measured instead of a build of the selected branch; see [Release runs](#release-runs) |
| `publish` | `false` | Add the results to the dashboard. Only on `main`, where the Pages environment deploys |
| `runs` | _(blank)_ | Runs of each case to average, 1 to 9. Blank is 3 for a `release`, else 1; see [Averaged runs](#averaged-runs) |

The nightly run and default manual dispatch test each profile against both
stacks sequentially on the same VM pair. They are not a matrix because the
relay and metrics poller are host-global. Profiles are defined in
[`scripts/perf/profiles.json`](/scripts/perf/profiles.json):

| Profile | Nominal Mbps/subscriber | Subscribers at 300% CPU | First object bytes | Other object bytes |
|---|---:|---:|---:|---:|
| `1mbps` | 1 | 728 | 26,516 | 3,788 |
| `4mbps` | 4 | 256 | 106,064 | 26,516 |
| `16mbps` | 16 | 144 | 424,242 | 60,606 |

Each profile defines `subscribers_at_300pct_cpu`, currently calibrated from
mvfst (`bbr2`) runs on the dedicated four-core relay VM. These counts estimate
slightly above 300% CPU; they are not an adaptive CPU limiter or a guarantee.
The workflow scales counts as
`max(8, ceil(subscribers_at_300pct_cpu * target_cpu_pct / 300 / 8) * 8)`.
Rounding to a multiple of 8 gives the client's eight threads equal subscriber
allocations. Both stacks receive the same derived count and client parameters,
so Picoquic may use less CPU on the identical workload.
`subscribers` overrides the derived count for both stacks; use a multiple of 8
to avoid the client truncating the count. Results record `target_cpu_pct`, the
subscriber count, nominal profile rate, and object sizes. The runner takes
`--subscriber-max` as the actual count; its `--target-cpu-pct` option records
metadata only and does not change that count or enforce a CPU limit.
The optional `mvfst_cc` dispatch input supports controlled CC experiments;
use `compare: false` for overrides because published baselines are currently
grouped by profile and stack, not congestion control.

The 1 Mbps profile keeps the existing result filenames
(`run-<sha>-mvfst.json` and `run-<sha>-picoquic.json`). Higher-rate profiles use
profile-qualified filenames, so existing 1 Mbps history remains valid and new
profiles are additive. Historical records without `params.profile` are treated
as `1mbps`; comparisons are isolated by both profile and stack. All requested
profile/stack cases are attempted. If any case fails, the workflow fails after
recording the successful results and failed cases. The step summary, successful
partial results, and diagnostic logs are retained, but nightly publication is
skipped.

The dashboard defaults to Overview. It shows the latest throughput/core result
for each profile and stack, followed by one history chart per profile with both
stacks overlaid. Compare mode shows all tracked metrics for both stacks within
the selected profile; Single mode shows one stack's history. The profile
selector appears to the right of the mode selector in Compare and Single modes.
Stack colors and line styles are consistent across modes.
Amber-outlined chart points and the expandable parameter-change list identify
changes from the preceding run on the same branch, profile, and stack, including
when that preceding run is outside the selected window. Hover over a marked
point to see the old and new values. Only parameters recorded in both runs are
compared; the measured client window is excluded because it can vary between
otherwise identical tests.

> **Branch under test:** there is no `ref` dispatch input — the run tests
> whatever branch/tag is chosen in "Use workflow from". The `ref` input exists
> only on the `workflow_call` form for programmatic callers.

> **Subscriber note:** use `subscribers` as a temporary override for smoke
> runs. Normal runs derive counts from `target_cpu_pct` and the selected profile.

> **Referencing a run on a PR without posting:** leave `pr` blank. The
> comparison report is always written to the run's **step summary**, whose URL
> can be pasted into a PR review by hand — zero automated PR footprint.

## Architecture

```
┌──────────────────────────┐
│  CI Runner (self-hosted)  │  Orchestrates via SSH
│  GitHub Actions           │
└──────┬───────────┬────────┘
       │ SSH       │ SSH
       ▼           ▼
┌──────────────┐  ┌──────────────┐
│ Relay VM      │  │ Client VM    │
│ Linode Ded-4  │  │ Linode Ded-4 │
│ Runs: moqx    │  │ Runs:        │
│       server  │  │  perf_client │
│       metrics │  │              │
└──────────────┘  └──────────────┘
       Same Linode region (low latency)
```

## Tracked Metrics

| Metric | Unit | Higher=Better | Regression Threshold |
|--------|------|:---:|---|
| Peak Subscribers | count | ✓ | 5% |
| Throughput | Mbps | ✓ | 5% |
| Throughput per Core | Mbps | ✓ | 5% |
| Subscribers per Core | count | ✓ | 5% |
| Delivery Success | % | ✓ | 2% |
| Relay CPU | % | ✗ | 10% |
| Relay RSS | MB | ✗ | 10% |
| RSS per Session | KB | ✗ | 10% |
| Total Resets | count | ✗ | 50% |
| UDP Errors/s | count | ✗ | 50% |
| Avg Latency | ms | ✗ | 10% |
| p95 Latency | ms | ✗ | 15% |
| p99 Latency | ms | ✗ | 20% |
| Max Latency | ms | ✗ | reported, not flagged |

Regression detection uses a rolling 10-run average on `main` for the same QUIC
stack and workload profile. The latency metrics keep their own thresholds
even when `--threshold` overrides the others. Missing `schema_version`, `params.quic_stack`, and
`params.profile` in historical results are treated as version 1, mvfst, and
`1mbps` respectively. Warnings are non-blocking (PRs are not failed).

From schema version 3, client metrics (throughput, peak throughput, totals,
resets, failures, latency) cover only the steady-state window
(`params.client_window`, client seconds after warmup and before cooldown).
Earlier runs averaged throughput over the full run, including ramp-up and
teardown, so v3 throughput is about 5% higher. `throughput_full_run_mbps`
keeps the old calculation for continuity.

Schema version 4 records the CPU calibration target as `params.target_cpu_pct`.
Client-stat anomaly detection checks full-run totals
against measured throughput and flags peaks above ten times the full-run
throughput; it no longer uses an assumed aggregate throughput target.

Schema version 5 adds `latency_p50_ms`, `latency_p90_ms`, `latency_p95_ms`,
`latency_p99_ms`, `latency_p999_ms`, `latency_max_ms` and `latency_samples`.
The percentiles add up the client's per-second `[LATENCY_HIST]` lines over the
steady-state window. They are exact to 1 ms below 128 ms and within 1/32 of
the value above that. They are null when the client doesn't print those
lines. `latency_max_ms` is the largest per-second maximum in the window.

On the first nightly run with the profile matrix, only `mvfst/1mbps` has a
compatible published baseline: legacy runs are interpreted as that series.
The other profiles and picoquic start without a baseline and become comparable
as nightly results accumulate. Comparisons are isolated by profile and stack,
not by CPU target or subscriber override; use `compare: false` for nonstandard
load experiments and while establishing a baseline for the recalibrated counts.

### Release runs

A run with `release` measures that release's `moqx-linux-amd64.tar.gz`, the
PGO+LTO build when the release was cut with `optimize`, using the harness and
moqtest tools of the selected branch. Each result records the tag and the tag's
commit. Published, it is drawn on `main`'s graphs as a purple diamond labeled
with the tag, apart from the nightly line, and the summaries and
`perf-compare.py`'s baseline leave it out. Release results stay on the dashboard
past the rolling window.

`version release` starts one with `publish` after it publishes a release that
has the linux-amd64 tarball, unless its `perf_test` input is off. To add one by
hand:

```sh
gh workflow run perf-test.yml --ref main -f release=v0.4.0-rc1 -f publish=true
```

### Averaged runs

Two runs of the same build can differ by about 5% in relay CPU, so a single run
can make a release look slower than it is. With `runs` above 1, the workflow
measures every case once per round and [`perf-average.py`](/scripts/perf/perf-average.py)
writes the mean of each numeric result, latency percentiles and maxima included.
`samples` in the result file keeps the values of each run; the step summary lists
them, and the dashboard shows their number and range when you hover over the point.

A case that fails in any round gets no result, as when a single run fails.
Each run's own JSON is in the `perf-results` artifact as `run-*.run<N>.json`.
Three runs of all cases take about 40 minutes instead of 13, and hold the perf
VMs for that time.

### Preserving Published History

The nightly publisher requires the published manifest and every retained run
file to download and validate before it stages a Pages deployment. A failed
request, malformed manifest, missing run file, or invalid run JSON fails the
`perf` job, which prevents deployment and leaves the current dashboard intact.

For a genuine first deployment only, set the repository Actions variable
`MOQX_PERF_ALLOW_EMPTY_BASELINE` to `true` for the scheduled bootstrap run, then
remove it. This permits an HTTP 404 for `index.json` to mean an empty baseline;
network errors, other HTTP statuses, and missing or invalid run files still fail
the job.

### Stack Comparability

Each stack uses its native congestion-control spelling and algorithm: mvfst
runs use `bbr2`, while picoquic runs use `bbr`. Consequently, differences
between the two trend lines reflect both QUIC implementation and congestion
control; cross-stack throughput comparisons are indicative, not controlled.
Use each stack's own history to evaluate regressions.

## Test Parameters

| Parameter | Value | Rationale |
|-----------|-------|-----------|
| Subscribers | 728, 256, or 144 at the default 300% CPU calibration target | Shared by both stacks; proportional CPU scaling rounds up to a multiple of 8; `subscribers` can override |
| Ramp rate | 150/s | Fixed by the workflow |
| Duration | 120s | Stable measurement window |
| IO threads | 4 | Matches VM core count |
| Client threads | 8 | Fixed by the workflow |
| Transport | QUIC | Primary protocol |
| Client delivery timeout | 5000ms | Passed through the runner and recorded in result JSON |

## Infrastructure Setup (One-Time)

### 1. Provision VMs

Create two Linode Dedicated 4-core (8GB) instances in the same region:

```bash
# Example: us-east, Ubuntu 22.04
linode-cli linodes create --label moqx-perf-relay --type g6-dedicated-4 --region us-east --image linode/ubuntu22.04
linode-cli linodes create --label moqx-perf-client --type g6-dedicated-4 --region us-east --image linode/ubuntu22.04
```

### 2. Configure VMs

On both VMs:

```bash
# System limits
echo '* soft nofile 65536' >> /etc/security/limits.conf
echo '* hard nofile 65536' >> /etc/security/limits.conf

# Install runtime dependencies (match build platform: Ubuntu 22.04)
apt-get update && apt-get install -y \
  libssl3 libgoogle-glog0v5 libgflags2.2 libdouble-conversion3 \
  libevent-2.1-7 libunwind8 libzstd1 curl

# Install jemalloc (optional, for production-like memory behavior)
apt-get install -y libjemalloc2
ln -sf /usr/lib/x86_64-linux-gnu/libjemalloc.so.2 /lib64/libjemalloc.so.2

# UDP sysctls (from a checkout of this repo), then check the host
install -m 0644 scripts/host/99-moqx-quic.conf /etc/sysctl.d/
sysctl -p /etc/sysctl.d/99-moqx-quic.conf
bash scripts/host-check.sh --strict
```

Each run also tries to save both VMs' settings in `run-*.host.txt`. If SSH
or the check fails for a VM, its section is missing and the run carries on.
See [tuning.md](tuning.md) for what each setting does.

### 3. Configure SSH Access

```bash
# On CI runner (or locally):
ssh-keygen -t ed25519 -f perf-key -N ""

# Copy public key to both VMs:
ssh-copy-id -i perf-key.pub root@<relay-ip>
ssh-copy-id -i perf-key.pub root@<client-ip>
```

### 4. Add GitHub Secrets and Variables

In the repository settings → Secrets and variables → Actions:

| Secret | Value |
|--------|-------|
| `OMOQ_APP_ID` | Numeric GitHub App ID used by other workflows that still accept `app-id` |
| `OMOQ_APP_PRIV_KEY` | GitHub App private key |
| `PERF_SSH_KEY` | Contents of `perf-key` (private key) |
| `PERF_RELAY_HOST` | `root@<relay-ip>` |
| `PERF_CLIENT_HOST` | `root@<client-ip>` |

Add this repository Actions variable for `perf-test.yml`'s GitHub App token steps:

| Variable | Value |
|----------|-------|
| `OMOQ_APP_CLIENT_ID` | Client ID from the GitHub App settings (not the numeric App ID) |

### 5. Enable GitHub Pages (GitHub Actions Source)

Repository → Settings → Pages → Source: **GitHub Actions**.

The workflow stages a Pages artifact (`perf-out/`) and deploys it with
`actions/deploy-pages`.

## Files

| File | Purpose |
|------|---------|
| [`scripts/perf/perf-test-ci.sh`](/scripts/perf/perf-test-ci.sh) | CI orchestration (deploy, run, collect) |
| [`scripts/perf/perf-results-to-json.sh`](/scripts/perf/perf-results-to-json.sh) | Parse client output → JSON |
| [`scripts/perf/perf-average.py`](/scripts/perf/perf-average.py) | Average repeated runs of one case |
| [`scripts/perf/perf-compare.py`](/scripts/perf/perf-compare.py) | Regression detection + markdown |
| [`scripts/perf/perf-test.sh`](/scripts/perf/perf-test.sh) | Underlying test runner |
| [`scripts/perf/perf-metrics.sh`](/scripts/perf/perf-metrics.sh) | Prometheus metrics poller |
| [`scripts/host-check.sh`](/scripts/host-check.sh) | Host and relay-process report written to `run-*.host.txt` |
| [`.github/workflows/perf-test.yml`](/.github/workflows/perf-test.yml) | Standalone perf workflow (run, compare, stage, deploy) |
| [`status/index.html`](/status/index.html) | Dashboard shell (copied to Pages artifact root) |
| `perf-out/perf/index.json` | Generated run manifest in Pages artifact |
| `perf-out/perf/run-*.json` | Generated per-run result files |

## Viewing Results

- **Dashboard:** `https://openmoq.org/moqx/` (nightly trend)
- **Perf data:** `https://openmoq.org/moqx/perf/index.json`
- **Artifacts:** Available in the Actions run under "perf-results" (every run),
  including each case's relay and client logs and `run-*.host.txt`
- **Step summary:** Visible inline in the GitHub Actions job view
- **PR comments:** Only when a manual/called run sets the `pr` input; otherwise
  the report stays in the step summary

Notes:

- Every run uploads artifacts for inspection.
- The `deploy` job publishes to Pages on the nightly schedule and on a dispatch
  of `main` with `publish`.

## Concurrency

The `perf-test` job uses a concurrency group (`perf-test`) with
`cancel-in-progress: false`. If multiple CI runs trigger simultaneously, they
queue and execute sequentially to avoid conflicting on the shared VMs.

## Data Retention

The Pages payload keeps up to 1080 run files, enough for roughly 180 nightly
points for each of three profiles across two stacks (about six months). The
manifest is rebuilt newest-first and capped during staging. Release runs do not
count toward the cap and are never dropped.
