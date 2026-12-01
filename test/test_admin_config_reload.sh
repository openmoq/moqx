#!/usr/bin/env bash
# POST /config/reload against a real relay process: the status codes and JSON a script sees, and
# the behaviour that needs a real process (a reload held open, SIGTERM during a reload).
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
  # A reader blocked on the FIFO would hold the relay's shutdown until its watchdog. Opening and
  # closing the write end lets that read finish (with an empty file).
  if [[ -p "$TMPDIR/fifo" ]]; then
    exec 3<>"$TMPDIR/fifo"
    exec 3>&-
  fi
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
$(moq_service_path_yaml)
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

# The relay is started on a symlink, so the file it reads can be repointed atomically, including at
# a FIFO to hold a reload open.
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

relay_log_runs() {
  grep -c 'Config reload requested' "$TMPDIR/relay.log" || true
}

# Waits until the relay has started a reload run beyond the first `$1`.
wait_for_run_after() {
  local before=$1 i
  for i in $(seq 1 50); do
    if (( $(relay_log_runs) > before )); then
      return 0
    fi
    sleep 0.1
  done
  fail "the relay never started a reload run"
}

start_relay() {
  point_at base.yaml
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

# A FIFO makes the read block in open() on the reload thread, off the main EventBase, until
# something writes to it. That holds a reload open from a shell.
hold_reload_open() { # sets P1 to the pid of a background POST that is now blocked in the read
  mkfifo "$TMPDIR/fifo"
  point_at fifo
  local before
  before=$(relay_log_runs)
  curl -s -o "$TMPDIR/p1.body" -w '%{http_code}' --max-time 20 -X POST "$RELOAD_URL" \
    > "$TMPDIR/p1.code" 2>/dev/null &
  P1=$!
  BG_PIDS+=("$P1")
  wait_for_run_after "$before"
}

release_reload() { # <file the blocked read should see>
  cat "$1" > "$TMPDIR/fifo"
}

echo "== 6. a second reload while one is held open is busy"
hold_reload_open
post_reload
expect_code 409 "busy"
expect_body '"error":"reload in progress"' "busy"
# The admin server keeps answering while the reload waits.
curl -sf --max-time 5 "${ADMIN_URL}/info" > /dev/null || fail "/info stopped answering during a reload"
get_config > /dev/null || fail "/config stopped answering during a reload"
release_reload "$TMPDIR/with_extra2.yaml"
wait "$P1" || true
[[ "$(cat "$TMPDIR/p1.code")" == 200 ]] || fail "held reload: expected 200, got $(cat "$TMPDIR/p1.code")"
grep -qF '"applied":["extra2"]' "$TMPDIR/p1.body" || fail "held reload: $(cat "$TMPDIR/p1.body")"
rm -f "$TMPDIR/fifo"
point_at with_extra2.yaml

echo "== 7. SIGTERM while a reload is held open"
hold_reload_open
kill -TERM "$MOQX_PID"
sleep 0.5
post_reload
if [[ "$HTTP_CODE" != 503 && "$HTTP_CODE" != 000 ]]; then
  fail "POST during shutdown: expected 503 or a refused connection, got $HTTP_CODE: $BODY"
fi
# Release before the relay's shutdown watchdog fires.
release_reload "$TMPDIR/with_extra2.yaml"
wait "$P1" || true
[[ "$(cat "$TMPDIR/p1.code")" == 503 ]] || fail "held reload at shutdown: expected 503, got $(cat "$TMPDIR/p1.code")"
grep -qF '"error":"shutting down"' "$TMPDIR/p1.body" || fail "held reload at shutdown: $(cat "$TMPDIR/p1.body")"
rm -f "$TMPDIR/fifo"
reap_relays "$MOQX_PID" || fail "relay exited non-zero after SIGTERM during a reload"
MOQX_PID=""

echo "== 8. POST together with SIGTERM"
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

echo "PASS"
