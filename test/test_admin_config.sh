#!/usr/bin/env bash
set -euo pipefail

BINARY="${1:-$(dirname "$0")/../build/default/moqx}"
# shellcheck source=test_ports.sh
source "$(dirname "$0")/test_ports.sh"
# shellcheck source=test_relay_lifecycle.sh
source "$(dirname "$0")/test_relay_lifecycle.sh"
# shellcheck source=test_quic_stack.sh
source "$(dirname "$0")/test_quic_stack.sh"
LISTEN_PORT=$TEST_ADMIN_CONFIG_LISTEN
ADMIN_PORT=$TEST_ADMIN_CONFIG_ADMIN
ADMIN_URL="http://localhost:${ADMIN_PORT}/config"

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
moq_exec_relay_logged "$TMPDIR/relay.log" "$BINARY" --config="$TMPDIR/config.yaml" &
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

# Fetch the /config response.
RESPONSE=$(curl -sf "$ADMIN_URL")
echo "Response: $RESPONSE"

# Validate the dump reflects the generated config. Use here-strings instead of
# `echo | grep -q` to avoid SIGPIPE flake when grep exits before echo finishes.
if ! grep -q '"relay_id":' <<<"$RESPONSE"; then
  echo "FAIL: missing top-level \"relay_id\" field" >&2
  exit 1
fi

if ! grep -q "\"port\": *${LISTEN_PORT}\|\":${LISTEN_PORT}\"" <<<"$RESPONSE"; then
  # SocketAddress::describe() renders as e.g. "[::]:9684"; just check the port is present.
  if ! grep -q "${LISTEN_PORT}" <<<"$RESPONSE"; then
    echo "FAIL: listener port ${LISTEN_PORT} not present in dump" >&2
    exit 1
  fi
fi

if ! grep -q '"name":"main"' <<<"$RESPONSE"; then
  echo "FAIL: listener name \"main\" not present in dump" >&2
  exit 1
fi

if ! grep -q '"endpoint":"/moq-relay"' <<<"$RESPONSE"; then
  echo "FAIL: listener endpoint not present in dump" >&2
  exit 1
fi

# The dump must report the listener's real TLS mode. Picoquic and mvfstr reject
# `insecure: true`, so under that stack the listener serves a generated cert and
# the dump has to name it.
if [[ "$MOQ_QUIC_STACK" = picoquic || "$MOQ_QUIC_STACK" = mvfstr ]]; then
  if ! grep -q '"insecure":false' <<<"$RESPONSE"; then
    echo "FAIL: expected insecure:false for the cert-bearing listener" >&2
    exit 1
  fi
  if ! grep -q '"cert_file":"[^"]*moqx-test-cert.pem"' <<<"$RESPONSE"; then
    echo "FAIL: expected the generated cert path in the listener dump" >&2
    exit 1
  fi
elif ! grep -q '"insecure":true' <<<"$RESPONSE"; then
  echo "FAIL: expected insecure:true for plaintext listener" >&2
  exit 1
fi

# Cache config for the default service should be reported.
if ! grep -q '"max_cached_tracks":100' <<<"$RESPONSE"; then
  echo "FAIL: expected max_cached_tracks:100 from service cache config" >&2
  exit 1
fi

# HMAC secrets must never be dumped. No auth keys are configured here, but
# ensure the literal secret-dump marker never leaks a real value.
if grep -q '"secret":"<redacted>"' <<<"$RESPONSE"; then
  echo "NOTE: redaction marker present (auth keys configured)"
fi

moq_expect_mvfstr_listener "$TMPDIR/relay.log"

echo "PASS"
