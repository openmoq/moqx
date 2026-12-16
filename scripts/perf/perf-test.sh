#!/usr/bin/env bash
# perf-test.sh — relay throughput/subscriber perf test
#
# Starts a moqx relay, moqtest_server (publisher), and moqperf_test_client
# (subscriber ramp), then prints the client's output.  Logs for all three
# processes are always saved to /tmp/moqx-perf-<timestamp>/.
#
# Usage: scripts/perf/perf-test.sh [options]
#   --relay PATH           Path to moqx binary (default: build/default/moqx)
#   --moqbin PATH          Path to moxygen bin dir
#                          (default: the moxygen install bin (auto-detected from the build))
#   -s, --subscriber-max N Max total subscribers (default: 500)
#   --ramp N               Subscribers added per second (default: 100)
#   -d, --duration N       Test duration in seconds (default: 30)
#   --delivery-timeout N   Delivery timeout in ms (default: 500)
#   -t, --transport TYPE   quic, webtransport, or qmux (default: quic); qmux
#                          selects the relay's TCP listener, not a QUIC stack
#   --quic-stack STACK     Relay QUIC listener stack: mvfst or picoquic
#                          (default: mvfst).
#                          picoquic rejects the dev cert, so the script serves real
#                          TLS: --cert/--key if given, else the repo's localhost
#                          test cert, else a throwaway pair minted in LOG_DIR.
#                          Congestion control follows the stack (bbr2 / bbr).
#   --cert PATH            TLS cert PEM (picoquic only; see --quic-stack)
#   --key PATH             TLS key PEM  (picoquic only; see --quic-stack)
#   --draft N              pin a single MoQ draft, e.g. 16, 18 (default: relay
#                          offers 16,18 and all three parties negotiate 16).
#                          Sets the relay's offered versions AND the publisher/
#                          subscriber --versions so all three agree.
#   --no-relay-thread      Disable relay exec thread (use_relay_thread: false)
#   --local-forwarders     Enable per-subscriber-thread local forwarders
#                          (use_local_forwarders: true; requires relay thread)
#   --no-batch-writes      Turn off mvfst batch_writes_across_connections (on by default)
#   --io-threads N         Number of relay IO threads (default: 1)
#   --threads N            Number of perf client threads (default: 2)
#   -l, --relay-log SPEC   folly XLOG config passed as --logging=SPEC to relay
#   --bpf-steering         Enable mvfst BPF reuseport steering (requires MOQX_ENABLE_BPF_STEERING build)
#   --no-bpf-steering      Disable mvfst BPF reuseport steering (default)
#   -j, --jemalloc         LD_PRELOAD jemalloc for the relay AND the perf client
#                          (moqx-run auto-detects the lib for the relay; the client
#                          side is resolved here, on the remote host for --remote-client)
#   --metrics              Run perf-metrics.sh alongside the relay; logs to LOG_DIR/metrics.log
#   --perf-duration N      Run perf record -F 499 -g -e cycles on relay for N seconds; starts after
#                          subscribers finish ramping (delay = 3*max/ramp s); saves to LOG_DIR/
#   --perf-events EVENTS   Run a second perf record -F 99 -g with these events alongside --perf-duration
#                          e.g. --perf-events cache-misses,dTLB-load-misses; saves to LOG_DIR/perf-events.data
#   --perf-stat            Run perf stat for the full test duration; saves to LOG_DIR/perf-stat.txt
#   --trace-script PATH    Run PATH <relay_pid> for the duration; output → LOG_DIR/trace.log
#   --client-args ARGS     Extra flags appended to moqperf_test_client invocation
#                          e.g. --client-args "--first_object_size=5000 --object_size=1400"
#   --client-metrics PATH  Write a Prometheus .prom file (incl. latency histogram)
#                          for a node_exporter textfile collector. Defaults to
#                          LOG_DIR/metrics.prom for local runs; for --remote-client
#                          it is off unless set (PATH is on the remote host).
#   --remote-client HOST   Run moqperf_test_client on HOST via ssh instead of
#                          locally.  The binary is expected at
#                          /tmp/moqperf_test_client on the remote host.
#                          HOST may include a user prefix (user@host).
#                          A comma-separated list runs one client per host, each
#                          with subscriber-max/N subscribers, ramp/N and --threads
#                          threads; their logs merge into client.log
#                          (scripts/perf/merge-client-logs.py).
#   --udp-socket-buffer-bytes N
#                          UDP socket send/recv buffer size in bytes for the
#                          relay listener (defaults to net.core.wmem_max).
#
# Linux-only options (not supported on macOS):
#   --metrics, --perf-duration, --perf-events, --perf-stat, --jemalloc,
#   --remote-client

set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"

# ── Defaults ───────────────────────────────────────────────────────────────────
BINARY="${RELAY:-$REPO/build/default/moqx}"
SUBSCRIBER_MAX=500
RAMP=100
DURATION=30
DELIVERY_TIMEOUT=500
TRANSPORT="quic"
QUIC_STACK=""   # empty distinguishes "not given" from an explicit mvfst
CERT=""
KEY=""
DRAFT=""
USE_RELAY_THREAD="true"
USE_LOCAL_FORWARDERS="false"
BATCH_WRITES="true"
IO_THREADS=1
CLIENT_THREADS=2
RELAY_LOG_SPEC=""
BPF_STEERING="false"
JEMALLOC=""
RUN_METRICS=false
PERF_DURATION=0
PERF_EVENTS=""
RUN_PERF_STAT=false
REMOTE_CLIENT_HOST=""
UDP_SOCKET_BUFFER_BYTES=$(cat /proc/sys/net/core/wmem_max 2>/dev/null || echo 1048576)
TRACE_SCRIPT=""
CLIENT_EXTRA_ARGS=()
METRICS_OUT=""

RELAY_PORT=4433
RELAY_ADMIN_PORT=19701
ENDPOINT="/moq-relay"

# ── Arg parsing ────────────────────────────────────────────────────────────────
while [[ $# -gt 0 ]]; do
  case "$1" in
    --relay)            BINARY="$2";            shift 2 ;;
    --moqbin)           MOQBIN="$2";            shift 2 ;;
    -s|--subscriber-max) SUBSCRIBER_MAX="$2";   shift 2 ;;
    --ramp)             RAMP="$2";              shift 2 ;;
    -d|--duration)      DURATION="$2";          shift 2 ;;
    --delivery-timeout) DELIVERY_TIMEOUT="$2";  shift 2 ;;
    -t|--transport)     TRANSPORT="$2";         shift 2 ;;
    --quic-stack)       QUIC_STACK="$2";        shift 2 ;;
    --cert)             CERT="$2";              shift 2 ;;
    --key)              KEY="$2";               shift 2 ;;
    --draft)            DRAFT="$2";             shift 2 ;;
    --no-relay-thread)  USE_RELAY_THREAD="false"; shift ;;
    --local-forwarders) USE_LOCAL_FORWARDERS="true"; shift ;;
    --no-batch-writes)  BATCH_WRITES="false";       shift ;;
    --io-threads)       IO_THREADS="$2";          shift 2 ;;
    --threads)          CLIENT_THREADS="$2";      shift 2 ;;
    -l|--relay-log)     RELAY_LOG_SPEC="$2";      shift 2 ;;
    --bpf-steering)     BPF_STEERING="true";      shift ;;
    --no-bpf-steering)  BPF_STEERING="false";     shift ;;
    -j|--jemalloc)      JEMALLOC="auto";           shift ;;
    --metrics)          RUN_METRICS=true;          shift ;;
    --perf-duration)    PERF_DURATION="$2";        shift 2 ;;
    --perf-events)      PERF_EVENTS="$2";          shift 2 ;;
    --perf-stat)        RUN_PERF_STAT=true;        shift ;;
    --trace-script)     TRACE_SCRIPT="$2";         shift 2 ;;
    --client-args)      read -ra CLIENT_EXTRA_ARGS <<< "$2"; shift 2 ;;
    --client-metrics)   METRICS_OUT="$2";         shift 2 ;;
    --remote-client)    REMOTE_CLIENT_HOST="$2";  shift 2 ;;
    --udp-socket-buffer-bytes) UDP_SOCKET_BUFFER_BYTES="$2"; shift 2 ;;
    *) echo "Unknown option: $1" >&2; exit 1 ;;
  esac
done

# moxygen sample-binary dir: --moqbin/env override, else the tool-paths file that
# sits beside the relay. After the arg loop, so it follows a --relay pointing at a
# different build rather than the default one.
if [[ -z "${MOQBIN:-}" && -f "$(dirname "$BINARY")/moqx-tools.env" ]]; then
  source "$(dirname "$BINARY")/moqx-tools.env"
fi
# Always leave MOQBIN set (possibly empty) so the binary checks below report a
# clear not-found error instead of aborting under `set -u`.
MOQBIN="${MOQBIN:-}"

MOQTEST_SERVER="$MOQBIN/moqtest_server"
MOQPERF_CLIENT="$MOQBIN/moqperf_test_client"
METRICS_SCRIPT="$REPO/scripts/perf/perf-metrics.sh"

# jemalloc detection for the relay is delegated to moqx-run.sh (-j auto): it probes
# the common multiarch + /lib64 paths and LD_PRELOADs the lib, warning (in the relay
# log) if none is found. JEMALLOC is just the request flag here.
#
# The perf client is launched directly (not via moqx-run), so when -j is requested we
# resolve libjemalloc.so.2 ourselves and LD_PRELOAD it for the client too. This mirrors
# moqx-run's candidate list + ldconfig fallback.
CLIENT_JEMALLOC=""
if [[ -n "$JEMALLOC" && -z "$REMOTE_CLIENT_HOST" ]]; then
  for cand in \
    /usr/lib/x86_64-linux-gnu/libjemalloc.so.2 \
    /usr/lib/aarch64-linux-gnu/libjemalloc.so.2 \
    /lib64/libjemalloc.so.2 \
    /usr/lib64/libjemalloc.so.2 \
    /usr/lib/libjemalloc.so.2 \
    /usr/local/lib/libjemalloc.so.2; do
    [[ -f "$cand" ]] && { CLIENT_JEMALLOC="$cand"; break; }
  done
  if [[ -z "$CLIENT_JEMALLOC" ]] && command -v ldconfig >/dev/null 2>&1; then
    CLIENT_JEMALLOC="$(ldconfig -p 2>/dev/null | awk '/libjemalloc\.so\.2/ {print $NF; exit}')"
  fi
  [[ -n "$CLIENT_JEMALLOC" ]] || echo "WARNING: jemalloc requested but libjemalloc.so.2 not found for client; using system allocator" >&2
fi

# ── Log directory (always on) ─────────────────────────────────────────────────
LOG_DIR="/tmp/moqx-perf-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$LOG_DIR"
RELAY_LOG="$LOG_DIR/relay.log"
SERVER_LOG="$LOG_DIR/server.log"
CLIENT_LOG="$LOG_DIR/client.log"
echo "Logs: $LOG_DIR"

# Default the Prometheus dump into the run dir for local runs. For a remote
# client the path would live on the remote host, so leave it off unless set.
if [[ -z "$METRICS_OUT" && -z "$REMOTE_CLIENT_HOST" ]]; then
  METRICS_OUT="$LOG_DIR/metrics.prom"
fi
METRICS_FLAG=()
[[ -n "$METRICS_OUT" ]] && METRICS_FLAG=(--metrics_out="$METRICS_OUT")
[[ -n "$METRICS_OUT" ]] && echo "Metrics (.prom): $METRICS_OUT"

# ── Prereq checks ──────────────────────────────────────────────────────────────
CHECK_BINS=("$BINARY" "$MOQTEST_SERVER")
[[ -z "$REMOTE_CLIENT_HOST" ]] && CHECK_BINS+=("$MOQPERF_CLIENT")
[[ "$RUN_METRICS" == true ]] && CHECK_BINS+=("$METRICS_SCRIPT")
if [[ "$PERF_DURATION" -gt 0 ]] && ! command -v perf >/dev/null 2>&1; then
  echo "ERROR: --perf-duration requires 'perf' in PATH" >&2; exit 1
fi
for f in "${CHECK_BINS[@]}"; do
  if [[ ! -x "$f" ]]; then
    echo "ERROR: not found or not executable: $f" >&2; exit 1
  fi
done

if [[ "$TRANSPORT" != "quic" && "$TRANSPORT" != "webtransport" && "$TRANSPORT" != "qmux" ]]; then
  echo "ERROR: --transport must be 'quic', 'webtransport', or 'qmux'" >&2; exit 1
fi
if [[ "$RAMP" -le 0 ]]; then
  echo "ERROR: --ramp must be > 0" >&2; exit 1
fi
case "$QUIC_STACK" in
  ""|mvfst|picoquic) ;;
  proxygen_qmux) echo "ERROR: select the qmux listener with --transport qmux, not --quic-stack" >&2; exit 1 ;;
  *) echo "ERROR: --quic-stack must be 'mvfst' or 'picoquic'" >&2; exit 1 ;;
esac
if [[ "$TRANSPORT" == "qmux" ]]; then
  [[ -z "$QUIC_STACK" ]] || { echo "ERROR: --quic-stack does not apply to --transport qmux" >&2; exit 1; }
  QUIC_STACK="proxygen_qmux"
fi
QUIC_STACK="${QUIC_STACK:-mvfst}"
if [[ "$QUIC_STACK" != "mvfst" && "$BPF_STEERING" == true ]]; then
  echo "ERROR: --bpf-steering is an mvfst feature; drop it or use --quic-stack mvfst" >&2; exit 1
fi

# Each stack spells BBR differently and the relay rejects the other's name.
case "$QUIC_STACK" in
  mvfst)         CC="bbr2" ;;
  picoquic)      CC="bbr" ;;
  proxygen_qmux) CC="" ;;
esac

# picoquic refuses `insecure: true`, so it needs a cert/key on disk. Nothing
# verifies it — both moqtest_server and moqperf_test_client use moxygen's
# insecure verifier — so a self-signed localhost pair is enough.
cert_usable() {  # no openssl: assume usable; the mint path below needs it anyway
  ! command -v openssl >/dev/null 2>&1 || openssl x509 -checkend 0 -noout -in "$1" >/dev/null 2>&1
}
if [[ "$QUIC_STACK" == "picoquic" ]]; then
  if [[ -n "$CERT" || -n "$KEY" ]]; then
    if [[ -z "$CERT" || -z "$KEY" ]]; then
      echo "ERROR: --cert and --key must be given together" >&2; exit 1
    fi
    for f in "$CERT" "$KEY"; do
      [[ -r "$f" ]] || { echo "ERROR: TLS file not readable: $f" >&2; exit 1; }
    done
  elif [[ -r "$REPO/test/test_cert.pem" && -r "$REPO/test/test_key.pem" ]] \
       && cert_usable "$REPO/test/test_cert.pem"; then
    CERT="$REPO/test/test_cert.pem"
    KEY="$REPO/test/test_key.pem"
  else
    command -v openssl >/dev/null 2>&1 || {
      echo "ERROR: --quic-stack picoquic needs a cert; no usable one found and openssl is missing" >&2
      echo "       pass --cert/--key explicitly" >&2; exit 1
    }
    CERT="$LOG_DIR/cert.pem"
    KEY="$LOG_DIR/key.pem"
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$KEY" -out "$CERT" \
      -days 1 -subj "/CN=localhost" >/dev/null 2>&1 \
      || { echo "ERROR: failed to generate a self-signed cert for picoquic" >&2; exit 1; }
    echo "Generated self-signed cert: $CERT"
  fi
fi

is_port_in_use() {
  if command -v ss >/dev/null 2>&1; then
    ss -tunlp 2>/dev/null | grep -q ":$1 "
  else
    lsof -iTCP:"$1" -sTCP:LISTEN -P -n 2>/dev/null | grep -q .
  fi
}
for port in "$RELAY_PORT" "$RELAY_ADMIN_PORT"; do
  if is_port_in_use "$port"; then
    echo "ERROR: port $port already in use" >&2; exit 1
  fi
done

# Several clients: the first host stands in for "the remote client" everywhere
# else; the launch below fans out to all of them.
IFS=',' read -r -a REMOTE_CLIENT_HOSTS <<< "$REMOTE_CLIENT_HOST"
REMOTE_CLIENT_HOST="${REMOTE_CLIENT_HOSTS[0]:-}"
if (( ${#REMOTE_CLIENT_HOSTS[@]} > 1 && SUBSCRIBER_MAX % (${#REMOTE_CLIENT_HOSTS[@]} * CLIENT_THREADS) != 0 )); then
  echo "ERROR: --subscriber-max $SUBSCRIBER_MAX must be a multiple of clients x --threads ($(( ${#REMOTE_CLIENT_HOSTS[@]} * CLIENT_THREADS )))" >&2
  exit 1
fi

# ── URL scheme ────────────────────────────────────────────────────────────────
if [[ -n "$REMOTE_CLIENT_HOST" ]]; then
  LOCAL_IP="$(hostname -I | awk '{print $1}')"
  RELAY_URL="https://${LOCAL_IP}:${RELAY_PORT}${ENDPOINT}"
else
  RELAY_URL="https://127.0.0.1:${RELAY_PORT}${ENDPOINT}"
fi
case "$TRANSPORT" in
  qmux)         TRANSPORT_FLAG="--transport=qmux" ;;
  quic)         TRANSPORT_FLAG="--transport=quic" ;;
  webtransport) TRANSPORT_FLAG="--transport=h3wt" ;;
esac

# Pin the MoQ draft on publisher + subscriber so all three parties negotiate the
# same version the relay offers (--draft). Empty = parties use their defaults.
VERSIONS_FLAG=()
[[ -n "$DRAFT" ]] && VERSIONS_FLAG=(--versions="$DRAFT")

# ── Cleanup ───────────────────────────────────────────────────────────────────
PIDS=()
RELAY_PID=""
PERF_STAT_PID=""
cleanup() {
  # Send SIGINT to perf stat first so it prints its summary before we kill the relay
  [[ -n "$PERF_STAT_PID" ]] && kill -INT "$PERF_STAT_PID" 2>/dev/null || true
  [[ -n "$RELAY_PID" ]] && kill "$RELAY_PID" 2>/dev/null || true
  # Wait for perf stat to finish writing (up to 3s)
  if [[ -n "$PERF_STAT_PID" ]]; then
    local ps_deadline=$(( $(date +%s) + 3 ))
    while kill -0 "$PERF_STAT_PID" 2>/dev/null; do
      (( $(date +%s) >= ps_deadline )) && { kill -KILL "$PERF_STAT_PID" 2>/dev/null || true; break; }
      sleep 0.1
    done
    wait "$PERF_STAT_PID" 2>/dev/null || true
  fi
  for pid in ${PIDS[@]+"${PIDS[@]}"}; do kill "$pid" 2>/dev/null || true; done
  local deadline=$(( $(date +%s) + 5 ))
  for pid in ${PIDS[@]+"${PIDS[@]}"}; do
    while kill -0 "$pid" 2>/dev/null; do
      (( $(date +%s) >= deadline )) && { kill -KILL "$pid" 2>/dev/null || true; break; }
      sleep 0.1
    done
  done
  [[ ${#PIDS[@]} -gt 0 ]] && wait ${PIDS[@]+"${PIDS[@]}"} 2>/dev/null || true
  [[ -n "$RELAY_PID" ]] && wait "$RELAY_PID" 2>/dev/null || true
  echo "Logs saved to $LOG_DIR"
}
trap cleanup EXIT

# The relay config is rendered by scripts/moqx-run.sh from config.bench.yaml at
# launch (below) and written straight to $LOG_DIR/relay.yaml (MOQX_RESOLVED_CONFIG).

# ── Run params ────────────────────────────────────────────────────────────────
{
  echo "date:             $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "moqx_git:         $(git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo unknown)"
  echo "moxygen_git:      $(cmake -DPIN=MOXYGEN_REV -P "$REPO/cmake/print-pin.cmake" 2>/dev/null | cut -c1-12 || echo unknown)"
  echo "relay_binary:     $BINARY"
  echo "moqbin:           $MOQBIN"
  echo "relay_url:        $RELAY_URL"
  echo "transport:        $TRANSPORT"
  echo "quic_stack:       $QUIC_STACK"
  echo "cc:               ${CC:-n/a (qmux runs over TCP)}"
  [[ "$QUIC_STACK" == "picoquic" ]] && echo "tls_cert:         $CERT" || true
  echo "draft:            ${DRAFT:-default (offers 16,18)}"
  echo "io_threads:       $IO_THREADS"
  echo "use_relay_thread: $USE_RELAY_THREAD"
  echo "local_forwarders: $USE_LOCAL_FORWARDERS"
  echo "batch_writes:     $BATCH_WRITES"
  echo "subscriber_max:   $SUBSCRIBER_MAX"
  echo "ramp:             $RAMP"
  echo "duration:         $DURATION"
  echo "delivery_timeout: $DELIVERY_TIMEOUT"
  echo "client_threads:   $CLIENT_THREADS"
  echo "jemalloc:         ${JEMALLOC:-none}"
  echo "udp_socket_buf:     $UDP_SOCKET_BUFFER_BYTES"
  echo "mvfst_bpf_steering: $BPF_STEERING"
  [[ "$PERF_DURATION" -gt 0 ]] && echo "perf_duration:    ${PERF_DURATION}s (delay=$(( 3 * SUBSCRIBER_MAX / RAMP ))s)" || true
  [[ -n "$PERF_EVENTS" ]] && echo "perf_events:      $PERF_EVENTS" || true
  [[ -n "$REMOTE_CLIENT_HOST" ]] && echo "remote_client:    $REMOTE_CLIENT_HOST" || true
} | tee "$LOG_DIR/run_params.txt"
echo ""

# ── Start relay (via scripts/moqx-run.sh + config.bench.yaml) ──────────────────
ulimit -n 65536 2>/dev/null || true
echo "Starting relay (quic_stack=$QUIC_STACK, use_relay_thread=$USE_RELAY_THREAD, local_forwarders=$USE_LOCAL_FORWARDERS, io_threads=$IO_THREADS, transport=$TRANSPORT, mvfst_bpf_steering=$BPF_STEERING)..."

# Map perf knobs -> moqx-run.sh. moqx-run runs without sudo by default (do NOT
# set MOQX_USE_SUDO=1 / pass --sudo here): it execs the relay, so under sudo $!
# would be the sudo PID and perf -p would profile sudo, not moqx.
RELAY_RUN_ARGS=(
  --no-cache --ignore-path-mtu
  --bin        "$BINARY"
  --bind       "0.0.0.0"   # all IPv4 interfaces: the clients use IPv4 and may run on another box
  --port       "$RELAY_PORT"
  --admin-port "$RELAY_ADMIN_PORT"
  --endpoint   "$ENDPOINT"
  --threads    "$IO_THREADS"
  --udp-buffer "$UDP_SOCKET_BUFFER_BYTES"
  --quic-stack "$QUIC_STACK"
)
[[ "$BATCH_WRITES" == true ]] && RELAY_RUN_ARGS+=(--batch-writes) || RELAY_RUN_ARGS+=(--no-batch-writes)
[[ -n "$CC" ]] && RELAY_RUN_ARGS+=(--cc "$CC")
if [[ "$QUIC_STACK" == "picoquic" ]]; then
  RELAY_RUN_ARGS+=(--cert "$CERT" --key "$KEY")
else
  RELAY_RUN_ARGS+=(--insecure)
fi
[[ "$USE_RELAY_THREAD" == true ]]     && RELAY_RUN_ARGS+=(--relay-thread)     || RELAY_RUN_ARGS+=(--no-relay-thread)
[[ "$USE_LOCAL_FORWARDERS" == true ]] && RELAY_RUN_ARGS+=(--local-forwarders) || RELAY_RUN_ARGS+=(--no-local-forwarders)
[[ "$BPF_STEERING" == true ]] && RELAY_RUN_ARGS+=(--bpf-steering)
[[ "$TRANSPORT" == "qmux" ]]  && RELAY_RUN_ARGS+=(--quic-stack proxygen_qmux)
[[ -n "$DRAFT" ]]             && RELAY_RUN_ARGS+=(--moqt-versions "$DRAFT")
[[ -n "$RELAY_LOG_SPEC" ]]    && RELAY_RUN_ARGS+=(-x "$RELAY_LOG_SPEC")
[[ -n "$JEMALLOC" ]]          && RELAY_RUN_ARGS+=(-j auto)   # moqx-run resolves + LD_PRELOADs

# Relay identity + render the resolved config straight into the run's log dir.
export MOQX_RELAY_ID="perf-test-relay"
export MOQX_RESOLVED_CONFIG="$LOG_DIR/relay.yaml"

"$REPO/scripts/moqx-run.sh" "${RELAY_RUN_ARGS[@]}" >"$RELAY_LOG" 2>&1 &
RELAY_PID=$!     # moqx-run execs moqx, so $! is the relay process itself

deadline=$(( $(date +%s) + 10 ))
until curl -sf "http://localhost:$RELAY_ADMIN_PORT/info" >/dev/null 2>&1; do
  (( $(date +%s) >= deadline )) && { echo "ERROR: relay not ready after 10s" >&2; exit 1; }
  sleep 0.1
done
echo "Relay ready on port $RELAY_PORT"

# ── Trace script (optional) ───────────────────────────────────────────────────
if [[ -n "$TRACE_SCRIPT" ]]; then
  echo "Starting trace script $TRACE_SCRIPT (pid=$RELAY_PID) → $LOG_DIR/trace.log"
  bash "$TRACE_SCRIPT" "$RELAY_PID" >"$LOG_DIR/trace.log" 2>&1 &
  PIDS+=($!)
fi

# ── perf stat (optional) ──────────────────────────────────────────────────────
if [[ "$RUN_PERF_STAT" == true ]]; then
  perf_stat_out="$LOG_DIR/perf-stat.txt"
  echo "Starting perf stat → $perf_stat_out"
  perf stat -e cycles,instructions,cache-misses,cache-references,context-switches,cpu-migrations,dTLB-load-misses,L1-dcache-load-misses \
    -p "$RELAY_PID" >"$perf_stat_out" 2>&1 &
  PERF_STAT_PID=$!
fi

# ── Start metrics poller (optional) ──────────────────────────────────────────
if [[ "$RUN_METRICS" == true ]]; then
  METRICS_LOG="$LOG_DIR/metrics.log"
  echo "Starting metrics poller → $METRICS_LOG"
  bash "$METRICS_SCRIPT" "$RELAY_ADMIN_PORT" "$METRICS_LOG" >"$LOG_DIR/metrics_stderr.log" 2>&1 &
  PIDS+=($!)
fi

# ── Start moqtest_server (publisher) ─────────────────────────────────────────
echo "Starting moqtest_server -> $RELAY_URL ..."
"$MOQTEST_SERVER" \
  --relay_url="$RELAY_URL" \
  $TRANSPORT_FLAG \
  "${VERSIONS_FLAG[@]+"${VERSIONS_FLAG[@]}"}" \
  --include_timestamp_extension=true \
  >"$SERVER_LOG" 2>&1 &
PIDS+=($!)

deadline=$(( $(date +%s) + 10 ))
until [[ "$(curl -sf "http://localhost:$RELAY_ADMIN_PORT/metrics" 2>/dev/null \
           | grep "^moqx_moqActiveSessions " | awk '{print $2}')" -ge 1 ]] 2>/dev/null; do
  (( $(date +%s) >= deadline )) && { echo "ERROR: moqtest_server did not connect after 10s" >&2; exit 1; }
  sleep 0.1
done
echo "Publisher connected"

# ── Start perf record (optional) ─────────────────────────────────────────────
if [[ "$PERF_DURATION" -gt 0 ]]; then
  perf_delay=$(( 3 * SUBSCRIBER_MAX / RAMP ))
  perf_data="$LOG_DIR/perf.data"
  echo "perf record: starts in ${perf_delay}s, runs ${PERF_DURATION}s → $perf_data"
  ( sleep "$perf_delay" && \
    perf record -F 499 -g -e cycles -p "$RELAY_PID" -o "$perf_data" -- sleep "$PERF_DURATION" \
    && echo "perf record complete → $perf_data" ) &
  PIDS+=($!)
fi

if [[ -n "$PERF_EVENTS" && "$PERF_DURATION" -gt 0 ]]; then
  perf_delay=$(( 3 * SUBSCRIBER_MAX / RAMP ))
  perf_events_data="$LOG_DIR/perf-events.data"
  echo "perf record ($PERF_EVENTS): starts in ${perf_delay}s, runs ${PERF_DURATION}s → $perf_events_data"
  ( sleep "$perf_delay" && \
    perf record -F 99 -g -e "$PERF_EVENTS" -p "$RELAY_PID" -o "$perf_events_data" -- sleep "$PERF_DURATION" \
    && echo "perf record ($PERF_EVENTS) complete → $perf_events_data" ) &
  PIDS+=($!)
elif [[ -n "$PERF_EVENTS" ]]; then
  echo "WARNING: --perf-events requires --perf-duration; ignoring" >&2
fi

# ── Run moqperf_test_client ───────────────────────────────────────────────────
CLIENT_ARGS=(
  --relay_url="$RELAY_URL"
  $TRANSPORT_FLAG
  "${VERSIONS_FLAG[@]+"${VERSIONS_FLAG[@]}"}"
  --subscriber_max="$SUBSCRIBER_MAX"
  --subscriber_ramp="$RAMP"
  --duration="$DURATION"
  --delivery_timeout="$DELIVERY_TIMEOUT"
  --num_threads="$CLIENT_THREADS"
  "${METRICS_FLAG[@]+"${METRICS_FLAG[@]}"}"
  "${CLIENT_EXTRA_ARGS[@]+"${CLIENT_EXTRA_ARGS[@]}"}"
)

if [[ -n "$REMOTE_CLIENT_HOST" ]]; then
  echo "Syncing moqperf_test_client to $REMOTE_CLIENT_HOST..."
  rsync -az -e ssh "$MOQPERF_CLIENT" "${REMOTE_CLIENT_HOST}:/tmp/moqperf_test_client"
  echo "Running perf client on $REMOTE_CLIENT_HOST: subscriber_max=$SUBSCRIBER_MAX ramp=$RAMP duration=${DURATION}s delivery_timeout=${DELIVERY_TIMEOUT}ms threads=$CLIENT_THREADS"
  echo "---"
  # When -j is requested, resolve + LD_PRELOAD jemalloc on the remote host (the lib
  # path is host-specific, so we probe there rather than reuse the local resolution).
  REMOTE_JEMALLOC_SETUP=""
  if [[ -n "$JEMALLOC" ]]; then
    REMOTE_JEMALLOC_SETUP='jl=""; for c in /usr/lib/x86_64-linux-gnu/libjemalloc.so.2 /usr/lib/aarch64-linux-gnu/libjemalloc.so.2 /lib64/libjemalloc.so.2 /usr/lib64/libjemalloc.so.2 /usr/lib/libjemalloc.so.2 /usr/local/lib/libjemalloc.so.2; do [ -f "$c" ] && jl="$c" && break; done; [ -z "$jl" ] && jl=$(ldconfig -p 2>/dev/null | awk "/libjemalloc/{print \$NF; exit}"); if [ -n "$jl" ]; then export LD_PRELOAD="$jl"; echo "client LD_PRELOAD=$jl" >&2; else echo "WARNING: jemalloc requested but not found on remote; using system allocator" >&2; fi; '
  fi
  if (( ${#REMOTE_CLIENT_HOSTS[@]} == 1 )); then
    ssh "$REMOTE_CLIENT_HOST" \
      "ulimit -n 65536 2>/dev/null || true; ${REMOTE_JEMALLOC_SETUP}/tmp/moqperf_test_client ${CLIENT_ARGS[*]@Q}" \
      2>&1 | tee "$CLIENT_LOG"
  else
    n=${#REMOTE_CLIENT_HOSTS[@]}
    share_args=()
    for a in "${CLIENT_ARGS[@]}"; do
      case "$a" in
        --subscriber_max=*)  share_args+=("--subscriber_max=$(( SUBSCRIBER_MAX / n ))") ;;
        --subscriber_ramp=*) r=$(( RAMP / n )); share_args+=("--subscriber_ramp=$(( r > 0 ? r : 1 ))") ;;
        *) share_args+=("$a") ;;
      esac
    done
    echo "Fanning out to $n clients, $(( SUBSCRIBER_MAX / n )) subscribers each: ${REMOTE_CLIENT_HOSTS[*]}"
    client_logs=() client_pids=()
    for h in "${REMOTE_CLIENT_HOSTS[@]:1}"; do
      rsync -az -e ssh "$MOQPERF_CLIENT" "${h}:/tmp/moqperf_test_client"
    done
    ci=0
    for h in "${REMOTE_CLIENT_HOSTS[@]}"; do
      ci=$(( ci + 1 ))
      lg="$LOG_DIR/client-${ci}-${h//[^A-Za-z0-9._-]/_}.log"
      client_logs+=("$lg")
      ssh "$h" \
        "ulimit -n 65536 2>/dev/null || true; ${REMOTE_JEMALLOC_SETUP}/tmp/moqperf_test_client ${share_args[*]@Q}" \
        > "$lg" 2>&1 &
      client_pids+=($!)
    done
    # Show the first client live; the merged log is what the analysis reads.
    tail -n +1 --pid="${client_pids[0]}" -f "${client_logs[0]}" &
    tail_pid=$!
    wait "${client_pids[@]}" || true
    wait "$tail_pid" 2>/dev/null || true
    python3 "$REPO/scripts/perf/merge-client-logs.py" "$CLIENT_LOG" "${client_logs[@]}"
    echo "--- merged ${n} clients:"
    grep -E '^  (Clients merged|Total|Throughput|Result)' "$CLIENT_LOG"
  fi
else
  ulimit -n 65536 2>/dev/null || true
  echo "Running perf client: subscriber_max=$SUBSCRIBER_MAX ramp=$RAMP duration=${DURATION}s delivery_timeout=${DELIVERY_TIMEOUT}ms threads=$CLIENT_THREADS"
  [[ -n "$CLIENT_JEMALLOC" ]] && echo "client LD_PRELOAD=$CLIENT_JEMALLOC"
  echo "---"
  CLIENT_PRELOAD=()
  [[ -n "$CLIENT_JEMALLOC" ]] && CLIENT_PRELOAD=(env "LD_PRELOAD=$CLIENT_JEMALLOC")
  "${CLIENT_PRELOAD[@]+"${CLIENT_PRELOAD[@]}"}" "$MOQPERF_CLIENT" "${CLIENT_ARGS[@]}" 2>&1 | tee "$CLIENT_LOG"
fi
