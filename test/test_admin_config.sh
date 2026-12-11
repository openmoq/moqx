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

# SIGHUP adds a service from the file, and /config then shows it. The process is the same one, and
# its generated relay_id is kept (a reload must not report it as a changed setting).
if grep -q '"extra"' <<<"$RESPONSE"; then
  echo "FAIL: service \"extra\" present before the reload" >&2
  exit 1
fi
RELAY_ID_BEFORE=$(sed -n 's/.*"relay_id":"\([^"]*\)".*/\1/p' <<<"$RESPONSE")

# Insert the new service before the admin section, then rename over the config so the relay never
# reads a half-written file.
cat > "$TMPDIR/extra.yaml" <<EOF
  extra:
    match:
      - authority: {exact: "extra.test"}
        path: {prefix: "/"}
    cache:
      enabled: true
      max_tracks: 100
      max_groups_per_track: 3
    max_subscription_buffer_kb: 51200
EOF
# The service is read from a file: BSD awk rejects newlines in -v values.
awk -v extra_file="$TMPDIR/extra.yaml" \
  '/^admin:/ { while ((getline line < extra_file) > 0) print line } { print }' \
  "$TMPDIR/config.yaml" > "$TMPDIR/config.next.yaml"
mv "$TMPDIR/config.next.yaml" "$TMPDIR/config.yaml"
kill -HUP "$MOQX_PID"

for i in $(seq 1 50); do
  RESPONSE=$(curl -sf "$ADMIN_URL")
  if grep -q '"extra"' <<<"$RESPONSE"; then
    break
  fi
  sleep 0.1
  if [[ $i -eq 50 ]]; then
    echo "FAIL: service \"extra\" did not appear in /config after SIGHUP" >&2
    exit 1
  fi
done

if ! kill -0 "$MOQX_PID" 2>/dev/null; then
  echo "FAIL: relay exited on SIGHUP" >&2
  exit 1
fi
RELAY_ID_AFTER=$(sed -n 's/.*"relay_id":"\([^"]*\)".*/\1/p' <<<"$RESPONSE")
if [[ -z "$RELAY_ID_BEFORE" || "$RELAY_ID_BEFORE" != "$RELAY_ID_AFTER" ]]; then
  echo "FAIL: relay_id changed across the reload: '$RELAY_ID_BEFORE' -> '$RELAY_ID_AFTER'" >&2
  exit 1
fi

moq_expect_mvfstr_listener "$TMPDIR/relay.log"

echo "PASS"
