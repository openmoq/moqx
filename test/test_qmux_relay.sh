#!/usr/bin/env bash
# test_qmux_relay.sh — end-to-end test of a moqx relay's proxygen_qmux listeners.
#
# Starts one moqx relay with two quic_stack: proxygen_qmux listeners
# (QMUX-on-TCP + Fizz, insecure); the service is bound to one of them.
# A moqdateserver publishes to that listener over qmux and a moqtextclient
# subscribes from it. Passes if at least one date object flows through the
# relay within the timeout, and the other listener rejects a subscriber at setup.
#
# The moqtest_* binaries can't drive this: their client side speaks only
# QUIC/WebTransport. moqdateserver/moqtextclient have a real client-side
# --qmux (makeRelayClientTransport TransportType::QMUX), so they're used here.
#
# moqdateserver/moqtextclient come from the moxygen install bin, resolved from
# the build (MOQBIN overrides).
#
# Usage: bash test/test_qmux_relay.sh [path/to/moqx]

set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
# Explicit arg wins; otherwise pick the most recently built moqx, so a fresh
# build/san is preferred over a stale build/default that may predate
# proxygen_qmux.
BINARY="${1:-}"
if [[ -z "$BINARY" ]]; then
  BINARY="$(ls -t "$REPO"/build/*/moqx 2>/dev/null | head -1 || true)"
  BINARY="${BINARY:-$REPO/build/default/moqx}"
fi
# shellcheck source=test_moqbin.sh
source "$REPO/test/test_moqbin.sh"
resolve_moqbin "$BINARY"
# shellcheck source=test_ports.sh
source "$REPO/test/test_ports.sh"
# shellcheck source=test_versions.sh
source "$REPO/test/test_versions.sh"
# shellcheck source=test_relay_lifecycle.sh
source "$REPO/test/test_relay_lifecycle.sh"

# Resolve a qmux-capable sample binary ($1 = name). Prefer MOQBIN; if that is a
# pre-qmux release, fall back to a from-source install under .scratch. Empty if
# neither has it.
resolve_qmux_bin() {
  local name="$1" cand
  for cand in "$MOQBIN/$name" "$REPO"/.scratch/moxygen-build*/moxygen-install/bin/"$name"; do
    if [[ -x "$cand" ]] && grep -q "qmux" <<<"$("$cand" --help 2>&1 || true)"; then
      echo "$cand"
      return
    fi
  done
}

DATESERVER="$(resolve_qmux_bin moqdateserver)"
TEXTCLIENT="$(resolve_qmux_bin moqtextclient)"

RELAY_PORT=$TEST_QMUX_RELAY_LISTEN
ADMIN_PORT=$TEST_QMUX_RELAY_ADMIN
DATESERVER_PORT=$TEST_QMUX_DATESERVER_LISTEN
ISOLATED_PORT=$TEST_QMUX_RELAY_ISOLATED_LISTEN
NAMESPACE="moq-date"
TIMEOUT=3   # seconds to wait for data

# ── Prereq checks ───────────────────────────────────────────────────────────────
if [[ ! -x "$BINARY" ]]; then
  echo "ERROR: not found or not executable: $BINARY" >&2
  exit 1
fi

# Skip (ctest SKIP_RETURN_CODE 77) when no qmux-capable moqdateserver/moqtextclient
# is available — the sample binaries only gained client-side --qmux after moxygen's
# qmux work, so a pre-qmux install (and no from-source build) can't drive this.
if [[ -z "$DATESERVER" || -z "$TEXTCLIENT" ]]; then
  echo "SKIP: no qmux-capable moqdateserver/moqtextclient found (pre-qmux build)" >&2
  exit 77
fi
echo "Using publisher: $DATESERVER"
echo "Using subscriber: $TEXTCLIENT"

# qmux is TCP — check TCP listeners (relay chain checks UDP).
for port in "$RELAY_PORT" "$ADMIN_PORT" "$DATESERVER_PORT" "$ISOLATED_PORT"; do
  if ss -tlnp 2>/dev/null | grep -q ":$port "; then
    echo "ERROR: port $port already in use (stale process?)" >&2
    exit 1
  fi
done

# ── Temp files / cleanup ────────────────────────────────────────────────────────
TMPDIR_SCRIPT="$(mktemp -d)"
RELAY_CFG="$TMPDIR_SCRIPT/relay.yaml"
CLIENT_OUT="$TMPDIR_SCRIPT/client.out"
ISOLATED_OUT="$TMPDIR_SCRIPT/isolated.out"
DATESERVER_LOG="$TMPDIR_SCRIPT/dateserver.log"
RELAY_LOG="$TMPDIR_SCRIPT/relay.log"

PIDS=()        # helpers — 2s grace then SIGKILL
RELAY_PIDS=()  # relay — wait indefinitely (relay has a hard shutdown watchdog)
cleanup() {
  # First statement: $? is the status the script is exiting with.
  local rc=$?
  for pid in "${PIDS[@]:-}" "${RELAY_PIDS[@]:-}"; do
    kill "$pid" 2>/dev/null || true
  done
  local deadline=$(( $(date +%s) + 2 ))
  while true; do
    local any_alive=false
    for pid in "${PIDS[@]:-}"; do
      kill -0 "$pid" 2>/dev/null && { any_alive=true; break; }
    done
    [[ "$any_alive" == true ]] || break
    (( $(date +%s) >= deadline )) && break
    sleep 0.2
  done
  for pid in "${PIDS[@]:-}"; do
    kill -KILL "$pid" 2>/dev/null || true
  done
  reap_helpers "${PIDS[@]:-}"
  local relay_failed=0
  reap_relays "${RELAY_PIDS[@]:-}" || relay_failed=1
  if (( rc != 0 || relay_failed != 0 )) && [[ -s "$RELAY_LOG" ]]; then
    echo "--- relay log ---" >&2; cat "$RELAY_LOG" >&2 || true
  fi
  rm -rf "$TMPDIR_SCRIPT"
  (( relay_failed == 0 )) || exit 1
}
trap cleanup EXIT

# ── Readiness helpers ───────────────────────────────────────────────────────────
wait_ready() {
  local port="$1" label="$2"
  local deadline=$(( $(date +%s) + 10 ))
  until curl -sf "http://localhost:$port/info" >/dev/null 2>&1; do
    (( $(date +%s) >= deadline )) && { echo "ERROR: $label not ready after 10s" >&2; exit 1; }
    sleep 0.1
  done
}

wait_sessions() {
  local port="$1" min="$2" label="$3"
  local deadline=$(( $(date +%s) + 10 ))
  local val
  until val=$(curl -sf "http://localhost:$port/metrics" 2>/dev/null \
        | grep "^moqx_moqActiveSessions " | awk '{print $2}') \
        && [[ -n "$val" && "$val" -ge "$min" ]]; do
    (( $(date +%s) >= deadline )) && {
      echo "ERROR: $label: moqActiveSessions=${val:-?} < $min after 10s" >&2; exit 1;
    }
    sleep 0.1
  done
}

# ── Relay config: two proxygen_qmux listeners, insecure; the service is on one ──
cat >"$RELAY_CFG" <<EOF
relay_id: "qmux-test"
listeners:
  qmux:
    quic_stack: proxygen_qmux
    udp:
      socket:
        address: "::"
        port: $RELAY_PORT
    tls:
      insecure: true
    moqt_versions: ${MOQT_TEST_VERSIONS}
  isolated:
    quic_stack: proxygen_qmux
    udp:
      socket:
        address: "::"
        port: $ISOLATED_PORT
    tls:
      insecure: true
    moqt_versions: ${MOQT_TEST_VERSIONS}
services:
  default:
    listeners: [qmux]
    match:
      - authority: {any: true}
        path: {prefix: "/"}
    cache:
      enabled: false
      max_tracks: 100
      max_groups_per_track: 3
    max_subscription_buffer_kb: 51200
admin:
  port: $ADMIN_PORT
  address: "::"
  plaintext: true
EOF

echo "Starting moqx relay (proxygen_qmux) on port $RELAY_PORT..."
"$BINARY" --config="$RELAY_CFG" >"$RELAY_LOG" 2>&1 &
RELAY_PIDS+=($!)
wait_ready "$ADMIN_PORT" "relay"

# ── Publisher: moqdateserver connects to the relay over qmux ────────────────────
# --quic=false so only a throwaway qmux listener binds; --qmux selects QMUX as
# the relay-client transport (makeRelayClientTransport).
echo "Starting moqdateserver (qmux publisher)..."
"$DATESERVER" \
  --relay_url="https://localhost:$RELAY_PORT/moq-relay" \
  --ns="$NAMESPACE" --qmux --quic=false --port="$DATESERVER_PORT" \
  --versions="$MOQT_CLIENT_VERSION" --insecure \
  >"$DATESERVER_LOG" 2>&1 &
PIDS+=($!)
wait_sessions "$ADMIN_PORT" 1 "publisher"

# ── Subscriber: moqtextclient subscribes from the relay over qmux ───────────────
# Poll the output and stop as soon as the first object (or an error) appears,
# rather than waiting the full timeout — the date track emits one object/sec.
echo "Starting moqtextclient (qmux subscriber)..."
"$TEXTCLIENT" \
  --connect_url="https://localhost:$RELAY_PORT/moq-relay" \
  --track_namespace="$NAMESPACE" --track_name="date" --qmux \
  --versions="$MOQT_CLIENT_VERSION" --insecure \
  >"$CLIENT_OUT" 2>&1 &
TCPID=$!
PIDS+=($TCPID)
deadline=$(( $(date +%s) + TIMEOUT ))
while (( $(date +%s) < deadline )); do
  grep -qE "^[0-9]|SubscribeError" "$CLIENT_OUT" 2>/dev/null && break
  kill -0 "$TCPID" 2>/dev/null || break
  sleep 0.1
done
kill "$TCPID" 2>/dev/null || true

# ── Verify ──────────────────────────────────────────────────────────────────────
if grep -q "SubscribeError" "$CLIENT_OUT" 2>/dev/null; then
  echo "FAIL [qmux relay]: SubscribeError" >&2
  cat "$CLIENT_OUT" >&2
  echo "--- dateserver log ---" >&2; cat "$DATESERVER_LOG" >&2 || true
  exit 1
elif grep -qE "^[0-9]" "$CLIENT_OUT" 2>/dev/null; then
  echo "PASS [qmux relay]: received '$(grep -E "^[0-9]" "$CLIENT_OUT" | head -1)'"
else
  echo "FAIL [qmux relay]: no data received over qmux" >&2
  cat "$CLIENT_OUT" >&2
  echo "--- dateserver log ---" >&2; cat "$DATESERVER_LOG" >&2 || true
  exit 1
fi

# ── Subscriber on the listener no service is bound to ───────────────────────────
echo "Starting moqtextclient on the isolated qmux listener..."
"$TEXTCLIENT" \
  --connect_url="https://localhost:$ISOLATED_PORT/moq-relay" \
  --track_namespace="$NAMESPACE" --track_name="date" --qmux \
  --versions="$MOQT_CLIENT_VERSION" --insecure \
  >"$ISOLATED_OUT" 2>&1 &
TCPID=$!
PIDS+=($TCPID)
deadline=$(( $(date +%s) + TIMEOUT ))
while (( $(date +%s) < deadline )); do
  grep -q "No service matched on listener 'isolated'" "$RELAY_LOG" 2>/dev/null && break
  kill -0 "$TCPID" 2>/dev/null || break
  sleep 0.1
done
# Wait for the rejected client's session to end. moqtextclient logs "exit run"
# once its run() returns; the process itself can then linger on a pending
# timer, so its exit is not the signal.
deadline=$(( $(date +%s) + TIMEOUT ))
until grep -q "exit run" "$ISOLATED_OUT" 2>/dev/null; do
  kill -0 "$TCPID" 2>/dev/null || break
  (( $(date +%s) >= deadline )) && break
  sleep 0.1
done
ISOLATED_EXITED=0
grep -q "exit run" "$ISOLATED_OUT" 2>/dev/null && ISOLATED_EXITED=1
kill "$TCPID" 2>/dev/null || true

if grep -qE "^[0-9]" "$ISOLATED_OUT" 2>/dev/null; then
  echo "FAIL [qmux isolated]: received data on a listener with no service" >&2
  cat "$ISOLATED_OUT" >&2
  exit 1
elif ! grep -q "No service matched on listener 'isolated'" "$RELAY_LOG"; then
  echo "FAIL [qmux isolated]: relay did not reject the session" >&2
  cat "$ISOLATED_OUT" >&2
  exit 1
elif (( ! ISOLATED_EXITED )); then
  echo "FAIL [qmux isolated]: client session still running after the rejection" >&2
  cat "$ISOLATED_OUT" >&2
  exit 1
else
  echo "PASS [qmux isolated]: rejected at setup"
fi
