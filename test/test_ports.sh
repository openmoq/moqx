#!/usr/bin/env bash
# Central port registry for shell integration tests.
#
# Every test that binds a port must claim it here so tests can run in
# parallel without conflicts.  Ports are assigned in sequential pairs
# (UDP listener + admin HTTP).
#
# To add a new test:
#   1. Append a new block below, incrementing from the highest port used.
#   2. Source this file in your test: source "$(dirname "$0")/test_ports.sh"
#   3. Use the exported variables for your LISTEN_PORT / ADMIN_PORT.
#
# The Python harness reads this file too (test/lib/shellvars.py), so keep every
# entry a plain NAME=value assignment — no expansion, no command substitution.
#
# To verify no duplicate ports exist:
#   grep -Eo '[0-9]{4,5}' test/test_ports.sh | sort | uniq -d
#   (should print nothing)

# test_admin_info.sh
TEST_ADMIN_INFO_LISTEN=9660
TEST_ADMIN_INFO_ADMIN=9661

# test_admin_metrics.sh
TEST_ADMIN_METRICS_LISTEN=9662
TEST_ADMIN_METRICS_ADMIN=9663

# test_admin_tls.sh
TEST_ADMIN_TLS_LISTEN=9664
TEST_ADMIN_TLS_ADMIN=9665

# test_admin_cache_purge.sh
TEST_CACHE_PURGE_LISTEN=9666
TEST_CACHE_PURGE_ADMIN=9667

# test_admin_config.sh
TEST_ADMIN_CONFIG_LISTEN=9668
TEST_ADMIN_CONFIG_ADMIN=9669

# test_admin_connection_logs.sh
TEST_ADMIN_CONNECTION_LOGS_LISTEN=9670
TEST_ADMIN_CONNECTION_LOGS_ADMIN=9671

# test_admin_config_reload.sh (plus a QMUX listener serving a certificate)
TEST_CONFIG_RELOAD_LISTEN=9672
TEST_CONFIG_RELOAD_ADMIN=9673
TEST_CONFIG_RELOAD_QMUX=9674

# The remaining seven ports between the block above and the one below are free: they held
# test_relay_chain.sh and test_relay_hops_cycle.sh, which now allocate from the
# harness bases at the end of this file. Claim them before extending the range.

# test_admin_cache_purge_race.sh
TEST_CACHE_PURGE_RACE_RELAY=19678
TEST_CACHE_PURGE_RACE_ADMIN=19679

# test_qmux_relay.sh  (relay listener + admin, a throwaway dateserver listener,
# and a relay listener no service is bound to)
TEST_QMUX_RELAY_LISTEN=19680
TEST_QMUX_RELAY_ADMIN=19681
TEST_QMUX_DATESERVER_LISTEN=19682
TEST_QMUX_RELAY_ISOLATED_LISTEN=19683

# test_admin_track_metrics.sh
TEST_ADMIN_TRACK_METRICS_LISTEN=19684
TEST_ADMIN_TRACK_METRICS_ADMIN=19685

# test_admin_state.sh
TEST_ADMIN_STATE_LISTEN=19686
TEST_ADMIN_STATE_ADMIN=19687

# test_conformance.sh does NOT source this file — it self-assigns a random relay
# port inside the span below (base + RANDOM % 100, admin one above), so the
# whole span is spoken for and nothing here may allocate inside it. Recorded as
# variables rather than prose so the range is visible to the duplicate check.
TEST_CONFORMANCE_PORT_MIN=19700
TEST_CONFORMANCE_PORT_MAX=19799

# test/lib/moq_harness.py — each harness test gets its own base, and each
# h.relay() call takes the next ports counting up from it: one per listener,
# plus one for admin.
#
# These MUST be distinct per test: scripts/test.sh runs ctest --parallel, so
# harness tests execute concurrently. Sharing a base makes them fight over the
# same ports, and a relay can even pass its readiness check against another
# test's relay listening on the same admin port.
#
# Placed above the conformance span, not inside it. Each base starts a span of
# twenty ten-port slots, one per ctest variant (MOQ_HARNESS_PORT_SLOT), so the
# variants run in parallel. A slot fits five one-listener relays; h.relay()
# rejects a topology that needs more. Set HARNESS_BASE_PORT to override.
# Do not write literal port numbers in comments here: the duplicate check
# greps every number in this file and cannot tell a comment from an assignment.
TEST_HARNESS_CHAIN_BASE=20000
TEST_HARNESS_HOPS_BASE=20200
TEST_HARNESS_PYRAMID_BASE=20400
TEST_HARNESS_UPSTREAMS_BASE=20600
TEST_HARNESS_SIGHUP_BASE=20800
TEST_HARNESS_CLUSTER_BASE=21000
TEST_HARNESS_LISTENER_SERVICES_BASE=21200
TEST_HARNESS_SERVICE_ROUTING_BASE=21400
TEST_HARNESS_REOPEN_LOGS_BASE=21600
TEST_HARNESS_FABRIC_RESTART_BASE=21800
TEST_HARNESS_FABRIC_PUBLISHER_MOVES_BASE=22000
TEST_HARNESS_FABRIC_FANOUT_BASE=22200
TEST_HARNESS_GOAWAY_BASE=22400
TEST_HARNESS_ADMIN_DRAIN_BASE=22600
TEST_HARNESS_MULTI_PUBLISHER_BASE=22800
TEST_HARNESS_MOSH_PUBLISH_HOPS_BASE=23000
TEST_HARNESS_MOSH_PUBLISHER_MOVES_BASE=23200
TEST_HARNESS_MOSH_SHARED_LINKS_BASE=23400
TEST_HARNESS_MOSH_PASS_THROUGH_BASE=23600
TEST_HARNESS_MOSH_TWO_SOURCES_END_BASE=23800
TEST_HARNESS_MOSH_REDUNDANCY_BASE=24000
TEST_HARNESS_MOSH_SOURCE_LIMIT_BASE=24200
TEST_HARNESS_MOSH_SOURCE_SET_BASE=24400
TEST_HARNESS_MOSH_SOURCE_COST_BASE=24600
TEST_HARNESS_MOSH_REROUTE_BASE=24800
TEST_HARNESS_MOSH_SOURCE_SET_GROWS_BASE=25000
TEST_HARNESS_MOSH_RING_BASE=25200
TEST_HARNESS_MOSH_TWO_PUBLISHES_BASE=25400
TEST_HARNESS_MOSH_PATH_FAILS_BASE=25600
