#!/usr/bin/env bash
# test_moqx_run.sh — the mvfstr stack's bench knobs in scripts/moqx-run.sh.
#
# The perf harness picks the mvfstr release hold, work budget, build horizon and transmit slots
# per cell from the environment, which moqx-run.sh renders into scripts/perf/config.bench.yaml,
# so no cell edits a tracked file. Each case renders the template with --dry-run (nothing is
# served) and reads listener_defaults.mvfstr back from the rendered file:
# - with none of the four variables set, the block carries the resolver's defaults (MvfstrConfig
#   in src/config/Config.h: release hold 0 = off, work budget 250 us, build horizon 2000 us, 2048
#   transmit slots), so the rendered config resolves as it did before the knobs, and
#   `moqx validate-config` accepts it (in a build without the mvfstr stack, it refuses it with
#   exit 1 and the server factory's message instead);
# - each variable reaches its own key, at the edges of the resolver's range too, and the file
#   still validates; a whole number written with leading zeros renders in plain decimal;
# - a value that is not a whole number in the resolver's range makes moqx-run.sh exit 2 with a
#   message naming the variable;
# - without --bind or MOQX_BIND_ADDR, the mvfstr listener and the admin server bind 127.0.0.1, the
#   default of every stack; an address given in MOQX_BIND_ADDR is rendered instead;
# - the mvfstr variables are checked only when mvfstr is the stack: an invalid MOQX_MVFSTR_* value
#   left in the environment does not stop an mvfst, picoquic or proxygen_qmux run, whose rendered
#   config still validates, and it still stops an mvfstr run with exit 2.
#
# Usage: bash test/test_moqx_run.sh [path/to/moqx [WITH_MVFSTR]]
#   WITH_MVFSTR: 1 (the default) when moqx was built with -DMOQX_WITH_MVFSTR=ON, 0 otherwise.

set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
BINARY="${1:-$REPO/build/default/moqx}"
WITH_MVFSTR="${2:-1}"
if [[ ! -x "$BINARY" ]]; then
  echo "ERROR: not found or not executable: $BINARY" >&2
  exit 1
fi
if [[ "$WITH_MVFSTR" != 0 && "$WITH_MVFSTR" != 1 ]]; then
  echo "ERROR: WITH_MVFSTR must be 0 or 1, got '$WITH_MVFSTR'" >&2
  exit 1
fi
# moqx-run.sh renders the template with envsubst (gettext), so without it no case can run: skip
# (77, the test's SKIP_RETURN_CODE in test/CMakeLists.txt).
if ! command -v envsubst >/dev/null 2>&1; then
  echo "SKIP: envsubst (gettext) is not on PATH, and moqx-run.sh renders the template with it" >&2
  exit 77
fi

# moqx-run.sh reads MOQX_* and DOMAIN from the environment; start from none of them.
while read -r var; do
  unset "$var"
done < <(compgen -e | grep -E '^(MOQX_|DOMAIN$)' || true)

TMPDIR_SCRIPT="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_SCRIPT"' EXIT
OUT="$TMPDIR_SCRIPT/out"
CFG="$TMPDIR_SCRIPT/relay.yaml"

failures=0
fail() {
  echo "FAIL: $1" >&2
  if [[ -s "$OUT" ]]; then
    sed 's/^/  | /' "$OUT" >&2
  fi
  failures=$((failures + 1))
}

# render [VAR=VALUE...]: moqx-run.sh --dry-run for an mvfstr listener with the test certificate
# and the given variables set. Its output goes to $OUT and the rendered config to $CFG; returns
# the script's exit status.
render() {
  render_stack mvfstr "$@"
}

# render_stack STACK [VAR=VALUE...]: render, for a listener of the given stack.
render_stack() {
  local stack=$1
  shift
  rm -f "$CFG"
  env "$@" MOQX_RESOLVED_CONFIG="$CFG" bash "$REPO/scripts/moqx-run.sh" --env /dev/null \
    --bin "$BINARY" --quic-stack "$stack" --cert "$REPO/test/test_cert.pem" \
    --key "$REPO/test/test_key.pem" -n >"$OUT" 2>&1
}

# mvfstr_key KEY: KEY's value in the rendered file's listener_defaults.mvfstr block, without
# quotes or a trailing comment; empty when the block has no such key.
mvfstr_key() {
  [[ -f "$CFG" ]] || return 0
  awk -v key="$1" '
    /^listener_defaults:/ { defaults = 1; next }
    defaults && /^[^ #]/ { defaults = 0 }
    defaults && /^  mvfstr:/ { block = 1; next }
    block && /^  [^ ]/ { block = 0 }
    block && $1 == key ":" {
      value = $0
      sub(/^[^:]*: */, "", value)
      sub(/ *#.*$/, "", value)
      gsub(/"/, "", value)
      print value
      exit
    }
  ' "$CFG"
}

# expect_key LABEL KEY WANT
expect_key() {
  local got
  got="$(mvfstr_key "$2")"
  if [[ "$got" == "$3" ]]; then
    echo "PASS: $1: listener_defaults.mvfstr.$2 is $3"
  else
    fail "$1: listener_defaults.mvfstr.$2 is '${got}', want '$3'"
  fi
}

# rendered_address SECTION: the address the rendered file binds for SECTION, the relay listener's
# UDP socket (listener) or the admin server (admin), without quotes; empty when there is none.
rendered_address() {
  [[ -f "$CFG" ]] || return 0
  awk -v want="$1" '
    /^listeners:/ { section = "listener"; next }
    /^admin:/ { section = "admin"; next }
    /^[^ #]/ { section = "" }
    section == want && $1 == "address:" {
      value = $2
      gsub(/"/, "", value)
      print value
      exit
    }
  ' "$CFG"
}

# expect_address LABEL SECTION WANT
expect_address() {
  local got
  got="$(rendered_address "$2")"
  if [[ "$got" == "$3" ]]; then
    echo "PASS: $1: the $2 binds $3"
  else
    fail "$1: the $2 binds '${got}', want '$3'"
  fi
}

REFUSAL="quic_stack mvfstr: this moqx does not include the mvfstr server"

# expect_valid LABEL: moqx validate-config accepts the rendered file; a build without the mvfstr
# stack refuses it with exit 1 and the server factory's message.
expect_valid() {
  local rc=0
  "$BINARY" validate-config --config="$CFG" >"$OUT" 2>&1 || rc=$?
  if [[ "$WITH_MVFSTR" == 1 ]]; then
    if ((rc == 0)); then
      echo "PASS: $1: the rendered config validates"
    else
      fail "$1: moqx validate-config rejects the rendered config"
    fi
  elif ((rc == 1)) && grep -qE "^Error: listener '[^']+': ${REFUSAL}\$" "$OUT"; then
    echo "PASS: $1: a moqx built without mvfstr refuses the rendered config"
  else
    fail "$1: moqx validate-config exited $rc, want 1 and the message of a moqx built without mvfstr"
  fi
}

VARS=(MOQX_MVFSTR_RELEASE_HOLD_US MOQX_MVFSTR_WORK_BUDGET_US MOQX_MVFSTR_BUILD_HORIZON_US
  MOQX_MVFSTR_TX_SLOTS)
declare -A KEY=(
  [MOQX_MVFSTR_RELEASE_HOLD_US]=release_hold_us
  [MOQX_MVFSTR_WORK_BUDGET_US]=work_budget_us
  [MOQX_MVFSTR_BUILD_HORIZON_US]=build_horizon_us
  [MOQX_MVFSTR_TX_SLOTS]=tx_slots
)
# The resolver's defaults (MvfstrConfig, src/config/Config.h).
declare -A DEFAULT=(
  [MOQX_MVFSTR_RELEASE_HOLD_US]=0
  [MOQX_MVFSTR_WORK_BUDGET_US]=250
  [MOQX_MVFSTR_BUILD_HORIZON_US]=2000
  [MOQX_MVFSTR_TX_SLOTS]=2048
)
# The resolver's range edges (validateMvfstrConfig in src/config/ConfigResolver.cpp; the parsed
# fields are uint32): release hold [0, 1000000], work budget [0, 1000000] (0 = no limit), build
# horizon [1, 1000000] (the longest horizon the mvfstr stack accepts) and transmit slots
# [1, 2^32 - 1].
declare -A EDGES=(
  [MOQX_MVFSTR_RELEASE_HOLD_US]="0 1000000"
  [MOQX_MVFSTR_WORK_BUDGET_US]="0 1000000"
  [MOQX_MVFSTR_BUILD_HORIZON_US]="1 1000000"
  [MOQX_MVFSTR_TX_SLOTS]="1 4294967295"
)
declare -A OUT_OF_RANGE=(
  [MOQX_MVFSTR_RELEASE_HOLD_US]="1000001 4294967296"
  [MOQX_MVFSTR_WORK_BUDGET_US]="1000001 4294967295 4294967296"
  [MOQX_MVFSTR_BUILD_HORIZON_US]="0 1000001 4294967295 4294967296"
  [MOQX_MVFSTR_TX_SLOTS]="0 4294967296"
)
# Not whole numbers; the last one is a whole number past every range, and past bash's 64-bit
# integers.
NOT_NUMBERS=(abc 25us 1.5 -1 +5 1e3 0x10 99999999999999999999)

# 1. No knob set: the defaults, and a valid config.
if render; then
  for var in "${VARS[@]}"; do
    expect_key "no knob set" "${KEY[$var]}" "${DEFAULT[$var]}"
  done
  expect_valid "no knob set"
else
  fail "no knob set: moqx-run.sh exited $?"
fi

# 2. All four set to different values: each reaches its own key.
SET=(MOQX_MVFSTR_RELEASE_HOLD_US=75 MOQX_MVFSTR_WORK_BUDGET_US=1000
  MOQX_MVFSTR_BUILD_HORIZON_US=5000 MOQX_MVFSTR_TX_SLOTS=512)
if render "${SET[@]}"; then
  for assignment in "${SET[@]}"; do
    var="${assignment%%=*}"
    expect_key "all four set" "${KEY[$var]}" "${assignment#*=}"
  done
  expect_valid "all four set"
else
  fail "all four set (${SET[*]}): moqx-run.sh exited $?"
fi

# 3. Each variable alone at the edges of the resolver's range: accepted, rendered and valid.
for var in "${VARS[@]}"; do
  read -r -a edges <<<"${EDGES[$var]}"
  for value in "${edges[@]}"; do
    if render "$var=$value"; then
      expect_key "$var=$value" "${KEY[$var]}" "$value"
      expect_valid "$var=$value"
    else
      fail "$var=$value is in the resolver's range, but moqx-run.sh exited $?"
    fi
  done
done

# 3b. A whole number written with leading zeros is that number, rendered in plain decimal (never
# read as octal, as bash arithmetic and some YAML readers would read it).
for case in MOQX_MVFSTR_TX_SLOTS=0512:512 MOQX_MVFSTR_WORK_BUDGET_US=0080:80 \
  MOQX_MVFSTR_RELEASE_HOLD_US=00:0 MOQX_MVFSTR_BUILD_HORIZON_US=09:9; do
  assignment="${case%:*}"
  var="${assignment%%=*}"
  if render "$assignment"; then
    expect_key "$assignment" "${KEY[$var]}" "${case##*:}"
    expect_valid "$assignment"
  else
    fail "$assignment is a whole number in the resolver's range, but moqx-run.sh exited $?"
  fi
done

# 4. Each variable alone outside the range or not a number: exit 2, naming the variable.
for var in "${VARS[@]}"; do
  read -r -a bad <<<"${OUT_OF_RANGE[$var]}"
  for value in "${bad[@]}" "${NOT_NUMBERS[@]}"; do
    rc=0
    render "$var=$value" || rc=$?
    if [[ "$rc" -ne 2 ]]; then
      fail "$var=$value: moqx-run.sh exited $rc, want 2"
    elif ! grep -q "$var" "$OUT"; then
      fail "$var=$value: exit 2, but the message does not name $var"
    else
      echo "PASS: $var=$value is rejected (exit 2)"
    fi
  done
done

# 5. The bind address: 127.0.0.1 without --bind or MOQX_BIND_ADDR, for the listener and the admin
# server alike; MOQX_BIND_ADDR replaces it in both.
if render; then
  expect_address "no --bind or MOQX_BIND_ADDR" listener 127.0.0.1
  expect_address "no --bind or MOQX_BIND_ADDR" admin 127.0.0.1
else
  fail "no --bind or MOQX_BIND_ADDR: moqx-run.sh exited $?"
fi
for addr in :: 0.0.0.0; do
  if render "MOQX_BIND_ADDR=$addr"; then
    expect_address "MOQX_BIND_ADDR=$addr" listener "$addr"
    expect_address "MOQX_BIND_ADDR=$addr" admin "$addr"
  else
    fail "MOQX_BIND_ADDR=$addr: moqx-run.sh exited $?"
  fi
done

# 6. The mvfstr variables apply to mvfstr listeners only. An invalid value of each one, as an
# environment left over from an mvfstr run would carry, does not stop a run of another stack: the
# script renders and the rendered config validates (with an mvfst, picoquic or proxygen_qmux
# listener, in a build with or without the mvfstr stack). An mvfstr run still exits 2 on it, naming
# the variable.
INVALID=(MOQX_MVFSTR_TXTIME=sometimes MOQX_MVFSTR_STEERING=random
  MOQX_MVFSTR_RELEASE_HOLD_US=1000001 MOQX_MVFSTR_WORK_BUDGET_US=abc
  MOQX_MVFSTR_BUILD_HORIZON_US=0 MOQX_MVFSTR_TX_SLOTS=0)
for assignment in "${INVALID[@]}"; do
  var="${assignment%%=*}"
  for stack in mvfst picoquic proxygen_qmux; do
    rc=0
    render_stack "$stack" "$assignment" || rc=$?
    if ((rc != 0)); then
      fail "$assignment with --quic-stack $stack: moqx-run.sh exited $rc, want 0"
      continue
    fi
    rc=0
    "$BINARY" validate-config --config="$CFG" >"$OUT" 2>&1 || rc=$?
    if ((rc == 0)); then
      echo "PASS: $assignment does not stop a $stack run, and its config validates"
    else
      fail "$assignment with --quic-stack $stack: moqx validate-config exited $rc on the rendered config"
    fi
  done
  rc=0
  render "$assignment" || rc=$?
  if [[ "$rc" -ne 2 ]]; then
    fail "$assignment with --quic-stack mvfstr: moqx-run.sh exited $rc, want 2"
  elif ! grep -q "$var" "$OUT"; then
    fail "$assignment with --quic-stack mvfstr: exit 2, but the message does not name $var"
  else
    echo "PASS: $assignment still stops an mvfstr run (exit 2)"
  fi
done

if ((failures > 0)); then
  echo "$failures failure(s)" >&2
fi
exit $((failures > 0))
