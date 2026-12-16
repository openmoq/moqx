#!/usr/bin/env bash
# perf-sweep.sh — subscriber-capacity sweep across video track profiles.
#
# For each track profile, searches for the maximum subscriber count that
# sustains the stream with ZERO delivery timeouts / resets while keeping
# average relay CPU at or below the target (default 80%).
#
# Each measurement point is one scripts/perf/perf-test.sh run.  Between points
# the search extrapolates from the measured CPU (CPU scales ~linearly with
# subscriber count) and brackets on pass/fail, so it converges in the 3 points
# per profile the sweep is budgeted.
#
# Run this ON THE RELAY HOST, from a moqx checkout (it calls ../perf-test.sh
# next to it).  The perf client runs on --remote-client over ssh.
#
# Usage: scripts/perf/perf-sweep.sh --remote-client HOST [options]
#
#   --remote-client HOST     ssh host running moqperf_test_client (required); a
#                            comma-separated list splits the subscribers across
#                            hosts (see perf-test.sh)
#   --client-metrics PATH    node_exporter textfile .prom path ON THE CLIENT HOST
#   --out DIR                output directory (default ./moqx-sweep-<timestamp>)
#   --relay PATH             moqx binary (passed through to perf-test.sh)
#   --moqbin PATH            moxygen bin dir (passed through to perf-test.sh)
#
#   --tracks LIST            comma-separated profile ids to run, in order
#                            (default: uhd30,hd1080p30,hd720p30)
#   --seed ID=N              override the starting subscriber count for a
#                            profile; repeatable (e.g. --seed uhd30=3500)
#   --max-points N           measurement points per profile (default 3)
#
#   --duration N             client duration, seconds (default 120)
#   --ramp N                 pin the subscriber ramp rate for every point
#                            (default: subscriber_max / 5)
#   --threads N              perf client threads (default 50)
#   --io-threads N           relay IO threads (default 48)
#   --quic-stack STACK       mvfst | picoquic (passed through to perf-test.sh)
#   --no-batch-writes        turn off mvfst batch writes (passed through)
#   --delivery-timeout N     delivery timeout, ms (default 500)
#   --objects-per-group N    objects (frames) per group (default 60)
#
#   --cpu-target PCT         relay CPU budget (default 80)
#   --cpu-tolerance PCT      allowed overshoot in absolute points (default 3)
#   --cpu-metric M           io_avg | per_core | total   (default io_avg)
#                            io_avg   mean CPU% across the moqx-ioN threads
#                            per_core process CPU% / nproc
#                            total    raw process CPU% (0..nproc*100)
#   --settle N               seconds after the ramp completes before the
#                            measurement window opens (default 10)
#   --cooldown N             seconds trimmed off the end of the run (default 5)
#   --gap N                  idle seconds between runs (default 15, which clears
#                            the relay's 10s hard-shutdown path)
#
#   --malloc-conf STR        MALLOC_CONF for the relay (default thp:always)
#   --dry-run                print the perf-test.sh command lines only
#
# Output (copy the whole directory back for analysis):
#   <out>/summary.txt   human-readable per-profile conclusion
#   <out>/summary.tsv   one row per measurement point
#   <out>/summary.json  same, structured
#   <out>/sweep.log     full driver console
#   <out>/runs/<profile>-<subs>/console.log   timestamped perf-test.sh output
#   <out>/runs/<profile>-<subs>/run.json      parsed metrics for that point
#   <out>/runs/<profile>-<subs>/artifacts/    perf-test.sh log dir (relay.log,
#                                             client.log, metrics.log, ...)

set -uo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
PERF_TEST="$REPO/scripts/perf/perf-test.sh"

# ── Defaults ───────────────────────────────────────────────────────────────────
REMOTE_CLIENT=""
CLIENT_METRICS=""
OUT_DIR=""
RELAY_BIN=""
MOQBIN_ARG=""

TRACK_LIST="uhd30,hd1080p30,hd720p30"
MAX_POINTS=3

DURATION=120
RAMP_FIXED=""   # empty = subs/5; set to pin the ramp rate across every point
THREADS=50
IO_THREADS=48
DELIVERY_TIMEOUT=500
OBJECTS_PER_GROUP=60

CPU_TARGET=80
CPU_TOLERANCE=3
CPU_METRIC="io_avg"
SETTLE=10
COOLDOWN=5
GAP=15          # relay hard-exits after 10s; wait_for_ports covers the rest

MALLOC_CONF_VAL="thp:always"
QUIC_STACK=""
NO_BATCH_WRITES=false
DRY_RUN=false

declare -A SEED_OVERRIDE=()

# ── Track profiles ────────────────────────────────────────────────────────────
# id|label|kbps|first_object_size|other_object_size|seed_subscribers
#
# Sizes are derived from the 16 Mbps anchor (424242 / 60606 bytes, i.e. an
# I-frame 7x the size of a P-frame) scaled by bitrate, with 60 objects per
# group at the client's fixed 33 ms object interval (30 fps).  Mean object size
# = bitrate / 30 / 8, so each profile reproduces its nominal bitrate exactly.
TRACK_IDS=(uhd30 hd1080p30 hd720p30)
declare -A TRACK_LABEL=(
  [uhd30]="AVC UHD30 @ 16000 kbps (3840x2160)"
  [hd1080p30]="AVC 1080p30 @ 4000 kbps (1920x1080)"
  [hd720p30]="AVC 720p30 @ 1000 kbps (1280x720)"
)
declare -A TRACK_KBPS=(  [uhd30]=16000  [hd1080p30]=4000   [hd720p30]=1000  )
declare -A TRACK_FIRST=( [uhd30]=424242 [hd1080p30]=106061 [hd720p30]=26515 )
declare -A TRACK_OTHER=( [uhd30]=60606  [hd1080p30]=15152  [hd720p30]=3788  )
# Seeds: 3500 is the measured 16 Mbps capacity; the relay costs less per bit on
# larger objects, so the lower-bitrate profiles seed proportionally higher.
declare -A TRACK_SEED=(  [uhd30]=3500   [hd1080p30]=10000  [hd720p30]=27500 )

# ── Arg parsing ────────────────────────────────────────────────────────────────
while [[ $# -gt 0 ]]; do
  case "$1" in
    --remote-client)     REMOTE_CLIENT="$2";     shift 2 ;;
    --client-metrics)    CLIENT_METRICS="$2";    shift 2 ;;
    --out)               OUT_DIR="$2";           shift 2 ;;
    --relay)             RELAY_BIN="$2";         shift 2 ;;
    --moqbin)            MOQBIN_ARG="$2";        shift 2 ;;
    --tracks)            TRACK_LIST="$2";        shift 2 ;;
    --seed)              SEED_OVERRIDE["${2%%=*}"]="${2#*=}"; shift 2 ;;
    --max-points)        MAX_POINTS="$2";        shift 2 ;;
    --duration)          DURATION="$2";          shift 2 ;;
    --ramp)              RAMP_FIXED="$2";        shift 2 ;;
    --threads)           THREADS="$2";           shift 2 ;;
    --io-threads)        IO_THREADS="$2";        shift 2 ;;
    --quic-stack)        QUIC_STACK="$2";        shift 2 ;;
    --no-batch-writes)   NO_BATCH_WRITES=true;   shift ;;
    --delivery-timeout)  DELIVERY_TIMEOUT="$2";  shift 2 ;;
    --objects-per-group) OBJECTS_PER_GROUP="$2"; shift 2 ;;
    --cpu-target)        CPU_TARGET="$2";        shift 2 ;;
    --cpu-tolerance)     CPU_TOLERANCE="$2";     shift 2 ;;
    --cpu-metric)        CPU_METRIC="$2";        shift 2 ;;
    --settle)            SETTLE="$2";            shift 2 ;;
    --cooldown)          COOLDOWN="$2";          shift 2 ;;
    --gap)               GAP="$2";               shift 2 ;;
    --malloc-conf)       MALLOC_CONF_VAL="$2";   shift 2 ;;
    --dry-run)           DRY_RUN=true;           shift ;;
    -h|--help)           sed -n '2,/^$/p' "$0"; exit 0 ;;
    *) echo "Unknown option: $1" >&2; exit 1 ;;
  esac
done

IFS=',' read -r -a CLIENT_HOSTS <<< "$REMOTE_CLIENT"
# Subscriber counts must divide evenly across every client host's threads.
SUB_STEP=$(( THREADS * ${#CLIENT_HOSTS[@]} ))
if [[ -z "$REMOTE_CLIENT" ]]; then
  echo "ERROR: --remote-client HOST is required" >&2; exit 1
fi
if [[ ! -x "$PERF_TEST" ]]; then
  echo "ERROR: not found or not executable: $PERF_TEST" >&2; exit 1
fi
case "$CPU_METRIC" in
  io_avg|per_core|total) ;;
  *) echo "ERROR: --cpu-metric must be io_avg, per_core or total" >&2; exit 1 ;;
esac

for id in ${TRACK_LIST//,/ }; do
  if [[ -z "${TRACK_LABEL[$id]:-}" ]]; then
    echo "ERROR: unknown track id '$id' (known: ${TRACK_IDS[*]})" >&2; exit 1
  fi
done
for id in "${!SEED_OVERRIDE[@]}"; do
  if [[ -z "${TRACK_LABEL[$id]:-}" ]]; then
    echo "ERROR: --seed for unknown track id '$id'" >&2; exit 1
  fi
  TRACK_SEED[$id]="${SEED_OVERRIDE[$id]}"
done

[[ -z "$OUT_DIR" ]] && OUT_DIR="$PWD/moqx-sweep-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT_DIR/runs"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

exec > >(tee "$OUT_DIR/sweep.log") 2>&1

NPROC="$(nproc 2>/dev/null || echo 1)"
SUMMARY_TSV="$OUT_DIR/summary.tsv"
RUN_JSONS=()

printf 'profile\tkbps\tsubs_target\tsubs_peak\tramp\tpass\treason\tcpu_metric\tcpu_io_avg\tcpu_io_max\tcpu_per_core\tcpu_total\trelay_dt_resets\tclient_resets\tclient_failures\text_mbps\tclient_mbps\tlat_run_avg_ms\tlat_ivl_avg_ms\tlat_ivl_max_ms\trss_mb\tudp_err_s\tudp_drop_s\twindow\trun_dir\n' \
  > "$SUMMARY_TSV"

echo "═══════════════════════════════════════════════════════════════════════"
echo " moqx subscriber-capacity sweep"
echo "═══════════════════════════════════════════════════════════════════════"
echo "  repo:            $REPO ($(git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo unknown))"
echo "  host:            $(hostname) (${NPROC} cpus)"
echo "  remote client:   $REMOTE_CLIENT"
echo "  out:             $OUT_DIR"
echo "  profiles:        $TRACK_LIST"
echo "  points/profile:  $MAX_POINTS"
echo "  duration:        ${DURATION}s   ramp: subs/5   threads: $THREADS   io-threads: $IO_THREADS"
echo "  delivery t/o:    ${DELIVERY_TIMEOUT}ms   objects/group: $OBJECTS_PER_GROUP"
echo "  cpu budget:      ${CPU_TARGET}% (+${CPU_TOLERANCE} tolerance) measured as '$CPU_METRIC'"
echo "  window:          ramp_end+${SETTLE}s .. end-${COOLDOWN}s      gap between runs: ${GAP}s"
echo "  MALLOC_CONF:     $MALLOC_CONF_VAL"
echo "  quic stack:      ${QUIC_STACK:-mvfst (default)}"
echo "═══════════════════════════════════════════════════════════════════════"
echo ""

# ── Helpers ───────────────────────────────────────────────────────────────────

# Round a subscriber count to a step that is also a whole multiple of the client
# thread count, so subscriber_max/num_threads divides evenly and the client
# actually reaches the number we asked for.
round_subs() {
  awk -v c="$1" -v th="$SUB_STEP" 'BEGIN {
    base = (c < 5000 ? 100 : (c < 15000 ? 250 : 500))
    if (th > 0) { step = int((base + th - 1) / th) * th } else { step = base }
    if (step < 1) step = 1
    v = int(c / step + 0.5) * step
    if (v < step) v = step
    print v
  }'
}

wait_for_ports() {
  local deadline=$(( $(date +%s) + 120 ))
  while :; do
    local busy=0
    for port in 4433 19701; do
      if command -v ss >/dev/null 2>&1 && ss -tunlp 2>/dev/null | grep -q ":$port "; then
        busy=1
      fi
    done
    [[ "$busy" -eq 0 ]] && return 0
    if (( $(date +%s) >= deadline )); then
      echo "  WARNING: ports 4433/19701 still busy after 120s; continuing anyway"
      return 0
    fi
    sleep 2
  done
}

kill_stragglers() {
  pkill -f moqtest_server >/dev/null 2>&1
  pkill -x moqx           >/dev/null 2>&1
  pkill -f perf-metrics.sh >/dev/null 2>&1
  local h
  for h in "${CLIENT_HOSTS[@]}"; do
    ssh -o BatchMode=yes -o ConnectTimeout=10 "$h" \
      "pkill -f moqperf_test_client >/dev/null 2>&1; exit 0" >/dev/null 2>&1
  done
  return 0
}

# Parse the perf client's [AGGREGATE] lines.  Emits KEY=VALUE lines.
# The measurement window starts <settle>s after the client first reaches the
# requested subscriber count (data-driven, so an adaptive/slow ramp can't skew
# the numbers) and ends <cooldown>s before the last aggregate line.
analyze_client() {
  local log="$1" target="$2"
  awk -v target="$target" -v settle="$SETTLE" -v cooldown="$COOLDOWN" '
    function trim(s) { gsub(/^[ \t]+|[ \t]+$/, "", s); return s }
    {
      i = index($0, "[AGGREGATE] [")
      if (i == 0) next
      rest = substr($0, i + 12)                 # "[12s] Subs: ... | ..."
      cb = index(rest, "]")
      if (cb == 0) next
      sec = substr(rest, 2, cb - 2); gsub(/s$/, "", sec); sec = sec + 0
      n = split(substr(rest, cb + 1), part, "|")
      subs = -1; mbps = 0; lat = 0; ivl_avg = 0; ivl_max = 0
      rtot = -1; ftot = -1
      for (k = 1; k <= n; k++) {
        p = trim(part[k])
        if      (p ~ /^Subs:/)   { split(p, a, ":"); subs = a[2] + 0 }
        else if (p ~ /^Mbps:/)   { split(p, a, ":"); mbps = a[2] + 0 }
        else if (p ~ /^Resets:/) { split(p, a, ":"); split(a[2], b, ","); rtot = b[2] + 0 }
        else if (p ~ /^Failures:/) { split(p, a, ":"); split(a[2], b, ","); ftot = b[2] + 0 }
        else if (p ~ /^Latency\(run avg\):/) { split(p, a, ":"); lat = a[2] + 0 }
        else if (p ~ /^Latency\(interval min\/avg\/max\):/) {
          split(p, a, ":"); v = trim(a[2]); gsub(/ms/, "", v)
          split(v, c, "/"); ivl_avg = c[2] + 0; ivl_max = c[3] + 0
        }
      }
      if (subs < 0) next
      ns++
      S[ns] = sec; SUB[ns] = subs; MB[ns] = mbps; LAT[ns] = lat
      IA[ns] = ivl_avg; IM[ns] = ivl_max; RSTOT[ns] = rtot; FLTOT[ns] = ftot
      if (subs > peak) peak = subs
      if (sec > last_sec) last_sec = sec
    }
    END {
      if (ns == 0) { print "C_ok=0"; print "C_note=no_aggregate_lines"; exit }

      # Ramp end = first second at which the client held >= 98% of the target.
      ramp_end = -1
      for (i = 1; i <= ns; i++) {
        if (SUB[i] >= target * 0.98) { ramp_end = S[i]; break }
      }
      reached = (ramp_end >= 0) ? 1 : 0
      if (ramp_end < 0) ramp_end = int(last_sec / 3)

      ws = ramp_end + settle
      we = last_sec - cooldown
      if (we <= ws) { ws = int(last_sec / 2); we = last_sec }

      base_r = 0; base_f = 0
      for (i = 1; i <= ns; i++) {
        if (S[i] < ws) { if (RSTOT[i] >= 0) base_r = RSTOT[i]; if (FLTOT[i] >= 0) base_f = FLTOT[i] }
      }
      end_r = base_r; end_f = base_f
      nwin = 0; sum_mb = 0; sum_ia = 0; max_im = 0; last_lat = 0; wpeak = 0; wmin = 0
      for (i = 1; i <= ns; i++) {
        if (S[i] < ws || S[i] > we) continue
        nwin++
        sum_mb += MB[i]; sum_ia += IA[i]
        if (IM[i] > max_im) max_im = IM[i]
        if (LAT[i] > 0) last_lat = LAT[i]
        if (SUB[i] > wpeak) wpeak = SUB[i]
        if (nwin == 1 || SUB[i] < wmin) wmin = SUB[i]
        if (RSTOT[i] >= 0) end_r = RSTOT[i]
        if (FLTOT[i] >= 0) end_f = FLTOT[i]
      }
      printf "C_ok=1\n"
      printf "C_reached=%d\n", reached
      printf "C_win_start=%d\n", ws
      printf "C_win_end=%d\n", we
      printf "C_win_samples=%d\n", nwin
      printf "C_last_sec=%d\n", last_sec
      printf "C_subs_peak=%d\n", peak
      printf "C_subs_win_min=%d\n", wmin
      printf "C_subs_win_max=%d\n", wpeak
      printf "C_resets_win=%d\n", end_r - base_r
      printf "C_failures_win=%d\n", end_f - base_f
      printf "C_resets_total=%d\n", (RSTOT[ns] >= 0 ? RSTOT[ns] : 0)
      printf "C_failures_total=%d\n", (FLTOT[ns] >= 0 ? FLTOT[ns] : 0)
      printf "C_mbps=%.1f\n", (nwin > 0 ? sum_mb / nwin : 0)
      printf "C_lat_run_avg=%.1f\n", last_lat
      printf "C_lat_ivl_avg=%.1f\n", (nwin > 0 ? sum_ia / nwin : 0)
      printf "C_lat_ivl_max=%.0f\n", max_im
    }
  ' "$log"
}

# Parse the relay-side metrics TSV over [ws,we] (the 'elapsed' column).
# Emits KEY=VALUE lines.  Counter columns are per-second rates on ~1s ticks, so
# summing them over the window recovers the event count closely enough for the
# zero/non-zero test the sweep needs.
analyze_relay() {
  local log="$1" ws="$2" we="$3"
  awk -F'\t' -v ws="$ws" -v we="$we" -v nproc="$NPROC" '
    NR == 1 {
      for (i = 1; i <= NF; i++) {
        h = $i
        if      (h == "CPU%")         cpu_c = i
        else if (h == "ext_Mbps")     ext_c = i
        else if (h == "RSS_MB")       rss_c = i
        else if (h == "UDPErr/s")     uerr_c = i
        else if (h == "UDPBufDrop/s") udrp_c = i
        else if (h ~ /^moqx-io[0-9]+_CPU%$/) io_c[++nio] = i
        else if (h ~ /pubSubgroupReset.*delivery_timeout/) pdt_c = i
        else if (h ~ /subSubgroupReset.*delivery_timeout/) sdt_c = i
        else if (h ~ /pubSubgroupReset/) pres_c[++npres] = i
      }
      next
    }
    {
      e = $1 + 0
      if (e < ws || e > we) next
      n++
      if (cpu_c && $cpu_c ~ /^[0-9.]+$/) { cpu_sum += $cpu_c; cpu_n++ }
      if (ext_c && $ext_c ~ /^[0-9.]+$/) ext_sum += $ext_c
      if (rss_c && $rss_c ~ /^[0-9.]+$/ && $rss_c + 0 > rss_max) rss_max = $rss_c + 0
      if (uerr_c && $uerr_c ~ /^[0-9.]+$/) uerr_sum += $uerr_c
      if (udrp_c && $udrp_c ~ /^[0-9.]+$/) udrp_sum += $udrp_c
      if (pdt_c && $pdt_c ~ /^[0-9.]+$/) pdt_sum += $pdt_c
      if (sdt_c && $sdt_c ~ /^[0-9.]+$/) sdt_sum += $sdt_c
      for (k = 1; k <= npres; k++) { c = pres_c[k]; if ($c ~ /^[0-9.]+$/) pres_sum += $c }
      for (k = 1; k <= nio; k++) {
        c = io_c[k]
        if ($c ~ /^[0-9.]+$/) { io_sum[k] += $c; io_n[k]++ }
      }
    }
    END {
      printf "R_samples=%d\n", n
      cpu_avg = (cpu_n > 0 ? cpu_sum / cpu_n : 0)
      printf "R_cpu_total=%.1f\n", cpu_avg
      printf "R_cpu_per_core=%.1f\n", (nproc > 0 ? cpu_avg / nproc : 0)
      io_tot = 0; io_max = 0; io_cnt = 0
      for (k = 1; k <= nio; k++) {
        if (io_n[k] > 0) {
          a = io_sum[k] / io_n[k]
          io_tot += a; io_cnt++
          if (a > io_max) io_max = a
        }
      }
      printf "R_io_threads=%d\n", io_cnt
      printf "R_cpu_io_avg=%.1f\n", (io_cnt > 0 ? io_tot / io_cnt : 0)
      printf "R_cpu_io_max=%.1f\n", io_max
      printf "R_ext_mbps=%.1f\n", (n > 0 ? ext_sum / n : 0)
      printf "R_rss_mb=%.0f\n", rss_max
      printf "R_udp_err=%.2f\n", (n > 0 ? uerr_sum / n : 0)
      printf "R_udp_drop=%.2f\n", (n > 0 ? udrp_sum / n : 0)
      printf "R_dt_col=%d\n", (pdt_c ? 1 : 0)
      printf "R_dt_resets=%.0f\n", pdt_sum
      printf "R_sub_dt_resets=%.0f\n", sdt_sum
      printf "R_pub_resets_all=%.0f\n", pres_sum
    }
  ' "$log"
}

# Next subscriber count to try.  Extrapolates linearly from measured CPU toward
# the budget, then clamps into the pass/fail bracket (falling back to bisection
# when the extrapolation lands outside it).  Prints 0 when the bracket is closed.
next_candidate() {
  local subs="$1" cpu="$2" pass="$3" reason="$4" lo="$5" hi="$6"
  awk -v subs="$subs" -v cpu="$cpu" -v pass="$pass" -v reason="$reason" \
      -v lo="$lo" -v hi="$hi" -v tgt="$CPU_TARGET" -v th="$SUB_STEP" 'BEGIN {
    if (pass == 1) {
      f = (cpu > 1 ? tgt / cpu : 1.25)
      if (f < 1.10) f = 1.10
      if (f > 2.00) f = 2.00
    } else if (reason == "cpu" && cpu > 1) {
      f = tgt / cpu
      if (f > 0.95) f = 0.95
      if (f < 0.50) f = 0.50
    } else {
      f = 0.75                      # timeouts/resets: back off, CPU says nothing
    }
    c = subs * f
    if (lo > 0 && hi > 0) { if (c <= lo || c >= hi) c = (lo + hi) / 2 }
    else if (lo > 0 && c <= lo) c = lo * 1.15
    else if (hi > 0 && c >= hi) c = hi * 0.85

    base = (c < 5000 ? 100 : (c < 15000 ? 250 : 500))
    step = (th > 0 ? int((base + th - 1) / th) * th : base)
    if (step < 1) step = 1
    c = int(c / step + 0.5) * step
    if (c < step) c = step
    if (lo > 0 && c <= lo) c = lo + step
    if (hi > 0 && c >= hi) c = hi - step
    if (lo > 0 && hi > 0 && (c <= lo || c >= hi)) c = 0
    printf "%d\n", c
  }'
}

json_num() { local v="$1"; [[ "$v" =~ ^-?[0-9]+(\.[0-9]+)?$ ]] && echo "$v" || echo "null"; }

# ── One measurement point ─────────────────────────────────────────────────────
# Sets R_* / C_* / P_* globals consumed by the search loop.
run_point() {
  local id="$1" subs="$2" idx="$3"
  local kbps="${TRACK_KBPS[$id]}"
  local first="${TRACK_FIRST[$id]}"
  local other="${TRACK_OTHER[$id]}"
  local ramp
  if [[ -n "$RAMP_FIXED" ]]; then
    ramp="$RAMP_FIXED"                 # pinned, e.g. to match a known-good manual run
  else
    ramp=$(( subs / 5 ))
  fi
  [[ "$ramp" -lt 1 ]] && ramp=1

  local run_dir="$OUT_DIR/runs/${id}-${subs}"
  mkdir -p "$run_dir"
  P_run_dir="$run_dir"

  local client_args="--first_object_size=${first} --other_object_size=${other} --objects_per_group ${OBJECTS_PER_GROUP}"

  local cmd=("$PERF_TEST"
    --jemalloc --local-forwarders --metrics
    --threads "$THREADS"
    --io-threads "$IO_THREADS"
    --subscriber-max "$subs"
    --ramp "$ramp"
    --duration "$DURATION"
    --delivery-timeout "$DELIVERY_TIMEOUT"
    --remote-client "$REMOTE_CLIENT"
    --client-args "$client_args")
  [[ -n "$CLIENT_METRICS" ]] && cmd+=(--client-metrics "$CLIENT_METRICS")
  [[ -n "$RELAY_BIN" ]]      && cmd+=(--relay "$RELAY_BIN")
  [[ -n "$MOQBIN_ARG" ]]     && cmd+=(--moqbin "$MOQBIN_ARG")
  [[ -n "$QUIC_STACK" ]]     && cmd+=(--quic-stack "$QUIC_STACK")
  [[ "$NO_BATCH_WRITES" == true ]] && cmd+=(--no-batch-writes)

  # Record the literal invocation so a run can be replayed or diffed by hand;
  # perf-test.sh's own run_params.txt omits --client-args, so the object sizes
  # only appear here.
  printf 'MALLOC_CONF=%s %s\n' "$MALLOC_CONF_VAL" "${cmd[*]@Q}" > "$run_dir/cmd.txt"

  echo "───────────────────────────────────────────────────────────────────────"
  echo " [$id] point $idx/$MAX_POINTS: ${subs} subscribers (ramp ${ramp}/s, ${kbps} kbps/track)"
  echo "  objects: first=${first}B other=${other}B x${OBJECTS_PER_GROUP}/group"
  echo "  → $run_dir"
  echo "  cmd: $(cat "$run_dir/cmd.txt")"
  echo "───────────────────────────────────────────────────────────────────────"

  if [[ "$DRY_RUN" == true ]]; then
    echo "  DRY RUN: MALLOC_CONF=$MALLOC_CONF_VAL ${cmd[*]@Q}"
    P_pass=0; P_reason="dry-run"; P_cpu=0
    return 0
  fi

  kill_stragglers
  wait_for_ports

  # Stamp every line with an epoch second so the relay metrics window can be
  # anchored to the client start without guessing at startup latency.
  { MALLOC_CONF="$MALLOC_CONF_VAL" "${cmd[@]}"; echo "SWEEP_EXIT:$?"; } 2>&1 \
    | while IFS= read -r line; do printf '%s\t%s\n' "$(date +%s)" "$line"; done \
    | tee "$run_dir/console.log" \
    | awk -F'\t' '
        $2 ~ /^SWEEP_EXIT:/ { next }
        $2 ~ /\[AGGREGATE\]/ { na++; if (na % 10 == 0) print "  " $2; next }
        { print "  " $2 }'

  local exit_code
  exit_code="$(awk -F'\t' '$2 ~ /^SWEEP_EXIT:/ { sub(/^SWEEP_EXIT:/, "", $2); print $2 }' "$run_dir/console.log" | tail -1)"
  [[ -z "$exit_code" ]] && exit_code=99

  # Pull the perf-test.sh log dir into the run dir so the sweep output is
  # self-contained and can be copied off the host in one go.
  local ptdir
  ptdir="$(awk -F'\t' '$2 ~ /^Logs: / { sub(/^Logs: /, "", $2); print $2 }' "$run_dir/console.log" | head -1)"
  if [[ -n "$ptdir" && -d "$ptdir" ]]; then
    rm -rf "$run_dir/artifacts"
    mv "$ptdir" "$run_dir/artifacts" 2>/dev/null || cp -a "$ptdir" "$run_dir/artifacts"
  else
    mkdir -p "$run_dir/artifacts"
  fi

  # Anchor: metrics.log 'elapsed' 0 == the poller start line; the client starts
  # at the "Running perf client" line.  Both come from this host's clock.
  local t_poll t_client offset
  t_poll="$(awk -F'\t'   '$2 ~ /Starting metrics poller/ { print $1; exit }' "$run_dir/console.log")"
  t_client="$(awk -F'\t' '$2 ~ /Running perf client/     { print $1; exit }' "$run_dir/console.log")"
  if [[ -n "$t_poll" && -n "$t_client" ]]; then
    offset=$(( t_client - t_poll ))
  else
    offset=3
  fi
  [[ "$offset" -lt 0 ]] && offset=0

  # ── Client-side analysis
  C_ok=0; C_reached=0; C_win_start=0; C_win_end=0; C_win_samples=0; C_last_sec=0
  C_subs_peak=0; C_subs_win_min=0; C_subs_win_max=0
  C_resets_win=0; C_failures_win=0; C_resets_total=0; C_failures_total=0
  C_mbps=0; C_lat_run_avg=0; C_lat_ivl_avg=0; C_lat_ivl_max=0; C_note=""
  if [[ -s "$run_dir/artifacts/client.log" ]]; then
    while IFS='=' read -r k v; do [[ -n "$k" ]] && printf -v "$k" '%s' "$v"; done \
      < <(analyze_client "$run_dir/artifacts/client.log" "$subs")
  else
    C_note="no_client_log"
  fi

  # ── Relay-side analysis over the same wall-clock slice
  R_samples=0; R_cpu_total=0; R_cpu_per_core=0; R_io_threads=0
  R_cpu_io_avg=0; R_cpu_io_max=0; R_ext_mbps=0; R_rss_mb=0
  R_udp_err=0; R_udp_drop=0; R_dt_col=0; R_dt_resets=0; R_sub_dt_resets=0; R_pub_resets_all=0
  local rws=$(( offset + C_win_start )) rwe=$(( offset + C_win_end ))
  if [[ -s "$run_dir/artifacts/metrics.log" && "$C_ok" -eq 1 ]]; then
    while IFS='=' read -r k v; do [[ -n "$k" ]] && printf -v "$k" '%s' "$v"; done \
      < <(analyze_relay "$run_dir/artifacts/metrics.log" "$rws" "$rwe")
  fi

  # ── Pick the CPU number the budget is judged on
  case "$CPU_METRIC" in
    io_avg)   P_cpu="$R_cpu_io_avg"   ;;
    per_core) P_cpu="$R_cpu_per_core" ;;
    total)    P_cpu="$R_cpu_total"    ;;
  esac
  # io_avg is meaningless if the poller never found the moqx-ioN threads.
  if [[ "$CPU_METRIC" == "io_avg" && "${R_io_threads:-0}" -eq 0 ]]; then
    P_cpu="$R_cpu_per_core"
    echo "  NOTE: no moqx-ioN threads in metrics.log; falling back to per_core CPU"
  fi

  # ── Verdict
  P_pass=1; P_reason="ok"
  if [[ "$exit_code" != "0" ]]; then
    P_pass=0; P_reason="perf-test-exit-$exit_code"
  elif [[ "$C_ok" -ne 1 ]]; then
    P_pass=0; P_reason="no-client-data"
  elif [[ "$C_reached" -ne 1 ]]; then
    P_pass=0; P_reason="subs-not-reached"
  elif [[ "$R_samples" -lt 5 ]]; then
    P_pass=0; P_reason="no-relay-metrics"
  elif [[ "${R_dt_resets%.*}" -gt 0 ]]; then
    P_pass=0; P_reason="delivery-timeouts"
  elif [[ "$C_resets_win" -gt 0 ]]; then
    P_pass=0; P_reason="client-resets"
  elif [[ "$C_failures_win" -gt 0 ]]; then
    P_pass=0; P_reason="client-failures"
  elif awk -v c="$P_cpu" -v t="$CPU_TARGET" -v tol="$CPU_TOLERANCE" 'BEGIN { exit !(c > t + tol) }'; then
    P_pass=0; P_reason="cpu"
  fi

  echo ""
  printf '  RESULT %s  subs=%d peak=%d  cpu[%s]=%s%%  (io_avg=%s io_max=%s per_core=%s total=%s)\n' \
    "$([[ "$P_pass" -eq 1 ]] && echo PASS || echo "FAIL($P_reason)")" \
    "$subs" "$C_subs_peak" "$CPU_METRIC" "$P_cpu" \
    "$R_cpu_io_avg" "$R_cpu_io_max" "$R_cpu_per_core" "$R_cpu_total"
  printf '         relay delivery-timeout resets=%s  client resets=%s failures=%s (window %ds..%ds, %d samples)\n' \
    "$R_dt_resets" "$C_resets_win" "$C_failures_win" "$C_win_start" "$C_win_end" "$C_win_samples"
  printf '         throughput ext=%s Mbps client=%s Mbps  latency run_avg=%s ivl_avg=%s ivl_max=%s ms  rss=%s MB\n' \
    "$R_ext_mbps" "$C_mbps" "$C_lat_run_avg" "$C_lat_ivl_avg" "$C_lat_ivl_max" "$R_rss_mb"
  echo ""

  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$id" "$kbps" "$subs" "$C_subs_peak" "$ramp" \
    "$([[ "$P_pass" -eq 1 ]] && echo pass || echo fail)" "$P_reason" \
    "$CPU_METRIC" "$R_cpu_io_avg" "$R_cpu_io_max" "$R_cpu_per_core" "$R_cpu_total" \
    "$R_dt_resets" "$C_resets_win" "$C_failures_win" \
    "$R_ext_mbps" "$C_mbps" "$C_lat_run_avg" "$C_lat_ivl_avg" "$C_lat_ivl_max" \
    "$R_rss_mb" "$R_udp_err" "$R_udp_drop" "${C_win_start}-${C_win_end}s" \
    "runs/${id}-${subs}" >> "$SUMMARY_TSV"

  cat > "$run_dir/run.json" <<EOF
{
  "profile": "$id",
  "label": "${TRACK_LABEL[$id]}",
  "track_kbps": $kbps,
  "point": $idx,
  "params": {
    "subscriber_max": $subs,
    "ramp": $ramp,
    "duration": $DURATION,
    "client_threads": $THREADS,
    "io_threads": $IO_THREADS,
    "delivery_timeout_ms": $DELIVERY_TIMEOUT,
    "objects_per_group": $OBJECTS_PER_GROUP,
    "first_object_size": $first,
    "other_object_size": $other
  },
  "verdict": { "pass": $([[ "$P_pass" -eq 1 ]] && echo true || echo false), "reason": "$P_reason" },
  "window": { "client_start_s": $(json_num "$C_win_start"), "client_end_s": $(json_num "$C_win_end"),
              "relay_offset_s": $offset, "relay_samples": $(json_num "$R_samples") },
  "relay": {
    "cpu_metric": "$CPU_METRIC",
    "cpu_judged_pct": $(json_num "$P_cpu"),
    "cpu_io_avg_pct": $(json_num "$R_cpu_io_avg"),
    "cpu_io_max_pct": $(json_num "$R_cpu_io_max"),
    "cpu_per_core_pct": $(json_num "$R_cpu_per_core"),
    "cpu_total_pct": $(json_num "$R_cpu_total"),
    "io_threads_seen": $(json_num "$R_io_threads"),
    "rss_mb": $(json_num "$R_rss_mb"),
    "ext_mbps": $(json_num "$R_ext_mbps"),
    "udp_errors_per_sec": $(json_num "$R_udp_err"),
    "udp_bufdrops_per_sec": $(json_num "$R_udp_drop"),
    "delivery_timeout_resets": $(json_num "$R_dt_resets"),
    "delivery_timeout_column_present": $([[ "${R_dt_col:-0}" -eq 1 ]] && echo true || echo false),
    "pub_resets_all_codes": $(json_num "$R_pub_resets_all"),
    "sub_delivery_timeout_resets": $(json_num "$R_sub_dt_resets")
  },
  "client": {
    "subscribers_peak": $(json_num "$C_subs_peak"),
    "subscribers_window_min": $(json_num "$C_subs_win_min"),
    "subscribers_window_max": $(json_num "$C_subs_win_max"),
    "target_reached": $([[ "${C_reached:-0}" -eq 1 ]] && echo true || echo false),
    "resets_window": $(json_num "$C_resets_win"),
    "failures_window": $(json_num "$C_failures_win"),
    "resets_total": $(json_num "$C_resets_total"),
    "failures_total": $(json_num "$C_failures_total"),
    "mbps": $(json_num "$C_mbps"),
    "latency_run_avg_ms": $(json_num "$C_lat_run_avg"),
    "latency_interval_avg_ms": $(json_num "$C_lat_ivl_avg"),
    "latency_interval_max_ms": $(json_num "$C_lat_ivl_max")
  }
}
EOF
  RUN_JSONS+=("$run_dir/run.json")
  return 0
}

# ── Per-profile search ────────────────────────────────────────────────────────
declare -A BEST_SUBS=() BEST_CPU=() BEST_MBPS=() BEST_LAT=() BEST_DIR=() FIRST_FAIL=()

sweep_track() {
  local id="$1"
  local cand="${TRACK_SEED[$id]}"
  # An explicit --seed is run as given, only snapped to a multiple of the client
  # thread count; the default seeds snap to the coarser search step.
  if [[ -n "${SEED_OVERRIDE[$id]:-}" ]]; then
    cand=$(( (cand + SUB_STEP / 2) / SUB_STEP * SUB_STEP ))
  else
    cand="$(round_subs "$cand")"
  fi
  local lo=0 hi=0 tried=" " p=1

  echo ""
  echo "#######################################################################"
  echo "# $id — ${TRACK_LABEL[$id]}"
  echo "#   seed ${cand} subscribers, up to $MAX_POINTS points"
  echo "#######################################################################"

  while [[ "$p" -le "$MAX_POINTS" ]]; do
    if [[ "$tried" == *" $cand "* ]]; then
      echo "  (candidate $cand already measured — search converged)"
      break
    fi
    tried="${tried}${cand} "

    run_point "$id" "$cand" "$p"

    # A harness failure (ssh, missing binary, port collision) says nothing about
    # capacity — backing the subscriber count off would just burn the remaining
    # runs producing nothing.  Stop and point at the error instead.
    case "$P_reason" in
      perf-test-exit-*|no-client-data|no-relay-metrics)
        echo ""
        echo "  ABORT: '$P_reason' is a harness failure, not a capacity limit."
        echo "         The underlying error is at the end of:"
        echo "           $P_run_dir/console.log"
        [[ -s "$P_run_dir/console.log" ]] && \
          tail -12 "$P_run_dir/console.log" | cut -f2- | sed 's/^/           | /'
        SWEEP_ABORT=1
        return 0
        ;;
    esac

    if [[ "$P_pass" -eq 1 ]]; then
      if [[ "$cand" -gt "$lo" ]]; then
        lo="$cand"
        BEST_SUBS[$id]="$cand"
        BEST_CPU[$id]="$P_cpu"
        BEST_MBPS[$id]="$R_ext_mbps"
        BEST_LAT[$id]="$C_lat_ivl_avg"
        BEST_DIR[$id]="runs/${id}-${cand}"
      fi
    else
      if [[ "$hi" -eq 0 || "$cand" -lt "$hi" ]]; then
        hi="$cand"
        FIRST_FAIL[$id]="$cand ($P_reason)"
      fi
    fi

    # Stop once the bracket is tighter than ~3% — another point wouldn't move
    # the answer more than run-to-run noise.
    if [[ "$lo" -gt 0 && "$hi" -gt 0 ]]; then
      if awk -v lo="$lo" -v hi="$hi" 'BEGIN { exit !((hi - lo) <= (lo * 0.03 > 100 ? lo * 0.03 : 100)) }'; then
        echo "  (bracket ${lo}..${hi} within 3% — stopping early)"
        break
      fi
    fi

    p=$((p + 1))
    [[ "$p" -gt "$MAX_POINTS" ]] && break

    cand="$(next_candidate "$cand" "$P_cpu" "$P_pass" "$P_reason" "$lo" "$hi")"
    if [[ -z "$cand" || "$cand" -le 0 ]]; then
      echo "  (no further candidate inside bracket ${lo}..${hi} — done)"
      break
    fi
    echo "  next candidate: $cand subscribers  (bracket: pass<=${lo}, fail>=${hi:-none})"
    if [[ "$DRY_RUN" == false ]]; then
      echo "  sleeping ${GAP}s before next run..."
      sleep "$GAP"
    fi
  done
}

# ── Preflight ─────────────────────────────────────────────────────────────────
# perf-test.sh rsyncs the perf client to the remote host over ssh (perf-test.sh:409)
# and, unlike the local case, never checks that the client binary exists first.
# Both failures surface only as a bare non-zero exit, so check them up front
# rather than after burning a run per profile.
preflight() {
  local fatal=0 err
  echo "Preflight:"

  local h
  for h in "${CLIENT_HOSTS[@]}"; do
    if err="$(ssh -o BatchMode=yes -o ConnectTimeout=10 "$h" true 2>&1)"; then
      echo "  ssh $h — OK"
    else
      echo "  ssh $h — FAILED (exit $?)"
      printf '      %s\n' "${err:-(no output)}"
      fatal=1
    fi
  done

  local bin moqbin
  bin="${RELAY_BIN:-$REPO/build/default/moqx}"
  moqbin="$MOQBIN_ARG"
  if [[ -z "$moqbin" && -f "$(dirname "$bin")/moqx-tools.env" ]]; then
    moqbin="$( . "$(dirname "$bin")/moqx-tools.env" >/dev/null 2>&1; printf '%s' "${MOQBIN:-}" )"
  fi
  if [[ -x "$bin" ]]; then
    echo "  relay binary — $bin"
  else
    echo "  relay binary — NOT FOUND: $bin"; fatal=1
  fi
  if [[ -n "$moqbin" && -x "$moqbin/moqperf_test_client" ]]; then
    echo "  perf client  — $moqbin/moqperf_test_client"
  else
    echo "  perf client  — NOT FOUND (moqbin='${moqbin:-unset}'); rsync to the"
    echo "                 remote host will fail. Pass --moqbin if this is wrong."
  fi

  if [[ "$fatal" -ne 0 ]]; then
    echo ""
    echo "Preflight failed — fix the above and re-run. Nothing was started."
    exit 1
  fi
  echo ""
}
[[ "$DRY_RUN" == false ]] && preflight

# ── Main ──────────────────────────────────────────────────────────────────────
SWEEP_START="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
SWEEP_ABORT=0
for id in ${TRACK_LIST//,/ }; do
  sweep_track "$id"
  [[ "$SWEEP_ABORT" -eq 1 ]] && break
  if [[ "$DRY_RUN" == false ]]; then
    echo "  sleeping ${GAP}s before next profile..."
    sleep "$GAP"
  fi
done

# ── Summary ───────────────────────────────────────────────────────────────────
{
  echo "moqx subscriber-capacity sweep"
  echo "  started:  $SWEEP_START"
  echo "  finished: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "  relay:    $(hostname) (${NPROC} cpus, ${IO_THREADS} io threads)"
  echo "  client:   $REMOTE_CLIENT (${THREADS} threads)"
  echo "  moqx:     $(git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo unknown)"
  echo "  criteria: 0 relay delivery-timeout resets, 0 client resets/failures,"
  echo "            relay CPU ('$CPU_METRIC') <= ${CPU_TARGET}% (+${CPU_TOLERANCE} tolerance)"
  echo "  run:      ${DURATION}s, ramp subs/5, delivery timeout ${DELIVERY_TIMEOUT}ms,"
  echo "            ${OBJECTS_PER_GROUP} objects/group, measured over ramp_end+${SETTLE}s .. end-${COOLDOWN}s"
  echo ""
  printf '%-11s %7s %10s %9s %10s %11s %10s  %s\n' \
    PROFILE KBPS MAX_SUBS "CPU%" EXT_MBPS LAT_AVG_MS FIRST_FAIL BEST_RUN
  for id in ${TRACK_LIST//,/ }; do
    printf '%-11s %7s %10s %9s %10s %11s %10s  %s\n' \
      "$id" "${TRACK_KBPS[$id]}" "${BEST_SUBS[$id]:-none}" "${BEST_CPU[$id]:--}" \
      "${BEST_MBPS[$id]:--}" "${BEST_LAT[$id]:--}" "${FIRST_FAIL[$id]:-none}" \
      "${BEST_DIR[$id]:--}"
  done
  echo ""
  echo "MAX_SUBS is the largest measured point that met every criterion; FIRST_FAIL"
  echo "is the smallest that did not, so the true capacity lies between them."
  echo ""
  echo "Per-point detail: summary.tsv / summary.json"
  echo "Raw logs:         runs/<profile>-<subs>/artifacts/"
} | tee "$OUT_DIR/summary.txt"

{
  echo "{"
  echo "  \"started\": \"$SWEEP_START\","
  echo "  \"finished\": \"$(date -u +%Y-%m-%dT%H:%M:%SZ)\","
  echo "  \"relay_host\": \"$(hostname)\","
  echo "  \"client_host\": \"$REMOTE_CLIENT\","
  echo "  \"nproc\": $NPROC,"
  echo "  \"moqx_commit\": \"$(git -C "$REPO" rev-parse --short HEAD 2>/dev/null || echo unknown)\","
  echo "  \"criteria\": { \"cpu_metric\": \"$CPU_METRIC\", \"cpu_target_pct\": $CPU_TARGET,"
  echo "                  \"cpu_tolerance_pct\": $CPU_TOLERANCE, \"delivery_timeout_ms\": $DELIVERY_TIMEOUT },"
  echo "  \"best\": {"
  sep=""
  for id in ${TRACK_LIST//,/ }; do
    printf '%s    "%s": { "track_kbps": %s, "max_subscribers": %s, "cpu_pct": %s, "ext_mbps": %s, "latency_ms": %s, "run": "%s" }' \
      "$sep" "$id" "${TRACK_KBPS[$id]}" "$(json_num "${BEST_SUBS[$id]:-}")" \
      "$(json_num "${BEST_CPU[$id]:-}")" "$(json_num "${BEST_MBPS[$id]:-}")" \
      "$(json_num "${BEST_LAT[$id]:-}")" "${BEST_DIR[$id]:-}"
    sep=$',\n'
  done
  echo ""
  echo "  },"
  echo "  \"points\": ["
  sep=""
  for f in ${RUN_JSONS[@]+"${RUN_JSONS[@]}"}; do
    printf '%s' "$sep"; sed 's/^/    /' "$f"; sep=","
  done
  echo ""
  echo "  ]"
  echo "}"
} > "$OUT_DIR/summary.json"

echo ""
echo "Sweep complete. Copy this directory back for analysis:"
echo "  $OUT_DIR"
