#!/usr/bin/env bash
# perf-results-to-json.sh — Parse moqperf_test_client output and metrics
# into a structured JSON results file for trend tracking.
#
# Usage: scripts/perf/perf-results-to-json.sh [options]
#   --client-output PATH   Path to client stdout capture
#   --metrics-log PATH     Path to metrics TSV log (optional)
#   --commit SHA           Git commit SHA
#   --branch NAME          Git branch name
#   --timestamp ISO        ISO timestamp
#   --subscriber-max N     Test parameter
#   --ramp N               Test parameter
#   --duration N           Test parameter
#   --io-threads N         Test parameter
#   --client-threads N     Test parameter
#   --client-window-start N  Optional [AGGREGATE] second where steady state starts
#   --client-window-end N    Optional [AGGREGATE] second where steady state ends
#   --relay-cpu PCT        Average relay CPU%
#   --relay-rss-kb N       Peak relay RSS in KB
#   --net-throughput-mbps N  Network throughput in Mbps
#   --transport NAME       quic | webtransport | qmux
#   --quic-stack STACK     Relay QUIC stack: mvfst | picoquic
#   --profile NAME         Workload profile (legacy default: 1mbps)
#   --target-cpu-pct N     CPU calibration target used to derive subscribers
#   --profile-rate-mbps N  Nominal Mbps per subscriber for this profile
#   --first-object-size N  Profile's first object size in bytes
#   --other-object-size N  Profile's other object size in bytes
#   --cc ALGO              Congestion control the relay ran with
#   --publisher-priority MODE  constant | alternating (moqtest_server publisher)
#   --output PATH          Output JSON file

set -euo pipefail

# Bumped whenever the emitted shape changes; consumers (perf-compare.py, the
# dashboard) treat missing stack/profile fields as mvfst/1mbps.
# v4: CPU calibration target replaces aggregate throughput target.
# v5: latency percentiles, max and sample count.
# v6: params.publisher_priority; a run without it used alternating.
SCHEMA_VERSION=6

# ── Defaults ───────────────────────────────────────────────────────────────────
CLIENT_OUTPUT=""
METRICS_LOG=""
COMMIT=""
BRANCH=""
TIMESTAMP=""
SUBSCRIBER_MAX=0
RAMP=0
DURATION=0
IO_THREADS=0
CLIENT_THREADS=0
CLIENT_WINDOW_START=""
CLIENT_WINDOW_END=""
RELAY_CPU="0"
RELAY_RSS_KB="0"
NET_THROUGHPUT_MBPS="0"
DELIVERY_TIMEOUT=500
TRANSPORT="quic"
QUIC_STACK="mvfst"
PROFILE="1mbps"
TARGET_CPU_PCT="0"
PROFILE_RATE_MBPS="1"
FIRST_OBJECT_SIZE="0"
OTHER_OBJECT_SIZE="0"
CC=""
PUBLISHER_PRIORITY="alternating"
OUTPUT="perf-results.json"

# ── Arg parsing ────────────────────────────────────────────────────────────────
while [[ $# -gt 0 ]]; do
  case "$1" in
    --client-output)       CLIENT_OUTPUT="$2";       shift 2 ;;
    --metrics-log)         METRICS_LOG="$2";         shift 2 ;;
    --commit)              COMMIT="$2";              shift 2 ;;
    --branch)              BRANCH="$2";              shift 2 ;;
    --timestamp)           TIMESTAMP="$2";           shift 2 ;;
    --subscriber-max)      SUBSCRIBER_MAX="$2";      shift 2 ;;
    --ramp)                RAMP="$2";                shift 2 ;;
    --duration)            DURATION="$2";            shift 2 ;;
    --io-threads)          IO_THREADS="$2";          shift 2 ;;
    --client-threads)      CLIENT_THREADS="$2";      shift 2 ;;
    --client-window-start) CLIENT_WINDOW_START="$2"; shift 2 ;;
    --client-window-end)   CLIENT_WINDOW_END="$2";   shift 2 ;;
    --relay-cpu)           RELAY_CPU="$2";           shift 2 ;;
    --relay-rss-kb)        RELAY_RSS_KB="$2";        shift 2 ;;
    --net-throughput-mbps) NET_THROUGHPUT_MBPS="$2"; shift 2 ;;
    --delivery-timeout)    DELIVERY_TIMEOUT="$2";    shift 2 ;;
    --transport)           TRANSPORT="$2";           shift 2 ;;
    --quic-stack)          QUIC_STACK="$2";          shift 2 ;;
    --profile)             PROFILE="$2";             shift 2 ;;
    --target-cpu-pct)       TARGET_CPU_PCT="$2";       shift 2 ;;
    --profile-rate-mbps)   PROFILE_RATE_MBPS="$2";   shift 2 ;;
    --first-object-size)   FIRST_OBJECT_SIZE="$2";   shift 2 ;;
    --other-object-size)   OTHER_OBJECT_SIZE="$2";   shift 2 ;;
    --cc)                  CC="$2";                  shift 2 ;;
    --publisher-priority)  PUBLISHER_PRIORITY="$2";  shift 2 ;;
    --output)              OUTPUT="$2";              shift 2 ;;
    *) echo "Unknown option: $1" >&2; exit 1 ;;
  esac
done

if [[ -z "$CLIENT_OUTPUT" || ! -f "$CLIENT_OUTPUT" ]]; then
  echo "ERROR: --client-output file required and must exist" >&2; exit 1
fi

# ── Parse client output ───────────────────────────────────────────────────────
# Extract final summary values from moqperf_test_client output.
# Lines like: "  Total Subscribers: 1000"
#             "  Total Objects: 45000"
#             "  Total Bytes: 123456789"
#             "  Total Resets: 0"
#             "  Duration: 120 seconds"
#             "  Throughput: 85.5 Mbps"
#             "  Average Latency: 12.3 ms"
#             "  Result: SUCCESS - Track ended naturally"

parse_field() {
  local pattern="$1"
  local file="$2"
  grep -oP "$pattern" "$file" | tail -1 || echo "0"
}

TOTAL_SUBSCRIBERS=$(grep "Total Subscribers:" "$CLIENT_OUTPUT" | tail -1 | awk '{print $NF}' || echo "0")
TOTAL_OBJECTS=$(grep "Total Objects:" "$CLIENT_OUTPUT" | tail -1 | awk '{print $NF}' || echo "0")
TOTAL_BYTES=$(grep "Total Bytes:" "$CLIENT_OUTPUT" | tail -1 | awk '{print $NF}' || echo "0")
TOTAL_RESETS=$(grep "Total Resets:" "$CLIENT_OUTPUT" | tail -1 | awk '{print $NF}' || echo "0")
CLIENT_DURATION=$(grep "Duration:" "$CLIENT_OUTPUT" | tail -1 | awk '{print $(NF-1)}' || echo "$DURATION")
THROUGHPUT_MBPS=$(grep "Throughput:" "$CLIENT_OUTPUT" | tail -1 | awk '{print $(NF-1)}' || echo "0")
TEST_RESULT=$(grep "Result:" "$CLIENT_OUTPUT" | tail -1 | sed 's/.*Result: //' || echo "UNKNOWN")

# Average latency (ms): prefer Latency(run avg) from [AGGREGATE] lines, and if
# a client window is supplied, only include aggregate seconds within that window.
# Example parsed token: "Latency(run avg): 11.2 ms".
if [[ -n "$CLIENT_WINDOW_START" && -n "$CLIENT_WINDOW_END" ]]; then
  AVG_LATENCY_MS=$(awk -v s="$CLIENT_WINDOW_START" -v e="$CLIENT_WINDOW_END" '
    /\[AGGREGATE\]/ {
      sec=""; lat=""
      if (match($0, /\[([0-9]+)s\]/, t)) sec=t[1]
      if (match($0, /Latency\(run avg\):[[:space:]]*([0-9]+(\.[0-9]+)?)[[:space:]]*ms/, m)) lat=m[1]
      if (sec != "" && lat != "" && sec >= s && sec <= e) { sum += lat; n++ }
    }
    END { if (n > 0) printf "%.2f", sum/n }
  ' "$CLIENT_OUTPUT")
else
  AVG_LATENCY_MS=$(awk '
    /\[AGGREGATE\]/ {
      if (match($0, /Latency\(run avg\):[[:space:]]*([0-9]+(\.[0-9]+)?)[[:space:]]*ms/, m)) { sum += m[1]; n++ }
    }
    END { if (n > 0) printf "%.2f", sum/n }
  ' "$CLIENT_OUTPUT")
fi

# Fallback for older/non-aggregate formats.
if [[ -z "$AVG_LATENCY_MS" ]]; then
  AVG_LATENCY_MS=$(grep -oP '(Average Latency|Avg Latency):\s*\K[0-9]+(?:\.[0-9]+)?' "$CLIENT_OUTPUT" | tail -1 || true)
fi
[[ -z "$AVG_LATENCY_MS" ]] && AVG_LATENCY_MS="0"

# Latency percentiles: sum the client's per-second [LATENCY_HIST] buckets
# ("<ms>:<count>", keyed by the bucket's largest value) over the client window
# and take nearest-rank quantiles. Max is the largest per-second interval max
# from [AGGREGATE], which older clients also print.
read -r LAT_P50 LAT_P90 LAT_P95 LAT_P99 LAT_P999 LAT_MAX LAT_SAMPLES < <(
  awk -v s="$CLIENT_WINDOW_START" -v e="$CLIENT_WINDOW_END" '
    function inwin(sec) { return s == "" || e == "" || (sec >= s + 0 && sec <= e + 0) }
    /\[LATENCY_HIST\]/ {
      if (!match($0, /\[LATENCY_HIST\] \[([0-9]+)s\](.*)$/, m) || !inwin(m[1] + 0)) next
      nf = split(m[2], kv, " ")
      for (i = 1; i <= nf; i++) {
        if (split(kv[i], p, ":") == 2 && p[1] ~ /^[0-9]+$/ && p[2] ~ /^[0-9]+$/) {
          cnt[p[1] + 0] += p[2]; total += p[2]
        }
      }
      next
    }
    /\[AGGREGATE\]/ {
      if (!match($0, /\[([0-9]+)s\]/, t) || !inwin(t[1] + 0)) next
      if (match($0, /interval min\/avg\/max\): [0-9]+\/[0-9.]+\/([0-9]+) ms/, x) && x[1] + 0 > max) max = x[1] + 0
    }
    END {
      n = asorti(cnt, keys, "@ind_num_asc")
      split("0.5 0.9 0.95 0.99 0.999", qs, " ")
      for (j = 1; j <= 5; j++) {
        out = "null"
        if (total > 0) {
          r = qs[j] * total - 1e-9; rank = int(r); if (rank < r) rank++
          if (rank < 1) rank = 1
          if (rank > total) rank = total
          run = 0
          for (k = 1; k <= n; k++) { run += cnt[keys[k]]; if (run >= rank) { out = keys[k]; break } }
        }
        printf "%s ", out
      }
      printf "%s %d\n", (max > 0 ? max : "null"), total
    }
  ' "$CLIENT_OUTPUT")
if [[ "$LAT_SAMPLES" -eq 0 ]]; then
  echo "::warning::$PROFILE/$QUIC_STACK client log has no [LATENCY_HIST] samples in the window; latency percentiles are null"
fi

# Parse per-second aggregate lines for latency/delivery stats
# Format: [AGGREGATE] [Ns] Subs: N | Obj/s: N | Mbps: N.NN | ...
# Get peak subscribers from aggregate lines
PEAK_SUBS=$(grep '\[AGGREGATE\]' "$CLIENT_OUTPUT" | grep -oP 'Subs: \K[0-9]+' | sort -n | tail -1 || echo "$TOTAL_SUBSCRIBERS")
# Get peak Mbps
PEAK_MBPS=$(grep '\[AGGREGATE\]' "$CLIENT_OUTPUT" | grep -oP 'Mbps: \K[0-9.]+' | sort -n | tail -1 || echo "$THROUGHPUT_MBPS")
# Get total failures
TOTAL_FAILURES=$(grep '\[AGGREGATE\]' "$CLIENT_OUTPUT" | grep -oP 'Failures: [0-9]+/s, \K[0-9]+' | tail -1 || echo "0")

RUN_TOTAL_BYTES="$TOTAL_BYTES"
RUN_THROUGHPUT_MBPS="$THROUGHPUT_MBPS"
RUN_PEAK_MBPS="$PEAK_MBPS"

# ── Window client metrics to steady state ─────────────────────────────────────
# Totals are deltas of the running [AGGREGATE] totals between the last sample
# before the window and the last sample in it; the final summary includes
# ramp-up and teardown. Client MB/Mbps are MiB-based.
CLIENT_WINDOW=""
if [[ -n "$CLIENT_WINDOW_START" && -n "$CLIENT_WINDOW_END" ]]; then
  read -r WIN_SAMPLES WIN_PEAK WIN_THROUGHPUT WIN_OBJECTS WIN_BYTES WIN_RESETS WIN_FAILURES < <(
    awk -v s="$CLIENT_WINDOW_START" -v e="$CLIENT_WINDOW_END" '
      /\[AGGREGATE\]/ {
        if (!match($0, /\[([0-9]+)s\]/, t)) next
        sec = t[1] + 0
        match($0, /Mbps: ([0-9.]+)/, m)
        match($0, /Total: ([0-9]+) objs, ([0-9.]+) MB/, tot)
        match($0, /Resets: [0-9]+\/s, ([0-9]+) total/, r)
        match($0, /Failures: [0-9]+\/s, ([0-9]+) total/, f)
        if (sec < s) {
          b_sec = sec; b_obj = tot[1]; b_mb = tot[2]; b_rst = r[1]; b_fail = f[1]
        } else if (sec <= e) {
          n++
          if (m[1] + 0 > peak) peak = m[1] + 0
          l_sec = sec; l_obj = tot[1]; l_mb = tot[2]; l_rst = r[1]; l_fail = f[1]
        }
      }
      END {
        if (n == 0 || l_sec <= b_sec) { print 0; exit }
        printf "%d %.2f %.3f %d %.0f %d %d\n", n, peak,
          (l_mb - b_mb) * 8 / (l_sec - b_sec), l_obj - b_obj,
          (l_mb - b_mb) * 1048576, l_rst - b_rst, l_fail - b_fail
      }
    ' "$CLIENT_OUTPUT")
  if [[ "${WIN_SAMPLES:-0}" -gt 0 ]]; then
    CLIENT_WINDOW="${CLIENT_WINDOW_START}-${CLIENT_WINDOW_END}"
    PEAK_MBPS="$WIN_PEAK"
    THROUGHPUT_MBPS="$WIN_THROUGHPUT"
    TOTAL_OBJECTS="$WIN_OBJECTS"
    TOTAL_BYTES="$WIN_BYTES"
    TOTAL_RESETS="$WIN_RESETS"
    TOTAL_FAILURES="$WIN_FAILURES"
  else
    echo "WARNING: client window [${CLIENT_WINDOW_START},${CLIENT_WINDOW_END}]s has no [AGGREGATE] samples; using full-run client metrics" >&2
  fi
fi

# ── Compute derived metrics ───────────────────────────────────────────────────
# RSS per session (KB)
if [[ "$PEAK_SUBS" -gt 0 && "$RELAY_RSS_KB" -gt 0 ]]; then
  RSS_PER_SESSION=$(awk "BEGIN {printf \"%.1f\", $RELAY_RSS_KB / $PEAK_SUBS}")
else
  RSS_PER_SESSION="0"
fi

# Throughput per CPU% (Mbps per 1% relay CPU)
if awk "BEGIN {exit !($RELAY_CPU > 0)}"; then
  THROUGHPUT_PER_CORE=$(awk "BEGIN {printf \"%.2f\", $THROUGHPUT_MBPS / ($RELAY_CPU / 100)}")
else
  THROUGHPUT_PER_CORE="0"
fi

# Subscribers per core
if [[ "$IO_THREADS" -gt 0 ]]; then
  SUBS_PER_CORE=$(awk "BEGIN {printf \"%.0f\", $PEAK_SUBS / $IO_THREADS}")
else
  SUBS_PER_CORE="$PEAK_SUBS"
fi

# Delivery success rate (%)
if [[ "$TOTAL_OBJECTS" -gt 0 ]]; then
  # Failures/resets indicate delivery issues
  TOTAL_ISSUES=$((TOTAL_RESETS + TOTAL_FAILURES))
  # This is approximate — objects delivered = total - failed
  DELIVERY_SUCCESS=$(awk "BEGIN {
    if ($TOTAL_OBJECTS > 0) {
      pct = (($TOTAL_OBJECTS - $TOTAL_ISSUES) / $TOTAL_OBJECTS) * 100
      if (pct < 0) pct = 0
      printf \"%.2f\", pct
    } else {
      printf \"0\"
    }
  }")
else
  DELIVERY_SUCCESS="0"
fi

# Flag client totals that disagree with final throughput (moxygen getResults() race).
# Client "Mbps" is MiB-based: bytes = Mbps * 2^20 / 8 * seconds.
STATS_ANOMALY=$(awk -v b="$RUN_TOTAL_BYTES" -v t="$RUN_THROUGHPUT_MBPS" -v d="$CLIENT_DURATION" \
  -v p="$RUN_PEAK_MBPS" 'BEGIN {
    expected = t * 1048576 / 8 * d
    bad = (expected > 0 && (b > 2 * expected || b < expected / 2)) || (t > 0 && p > 10 * t)
    print bad ? "true" : "false"
  }')
if [[ "$STATS_ANOMALY" == "true" ]]; then
  echo "::warning::$PROFILE/$QUIC_STACK implausible full-run client stats: total_bytes=$RUN_TOTAL_BYTES throughput=${RUN_THROUGHPUT_MBPS}Mbps duration=${CLIENT_DURATION}s peak=${RUN_PEAK_MBPS}Mbps"
fi

# RSS in MB
RELAY_RSS_MB=$(awk "BEGIN {printf \"%.1f\", $RELAY_RSS_KB / 1024}")

# ── Parse metrics log for additional stats ────────────────────────────────────
UDP_ERRORS_PER_SEC="0"
PKTS_PER_LOOP="0"
QUIC_BYTES_WRITTEN_PER_SEC="0"

if [[ -n "$METRICS_LOG" && -f "$METRICS_LOG" && -s "$METRICS_LOG" ]]; then
  # Extract UDP errors/s average
  UDP_COL=$(head -1 "$METRICS_LOG" | tr '\t' '\n' | grep -n 'UDPErr' | head -1 | cut -d: -f1 || echo "")
  if [[ -n "$UDP_COL" ]]; then
    UDP_ERRORS_PER_SEC=$(tail -n +2 "$METRICS_LOG" | awk -F'\t' -v c="$UDP_COL" '{sum+=$c; n++} END {if(n>0) printf "%.1f", sum/n; else print "0"}')
  fi

  # Extract QUIC bytes written/s average
  QBYTES_COL=$(head -1 "$METRICS_LOG" | tr '\t' '\n' | grep -n 'quicBytesWritten' | head -1 | cut -d: -f1 || echo "")
  if [[ -n "$QBYTES_COL" ]]; then
    QUIC_BYTES_WRITTEN_PER_SEC=$(tail -n +2 "$METRICS_LOG" | awk -F'\t' -v c="$QBYTES_COL" '{sum+=$c; n++} END {if(n>0) printf "%.0f", sum/n; else print "0"}')
  fi
fi

# ── Generate JSON ─────────────────────────────────────────────────────────────
cat > "$OUTPUT" <<EOF
{
  "schema_version": $SCHEMA_VERSION,
  "commit": "$COMMIT",
  "commit_short": "${COMMIT:0:7}",
  "branch": "$BRANCH",
  "timestamp": "$TIMESTAMP",
  "params": {
    "subscriber_max": $SUBSCRIBER_MAX,
    "ramp": $RAMP,
    "duration": $DURATION,
    "io_threads": $IO_THREADS,
    "client_threads": $CLIENT_THREADS,
    "delivery_timeout_ms": $DELIVERY_TIMEOUT,
    "transport": "$TRANSPORT",
    "quic_stack": "$QUIC_STACK",
    "profile": "$PROFILE",
    "target_cpu_pct": $TARGET_CPU_PCT,
    "profile_rate_mbps": $PROFILE_RATE_MBPS,
    "first_object_size": $FIRST_OBJECT_SIZE,
    "other_object_size": $OTHER_OBJECT_SIZE,
    "cc": "$CC",
    "publisher_priority": "$PUBLISHER_PRIORITY",
    "client_window": "$CLIENT_WINDOW"
  },
  "results": {
    "peak_subscribers": $PEAK_SUBS,
    "total_objects": $TOTAL_OBJECTS,
    "total_bytes": $TOTAL_BYTES,
    "total_resets": $TOTAL_RESETS,
    "total_failures": $TOTAL_FAILURES,
    "delivery_success_pct": $DELIVERY_SUCCESS,
    "throughput_mbps": $THROUGHPUT_MBPS,
    "throughput_full_run_mbps": $RUN_THROUGHPUT_MBPS,
    "avg_latency_ms": $AVG_LATENCY_MS,
    "latency_p50_ms": $LAT_P50,
    "latency_p90_ms": $LAT_P90,
    "latency_p95_ms": $LAT_P95,
    "latency_p99_ms": $LAT_P99,
    "latency_p999_ms": $LAT_P999,
    "latency_max_ms": $LAT_MAX,
    "latency_samples": $LAT_SAMPLES,
    "peak_throughput_mbps": $PEAK_MBPS,
    "throughput_per_core_mbps": $THROUGHPUT_PER_CORE,
    "subscribers_per_core": $SUBS_PER_CORE,
    "relay_cpu_pct": $RELAY_CPU,
    "relay_rss_mb": $RELAY_RSS_MB,
    "rss_per_session_kb": $RSS_PER_SESSION,
    "net_throughput_mbps": $NET_THROUGHPUT_MBPS,
    "udp_errors_per_sec": $UDP_ERRORS_PER_SEC,
    "quic_bytes_written_per_sec": $QUIC_BYTES_WRITTEN_PER_SEC,
    "test_result": "$TEST_RESULT",
    "stats_anomaly": $STATS_ANOMALY,
    "duration_actual_sec": $CLIENT_DURATION
  }
}
EOF

echo "Results JSON written to $OUTPUT"
