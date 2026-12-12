#!/usr/bin/env bash
set -euo pipefail

BINARY="${1:-$(dirname "$0")/../build/default/moqx}"
# shellcheck source=test_ports.sh
source "$(dirname "$0")/test_ports.sh"
# shellcheck source=test_quic_stack.sh
source "$(dirname "$0")/test_quic_stack.sh"
# shellcheck source=test_relay_lifecycle.sh
source "$(dirname "$0")/test_relay_lifecycle.sh"
LISTEN_PORT=$TEST_ADMIN_INFO_LISTEN
ADMIN_PORT=$TEST_ADMIN_INFO_ADMIN
ADMIN_URL="http://localhost:${ADMIN_PORT}/info"

if [[ ! -x "$BINARY" ]]; then
  echo "ERROR: binary not found or not executable: $BINARY" >&2
  exit 1
fi

TMPDIR=$(mktemp -d)
MOQX_PID=""
cleanup() {
  local relay_failed=0
  if [[ -n "$MOQX_PID" ]]; then
    kill "$MOQX_PID" 2>/dev/null || true
    reap_relays "$MOQX_PID" || relay_failed=1
  fi
  rm -rf "$TMPDIR"
  (( relay_failed == 0 )) || exit 1
}
trap cleanup EXIT

"$(dirname "$0")/make_test_config.sh" "$LISTEN_PORT" "$ADMIN_PORT" --tmpdir "$TMPDIR" > "$TMPDIR/config.yaml"

# Start moqx with the generated config in the background.
moq_exec_relay_logged "$TMPDIR/moqx.log" "$BINARY" --config="$TMPDIR/config.yaml" &
MOQX_PID=$!

# Wait for the admin server to become ready (up to 5 s).
for i in $(seq 1 50); do
  if curl -sf "$ADMIN_URL" >/dev/null 2>&1; then
    break
  fi
  sleep 0.1
  if [[ $i -eq 50 ]]; then
    echo "ERROR: admin server did not become ready in time" >&2
    exit 1
  fi
done

# Fetch the /info response.
RESPONSE=$(curl -sf "$ADMIN_URL")
echo "Response: $RESPONSE"

# Validate expected fields. Use here-strings instead of `echo | grep -q` to
# avoid SIGPIPE flake when grep -q exits before echo finishes writing.
if ! grep -q '"service":"moqx"' <<<"$RESPONSE"; then
  echo "FAIL: missing \"service\":\"moqx\" in response" >&2
  exit 1
fi

if ! grep -q '"version":' <<<"$RESPONSE"; then
  echo "FAIL: missing \"version\" field in response" >&2
  exit 1
fi

if ! grep -qE '"start_time":[0-9]{10}' <<<"$RESPONSE"; then
  echo "FAIL: missing/implausible \"start_time\" field in response" >&2
  exit 1
fi

if ! grep -qE '"uptime_seconds":[0-9]+' <<<"$RESPONSE"; then
  echo "FAIL: missing \"uptime_seconds\" field in response" >&2
  exit 1
fi

# The relay writes the request's log line once the request completes, which can follow the response.
for i in $(seq 1 20); do
  if grep -qE 'admin GET /info status=200 peer=\S+ ms=[0-9]+ bytes_in=0 bytes_out=[1-9]' "$TMPDIR/moqx.log"; then
    break
  fi
  sleep 0.1
  if [[ $i -eq 20 ]]; then
    echo "FAIL: missing admin request log line for /info" >&2
    exit 1
  fi
done

moq_expect_mvfstr_listener "$TMPDIR/moqx.log"

echo "PASS"
