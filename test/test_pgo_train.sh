#!/usr/bin/env bash
# test_pgo_train.sh — the scenarios scripts/pgo/train.sh trains for a relay build.
#
# train.sh reads the relay's CMakeCache.txt: a build with the mvfstr stack (MOQX_WITH_MVFSTR=ON,
# YES or another value CMake's if() reads as true) also trains mvfstr-quic, on bbr3 as the perf
# harness runs mvfstr, and merges its profile with the llvm-profdata of the build's rustc (RUSTC in
# the cache, asked in the crate's directory, not the rustc on PATH); a build without it trains
# mvfst and picoquic only. Each case points
# train.sh --dry-run at a stand-in build directory (an executable named moqx beside the
# CMakeCache.txt of a MOQX_PGO=generate build) and reads the lines it prints. A dry run starts
# nothing and leaves the profile directory as it was.
#
# train.sh --merge-only runs only the last step for the mvfstr stack: llvm-profdata merges the raw
# profiles, and every hot crate needs a function with a non-zero block count in `llvm-profdata
# show --all-functions --counts`. The stand-in llvm-profdata "merges" into the listing a case gives
# it and shows that listing, so the cases cover counts in every crate (with the stack set ON and set
# YES), a crate with only zero counts, a failed merge, and a build without the stack.
#
# Usage: bash test/test_pgo_train.sh

set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
OUT="$TMP/out"
CRATE="$REPO/rust/moqx-mvfstr"

# A rustc on PATH that the dry run must not ask.
mkdir -p "$TMP/path"
printf '#!/bin/sh\necho /nonexistent\n' >"$TMP/path/rustc"
chmod +x "$TMP/path/rustc"
export PATH="$TMP/path:$PATH"
unset LLVM_PROFDATA

failures=0
fail() {
  echo "FAIL: $1" >&2
  if [[ -s "$OUT" ]]; then
    sed 's/^/  | /' "$OUT" >&2
  fi
  failures=$((failures + 1))
}

# stand_in_build DIR WITH_MVFSTR: a build directory that train.sh takes for a generate build, with
# a counter file of each language in its profile directory, and as its RUSTC a rustc whose sysroot
# has llvm-profdata and which notes the directory it ran in. That llvm-profdata runs
# `merge -o OUT RAW...` by noting the RAW files in DIR/merged and copying DIR/listing.txt to OUT,
# or by failing when DIR/merge-fails exists, and `show ... FILE` by printing FILE.
stand_in_build() {
  local profdata="$1/sysroot/lib/rustlib/test-triple/bin/llvm-profdata"
  mkdir -p "$1/profile/rust" "$(dirname "$profdata")"
  printf '#!/bin/sh\nexit 0\n' >"$1/moqx"
  cat >"$profdata" <<EOF
#!/bin/sh
case "\$1" in
  merge)
    [ -e "$1/merge-fails" ] && exit 1
    out="\$3"; shift 3; echo "\$@" >"$1/merged"; cp "$1/listing.txt" "\$out" ;;
  show)
    for f; do :; done; cat "\$f" ;;
esac
EOF
  printf '#!/bin/sh\npwd >"%s/rustc-ran-in"\necho "%s/sysroot"\n' "$1" "$1" >"$1/rustc"
  chmod +x "$1/moqx" "$1/rustc" "$profdata"
  printf 'MOQX_PGO:STRING=generate\nMOQX_PGO_DIR:PATH=%s\nMOQX_WITH_MVFSTR:BOOL=%s\n' \
    "$1/profile" "$2" >"$1/CMakeCache.txt"
  printf 'RUSTC:FILEPATH=%s\n' "$1/rustc" >>"$1/CMakeCache.txt"
  : >"$1/profile/kept.gcda"
  : >"$1/profile/rust/kept.profraw"
}

# listing PROTO_COUNTS: llvm-profdata show output for an IR profile of Rust code, with one
# function of each hot crate; mvfstr_proto's function has the block counts PROTO_COUNTS.
listing() {
  cat <<EOF
Counters:
  moqx_mvfstr.ebb7a71f4763fc4a-cgu.0;_RNvNtCskeIwAKaAt8A_11moqx_mvfstr6worker4pump:
    Hash: 0x03fd5b90abbf5d50
    Counters: 3
    Block counts: [12, 0, 4]
  _RNvMNtCs4hQy7QpXGfZ_13mvfstr_driver4connNtB2_4Conn11handle_recv:
    Hash: 0x0a4d0ad3efffffff
    Counters: 1
    Block counts: [9]
  _RNvNtCs2kdV2CcPmLm_12mvfstr_proto5frame6decode:
    Hash: 0x0f9bab1873654d4e
    Counters: 2
    Block counts: [$1]
Instrumentation level: IR  entry_first = 0  instrument_loop_entries = 0
Functions shown: 3
Total functions: 3
EOF
}

for with_mvfstr in OFF ON YES; do
  dir="$TMP/build-$with_mvfstr"
  stand_in_build "$dir" "$with_mvfstr"
  rc=0
  bash "$REPO/scripts/pgo/train.sh" --relay "$dir/moqx" --work-dir "$TMP/work-$with_mvfstr" \
    --dry-run >"$OUT" 2>&1 || rc=$?
  if ((rc != 0)); then
    fail "MOQX_WITH_MVFSTR=$with_mvfstr: train.sh --dry-run exited $rc, want 0"
    continue
  fi
  got="$(sed -n 's/^\[pgo-train\] scenario \([^:]*\):.*/\1/p' "$OUT" | tr '\n' ' ')"
  want="mvfst-quic mvfst-wt picoquic-quic picoquic-wt "
  [[ "$with_mvfstr" != OFF ]] && want+="mvfstr-quic "
  if [[ "$got" == "$want" ]]; then
    echo "PASS: MOQX_WITH_MVFSTR=$with_mvfstr trains: $want"
  else
    fail "MOQX_WITH_MVFSTR=$with_mvfstr: scenarios '$got', want '$want'"
  fi
  profdata="$(sed -n 's/^\[pgo-train\] llvm-profdata: //p' "$OUT")"
  if [[ "$with_mvfstr" != OFF ]]; then
    if grep -qE '^\[pgo-train\] scenario mvfstr-quic: mvfstr/quic .*cc=bbr3( |$)' "$OUT"; then
      echo "PASS: mvfstr-quic runs the mvfstr stack over raw QUIC on bbr3"
    else
      fail "mvfstr-quic is not an mvfstr/quic scenario on bbr3"
    fi
    want="$dir/sysroot/lib/rustlib/test-triple/bin/llvm-profdata"
    ran_in="$(cat "$dir/rustc-ran-in" 2>/dev/null || true)"
    if [[ "$profdata" == "$want" && "$ran_in" == "$CRATE" ]]; then
      echo "PASS: llvm-profdata comes from the sysroot of the build's rustc, asked in the crate"
    else
      fail "llvm-profdata '$profdata' (rustc ran in '$ran_in'), want '$want' (rustc in '$CRATE')"
    fi
  elif [[ -n "$profdata" ]]; then
    fail "a build without the mvfstr stack looked for llvm-profdata ($profdata)"
  fi
  if [[ -e "$dir/profile/kept.gcda" && -e "$dir/profile/rust/kept.profraw" ]]; then
    echo "PASS: MOQX_WITH_MVFSTR=$with_mvfstr: the dry run left the profile directory alone"
  else
    fail "MOQX_WITH_MVFSTR=$with_mvfstr: the dry run removed counter files from the profile directory"
  fi
done

# value_case VALUE WANT: whether train.sh --dry-run finds the mvfstr stack (WANT on or off) in a
# build whose cache holds MOQX_WITH_MVFSTR=VALUE. It reads the value as if(MOQX_WITH_MVFSTR) does:
# only CMake's false constants leave the stack out (the empty value, and 0, N, NO, OFF, FALSE and
# IGNORE in any case; NOTFOUND and a -NOTFOUND suffix in capitals only), so 0.0, which is not one
# of them, turns it on.
value_case() {
  local dir="$TMP/value-$1" rc=0 got=off
  stand_in_build "$dir" "$1"
  bash "$REPO/scripts/pgo/train.sh" --relay "$dir/moqx" --dry-run >"$OUT" 2>&1 || rc=$?
  if grep -q '^\[pgo-train\] scenario mvfstr-quic:' "$OUT"; then got=on; fi
  if ((rc == 0)) && [[ "$got" == "$2" ]]; then
    echo "PASS: MOQX_WITH_MVFSTR=$1: the mvfstr stack is $2"
  else
    fail "MOQX_WITH_MVFSTR=$1: train.sh --dry-run exited $rc with the mvfstr stack $got, want $2"
  fi
}

for value in yes y True 2 0.0 notfound; do value_case "$value" on; done
for value in no N false 0 IGNORE NOTFOUND x-NOTFOUND; do value_case "$value" off; done

# merge_case NAME WITH_MVFSTR PROTO_COUNTS MERGE_FAILS WANT_RC WANT_LINE: train.sh --merge-only on
# a stand-in build with two raw profiles; passes when it exits WANT_RC and prints a line matching
# the regex WANT_LINE, and on success has merged both raw profiles into mvfstr.profdata.
merge_case() {
  local dir="$TMP/merge-$1" rc=0 raw
  stand_in_build "$dir" "$2"
  raw="$dir/profile/rust/kept.profraw $dir/profile/rust/second.profraw"
  : >"$dir/profile/rust/second.profraw"
  listing "$3" >"$dir/listing.txt"
  if [[ "$4" == yes ]]; then : >"$dir/merge-fails"; fi
  bash "$REPO/scripts/pgo/train.sh" --relay "$dir/moqx" --work-dir "$TMP/work-merge-$1" \
    --merge-only >"$OUT" 2>&1 || rc=$?
  if ((rc != $5)); then
    fail "merge-only $1: train.sh exited $rc, want $5"
  elif ! grep -qE "$6" "$OUT"; then
    fail "merge-only $1: no line matches '$6'"
  elif ((rc == 0)) && [[ ! -s "$dir/profile/rust/mvfstr.profdata" ]]; then
    fail "merge-only $1: $dir/profile/rust/mvfstr.profdata was not written"
  elif ((rc == 0)) && [[ "$(cat "$dir/merged")" != "$raw" ]]; then
    fail "merge-only $1: merged '$(cat "$dir/merged")', want '$raw'"
  else
    echo "PASS: merge-only $1"
  fi
}

merged='^\[pgo-train\] rust profile: 2 \.profraw files merged into .*/mvfstr\.profdata, counters in moqx_mvfstr mvfstr_driver mvfstr_proto$'
merge_case counts ON "0, 7" no 0 "$merged"
merge_case counts-yes YES "0, 7" no 0 "$merged"
merge_case all-zero ON "0, 0" no 1 'no non-zero counters for mvfstr_proto in '
merge_case merge-fails ON "0, 7" yes 1 'llvm-profdata merge failed'
merge_case no-stack OFF "0, 7" no 1 'built without the mvfstr stack'

if ((failures > 0)); then
  echo "$failures failure(s)" >&2
fi
exit $((failures > 0))
