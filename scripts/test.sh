#!/usr/bin/env bash
# test.sh — run the moqx test suite.
#
# Usage: test.sh [PROFILE] [--gtest_filter=PATTERN] [CTEST_ARGS...]
#   PROFILE: default | san | tsan, or any preset from CMakeUserPresets.json
#   test.sh                     # all tests (default profile)
#   test.sh san                 # all tests, sanitizer build
#   test.sh default --gtest_filter='MoqxCacheTest.*'   # only these unit test cases
#   test.sh default -R relay_chain                     # only these ctest entries
#
# ctest runs the unit tests in shards, so -R does not see their test cases.
# --gtest_filter and -R cannot be combined, and GTEST_FILTER is ignored.
#
# Env: MOQX_TEST_JOBS caps ctest parallelism (default: MOQX_BUILD_JOBS, else all
# cores). Lower it for sanitizer builds: instrumented binaries are slow enough
# that a full-parallel run starves the timing-sensitive integration tests.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

die() { echo "test.sh: $*" >&2; exit 1; }
. "$ROOT/scripts/lib/jobs.sh"

case "${1:-}" in
  -h|--help) awk 'NR>1 && /^#/ {sub(/^# ?/,""); print; next} NR>1 {exit}' "${BASH_SOURCE[0]}"; exit 0 ;;
esac

profile="default"
if (($#)) && [[ "$1" != -* ]]; then profile="$1"; shift; fi
gtest_filter="" tests_regex="" ctest_args=()
while (($#)); do
  case "$1" in
    --gtest_filter=*) gtest_filter="${1#*=}"; [[ -n "$gtest_filter" ]] || die "--gtest_filter needs a pattern"; shift ;;
    --gtest_filter)   (($# >= 2)) && [[ -n "$2" ]] || die "$1 needs a pattern"; gtest_filter="$2"; shift 2 ;;
    -R*|--tests-regex*) tests_regex="$1"; ctest_args+=("$1"); shift ;;
    *)                ctest_args+=("$1"); shift ;;
  esac
done

# ctest keeps only the last -R, and --gtest_filter adds its own.
[[ -z "$gtest_filter" || -z "$tests_regex" ]] || die "--gtest_filter and $tests_regex cannot be combined"

build_dir="build/$profile"
[[ -f "$build_dir/CMakeCache.txt" ]] \
  || die "no configured build dir '$build_dir' — build first (scripts/configure.sh $profile --moxygen …, scripts/build.sh $profile)"

# resolve_jobs, so a typo'd count is rejected here rather than by ctest, and so
# MOQX_TEST_JOBS/MOQX_BUILD_JOBS mean the same thing they do in the sibling
# scripts. No RAM derate: running tests is not compiling them.
jobs="$(resolve_jobs "${MOQX_TEST_JOBS:-}")"

# A filter left in the environment would shrink a full run that still passes.
unset GTEST_FILTER
if [[ -n "$gtest_filter" ]]; then
  # A shard that matches no test case passes, so check for a match here.
  matched=""
  for bin in "$build_dir"/test/moqx_*_test; do
    [[ -x "$bin" ]] || continue
    listing="$("$bin" --gtest_list_tests --gtest_filter="$gtest_filter" 2>/dev/null)" \
      || die "cannot list the tests in $bin"
    if grep -q '^  ' <<<"$listing"; then
      matched+="${matched:+|}$(basename "$bin")"
    fi
  done
  [[ -n "$matched" ]] || die "no unit test case matches '$gtest_filter'"
  export GTEST_FILTER="$gtest_filter"
  ctest_args=(-R "^($matched)\\.shard[0-9]+\$" ${ctest_args[@]+"${ctest_args[@]}"})
fi

# --parallel: shell tests carry unique ports so they can run concurrently.
# Explicit job count — a bare --parallel would swallow the next argument.
ctest --test-dir "$build_dir" --output-on-failure --parallel "$jobs" ${ctest_args[@]+"${ctest_args[@]}"}
