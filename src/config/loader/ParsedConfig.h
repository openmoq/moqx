/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <rfl.hpp>
#include <rfl/yaml.hpp>

namespace openmoq::moqx::config {

// Note: fields wrapped in rfl::Description<"...", T> expose a .value() accessor
// that unwraps the Description wrapper — this is NOT std::optional::value().
// For optional fields the type is rfl::Description<"...", std::optional<T>>,
// so .value() returns the std::optional, and a second .value() or
// .value_or() unwraps the optional itself.

struct ParsedSocketConfig {
  rfl::Description<"Bind address", std::string> address;
  rfl::Description<"Listen port, 1-65535", uint16_t> port;
};

struct ParsedUdpConfig {
  rfl::Description<"Socket configuration", ParsedSocketConfig> socket;
};

struct ParsedListenerTlsConfig {
  rfl::Description<"Path to TLS certificate file", std::optional<std::string>> cert_file;
  rfl::Description<"Path to TLS private key file", std::optional<std::string>> key_file;
  rfl::Description<
      "Path to a PKCS#12 bundle (.p12/.pfx) carrying the cert chain + private key; "
      "mutually exclusive with cert_file/key_file. Decrypted in memory (key never hits disk).",
      std::optional<std::string>>
      pkcs12_file;
  rfl::Description<
      "Inline PKCS#12 password (discouraged; prefer pkcs12_password_file). Empty for "
      "password-less bundles.",
      std::optional<std::string>>
      pkcs12_password;
  rfl::Description<
      "Path to a file containing the PKCS#12 password (preferred over inline).",
      std::optional<std::string>>
      pkcs12_password_file;
  rfl::Description<
      "Name of an environment variable holding the PKCS#12 password (cloud-vault "
      "friendly: the secret stays out of the config file). Errors if the variable is unset.",
      std::optional<std::string>>
      pkcs12_password_env;
  rfl::Description<"Insecure mode, use default compiled-in cert", bool> insecure;
};

struct ParsedAdminTlsConfig {
  rfl::Description<"Path to TLS certificate file", std::optional<std::string>> cert_file;
  rfl::Description<"Path to TLS private key file", std::optional<std::string>> key_file;
  rfl::Description<
      "Path to a PKCS#12 bundle (.p12/.pfx) carrying the cert chain + private key; "
      "mutually exclusive with cert_file/key_file. Decrypted in memory (key never hits disk).",
      std::optional<std::string>>
      pkcs12_file;
  rfl::Description<
      "Inline PKCS#12 password (discouraged; prefer pkcs12_password_file). Empty for "
      "password-less bundles.",
      std::optional<std::string>>
      pkcs12_password;
  rfl::Description<
      "Path to a file containing the PKCS#12 password (preferred over inline).",
      std::optional<std::string>>
      pkcs12_password_file;
  rfl::Description<
      "Name of an environment variable holding the PKCS#12 password (cloud-vault "
      "friendly: the secret stays out of the config file). Errors if the variable is unset.",
      std::optional<std::string>>
      pkcs12_password_env;
  rfl::Description<"ALPN protocol list", std::optional<std::vector<std::string>>> alpn;
};

struct ParsedQuicConfig {
  // Flow control
  rfl::Description<
      "Connection flow control window in bytes (default: 64MB)",
      std::optional<uint64_t>>
      max_data;
  rfl::Description<
      "Per-stream flow control window in bytes (default: 16MB)",
      std::optional<uint64_t>>
      max_stream_data;
  rfl::Description<"Max concurrent unidirectional streams (default: 8192)", std::optional<uint64_t>>
      max_uni_streams;
  rfl::Description<"Max concurrent bidirectional streams (default: 16)", std::optional<uint64_t>>
      max_bidi_streams;

  // Transport settings
  rfl::Description<"Idle timeout in milliseconds (default: 30000)", std::optional<uint64_t>>
      idle_timeout_ms;
  rfl::Description<
      "Max ACK delay in microseconds (default: 25000, QUIC spec default); "
      "mvfst ignores this field (logs DBG1 if set)",
      std::optional<uint32_t>>
      max_ack_delay_us;
  rfl::Description<"Min ACK delay in microseconds (default: 1000)", std::optional<uint32_t>>
      min_ack_delay_us;
  rfl::Description<"Default stream priority (default: 2)", std::optional<uint8_t>>
      default_stream_priority;
  rfl::Description<"Default datagram priority (default: 1)", std::optional<uint8_t>>
      default_datagram_priority;
  rfl::Description<
      "Congestion control algorithm (default: bbr; bbr3 on mvfstr). "
      "picoquic: bbr, bbr1, c4, cubic, dcubic, fast, newreno, prague, reno. "
      "mvfst: bbr, bbr2, bbr2modular, bbr3, copa, cubic, newreno, none. "
      "mvfstr: bbr3, cubic, newreno.",
      std::optional<std::string>>
      cc_algo;
  rfl::Description<
      "File holding the stateless reset secret as 64 hex digits (32 bytes), e.g. from "
      "`openssl rand -hex 32`. Keeps stateless resets valid across restarts, so clients "
      "notice a restart at their next packet. Default: a random secret at each start.",
      std::optional<std::string>>
      stateless_reset_secret_file;
};

// mvfst-specific transport tunables organised by CC algorithm.
// General fields (max_cwnd_in_mss, GSO/GRO) sit directly at the mvfst: level.
// CC-specific tunables are nested under mvfst: <algo>: blocks.
// All fields are optional; absent = use MvfstConfig defaults.
struct ParsedMvfstConfig {
  rfl::Description<
      "Maximum congestion window in MSS (default: 860000 = quic::kLargeMaxCwndInMss). "
      "Applies to all CC algorithms.",
      std::optional<uint64_t>>
      max_cwnd_in_mss;
  rfl::Description<
      "Enable pacing (default: true). "
      "Required for bbr, bbr2, bbr2modular and bbr3; optional for copa and cubic; "
      "ignored (always off) for newreno and none.",
      std::optional<bool>>
      pacing_enabled;
  rfl::Description<
      "Enable GSO (Generic Segmentation Offload) for packet segmentation (default: true). "
      "Requires kernel GSO support. Falls back to sendmmsg automatically if GSO is "
      "unavailable at runtime. Disable only on kernels or VMs where GSO is advertised "
      "but broken.",
      std::optional<bool>>
      enable_gso;
  rfl::Description<
      "Max packets written per connection per event-loop iteration (default: 48). "
      "Written to both maxBatchSize and writeConnectionDataPacketsLimit so the cap "
      "applies in all batching modes.",
      std::optional<uint32_t>>
      max_conn_packets_sent_per_loop;
  rfl::Description<
      "Use recvmmsg for batch receives in QuicServerWorker (default: true). "
      "Enables the recvmmsg kernel call to read multiple UDP packets per syscall, "
      "reducing overhead at high packet rates.",
      std::optional<bool>>
      use_recvmmsg;
  rfl::Description<
      "Max incoming packets processed per event-loop read callback. "
      "0 = unlimited. Default 64.",
      std::optional<uint16_t>>
      max_server_recv_packets_per_loop;
  rfl::Description<
      "Number of UDP GRO (Generic Receive Offload) buffers. "
      "1 = disabled (default). Values > 1 enable kernel-side packet coalescing: "
      "up to max value packets are merged per recvmsg call, reducing syscall "
      "overhead at high packet rates. Max 64. Requires kernel GRO support.",
      std::optional<uint32_t>>
      num_gro_buffers;
  rfl::Description<
      "Ignore the peer's path MTU and send full-size (max UDP payload) packets "
      "(default: false). Useful for testing or controlled networks where the "
      "path MTU is known; leave off to respect PMTU discovery.",
      std::optional<bool>>
      ignore_path_mtu;
  rfl::Description<
      "Adapt the loss detection time threshold after spurious losses (default: "
      "false). Under delay jitter, a fixed 5/4 RTT threshold declares late packets "
      "lost and throttles the congestion controller.",
      std::optional<bool>>
      adaptive_loss_time_threshold;

  // BBR (BBR1) congestion control tunables.
  // conservative_recovery is shared with BBR2 — set it here when using either.
  struct ParsedBBR {
    rfl::Description<
        "Enter conservative recovery on loss (also applies to BBR2).",
        std::optional<bool>>
        conservative_recovery;
    rfl::Description<"Use a large cwnd during PROBE_RTT.", std::optional<bool>>
        large_probe_rtt_cwnd;
    rfl::Description<
        "Estimate ACK aggregation in STARTUP for more aggressive cwnd growth.",
        std::optional<bool>>
        enable_ack_aggregation_in_startup;
    rfl::Description<"Skip PROBE_RTT rounds when the sender is app-limited.", std::optional<bool>>
        probe_rtt_disabled_if_app_limited;
    rfl::Description<"Drain cwnd to the estimated BDP after STARTUP.", std::optional<bool>>
        drain_to_target;
  };

  // BBR2-specific congestion control tunables.
  // Also set bbr.conservative_recovery if you want conservative recovery with BBR2.
  struct ParsedBBR2 {
    rfl::Description<
        "Ignore long-term inflight samples when estimating bandwidth.",
        std::optional<bool>>
        ignore_inflight_long_term;
    rfl::Description<"Ignore short-term bandwidth samples.", std::optional<bool>> ignore_short_term;
    rfl::Description<"Exit STARTUP on packet loss (default: true).", std::optional<bool>>
        exit_startup_on_loss;
    rfl::Description<"Allow cwnd recovery inside STARTUP (default: true).", std::optional<bool>>
        enable_recovery_in_startup;
    rfl::Description<
        "Allow cwnd recovery during PROBE_BW and PROBE_RTT states (default: true).",
        std::optional<bool>>
        enable_recovery_in_probe_states;
    rfl::Description<"Coexist with Reno/Cubic flows (halve cwnd on loss).", std::optional<bool>>
        enable_reno_coexistence;
    rfl::Description<"Pace the initial cwnd instead of sending it as a burst.", std::optional<bool>>
        pace_init_cwnd;
    rfl::Description<
        "Override the PROBE_BW cruise pacing gain; -1 = use BBR2 default (~1.0).",
        std::optional<float>>
        override_cruise_pacing_gain;
    rfl::Description<
        "Override the PROBE_BW cruise cwnd gain; -1 = use BBR2 default (~2.0).",
        std::optional<float>>
        override_cruise_cwnd_gain;
    rfl::Description<
        "Override the STARTUP pacing gain; -1 = use BBR2 default (~2.77).",
        std::optional<float>>
        override_startup_pacing_gain;
    rfl::Description<
        "Beta used to reduce the short-term bandwidth estimate; 0 = use BBR2 default.",
        std::optional<float>>
        override_bw_short_beta;
  };

  // Cubic congestion control tunables.
  struct ParsedCubic {
    rfl::Description<
        "Use additive cwnd increase instead of multiplicative after HyStart exit.",
        std::optional<bool>>
        additive_increase_after_hystart;
    rfl::Description<"Only grow cwnd when the connection is cwnd-limited.", std::optional<bool>>
        only_grow_cwnd_when_limited;
    rfl::Description<
        "Leave headroom below cwnd for the OS send buffer when cwnd-limited.",
        std::optional<bool>>
        leave_headroom_for_cwnd_limited;
  };

  // Copa congestion control tunables.
  struct ParsedCopa {
    rfl::Description<
        "Delta parameter controlling the target utilisation (moqx default: 0.05).",
        std::optional<double>>
        delta_param;
  };

  // L4S tunables (usable alongside any ECN-aware CC algorithm).
  struct ParsedL4S {
    rfl::Description<"ECN CE marking threshold target (0 = disabled).", std::optional<float>>
        ce_target;
  };

  rfl::Description<
      "BBR congestion control tunables. conservative_recovery also applies to BBR2.",
      std::optional<ParsedBBR>>
      bbr;
  rfl::Description<"BBR2-specific congestion control tunables.", std::optional<ParsedBBR2>> bbr2;
  rfl::Description<"Cubic congestion control tunables.", std::optional<ParsedCubic>> cubic;
  rfl::Description<"Copa congestion control tunables.", std::optional<ParsedCopa>> copa;
  rfl::Description<
      "L4S tunables (ECN CE target). Usable alongside any ECN-aware CC algorithm.",
      std::optional<ParsedL4S>>
      l4s;
  rfl::Description<
      "UDP socket send and receive buffer size in bytes. Default: 0 (use MoQServer built-in "
      "default of 1 MB). Increase to reduce EAGAIN errors under high fan-out burst load.",
      std::optional<uint64_t>>
      udp_socket_buffer_bytes;
  rfl::Description<
      "HTTP/3 transaction idle timeout in ms; ends idle WebTransport sessions. "
      "Default: 0 (none). At most a year (31536000000).",
      std::optional<uint64_t>>
      h3_txn_timeout_ms;
};

// mvfstr stack tunables (quic_stack: mvfstr). All fields are optional; absent = use MvfstrConfig
// defaults.
struct ParsedMvfstrConfig {
  rfl::Description<
      "Kernel release pacing through SO_TXTIME and fq (default: auto). auto: on when every routed "
      "egress device has fq; on: required, the listener fails to start without it; off: userspace "
      "pacing.",
      std::optional<rfl::Literal<"auto", "on", "off">>>
      txtime;
  rfl::Description<
      "How far ahead of its release time a packet may be built under kernel release, in "
      "microseconds (default: 2000; at most 1000000).",
      std::optional<uint32_t>>
      build_horizon_us;
  rfl::Description<
      "How long the socket may hold built packets under kernel release so that one sendmmsg "
      "carries those of many connections, in microseconds (default: 0 = off; at most 1000000).",
      std::optional<uint32_t>>
      release_hold_us;
  rfl::Description<"Pace sends (default: true; required with cc_algo bbr3).", std::optional<bool>>
      pacing;
  rfl::Description<
      "How datagrams reach the worker that holds their connection (default: cid). cid: steer by "
      "connection ID, migration allowed; tuple: the kernel's reuseport hash, migration off.",
      std::optional<rfl::Literal<"cid", "tuple">>>
      steering;
  rfl::Description<
      "Time the mvfstr listeners of an IO thread may run per event-loop iteration of that "
      "thread, in microseconds (default: 250). The listeners of a thread share one budget, sized "
      "by the first of them with a nonzero value that starts there. 0 = none of the listener's "
      "own: its work is not counted, but once the thread's budget is spent it waits for the next "
      "iteration with the rest; with 0 on every mvfstr listener, no limit. At most 1000000.",
      std::optional<uint32_t>>
      work_budget_us;
  rfl::Description<
      "UDP socket send and receive buffer size in bytes, read back and logged "
      "(default: 16777216; 0 = the default; at most 2147483647).",
      std::optional<uint64_t>>
      udp_socket_buffer_bytes;
  rfl::Description<
      "Send datagrams at the peer's maximum UDP payload, at most 1452 bytes, once its transport "
      "parameters are processed, instead of 1232 (default: false).",
      std::optional<bool>>
      ignore_path_mtu;
  rfl::Description<
      "Messages per sendmmsg call (default: 64, at most 65535).",
      std::optional<uint32_t>>
      tx_batch;
  rfl::Description<"Transmit slots per worker (default: 2048).", std::optional<uint32_t>> tx_slots;
  rfl::Description<
      "Unsent bytes a connection may queue on its socket, in KiB (default: 128).",
      std::optional<uint32_t>>
      max_unsent_kb;
  rfl::Description<
      "Messages per recvmmsg call (default: 32, at most 65535).",
      std::optional<uint32_t>>
      rx_batch;
  rfl::Description<"UDP GSO (default: true).", std::optional<bool>> gso;
  rfl::Description<"UDP GRO (default: false).", std::optional<bool>> gro;
  rfl::Description<"Maximum congestion window in MSS (default: 860000).", std::optional<uint64_t>>
      max_cwnd_in_mss;
  rfl::Description<
      "Unshared write segments shorter than this many bytes are copied instead of referenced "
      "(default: 256; at most 65527).",
      std::optional<uint32_t>>
      inline_copy_threshold;
};

// Named proxygen_qmux (not bare "qmux") so a second qmux impl can be added later.
using ParsedQuicStack = rfl::Literal<"mvfst", "picoquic", "proxygen_qmux", "mvfstr">;

// A listener as written under its name in `listeners`.
struct ParsedListenerEntry {
  rfl::Description<"UDP/QUIC transport config", ParsedUdpConfig> udp;
  rfl::Description<"TLS configuration", ParsedListenerTlsConfig> tls;
  rfl::Description<
      "Deprecated and ignored: listeners accept WebTransport on every path, and services' match "
      "rules route by path",
      std::optional<std::string>>
      endpoint;
  rfl::Description<
      "MOQT draft versions: any of 16, 18, 22 in server preference order (empty = default 16)",
      std::optional<std::vector<uint32_t>>>
      moqt_versions;
  rfl::Description<"QUIC stack to use (default: mvfst)", std::optional<ParsedQuicStack>> quic_stack;
  rfl::Description<
      "QUIC transport settings (overrides listener_defaults.quic)",
      std::optional<ParsedQuicConfig>>
      quic;
  rfl::Description<
      "mvfst-specific CC tunables (overrides listener_defaults.mvfst; mvfst stack only)",
      std::optional<ParsedMvfstConfig>>
      mvfst;
  rfl::Description<
      "mvfstr-specific tunables (overrides listener_defaults.mvfstr; mvfstr stack only)",
      std::optional<ParsedMvfstrConfig>>
      mvfstr;
};

// A listener with its name. Not read from the file as is: see ParsedListeners.
struct ParsedListenerConfig : ParsedListenerEntry {
  rfl::Description<"Listener name", std::string> name;
};

// Deprecated: an entry of the list form of `listeners`.
struct ParsedDeprecatedListenerListEntry {
  rfl::Description<"Deprecated: key the listener by its name instead", std::string> name;
  rfl::Flatten<ParsedListenerEntry> listener;
};

// `listeners` accepts a map keyed by listener name, or the deprecated list form.
// Reading normalizes both into this list, in file order; writing emits the map.
class ParsedListeners : public std::vector<ParsedListenerConfig> {
public:
  using ReflectionType = rfl::
      Variant<rfl::Object<ParsedListenerEntry>, std::vector<ParsedDeprecatedListenerListEntry>>;

  ParsedListeners() = default;
  // Throws std::invalid_argument on an empty name; reflect-cpp reports it as a
  // parse error.
  explicit ParsedListeners(ReflectionType listeners);
  ReflectionType reflection() const;

  // True when read from the deprecated list form.
  bool listForm() const { return listForm_; }

private:
  bool listForm_{false};
};

struct ParsedCacheConfig {
  rfl::Description<"Enable relay cache", std::optional<bool>> enabled;
  rfl::Description<"Max cached tracks, ignored when disabled", std::optional<uint32_t>> max_tracks;
  rfl::Description<"Max cached groups per track, ignored when disabled", std::optional<uint32_t>>
      max_groups_per_track;
  rfl::Description<
      "Max total cache size in megabytes across all tracks. Default: 16. 0 is invalid. "
      "Ignored when cache is disabled.",
      std::optional<uint32_t>>
      max_cached_mb;
  rfl::Description<
      "Eviction batch floor in kilobytes: when the cache exceeds the byte limit, "
      "evict LRU tracks until usage falls to max_cached_mb - min_eviction_kb. "
      "Default: 64. Ignored when cache is disabled.",
      std::optional<uint32_t>>
      min_eviction_kb;
  rfl::Description<
      "Maximum cache duration (seconds) for any track; clamps publisher-set values. "
      "Also used as the default for tracks without a publisher-set duration when "
      "default_max_cache_duration_s is absent. Default: 86400 (1 day). 0 is invalid. "
      "Ignored when cache is disabled.",
      std::optional<uint32_t>>
      max_cache_duration_s;
  rfl::Description<
      "Default max cache duration (seconds) for tracks without a publisher-set cache duration. "
      "Absent: use max_cache_duration_s as the default. "
      "0: opt-in-only — do not cache tracks unless the publisher sets a cache duration. "
      "N: use N seconds as the default for tracks without a publisher-set cache duration. "
      "Ignored when cache is disabled.",
      std::optional<uint32_t>>
      default_max_cache_duration_s;
};

struct ParsedAdminAccessLogSink {
  rfl::Description<"Sink name, from logging.access_log.sinks", std::string> name;
  rfl::Description<"Write only failed admin requests (default: false)", std::optional<bool>>
      errors_only;
};

struct ParsedAdminAccessLogConfig {
  rfl::Description<
      "Access log sinks that admin requests go to",
      std::vector<ParsedAdminAccessLogSink>>
      sinks;
};

struct ParsedAdminConfig {
  rfl::Description<"HTTP admin server port, 1-65535", uint16_t> port;
  rfl::Description<"Bind address", std::string> address;
  rfl::Description<"Allow plain HTTP (mutually exclusive with tls)", bool> plaintext;
  rfl::Description<"TLS configuration", std::optional<ParsedAdminTlsConfig>> tls;
  rfl::Description<
      "Enable per-track counting and the /metrics/track endpoint (default false)",
      std::optional<bool>>
      track_metrics_enabled;
  rfl::Description<
      "Max tracks /metrics/track reports when the request omits limit (default 10)",
      std::optional<uint32_t>>
      track_metrics_endpoint_default_limit;
  rfl::Description<
      "Ceiling on the limit parameter accepted by /metrics/track (default 1000)",
      std::optional<uint32_t>>
      track_metrics_endpoint_max_limit;
  rfl::Description<
      "Also write admin requests to access log sinks (default: only the relay's own log)",
      std::optional<ParsedAdminAccessLogConfig>>
      access_log;
};

struct ParsedUpstreamTlsConfig {
  rfl::Description<"Skip TLS certificate verification (dev only)", bool> insecure;
  rfl::Description<"Path to CA certificate file for peer verification", std::optional<std::string>>
      ca_cert;
};

struct ParsedClusterConfig {
  rfl::Description<"Negotiate MoQ Cluster on draft 18+ links (default: true)", std::optional<bool>>
      enabled;
  rfl::Description<
      "MoQ Cluster Hop ID (optional; random if absent, 0 is anonymous)",
      std::optional<uint64_t>>
      hop_id;
};

using ParsedFabricNodeType = rfl::Literal<"edge", "via", "stub">;

struct ParsedFabricTlsConfig {
  rfl::Description<"PEM certificate chain this node presents", std::string> cert_file;
  rfl::Description<"Matching unencrypted PEM private key", std::string> key_file;
};

struct ParsedFabricPeerConfig {
  rfl::
      Description<"Peer hostname or IP. Brackets around an IPv6 address are optional.", std::string>
          host;
  rfl::Description<"Peer UDP port, 1-65535", uint16_t> port;
  rfl::Description<
      "Session metric used when it is greater than node_metric. Omit to use node_metric.",
      std::optional<uint64_t>>
      metric;
};

struct ParsedFabricConfig {
  rfl::Description<
      "Contact label. The numeric node id is the hash of this string. Defaults to relay_id.",
      std::optional<std::string>>
      node_id;
  rfl::Description<
      "Relay role: edge, via, or stub (default: edge)",
      std::optional<ParsedFabricNodeType>>
      node_type;
  rfl::Description<
      "Cost advertised for this node. Lower path sums are preferred (default: 100).",
      std::optional<uint64_t>>
      node_metric;
  rfl::Description<"UDP port for inbound peering (default: 33434)", std::optional<uint16_t>>
      listen_port;
  rfl::Description<
      "Peers dialed when the process starts",
      std::optional<std::vector<ParsedFabricPeerConfig>>>
      peers;
  rfl::Description<"Certificate and key this node presents", ParsedFabricTlsConfig> tls;
  rfl::Description<
      "TTL in milliseconds attached when a subgroup stream finishes (default: 5000)",
      std::optional<uint32_t>>
      object_ttl_ms;
  rfl::Description<
      "How often a disconnected outbound peer is dialed again, from 2000 to 10000 "
      "(default: 5000).",
      std::optional<uint64_t>>
      check_interval_ms;
  rfl::Description<
      "Accepted by moq-fabric and not read by the current library (default: 5000)",
      std::optional<uint32_t>>
      init_queue_size;
  rfl::Description<"Log extra subscriber-node-set detail (default: false)", std::optional<bool>>
      debug;
};

struct ParsedUpstreamConfig {
  rfl::Description<"Upstream MoQ server URL (moqt://host:port/path)", std::string> url;
  rfl::Description<"TLS configuration for upstream connection", ParsedUpstreamTlsConfig> tls;
  rfl::Description<"QUIC connect timeout in milliseconds (default: 5000)", std::optional<uint32_t>>
      connect_timeout_ms;
  rfl::Description<
      "MoQ session idle timeout in milliseconds (default: 5000)",
      std::optional<uint32_t>>
      idle_timeout_ms;
  rfl::Description<
      "MoQ Cluster RELAY_COST of what this relay sends on the link (default: 1; 0 is free)",
      std::optional<uint64_t>>
      relay_cost;
};

struct ParsedAuthConfig {
  struct HmacKey {
    rfl::Description<"Key identifier embedded in the token envelope", std::string> id;
    rfl::Description<"Shared HMAC secret for this key id", std::string> secret;
  };
  struct Es256Key {
    rfl::Description<"Key identifier embedded in the token envelope", std::string> id;
    rfl::Description<"PEM P-256 public key file used for ES256 verification", std::string>
        public_key_file;
  };

  // A statically-granted scope applied to every request on this service,
  // regardless of what token (if any) authenticated it (see docs/config.md).
  struct AnonymousScope {
    struct ExactNamespace {
      rfl::Description<"Match this exact ordered namespace segment list", std::vector<std::string>>
          exact;
    };
    struct PrefixNamespace {
      rfl::Description<
          "Match namespaces whose leading segments equal this list",
          std::vector<std::string>>
          prefix;
    };
    struct SuffixNamespace {
      rfl::Description<
          "Match namespaces whose trailing segments equal this list",
          std::vector<std::string>>
          suffix;
    };
    struct ContainsNamespace {
      rfl::Description<
          "Match namespaces containing this segment list as a contiguous run",
          std::vector<std::string>>
          contains;
    };
    using NamespaceMatch =
        rfl::Variant<ExactNamespace, PrefixNamespace, SuffixNamespace, ContainsNamespace>;

    struct ExactTrack {
      rfl::Description<"Match this exact track name", std::string> exact;
    };
    struct PrefixTrack {
      rfl::Description<"Match track names starting with this value", std::string> prefix;
    };
    struct SuffixTrack {
      rfl::Description<"Match track names ending with this value", std::string> suffix;
    };
    struct ContainsTrack {
      rfl::Description<"Match track names containing this value", std::string> contains;
    };
    using TrackMatch = rfl::Variant<ExactTrack, PrefixTrack, SuffixTrack, ContainsTrack>;

    rfl::Description<
        "C4M action names this scope grants without any token; setup/client_setup are "
        "rejected -- the anonymous claim never authorizes session setup",
        std::vector<std::string>>
        actions;
    rfl::Description<"Namespace match; omit to match any namespace", std::optional<NamespaceMatch>>
        namespace_match;
    rfl::Description<"Track match; omit to match any track", std::optional<TrackMatch>> track_match;
  };

  rfl::Description<"Enable per-service authorization", bool> enabled;
  rfl::Description<"Expected MOQT AUTHORIZATION_TOKEN token type", std::optional<uint64_t>>
      token_type;
  rfl::Description<"Accepted HMAC signing keys", std::optional<std::vector<HmacKey>>> hmac_keys;
  rfl::Description<"Accepted ES256 public verification keys", std::optional<std::vector<Es256Key>>>
      es256_keys;
  rfl::Description<
      "Require a valid setup token during CLIENT_SETUP (default: true)",
      std::optional<bool>>
      require_setup_token;
  rfl::Description<
      "Allow request AUTHORIZATION_TOKEN to override setup credentials (default: true)",
      std::optional<bool>>
      allow_request_token_override;
  rfl::Description<
      "Also reject informational CWT claims; unsupported restrictions are always rejected "
      "(default: false)",
      std::optional<bool>>
      strict_claims;
  rfl::Description<
      "Smallest moqt-reval interval in seconds that tokens may request. Tokens at or above it are "
      "honored by ending the affected action when the token expires; 0 rejects every token "
      "carrying a nonzero moqt-reval (default: 10)",
      std::optional<uint32_t>>
      min_revalidation_interval_seconds;
  rfl::Description<
      "CWT audience values this relay accepts. When set, tokens must carry a matching aud claim; "
      "when omitted, tokens carrying aud are rejected",
      std::optional<std::vector<std::string>>>
      audiences;
  rfl::Description<
      "CWT issuer values this relay accepts. When set, tokens must carry a matching iss claim",
      std::optional<std::vector<std::string>>>
      issuers;
  rfl::Description<
      "Anonymous (no-token) access grants applied to every request on this service, in "
      "addition to any verified setup/request token grants (default: none)",
      std::optional<std::vector<AnonymousScope>>>
      anonymous_claim;
  rfl::Description<
      "Maximum AUTHORIZATION_TOKEN parameters allowed per SETUP or per request message; "
      "a message over the cap is rejected outright. Required (directly or via "
      "service_defaults.auth) when enabled: true -- bounds per-message verification cost.",
      std::optional<uint32_t>>
      max_tokens_per_message;
};

struct ParsedAccessLogSampleConfig {
  rfl::Description<
      "Fraction of sessions whose non-error records are written (0.0-1.0, default 1.0)",
      std::optional<double>>
      session;
  rfl::Description<
      "Fraction of a sampled session's subscriptions with SUB_STATS records (0.0-1.0, "
      "default 1.0)",
      std::optional<double>>
      periodic;
};

struct ParsedAccessLogSinkSelection {
  rfl::Description<"Sink name, from logging.access_log.sinks", std::string> name;
  rfl::Description<
      "Record classes (session, request, periodic), messages, and event names to write "
      "(default: every class)",
      std::optional<std::vector<std::string>>>
      events;
  rfl::Description<
      "Only write sessions of these peer classes: participant, relay-peer (default: all)",
      std::optional<std::vector<std::string>>>
      peer_classes;
  rfl::Description<"Write only error records (default: false)", std::optional<bool>> errors_only;
  rfl::Description<
      "Write error records from unsampled sessions (default: true)",
      std::optional<bool>>
      unsampled_errors;
};

struct ParsedAccessLogServiceConfig {
  rfl::Description<"Sampling rates", std::optional<ParsedAccessLogSampleConfig>> sample;
  rfl::Description<
      "Interval between a subscription's SUB_STATS records, in ms (default 5000)",
      std::optional<uint32_t>>
      periodic_interval_ms;
  rfl::Description<
      "Access log sinks that the sessions' records go to (default: every sink, every class)",
      std::optional<std::vector<ParsedAccessLogSinkSelection>>>
      sinks;
};

struct ParsedServiceConfig {
  struct MatchRule {
    struct ExactAuthority {
      rfl::Description<"Exact authority to match", std::string> exact;
    };
    struct WildcardAuthority {
      rfl::Description<
          "Wildcard pattern, e.g. '*.example.com'. "
          "Matches single-label subdomains only (foo.example.com), "
          "not the bare domain (example.com) or multi-label (a.b.example.com).",
          std::string>
          wildcard;
    };
    struct AnyAuthority {
      rfl::Description<"Must be true", bool> any;
    };
    using AuthorityMatch = rfl::Variant<ExactAuthority, WildcardAuthority, AnyAuthority>;

    struct ExactPath {
      rfl::Description<"Exact path to match, must start with '/'", std::string> exact;
    };
    struct PrefixPath {
      rfl::Description<
          "Path prefix to match, must start with '/'. "
          "Uses simple string prefix matching (not segment-aware): "
          "prefix '/abc' matches '/abc', '/abc/def', and '/abcdef'. "
          "Use a trailing '/' (e.g. '/abc/') to restrict to path segments.",
          std::string>
          prefix;
    };
    using PathMatch = rfl::Variant<ExactPath, PrefixPath>;

    rfl::Description<"Authority matcher", AuthorityMatch> authority;
    rfl::Description<"Path matcher", PathMatch> path;
  };

  struct ActiveTrack {
    rfl::Description<
        "Namespace match; omit to match any namespace",
        std::optional<ParsedAuthConfig::AnonymousScope::NamespaceMatch>>
        namespace_match;
    rfl::Description<
        "Track match; omit to match any track",
        std::optional<ParsedAuthConfig::AnonymousScope::TrackMatch>>
        track_match;
  };

  rfl::Description<"Match rules for routing", std::vector<MatchRule>> match;
  rfl::Description<
      "Names of the listeners this service is available on (absent = all listeners)",
      std::optional<std::vector<std::string>>>
      listeners;
  rfl::Description<
      "Per-service cache settings (overrides service_defaults)",
      std::optional<ParsedCacheConfig>>
      cache;
  rfl::Description<
      "Upstream MoQ server for this service (optional; enables relay chaining)",
      std::optional<ParsedUpstreamConfig>>
      upstream;
  rfl::Description<
      "Several upstream MoQ servers for this service (optional; exclusive with upstream)",
      std::optional<std::vector<ParsedUpstreamConfig>>>
      upstreams;
  rfl::Description<
      "Authentication and authorization settings for this service",
      std::optional<ParsedAuthConfig>>
      auth;
  rfl::Description<
      "KB of a subscription's data the relay may hold unacknowledged (mvfst) or unsent "
      "(picoquic) before it ends the subscription with TOO_FAR_BEHIND; 0 is unlimited. "
      "Required here or in service_defaults; overrides service_defaults",
      std::optional<uint32_t>>
      max_subscription_buffer_kb;
  rfl::Description<
      "Access log settings; sample overrides service_defaults key by key, sinks replaces its list",
      std::optional<ParsedAccessLogServiceConfig>>
      access_log;
  rfl::Description<
      "Tracks kept unpaused upstream until their publisher ends them (default: none)",
      std::optional<std::vector<ActiveTrack>>>
      active_tracks;
};

struct ParsedListenerDefaultsConfig {
  rfl::Description<
      "Default QUIC transport settings for all listeners",
      std::optional<ParsedQuicConfig>>
      quic;
  rfl::Description<"Default mvfst CC tunables for all listeners", std::optional<ParsedMvfstConfig>>
      mvfst;
  rfl::Description<
      "Default mvfstr stack tunables for all listeners",
      std::optional<ParsedMvfstrConfig>>
      mvfstr;
};

struct ParsedServiceDefaultsConfig {
  rfl::Description<"Default cache settings for services", std::optional<ParsedCacheConfig>> cache;

  // Only max_tokens_per_message is inheritable; auth fields absent here
  // (keys, claims, flags) are per-service only.
  struct AuthDefaults {
    rfl::Description<
        "Default auth.max_tokens_per_message for services that don't set their own",
        std::optional<uint32_t>>
        max_tokens_per_message;
  };
  rfl::Description<"Default auth settings for services", std::optional<AuthDefaults>> auth;
  rfl::Description<
      "max_subscription_buffer_kb for services that do not set their own",
      std::optional<uint32_t>>
      max_subscription_buffer_kb;
  rfl::Description<
      "Access log settings for services, and for sessions without a service",
      std::optional<ParsedAccessLogServiceConfig>>
      access_log;
};

struct ParsedMLogConfig {
  rfl::Description<"Directory for per-session MoQ log files (empty = disabled)", std::string> dir;
  rfl::Description<"Fraction of sessions to log (0.0-1.0, default 0.0)", std::optional<float>>
      sample_rate;
};

struct ParsedQLogConfig {
  rfl::Description<"Directory for per-connection QUIC qlog files (empty = disabled)", std::string>
      dir;
  rfl::Description<
      "Fraction of connections to log (0.0-1.0, default 0.0; mvfst only)",
      std::optional<float>>
      sample_rate;
};

struct ParsedAccessLogBatchConfig {
  rfl::Description<"Records per write (default 256)", std::optional<uint32_t>> records;
  rfl::Description<
      "Longest a record waits for a write, in ms (default 1000)",
      std::optional<uint32_t>>
      flush_ms;
};

struct ParsedAccessLogFormatConfig {
  rfl::Description<"Template for session records", std::optional<std::string>> session;
  rfl::Description<"Template for request records", std::optional<std::string>> request;
  rfl::Description<"Template for periodic records", std::optional<std::string>> periodic;
  rfl::Description<"Template for admin request records", std::optional<std::string>> admin;
  rfl::Description<
      "Per-event templates that replace the class template, keyed by event name",
      std::optional<std::map<std::string, std::string>>>
      event;
};

struct ParsedAccessLogOtlpConfig {
  rfl::Description<"OTLP/HTTP logs endpoint, such as http://collector:4318/v1/logs", std::string>
      endpoint;
  rfl::Description<"Request timeout in ms (default 5000)", std::optional<uint32_t>> timeout_ms;
  rfl::Description<
      "Variables to send as attributes (default: every variable that applies)",
      std::optional<std::vector<std::string>>>
      fields;
};

struct ParsedAccessLogSinkConfig {
  rfl::Description<"Sink name, unique across access log sinks", std::string> name;
  rfl::Description<"Output file; \"-\" writes to stdout", std::optional<std::string>> file;
  rfl::Description<
      "Export to an OpenTelemetry collector over OTLP/HTTP",
      std::optional<ParsedAccessLogOtlpConfig>>
      otlp;
  rfl::Description<"Write batching", std::optional<ParsedAccessLogBatchConfig>> batch;
  rfl::Description<
      "Line templates (default: one per class)",
      std::optional<ParsedAccessLogFormatConfig>>
      format;
};

struct ParsedAccessLogConfig {
  rfl::Description<
      "Template variables, such as region or pop, keyed by name",
      std::optional<std::map<std::string, std::string>>>
      vars;
  rfl::Description<
      "Records queued for the writer before new ones are dropped (default 65536)",
      std::optional<uint32_t>>
      queue_limit;
  rfl::Description<"Access log sinks", std::optional<std::vector<ParsedAccessLogSinkConfig>>> sinks;
};

struct ParsedLoggingConfig {
  rfl::Description<"MoQ-level (mlog) per-session logging", std::optional<ParsedMLogConfig>> mlog;
  rfl::Description<"QUIC-level (qlog) per-connection logging", std::optional<ParsedQLogConfig>>
      qlog;
  rfl::Description<"Operator-facing access log", std::optional<ParsedAccessLogConfig>> access_log;
};

struct ParsedConfig {
  rfl::Description<"Listener definitions, keyed by listener name", ParsedListeners> listeners;
  rfl::Description<
      "Default settings inherited by all services",
      std::optional<ParsedServiceDefaultsConfig>>
      service_defaults;
  rfl::Description<"Service definitions", std::map<std::string, ParsedServiceConfig>> services;
  rfl::Description<"Admin HTTP server settings", std::optional<ParsedAdminConfig>> admin;
  rfl::Description<
      "Relay identity string (optional; random string generated if absent)",
      std::optional<std::string>>
      relay_id;
  rfl::Description<
      "Default settings inherited by all listeners",
      std::optional<ParsedListenerDefaultsConfig>>
      listener_defaults;
  rfl::Description<"Number of IO worker threads (default: 1)", std::optional<uint32_t>> threads;
  rfl::Description<
      "Dedicate one relay thread per service for relay state isolation (default: true). "
      "Disable for baseline performance comparison.",
      std::optional<bool>>
      use_relay_thread;
  rfl::Description<
      "Use per-subscriber-thread local forwarders to minimize cross-thread hops on the "
      "data path (requires use_relay_thread; default: false). Disable to run all subscribes "
      "on the relay thread via subscribeImpl.",
      std::optional<bool>>
      use_local_forwarders;
  rfl::Description<
      "Attach a classic BPF reuseport filter to steer QUIC packets to the correct mvfst worker "
      "based on the connection ID's workerId field (Linux only, mvfst stack only, default: true). "
      "Disable to fall back to kernel RSS distribution.",
      std::optional<bool>>
      mvfst_bpf_steering;
  rfl::Description<"Logging configuration", std::optional<ParsedLoggingConfig>> logging;
  rfl::Description<
      "MoQ Cluster settings. MoQ Cluster is on unless fabric is set. Cannot be combined with "
      "fabric.",
      std::optional<ParsedClusterConfig>>
      cluster;
  rfl::Description<
      "moq-fabric settings. Setting this block uses moq-fabric instead of MoQ Cluster. Cannot "
      "be combined with cluster or with service upstreams.",
      std::optional<ParsedFabricConfig>>
      fabric;
};

} // namespace openmoq::moqx::config
