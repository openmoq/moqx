#!/usr/bin/env bash
# POST /config/reload against a real relay process: the status codes and JSON a script sees,
# POST together with SIGTERM, and a listener certificate rotated by SIGHUP.
set -euo pipefail

BINARY="${1:-$(dirname "$0")/../build/default/moqx}"
# shellcheck source=test_ports.sh
source "$(dirname "$0")/test_ports.sh"
# shellcheck source=test_relay_lifecycle.sh
source "$(dirname "$0")/test_relay_lifecycle.sh"
# shellcheck source=test_quic_stack.sh
source "$(dirname "$0")/test_quic_stack.sh"
LISTEN_PORT=$TEST_CONFIG_RELOAD_LISTEN
ADMIN_PORT=$TEST_CONFIG_RELOAD_ADMIN
QMUX_PORT=$TEST_CONFIG_RELOAD_QMUX
ADMIN_URL="http://localhost:${ADMIN_PORT}"
RELOAD_URL="${ADMIN_URL}/config/reload"

if [[ ! -x "$BINARY" ]]; then
  echo "ERROR: binary not found or not executable: $BINARY" >&2
  exit 1
fi

TMPDIR=$(mktemp -d)
MOQX_PID=""
BG_PIDS=()
cleanup() {
  local relay_failed=0
  local pid
  for pid in ${BG_PIDS[@]+"${BG_PIDS[@]}"}; do
    kill "$pid" 2>/dev/null || true
  done
  if [[ -n "$MOQX_PID" ]]; then
    kill "$MOQX_PID" 2>/dev/null || true
    reap_relays "$MOQX_PID" || relay_failed=1
  fi
  rm -rf "$TMPDIR"
  (( relay_failed == 0 )) || exit 1
}
trap cleanup EXIT

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# --- Config files ---------------------------------------------------------------------------

"$(dirname "$0")/make_test_config.sh" "$LISTEN_PORT" "$ADMIN_PORT" --tmpdir "$TMPDIR" > "$TMPDIR/base.yaml"

service_block() { # <name> <authority>
  cat <<EOF
  $1:
    match:
      - authority: {exact: "$2"}
        path: {prefix: "/"}
    cache:
      enabled: true
      max_tracks: 100
      max_groups_per_track: 3
    max_subscription_buffer_kb: 51200
EOF
}

# build_config <out> <top-level line or ""> [name:authority ...]
# The base config plus the named services, inserted before the admin section.
build_config() {
  local out=$1 top=$2 spec
  shift 2
  : > "$TMPDIR/blocks.yaml"
  for spec in "$@"; do
    service_block "${spec%%:*}" "${spec#*:}" >> "$TMPDIR/blocks.yaml"
  done
  {
    if [[ -n "$top" ]]; then
      printf '%s\n' "$top"
    fi
    # The blocks come from a file: BSD awk rejects newlines in -v values.
    awk -v f="$TMPDIR/blocks.yaml" \
      '/^admin:/ { while ((getline line < f) > 0) print line } { print }' "$TMPDIR/base.yaml"
  } > "$out"
}

build_config "$TMPDIR/with_extra.yaml" "" "extra:extra.test"
build_config "$TMPDIR/with_extra2.yaml" "" "extra:extra.test" "extra2:extra2.test"
build_config "$TMPDIR/threads.yaml" "threads: 3" "extra:extra.test"
printf 'not: [valid yaml\n' > "$TMPDIR/bad.yaml"

# The relay is started on a symlink, so the file it reads can be repointed atomically.
point_at() {
  ln -sfn "$1" "$TMPDIR/active.next"
  mv -f "$TMPDIR/active.next" "$TMPDIR/active.yaml"
}

# --- HTTP helpers ---------------------------------------------------------------------------

post_reload() {
  rm -f "$TMPDIR/body"
  HTTP_CODE=$(curl -s -o "$TMPDIR/body" -w '%{http_code}' --max-time 5 -X POST "$RELOAD_URL" || true)
  BODY=$(cat "$TMPDIR/body" 2>/dev/null || true)
  echo "POST /config/reload -> $HTTP_CODE $BODY"
}

expect_code() {
  [[ "$HTTP_CODE" == "$1" ]] || fail "$2: expected HTTP $1, got $HTTP_CODE: $BODY"
}

expect_body() {
  grep -qF -- "$1" <<<"$BODY" || fail "$2: body lacks $1: $BODY"
}

get_config() {
  curl -sf --max-time 5 "${ADMIN_URL}/config"
}

start_relay() { # [config file in $TMPDIR, default base.yaml]
  point_at "${1:-base.yaml}"
  "$BINARY" --config="$TMPDIR/active.yaml" > "$TMPDIR/relay.log" 2>&1 &
  MOQX_PID=$!
  local i
  # Reload becomes available just after the admin server does, so probe with the request itself.
  for i in $(seq 1 100); do
    post_reload > /dev/null
    if [[ "$HTTP_CODE" == 200 ]]; then
      return 0
    fi
    sleep 0.1
  done
  fail "relay did not become ready for reload: $HTTP_CODE $BODY"
}

# --- The cases ------------------------------------------------------------------------------

start_relay
moq_expect_mvfstr_listener "$TMPDIR/relay.log"

echo "== 1. nothing changed"
post_reload
expect_code 200 "unchanged file"
expect_body '"generation":1' "unchanged file"
expect_body '"applied":[]' "unchanged file"
expect_body '"ignored":[]' "unchanged file"
expect_body '"errors":[]' "unchanged file"
expect_body '"warnings":[]' "unchanged file"

echo "== 2. add a service"
if get_config | grep -q '"extra"'; then
  fail "service extra present before the reload"
fi
point_at with_extra.yaml
post_reload
expect_code 200 "add"
expect_body '"generation":2' "add"
expect_body '"applied":["extra"]' "add"
get_config | grep -q '"extra"' || fail "extra missing from /config after the reload"
kill -0 "$MOQX_PID" 2>/dev/null || fail "relay exited"

echo "== 3. an ignored change"
point_at threads.yaml
post_reload
expect_code 200 "ignored only"
expect_body '"generation":2' "ignored only"
expect_body '"applied":[]' "ignored only"
expect_body '"path":"threads"' "ignored only"

echo "== 4. a file that does not load"
CONFIG_BEFORE=$(get_config)
point_at bad.yaml
post_reload
expect_code 400 "load failure"
expect_body '"applied":[]' "load failure"
expect_body '"errors":[{"service":null' "load failure"
[[ "$(get_config)" == "$CONFIG_BEFORE" ]] || fail "/config changed after a failed load"
point_at with_extra.yaml

echo "== 5. wrong method"
CODE=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 "$RELOAD_URL" || true)
[[ "$CODE" == 404 ]] || fail "GET /config/reload: expected 404, got $CODE"

kill -TERM "$MOQX_PID"
reap_relays "$MOQX_PID" || fail "relay exited non-zero after SIGTERM"
MOQX_PID=""

echo "== 6. POST together with SIGTERM"
for n in 1 2 3; do
  start_relay
  curl -s -o /dev/null -w '%{http_code}' --max-time 10 -X POST "$RELOAD_URL" \
    > "$TMPDIR/race.code" 2>/dev/null &
  RACE=$!
  BG_PIDS+=("$RACE")
  kill -TERM "$MOQX_PID"
  wait "$RACE" || true
  CODE=$(cat "$TMPDIR/race.code")
  case "$CODE" in
    200 | 503 | 000) ;;
    *) fail "POST racing SIGTERM (round $n): unexpected status $CODE" ;;
  esac
  reap_relays "$MOQX_PID" || fail "relay exited non-zero (round $n)"
  MOQX_PID=""
done

echo "== 7. certificate rotation"
for name in a b; do
  openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj "/CN=localhost" -keyout "$TMPDIR/$name.key" -out "$TMPDIR/$name.pem" > /dev/null 2>&1 || fail "openssl could not generate certificate $name"
done

serve() { # <cert name> <key name>: the files the QMUX listener reads
  cp "$TMPDIR/$1.pem" "$TMPDIR/served.pem"
  cp "$TMPDIR/$2.key" "$TMPDIR/served.key"
}

fingerprint() { # PEM certificate on stdin
  openssl x509 -noout -fingerprint -sha256 | cut -d= -f2 | tr -d : | tr 'A-F' 'a-f'
}

served_fingerprint() {
  openssl s_client -connect "127.0.0.1:$QMUX_PORT" -servername localhost -alpn moqt-18 < /dev/null 2> /dev/null | fingerprint
}

applied_count() {
  grep -c "TLS certificate for listener qmux: applied" "$TMPDIR/relay.log" || true
}

cat > "$TMPDIR/qmux.yaml" <<EOF
  qmux:
    quic_stack: proxygen_qmux
    udp:
      socket:
        address: "127.0.0.1"
        port: $QMUX_PORT
    tls:
      insecure: false
      cert_file: "$TMPDIR/served.pem"
      key_file: "$TMPDIR/served.key"
    moqt_versions: [18]
EOF
awk -v f="$TMPDIR/qmux.yaml" '{ print } /^listeners:/ { while ((getline line < f) > 0) print line }' "$TMPDIR/base.yaml" > "$TMPDIR/certificates.yaml"

A=$(fingerprint < "$TMPDIR/a.pem")
B=$(fingerprint < "$TMPDIR/b.pem")
serve a a
start_relay certificates.yaml
[[ "$(served_fingerprint)" == "$A" ]] || fail "the QMUX listener does not serve certificate a"

serve b b
BEFORE=$(applied_count)
kill -HUP "$MOQX_PID"
for _ in $(seq 1 50); do
  if (( $(applied_count) > BEFORE )); then
    break
  fi
  sleep 0.1
done
[[ "$(served_fingerprint)" == "$B" ]] || fail "SIGHUP did not rotate the QMUX certificate"

serve a b
post_reload
expect_code 200 "mismatched key"
expect_body "{\"listener\":\"qmux\",\"status\":\"rejected\",\"fingerprint_sha256\":\"$B\"" "mismatched key"
[[ "$(served_fingerprint)" == "$B" ]] || fail "a rejected update changed the served certificate"

kill -TERM "$MOQX_PID"
reap_relays "$MOQX_PID" || fail "relay exited non-zero after the rotation"
MOQX_PID=""

echo "PASS"
