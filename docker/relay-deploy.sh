#!/usr/bin/env bash
# Shared relay deploy core — used by both ci-main (auto-deploy on main) and
# deploy-relay (manual workflow_dispatch), so the two never drift.
#
# Copies docker/ to RELAY_DIR, writes its .env, (re)creates the relay — plus the
# stats stack when ENABLE_STATS=true — and runs a health check. Cert/DNS/GHCR-login
# and any restart-only or image-tag logic stay in the calling workflow.
#
# Inputs (env vars):
#   DOMAIN            (required) relay hostname / cert name
#   RELAY_DIR         (default ~/moqx-relay) where compose runs from, outside the
#                     runner's workspace
#   RELAY_PORT        (default 4433)
#   ADMIN_PORT        (default 8000)
#   MOQX_LOGGING      (optional) folly XLOG config; empty = baseline INFO
#   MOQX_CC, MOQX_PICO_CC
#                     (optional) congestion control overrides, see entrypoint.sh;
#                     empty = entrypoint default
#   MOQX_BBR_SKIP_PROBE_RTT (optional) mvfst bbr: skip PROBE_RTT while app-limited;
#                     empty = true
#   MOQX_BATCH_WRITES (optional) mvfst batch_writes_across_connections: true or
#                     false, any case; empty = false
#   MOQX_QLOG_SAMPLE  (optional) fraction of new mvfst connections to qlog;
#                     empty = off
#   PULL_IMAGE        (optional) full image ref to `docker pull` + retag :latest.
#                     Empty → `docker compose pull` (compose's pinned :latest).
#   ENABLE_STATS      "true" → stats stack
#   STATS_USER, STATS_PASSWORD, GRAFANA_ADMIN_PASSWORD   (required when stats on)
#   CRASH_WATCH       "true" → install/refresh the host crash watcher (crash/)
#   CRASH_GH_TOKEN    (optional) token with Issues write on openmoq/crash-report,
#                     where the watcher files issues; empty → crash reports stay
#                     on the host
#   CRASH_SLACK_WEBHOOK_URL (optional) Slack webhook for new crash issues
set -euo pipefail
cd "$(dirname "$0")"        # docker/

# Other jobs check out over the workspace, deleting .env and replacing the files
# the containers mount, so compose runs from a copy.
RELAY_DIR="${RELAY_DIR:-$HOME/moqx-relay}"
mkdir -p "$RELAY_DIR/docker" "$RELAY_DIR/tools"
if ! [ "$PWD" -ef "$RELAY_DIR/docker" ]; then
  cp -a ./. "$RELAY_DIR/docker/"
  cp -a ../tools/metrics-dashboard.html "$RELAY_DIR/tools/"
fi
cd "$RELAY_DIR/docker"

RELAY_PORT="${RELAY_PORT:-4433}"
ADMIN_PORT="${ADMIN_PORT:-8000}"

# The override check compares against lowercase true.
MOQX_BATCH_WRITES="${MOQX_BATCH_WRITES:-false}"
MOQX_BATCH_WRITES="${MOQX_BATCH_WRITES,,}"
case "$MOQX_BATCH_WRITES" in
  true|false) export MOQX_BATCH_WRITES ;;
  *) echo "::error::MOQX_BATCH_WRITES must be true or false, got '${MOQX_BATCH_WRITES}'" >&2; exit 1 ;;
esac

# ── docker/.env ──────────────────────────────────────────────────────────────
{
  echo "DOMAIN=${DOMAIN}"
  echo "CERTBOT_EMAIL=gmarzot@openmoq.org"
  echo "MOQX_PORT=${RELAY_PORT}"
  echo "MOQX_ADMIN_PORT=${ADMIN_PORT}"
  echo "MOQX_LOGGING=${MOQX_LOGGING:-}"
  echo "MOQX_CC=${MOQX_CC:-}"
  echo "MOQX_PICO_CC=${MOQX_PICO_CC:-}"
  echo "MOQX_BBR_SKIP_PROBE_RTT=${MOQX_BBR_SKIP_PROBE_RTT:-true}"
  echo "MOQX_BATCH_WRITES=${MOQX_BATCH_WRITES}"
  echo "MOQX_QLOG_SAMPLE=${MOQX_QLOG_SAMPLE:-}"
  echo "MOQX_CPUS=$(nproc)"
  echo "MOQX_THREADS=$(nproc)"
} > .env

PROFILE_ARGS=""
if [ "${ENABLE_STATS:-}" = "true" ]; then
  PROFILE_ARGS="--profile stats"
  {
    echo "STATS_USER=${STATS_USER}"
    echo "STATS_PASSWORD=${STATS_PASSWORD}"
    echo "GRAFANA_ADMIN_PASSWORD=${GRAFANA_ADMIN_PASSWORD}"
    # CI runner has the disk; let the 365d time limit bound history at 3s/5s.
    echo "PROMETHEUS_RETENTION_SIZE=20GB"
    # Demo/debug box: fresh namespace discovery (compose default is 10s).
    echo "MOQX_TARGETS_INTERVAL=${MOQX_TARGETS_INTERVAL:-5}"
  } >> .env
fi

# Host provisioning (kernel tuning + firewall) is done once by setup-host.sh, not
# on every deploy. Warn (don't fail) if it looks unapplied so a fresh host stands out.
if [ "$(cat /proc/sys/net/core/wmem_max 2>/dev/null || echo 0)" -lt 16777216 ]; then
  echo "::warning::Host looks unprovisioned (net.core.wmem_max < 16 MiB). Run: sudo bash docker/setup-host.sh"
fi

# ── crash watcher ────────────────────────────────────────────────────────────
# A host service, not a compose service: it keeps running while the relay is
# recreated below, so a crash during shutdown is caught too.
install_if_changed() {  # src dst mode; succeeds only if dst was replaced
  if sudo cmp -s "$1" "$2"; then return 1; fi
  sudo install -D -m "$3" "$1" "$2" || exit 1
}
if [ "${CRASH_WATCH:-}" = "true" ]; then
  if [ "$(cat /proc/sys/kernel/core_pattern)" != "/var/coredumps/core.%e.%p.%t" ]; then
    echo "::warning::Relay core dumps are off (kernel.core_pattern). Run: sudo bash docker/setup-host.sh"
  fi
  env_file=$(mktemp)
  printf 'GH_REPO=%s\nGH_TOKEN=%s\nCRASH_HOST=%s\nSLACK_WEBHOOK_URL=%s\n' "${GITHUB_REPOSITORY:-openmoq/moqx}" "${CRASH_GH_TOKEN:-}" "$DOMAIN" "${CRASH_SLACK_WEBHOOK_URL:-}" > "$env_file"
  changed=false
  install_if_changed crash/crash-watch.py /usr/local/libexec/moqx-crash/crash-watch.py 0755 && changed=true
  install_if_changed crash/moqx-crash-watch.service /etc/systemd/system/moqx-crash-watch.service 0644 && changed=true
  install_if_changed "$env_file" /etc/moqx-crash/env 0600 && changed=true
  rm -f "$env_file"
  if $changed || ! systemctl is-active --quiet moqx-crash-watch; then
    sudo systemctl daemon-reload
    sudo systemctl enable --quiet moqx-crash-watch
    sudo systemctl restart moqx-crash-watch
  fi
  echo "==> Crash watcher: $(systemctl is-active moqx-crash-watch)"
fi

# ── pull + (re)create ────────────────────────────────────────────────────────
if [ -n "${PULL_IMAGE:-}" ]; then
  docker pull "$PULL_IMAGE"
  # compose pins :latest — make the pulled tag the local :latest.
  [ "${PULL_IMAGE##*:}" != "latest" ] && docker tag "$PULL_IMAGE" "${PULL_IMAGE%%:*}:latest"
else
  docker compose pull
fi

# Recreate the relay alone (SIGTERM, up to stop_grace_period) so clients wait only
# for its restart; the other services follow once it answers.
# Same-named containers from outside the compose project would block it.
for c in moqx logmon; do
  if docker container inspect "$c" >/dev/null 2>&1 &&
     [ "$(docker container inspect -f '{{index .Config.Labels "com.docker.compose.project"}}' "$c")" != moqx ]; then
    docker stop "$c" >/dev/null && docker rm "$c"
  fi
done

# Follow the old relay's log through shutdown, by ID so a late follower cannot
# attach to the new relay; it is reported once the new relay answers or fails.
since=$(date -u +%Y-%m-%dT%H:%M:%S.%NZ)
stoplog=$(mktemp)
follower=
trap 'rm -f "$stoplog"; [ -z "$follower" ] || kill "$follower" 2>/dev/null || true' EXIT
if old_id=$(docker container inspect -f '{{.Id}}' moqx 2>/dev/null); then
  docker logs --follow --since "$since" "$old_id" > "$stoplog" 2>&1 &
  follower=$!
fi

echo "==> Recreating relay on ${DOMAIN}:${RELAY_PORT}..."
docker compose ${PROFILE_ARGS} up -d --no-deps --force-recreate moqx

# Old relay: time from SIGTERM to exit, exit code, and its log from the stop.
report_old_relay() {
  [ -z "$follower" ] || wait "$follower" || true
  read -r stop_ms rc < <(docker events --since "$since" --until "$(date +%s.%N)" \
    --filter container=moqx --filter event=kill --filter event=die \
    --format '{{.TimeNano}} {{.Action}} {{index .Actor.Attributes "exitCode"}}' |
    awk '$2 == "kill" && !t { t = $1 } $2 == "die" { printf "%s %s\n", (t ? int(($1 - t) / 1e6) : "?"), $3; exit }') || true
  if [ -n "${rc:-}" ]; then
    echo "==> Old relay stopped in ${stop_ms} ms, exit code ${rc}. Its log from the stop:"
    awk '/Received signal/ { on = 1 } on && n++ < 20' "$stoplog"
    [ "$rc" != 137 ] || echo "::warning::Relay was killed at the end of stop_grace_period"
  fi
}

# Recreate the other services so edits to their mounted files apply; nginx must
# restart after the relay, since it resolves moqx's address only at startup.
recreate_others() {
  mapfile -t OTHERS < <(docker compose ${PROFILE_ARGS} config --services | grep -vx moqx)
  echo "==> Recreating ${OTHERS[*]}..."
  docker compose ${PROFILE_ARGS} up -d --no-deps --force-recreate --remove-orphans "${OTHERS[@]}"
}

# ── health check ─────────────────────────────────────────────────────────────
for i in $(seq 1 30); do
  curl -sf "http://127.0.0.1:${ADMIN_PORT}/info" >/dev/null 2>&1 && break
  sleep 1
  if [ "$i" -eq 30 ]; then
    echo "::error::Admin endpoint did not respond within 30s"
    docker compose logs moqx
    report_old_relay || true
    recreate_others || true
    exit 1
  fi
done
echo "==> Relay running: $(curl -sf http://127.0.0.1:${ADMIN_PORT}/info)"
report_old_relay

# ── other services ───────────────────────────────────────────────────────────
recreate_others

# ── override check ───────────────────────────────────────────────────────────
# Compare the relay's live config with the requested settings; fail on mismatch.
curl -sf "http://127.0.0.1:${ADMIN_PORT}/config" | python3 -c '
import json, os, sys
cfg = json.load(sys.stdin)
want = {
    "mvfst": (os.environ.get("MOQX_CC") or "bbr2",
              (os.environ.get("MOQX_BBR_SKIP_PROBE_RTT") or "true") == "true"),
    "picoquic": (os.environ.get("MOQX_PICO_CC") or "bbr", None),
}
ok = True
for l in cfg["listeners"]:
    if l["quic_stack"] not in want:
        continue
    name = l["name"]
    cc, skip = want[l["quic_stack"]]
    got_cc = l["quic"]["cc_algo"]
    got_skip = l["mvfst"]["bbr"]["probe_rtt_disabled_if_app_limited"]
    extra = "" if skip is None else f" probe_rtt_disabled_if_app_limited={str(got_skip).lower()}"
    print(f"==> {name}: cc_algo={got_cc}{extra}")
    if got_cc != cc or (skip is not None and got_skip != skip):
        print(f"::error::{name} is not running the requested congestion control")
        ok = False
want_batch = os.environ.get("MOQX_BATCH_WRITES") == "true"
for l in cfg["listeners"]:
    if l["quic_stack"] != "mvfst":
        continue
    name = l["name"]
    got_batch = l["mvfst"].get("batch_writes_across_connections", False)
    print(f"==> {name}: batch_writes_across_connections={str(got_batch).lower()}")
    if got_batch != want_batch:
        print(f"::error::{name} is not running the requested write batching")
        ok = False
want_qlog = float(os.environ.get("MOQX_QLOG_SAMPLE") or 0)
qlog = (cfg.get("logging") or {}).get("qlog") or {}
got_qlog = qlog.get("sample_rate", 0.0)
qdir = qlog.get("dir", "-")
print(f"==> qlog: sample_rate={got_qlog:g} dir={qdir}")
if abs(got_qlog - want_qlog) > 1e-6:
    print("::error::relay is not running the requested qlog sample rate")
    ok = False
sys.exit(0 if ok else 1)
'
