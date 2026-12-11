#!/usr/bin/env bash
# train.sh — train PGO profiles by driving an instrumented moqx over loopback.
#
# Runs the relay as deployed (jemalloc, local forwarders, 4 IO threads, relay
# thread, cache) on mvfst and on picoquic, over raw QUIC and WebTransport,
# under moqtest_server and moqperf_test_client load. SIGTERM stops the relay
# so libgcov writes its counters. The publisher and client come from the same
# instrumented stack, so they write theirs under a discard GCOV_PREFIX.
# Scenarios share the profile dir, which libgcov sums into; it is emptied first.
#
# A relay built with the mvfstr stack (its CMakeCache.txt holds MOQX_WITH_MVFSTR
# set to ON, YES or another value CMake's if() reads as true) also runs on mvfstr
# over raw QUIC. When the relay stops, LLVM's profiler runtime writes the Rust
# code's raw profiles under <profile dir>/rust, which llvm-profdata then merges
# into <profile dir>/rust/mvfstr.profdata for the MOQX_PGO=use build.
#
# Usage:
#   scripts/pgo/train.sh [--relay PATH] [--moqbin DIR] [--profile-dir DIR]
#                        [--work-dir DIR] [--duration SECONDS] [--subscribers N]
#                        [--dry-run] [--merge-only]
#
#   --relay PATH        instrumented moqx (default: build/release-pgo/moqx)
#   --moqbin DIR        moxygen bin dir (default: from moqx-tools.env beside the relay)
#   --profile-dir DIR   profile dir (default: MOQX_PGO_DIR from the relay's build)
#   --work-dir DIR      logs and discarded counters (default: mktemp)
#   --duration SECONDS  base duration per scenario (default: 60)
#   --subscribers N     peak subscribers per scenario (default: 200)
#   --dry-run           print the scenarios for this relay (and, with the mvfstr
#                       stack, the llvm-profdata it merges with) and exit
#   --merge-only        run no scenario: merge and check the mvfstr stack's raw
#                       profiles already in the profile dir, from a run of your own
#
# Env: GCOV_DUMP names the gcov-dump matching the compiler (default: gcov-dump).
# LLVM_PROFDATA names the llvm-profdata matching rustc's LLVM (default: the one
# in the sysroot of the build's rustc, RUSTC in its CMakeCache.txt, from
# `rustup component add llvm-tools`).
#
# Fails when a scenario fails, when the relay does not exit on SIGTERM, or when
# a hot object of moqx, moxygen, mvfst, picoquic or folly, or a hot crate of the
# mvfstr stack, has no non-zero counters.

set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
RELAY="$REPO/build/release-pgo/moqx"
MOQBIN="${MOQBIN:-}"
PROFILE_DIR=""
WORK_DIR=""
DURATION=60
SUBSCRIBERS=200
IO_THREADS=4
CLIENT_THREADS=4
PORT=4433
ADMIN_PORT=19701
ENDPOINT=/moq-relay
GCOV_DUMP="${GCOV_DUMP:-gcov-dump}"
LLVM_PROFDATA="${LLVM_PROFDATA:-}"
DRY_RUN=0
MERGE_ONLY=0

# Columns: name, quic stack, transport, duration and subscriber percent, first/
# other object bytes, objects per group. Object sizes are the perf profiles'
# 1mbps and 4mbps; the 4mbps runs take a quarter of the subscribers so both
# carry ~200 Mbps, which the instrumented relay serves without timeouts.
SCENARIOS=(
  "mvfst-quic     mvfst     quic          100  100  26516   3788   60"
  "mvfst-wt       mvfst     webtransport  50   25   106064  26516  60"
  "picoquic-quic  picoquic  quic          100  100  26516   3788   60"
  "picoquic-wt    picoquic  webtransport  50   25   106064  26516  60"
)
# Added for a relay built with the mvfstr stack, which serves raw QUIC only.
MVFSTR_SCENARIO="mvfstr-quic    mvfstr    quic          100  100  26516   3788   60"

# One translation unit per layer whose counters prove its hot path ran.
HOT_OBJECTS=(MoqxRelay.cpp MoQSession.cpp QuicTransportFunctions.cpp sender.c EventBase.cpp)
# The same for the mvfstr stack's crates; Rust's symbol names carry the crate name.
HOT_CRATES=(moqx_mvfstr mvfstr_driver mvfstr_proto)

usage() { awk 'NR>1 && /^#/ {sub(/^# ?/,""); print; next} NR>1 {exit}' "$0"; exit "${1:-0}"; }

while [[ $# -gt 0 ]]; do
  case "$1" in
    --relay)        RELAY="$2"; shift 2 ;;
    --moqbin)       MOQBIN="$2"; shift 2 ;;
    --profile-dir)  PROFILE_DIR="$2"; shift 2 ;;
    --work-dir)     WORK_DIR="$2"; shift 2 ;;
    --duration)     DURATION="$2"; shift 2 ;;
    --subscribers)  SUBSCRIBERS="$2"; shift 2 ;;
    --dry-run)      DRY_RUN=1; shift ;;
    --merge-only)   MERGE_ONLY=1; shift ;;
    -h|--help)      usage 0 ;;
    *) echo "Unknown option: $1" >&2; usage 1 ;;
  esac
done

log() { printf '[pgo-train] %s\n' "$*"; }
die() { log "ERROR: $*" >&2; exit 1; }

[[ -x "$RELAY" ]] || die "relay $RELAY missing or not executable"
BUILD_DIR="$(cd "$(dirname "$RELAY")" && pwd)"
if [[ -z "$MOQBIN" && -f "$BUILD_DIR/moqx-tools.env" ]]; then
  # shellcheck disable=SC1091
  source "$BUILD_DIR/moqx-tools.env"
fi
if [[ -z "$PROFILE_DIR" && -f "$BUILD_DIR/CMakeCache.txt" ]]; then
  PROFILE_DIR="$(sed -n 's/^MOQX_PGO_DIR:[A-Z]*=//p' "$BUILD_DIR/CMakeCache.txt")"
  grep -q '^MOQX_PGO:[A-Z]*=generate$' "$BUILD_DIR/CMakeCache.txt" \
    || die "$BUILD_DIR is not a MOQX_PGO=generate build"
fi
[[ -n "$PROFILE_DIR" ]] || die "no --profile-dir and no MOQX_PGO_DIR in $BUILD_DIR/CMakeCache.txt"
RUST_PROFILE="$PROFILE_DIR/rust/mvfstr.profdata"

# True unless $1 is one of CMake's false constants, as if(<variable>) reads it:
# NOTFOUND and the -NOTFOUND suffix match in capitals only, the rest in any case.
cmake_true() {
  case "$(printf '%s' "$1" | tr '[:lower:]' '[:upper:]')" in
    ""|0|N|NO|OFF|FALSE|IGNORE) return 1 ;;
  esac
  [[ "$1" != NOTFOUND && "$1" != *-NOTFOUND ]]
}
MVFSTR=0
with_mvfstr="$(sed -n 's/^MOQX_WITH_MVFSTR:[A-Z]*=//p' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null || true)"
if cmake_true "$with_mvfstr"; then
  MVFSTR=1
  SCENARIOS+=("$MVFSTR_SCENARIO")
fi

# The relay's congestion control per stack; the perf harness runs mvfstr on bbr3.
stack_cc() {
  case "$1" in
    picoquic) echo bbr ;;
    mvfstr)   echo bbr3 ;;
    *)        echo bbr2 ;;
  esac
}

# The llvm-profdata of the build's rustc, whose sysroot is asked in the crate's
# directory, as cargo runs it, so a toolchain override there applies.
if (( MVFSTR )); then
  if [[ -z "$LLVM_PROFDATA" ]]; then
    rustc="$(sed -n 's/^RUSTC:FILEPATH=//p' "$BUILD_DIR/CMakeCache.txt")"
    crate="$REPO/rust/moqx-mvfstr"
    sysroot="$(cd "$crate" && "${rustc:-rustc}" --print sysroot 2>/dev/null)" || true
    for f in "$sysroot"/lib/rustlib/*/bin/llvm-profdata; do
      [[ -x "$f" ]] && LLVM_PROFDATA="$f" && break
    done
  fi
  if [[ -z "$LLVM_PROFDATA" ]] || ! command -v "$LLVM_PROFDATA" >/dev/null; then
    die "the mvfstr stack needs llvm-profdata: rustup component add llvm-tools, or set LLVM_PROFDATA"
  fi
fi

# Merges the Rust raw profiles into RUST_PROFILE; fails unless every hot crate
# has a function with a non-zero block count.
merge_rust_profile() {
  local raw shown crate n
  raw=("$PROFILE_DIR"/rust/*.profraw)
  [[ -f "${raw[0]}" ]] || die "no .profraw files under $PROFILE_DIR/rust"
  "$LLVM_PROFDATA" merge -o "$RUST_PROFILE" "${raw[@]}" || die "llvm-profdata merge failed"
  shown="$WORK_DIR/mvfstr-profile.txt"
  "$LLVM_PROFDATA" show --all-functions --counts "$RUST_PROFILE" >"$shown" \
    || die "llvm-profdata show failed on $RUST_PROFILE"
  for crate in "${HOT_CRATES[@]}"; do
    # Functions of the crate (two-space indented names) whose block counts are not all zero.
    n=$(awk -v crate="$crate" '/^  [^ ]/ { f = index($0, crate) > 0 }
        f && /Block counts:/ && /[1-9]/ { n++ } END { print n + 0 }' "$shown")
    (( n > 0 )) || die "no non-zero counters for $crate in $RUST_PROFILE"
  done
  log "rust profile: ${#raw[@]} .profraw files merged into $RUST_PROFILE, counters in ${HOT_CRATES[*]}"
}

if (( DRY_RUN )); then
  for row in "${SCENARIOS[@]}"; do
    read -r name stack transport _ <<<"$row"
    log "scenario $name: $stack/$transport cc=$(stack_cc "$stack")"
  done
  if (( MVFSTR )); then log "llvm-profdata: $LLVM_PROFDATA"; fi
  exit 0
fi
if (( MERGE_ONLY )); then
  (( MVFSTR )) || die "--merge-only: the relay in $BUILD_DIR was built without the mvfstr stack"
  [[ -n "$WORK_DIR" ]] || WORK_DIR="$(mktemp -d)"
  mkdir -p "$WORK_DIR"
  merge_rust_profile
  exit 0
fi

for bin in moqtest_server moqperf_test_client; do
  [[ -x "${MOQBIN:-}/$bin" ]] || die "${MOQBIN:-<unset>}/$bin missing; pass --moqbin"
done
for tool in ss curl openssl envsubst "$GCOV_DUMP"; do
  command -v "$tool" >/dev/null || die "$tool is required"
done

[[ -n "$WORK_DIR" ]] || WORK_DIR="$(mktemp -d)"
mkdir -p "$WORK_DIR" "$PROFILE_DIR"
# LLVM's runtime merges into an existing raw profile of the same binary, so it is emptied too.
find "$PROFILE_DIR" \( -name '*.gcda' -o -name '*.profraw' \) -delete
rm -f "$RUST_PROFILE"
DISCARD="$WORK_DIR/discard"
RELAY_URL="https://127.0.0.1:${PORT}${ENDPOINT}"

# picoquic and mvfstr refuse an insecure listener; nothing verifies the cert.
CERT="$WORK_DIR/cert.pem" KEY="$WORK_DIR/key.pem"
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$KEY" -out "$CERT" \
  -days 1 -subj "/CN=localhost" >/dev/null 2>&1 || die "could not mint a TLS cert"

RELAY_PID=""
PUB_PID=""
cleanup() {
  if [[ -n "$PUB_PID" ]]; then kill "$PUB_PID" 2>/dev/null || true; fi
  if [[ -n "$RELAY_PID" ]]; then kill "$RELAY_PID" 2>/dev/null || true; fi
}
trap cleanup EXIT

wait_until() {  # seconds, command...
  local deadline=$(( SECONDS + $1 )); shift
  until "$@"; do
    (( SECONDS < deadline )) || return 1
    sleep 0.5
  done
}
relay_ready() { curl -sf "http://127.0.0.1:${ADMIN_PORT}/info" >/dev/null 2>&1; }
publisher_connected() {
  local n
  n=$(curl -sf "http://127.0.0.1:${ADMIN_PORT}/metrics" 2>/dev/null \
      | awk '$1 == "moqx_moqActiveSessions" {print $2}')
  [[ -n "$n" ]] && (( ${n%.*} >= 1 ))
}

# SIGTERM, then wait: the relay returns from main and the profile runtimes write
# on exit. Past 10 s the shutdown watchdog writes the counters itself and exits 1.
stop_relay() {
  local log=$1 deadline=$(( SECONDS + 30 )) rc=0
  kill -TERM "$RELAY_PID"
  while kill -0 "$RELAY_PID" 2>/dev/null; do
    if (( SECONDS >= deadline )); then
      kill -KILL "$RELAY_PID" 2>/dev/null || true
      die "relay did not exit within 30s of SIGTERM; counters not written"
    fi
    sleep 0.5
  done
  wait "$RELAY_PID" || rc=$?
  RELAY_PID=""
  if (( rc != 0 )); then
    grep -q 'Shutdown timed out' "$log" || die "relay exited with status $rc (see $log)"
    log "relay teardown hit the watchdog; its counters were written before exit"
  fi
}

run_scenario() {
  local name=$1 stack=$2 transport=$3 dur_pct=$4 subs_pct=$5 first=$6 other=$7 per_group=$8
  local dur=$(( DURATION * dur_pct / 100 )) subs=$(( SUBSCRIBERS * subs_pct / 100 ))
  (( dur >= 10 )) || dur=10
  (( subs >= 1 )) || subs=1
  local ramp=$(( subs / 4 ))
  (( ramp >= 1 )) || ramp=1
  local dir="$WORK_DIR/$name"
  mkdir -p "$dir"
  local cc tls=(--insecure) tflag=--transport=quic
  cc=$(stack_cc "$stack")
  [[ "$stack" != mvfst ]] && tls=(--cert "$CERT" --key "$KEY")
  [[ "$transport" == webtransport ]] && tflag=--transport=h3wt
  log "scenario $name: $stack/$transport cc=$cc subscribers=$subs ramp=$ramp/s duration=${dur}s objects=${first}/${other} x ${per_group}"

  MOQX_RELAY_ID="pgo-train" MOQX_RESOLVED_CONFIG="$dir/relay.yaml" \
    "$REPO/scripts/moqx-run.sh" --env /dev/null \
      --bin "$RELAY" --config "$REPO/scripts/perf/config.bench.yaml" \
      --bind 127.0.0.1 --port "$PORT" --admin-port "$ADMIN_PORT" --endpoint "$ENDPOINT" \
      --threads "$IO_THREADS" --jemalloc --local-forwarders --relay-thread --cache --ignore-path-mtu \
      --quic-stack "$stack" --cc "$cc" "${tls[@]}" \
      >"$dir/relay.log" 2>&1 &
  RELAY_PID=$!     # moqx-run execs moqx
  wait_until 30 relay_ready || die "relay not ready (see $dir/relay.log)"
  # folly takes jemalloc-only paths when it is loaded; train on the allocator we ship.
  grep -q libjemalloc "/proc/$RELAY_PID/maps" \
    || die "jemalloc is not loaded in the relay (install libjemalloc2; see $dir/relay.log)"

  GCOV_PREFIX="$DISCARD" "$MOQBIN/moqtest_server" \
    --relay_url="$RELAY_URL" "$tflag" --include_timestamp_extension=true \
    >"$dir/publisher.log" 2>&1 &
  PUB_PID=$!
  wait_until 20 publisher_connected || die "publisher did not connect (see $dir/publisher.log)"

  local client_rc=0
  GCOV_PREFIX="$DISCARD" timeout $(( dur + 60 )) "$MOQBIN/moqperf_test_client" \
    --relay_url="$RELAY_URL" "$tflag" \
    --subscriber_max="$subs" --subscriber_ramp="$ramp" \
    --duration="$dur" --delivery_timeout=5000 --num_threads="$CLIENT_THREADS" \
    --first_object_size="$first" --other_object_size="$other" \
    --objects_per_group="$per_group" \
    >"$dir/client.log" 2>&1 || client_rc=$?

  kill -TERM "$PUB_PID" 2>/dev/null || true
  wait "$PUB_PID" 2>/dev/null || true
  PUB_PID=""
  stop_relay "$dir/relay.log"

  if (( client_rc != 0 )); then
    tail -n 20 "$dir/client.log" >&2
    die "scenario $name: client exited with status $client_rc"
  fi
  grep -F '[AGGREGATE]' "$dir/client.log" | tail -n 1 || true
  grep -qE 'Total Objects: *[1-9]' "$dir/client.log" \
    || die "scenario $name: client reports no objects received (see $dir/client.log)"
}

for row in "${SCENARIOS[@]}"; do
  # shellcheck disable=SC2086
  run_scenario $row
done

# Every linked object gets a .gcda, executed or not; gcov-dump marks the
# untouched ones "(all zero)".
count=$(find "$PROFILE_DIR" -name '*.gcda' | wc -l)
(( count > 0 )) || die "no .gcda files under $PROFILE_DIR"
for obj in "${HOT_OBJECTS[@]}"; do
  hit=0
  while IFS= read -r f; do
    # grep -c reads to the end: an early-exiting grep -q fails the pipe under pipefail.
    n=$("$GCOV_DUMP" -l "$f" 2>/dev/null | grep -E 'COUNTERS arcs [0-9]+ counts' | grep -vc 'all zero' || true)
    if (( n > 0 )); then
      hit=1
      break
    fi
  done < <(find "$PROFILE_DIR" -name "*#${obj}.gcda")
  (( hit )) || die "no non-zero counters for $obj under $PROFILE_DIR"
done
log "profile: $count .gcda files, $(du -sh "$PROFILE_DIR" | cut -f1), counters in ${HOT_OBJECTS[*]}"

if (( MVFSTR )); then
  merge_rust_profile
fi
