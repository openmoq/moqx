/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "auth/Action.h"
#include "config/FabricConfig.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <folly/SocketAddress.h>
#include <folly/container/F14Map.h>

// Adding or removing a field in this file? Also update the matching serialize*()
// helper in ConfigSerializer.h (the single source of truth for the /config dump).
// A field-count static_assert in test/config/ConfigSerializerTest.cpp breaks the
// build until you do. See docs/dev/config.md ("How to add a new config field").

namespace openmoq::moqx::config {

// Resolved, in-memory TLS material produced by transcoding a PKCS#12 bundle
// (cert chain + private key) without touching disk. The keyPem is unencrypted
// and lives only in process memory; never log it or write it out.
struct TlsMaterial {
  std::string certChainPem; // leaf + intermediates, concatenated PEM
  std::string keyPem;       // unencrypted private key PEM
  bool operator==(const TlsMaterial&) const = default;
};

struct TlsConfig {
  std::string certFile;
  std::string keyFile;
  std::vector<std::string> alpn; // must be empty for QUIC listener: ALPN derived from moqt_versions
  // When set (PKCS#12 source), consumers build their TLS context from these
  // in-memory PEM buffers instead of reading certFile/keyFile from disk.
  // certFile/keyFile are empty in that case.
  std::optional<TlsMaterial> material;
  bool operator==(const TlsConfig&) const = default;
};

struct Insecure {
  bool operator==(const Insecure&) const = default;
};

using TlsMode = std::variant<Insecure, TlsConfig>;

struct CacheConfig {
  size_t maxCachedTracks; // 0 when cache disabled
  size_t maxCachedGroupsPerTrack;
  uint32_t maxCachedMb{16};   // code default: 16 MB; 0 invalid
  uint32_t minEvictionKb{64}; // eviction batch floor in KB
  std::chrono::milliseconds maxCacheDuration{std::chrono::hours(24)}; // cap on any track duration
  std::optional<std::chrono::milliseconds>
      defaultMaxCacheDuration; // nullopt = use maxCacheDuration; 0ms = opt-in only
  bool operator==(const CacheConfig&) const = default;
};

// ProxygenQmux carries MoQ over QMUX-on-TCP + Fizz TLS, not QUIC/UDP.
enum class QuicStack { Mvfst, Picoquic, ProxygenQmux, Mvfstr };

// Matches quic::kStatelessResetTokenSecretLength.
inline constexpr size_t kStatelessResetSecretBytes = 32;

struct QuicConfig {
  // Flow control
  uint64_t maxData{67108864};       // connection flow control window (bytes)
  uint64_t maxStreamData{16777216}; // per-stream flow control window (bytes)
  uint64_t maxUniStreams{8192};     // max concurrent unidirectional streams
  uint64_t maxBidiStreams{16};      // max concurrent bidirectional streams

  // Transport settings
  uint64_t idleTimeoutMs{30000};      // idle timeout (ms)
  uint32_t maxAckDelayUs{25000};      // max ACK delay (us); mvfst ignores (logs DBG1)
  uint32_t minAckDelayUs{1000};       // min ACK delay (microseconds)
  uint8_t defaultStreamPriority{2};   // default stream priority
  uint8_t defaultDatagramPriority{1}; // default datagram priority
  std::string ccAlgo{"bbr"};          // congestion control algorithm name

  // This listener's stateless reset secret, derived from statelessResetSecretFile.
  // Unset: the QUIC stack picks a random one at startup. Never log or serialize the bytes.
  std::string statelessResetSecretFile;
  std::optional<std::array<uint8_t, kStatelessResetSecretBytes>> statelessResetSecret;
  bool operator==(const QuicConfig&) const = default;
};

// mvfst-specific transport tunables organised by congestion-control algorithm.
// Defaults match mvfst's own defaults except where moqx intentionally overrides
// them (noted inline).  CC-specific fields are in sub-structs that map to
// mvfst: <algo>: blocks in YAML.  General fields sit directly at the mvfst: level.
struct MvfstConfig {
  // Max congestion window in MSS (quic::kLargeMaxCwndInMss = 860000).
  uint64_t maxCwndInMss{860000};

  // Pacing: enabled by default. BBR and BBR2 require pacing; Copa and Cubic
  // support optional pacing; NewReno and None are always unpaced.
  bool pacingEnabled{true};

  // Send-path batching: sendmmsg + gso select the QuicBatchingMode (2×2).
  bool enableGSO{true}; // GSO segmentation; falls back to sendmmsg if unavailable at runtime
  // Per-connection write loop limit. Written to both maxBatchSize and
  // writeConnectionDataPacketsLimit so the cap is honored in all batching modes.
  uint32_t maxConnPacketsSentPerLoop{48};

  // Receive-path tuning.
  // Use recvmmsg for batch receives in QuicServerWorker.
  bool useRecvmmsg{true};
  // Max incoming packets processed per event-loop read callback. 0 = unlimited.
  // mvfst default is 1; moqx was hardcoded to 10.
  uint16_t maxServerRecvPacketsPerLoop{64};
  // Number of UDP GRO buffers. 1 = disabled. > 1 enables kernel GRO coalescing.
  uint32_t numGROBuffers{1};
  // Ignore the peer's path MTU and send full-size (max UDP payload) packets.
  // Useful for testing / controlled networks; off by default to respect PMTU.
  bool canIgnorePathMTU{false};
  // Raise the loss time threshold past the lateness of each spurious loss.
  bool adaptiveLossTimeThreshold{false};

  // BBR (BBR1) congestion control tunables.
  // conservativeRecovery is shared with BBR2.
  struct BBR {
    bool conservativeRecovery{false}; // also applies to BBR2
    bool largeProbeRttCwnd{false};
    bool enableAckAggregationInStartup{false};
    bool probeRttDisabledIfAppLimited{false};
    bool drainToTarget{false};
    bool operator==(const BBR&) const = default;
  };

  // BBR2 congestion control tunables (BBR2-specific fields only;
  // shared fields like conservativeRecovery live in bbr:).
  struct BBR2 {
    bool ignoreInflightLongTerm{false};
    bool ignoreShortTerm{false};
    bool exitStartupOnLoss{true};
    bool enableRecoveryInStartup{true};
    bool enableRecoveryInProbeStates{true};
    bool enableRenoCoexistence{false};
    bool paceInitCwnd{false};
    float overrideCruisePacingGain{-1.0f};  // -1 = use BBR2 default
    float overrideCruiseCwndGain{-1.0f};    // -1 = use BBR2 default
    float overrideStartupPacingGain{-1.0f}; // -1 = use BBR2 default
    float overrideBwShortBeta{0.0f};
    bool operator==(const BBR2&) const = default;
  };

  // Cubic congestion control tunables.
  struct Cubic {
    bool additiveIncreaseAfterHystart{false};
    bool onlyGrowCwndWhenLimited{false};
    bool leaveHeadroomForCwndLimited{false};
    bool operator==(const Cubic&) const = default;
  };

  // Copa congestion control tunables.
  struct Copa {
    // Target utilisation sensitivity (moqx default: 0.05).
    double deltaParam{0.05};
    bool operator==(const Copa&) const = default;
  };

  // L4S tunables (usable alongside any ECN-aware CC algorithm).
  struct L4S {
    float ceTarget{0.0f}; // 0 = disabled
    bool operator==(const L4S&) const = default;
  };

  // UDP socket send/receive buffer size in bytes. 0 = use MoQServer default (1 MB).
  // Increase when high fan-out causes EAGAIN bursts under load.
  uint64_t udpSocketBufferBytes{0};

  // HTTP/3 transaction and WebTransport session idle timeout. 0 = none.
  uint64_t h3TxnTimeoutMs{0};
  static constexpr uint64_t kMaxH3TxnTimeoutMs = 365ull * 24 * 60 * 60 * 1000;

  BBR bbr;
  BBR2 bbr2;
  Cubic cubic;
  Copa copa;
  L4S l4s;
  bool operator==(const MvfstConfig&) const = default;
};

// mvfstr stack (quic_stack: mvfstr) tunables: the `mvfstr:` block at listener or
// listener_defaults level, merged field by field.
enum class MvfstrTxtime : uint8_t { Auto, On, Off };
enum class MvfstrSteering : uint8_t { Cid, Tuple };

// The longest release hold and build horizon: the mvfstr worker refuses longer ones
// (MAX_RELEASE_HOLD_US and MAX_BUILD_HORIZON_US in rust/moqx-mvfstr/src/settings.rs).
inline constexpr uint32_t kMvfstrMaxReleaseHoldUs = 1'000'000;
inline constexpr uint32_t kMvfstrMaxBuildHorizonUs = 1'000'000;

// The largest work budget, and the largest inline copy threshold: one UDP payload (65,527 bytes,
// mvfstr's largest max_udp_payload_size).
inline constexpr uint32_t kMvfstrMaxWorkBudgetUs = 1'000'000;
inline constexpr uint32_t kMvfstrMaxInlineCopyThreshold = 65'527;

// The `quic:` values mvfstr's transport config refuses past these: max_ack_delay_us is advertised
// in whole milliseconds below 2^14, stream counts are at most 2^60 (RFC 9000), and flow-control
// windows and the idle timeout in milliseconds are QUIC varints, below 2^62.
inline constexpr uint32_t kMvfstrMaxAckDelayUs = 16'383'000;
inline constexpr uint64_t kMvfstrMaxStreams = 1ull << 60;
inline constexpr uint64_t kMvfstrMaxWindow = (1ull << 62) - 1;
inline constexpr uint64_t kMvfstrMaxIdleTimeoutMs = (1ull << 62) - 1;

// mvfstr numbers its workers, one per IO thread, in 8 bits.
inline constexpr uint32_t kMvfstrMaxThreads = 256;

// The most mvfstr listeners one process serves: each puts a socket on the host of every IO
// thread, and a host's ready mask has 61 socket bits (FIRST_SOCKET_BIT in
// rust/moqx-mvfstr/src/host/io.rs).
inline constexpr size_t kMaxMvfstrListeners = 61;

struct MvfstrConfig {
  // Kernel release: auto = on when every routed egress device has fq; on = required; off = the
  // userspace pacer.
  MvfstrTxtime txtime{MvfstrTxtime::Auto};
  // How far ahead of its release time a packet may be built under kernel release; at most
  // kMvfstrMaxBuildHorizonUs.
  uint32_t buildHorizonUs{2000};
  // How long the socket may hold built runs under kernel release so one flush carries many
  // (mvfstr's release hold); 0 = off, at most kMvfstrMaxReleaseHoldUs.
  uint32_t releaseHoldUs{0};
  bool pacing{true};
  // cid = mvfstr steering by connection ID, migration on; tuple = reuseport hash, migration off.
  MvfstrSteering steering{MvfstrSteering::Cid};
  // Driver time per event-loop iteration of an IO thread. The mvfstr listeners of an IO thread
  // share one budget, sized by the first of them with a nonzero value that starts there. 0 = none
  // of the listener's own: its work is not counted, but once the thread's budget is spent it waits
  // for the next iteration with the rest; with 0 on every mvfstr listener, no limit. At most
  // kMvfstrMaxWorkBudgetUs.
  uint32_t workBudgetUs{250};
  // UDP socket send and receive buffers; read back and logged. At most INT_MAX, the most a socket
  // buffer option takes.
  uint64_t udpSocketBufferBytes{16777216};
  // true: 1232-byte datagrams until the peer's transport parameters are processed, then
  // min(peer's max_udp_payload_size, 1452); false: 1232-byte datagrams.
  bool ignorePathMtu{false};
  uint32_t txBatch{64};      // messages per sendmmsg
  uint32_t txSlots{2048};    // transmit slots per worker
  uint32_t maxUnsentKb{128}; // unsent bytes per connection on the socket
  uint32_t rxBatch{32};      // messages per recvmmsg
  bool gso{true};
  bool gro{false};
  // moqx's mvfst default (MvfstConfig::maxCwndInMss); mvfstr's own default is 2000.
  uint64_t maxCwndInMss{860000};
  // Unshared write segments shorter than this are copied into the pump's inline arena; at most
  // kMvfstrMaxInlineCopyThreshold.
  uint32_t inlineCopyThreshold{256};
  bool operator==(const MvfstrConfig&) const = default;
};

struct ListenerConfig {
  std::string name;
  folly::SocketAddress address;
  TlsMode tlsMode;
  std::string moqtVersions; // comma-separated string
  QuicStack quicStack{QuicStack::Mvfst};
  QuicConfig quic;     // merged from listener_defaults.quic + per-listener quic override
  MvfstConfig mvfst;   // merged from listener_defaults.mvfst + per-listener mvfst override
  MvfstrConfig mvfstr; // merged from listener_defaults.mvfstr + per-listener mvfstr override
  bool operator==(const ListenerConfig&) const = default;
};

struct UpstreamTlsConfig {
  bool insecure{false};
  std::optional<std::string> caCertFile; // mutually exclusive with insecure=true
  bool operator==(const UpstreamTlsConfig&) const = default;
};

struct ClusterConfig {
  uint64_t hopID{0}; // 0 is anonymous
  bool operator==(const ClusterConfig&) const = default;
};

struct UpstreamConfig {
  std::string url;
  UpstreamTlsConfig tls;
  std::chrono::milliseconds connectTimeout{5000};
  std::chrono::milliseconds idleTimeout{5000};
  uint64_t relayCost{1}; // declared as RELAY_COST; 0 is free
  bool operator==(const UpstreamConfig&) const = default;
};

struct AuthConfig {
  struct HmacKey {
    std::string id;
    std::string secret;
    bool operator==(const HmacKey&) const = default;
  };
  struct Es256Key {
    std::string id;
    std::string publicKeyFile;
    bool operator==(const Es256Key&) const = default;
  };

  // A statically-granted scope applied to every request, regardless of
  // token.
  struct AnonymousScope {
    std::vector<auth::Action> actions;
    // nullopt matches any namespace. An empty vector matches only the zero-segment namespace.
    std::optional<std::vector<std::string>> namespaceSegments;
    auth::MatchRuleType namespaceMatchMode{auth::MatchRuleType::Exact};
    std::optional<std::string> trackName; // nullopt = match any track
    auth::MatchRuleType trackMatchMode{auth::MatchRuleType::Exact};
    bool operator==(const AnonymousScope&) const = default;
  };

  bool enabled{false};
  uint64_t tokenType{1}; // C4M CAT token type, draft-ietf-moq-c4m-02 section 8.2.
  std::vector<HmacKey> hmacKeys;
  std::vector<Es256Key> es256Keys;
  bool requireSetupToken{true};
  bool allowRequestTokenOverride{true};
  bool strictClaims{false};
  uint32_t minRevalidationSeconds{10}; // smallest moqt-reval accepted; 0 rejects any nonzero one
  std::vector<std::string> audiences;  // CWT aud values this relay accepts; empty = reject aud
  std::vector<std::string> issuers;    // CWT iss values accepted; empty = iss not checked
  std::vector<AnonymousScope> anonymousClaim; // empty = no anonymous access (default)
  uint32_t maxTokensPerMessage{0};
  bool operator==(const AuthConfig&) const = default;
};

// How one service's sessions reach one access log sink.
struct AccessLogSinkSelectionConfig {
  std::string name;
  std::vector<std::string> events;      // class and event names; empty = every class
  std::vector<std::string> peerClasses; // empty = all
  bool errorsOnly{false};
  bool unsampledErrors{true};
  bool operator==(const AccessLogSinkSelectionConfig&) const = default;
};

struct AccessLogServiceConfig {
  double sessionSample{1.0};
  double periodicSample{1.0};
  uint32_t periodicIntervalMs{5000};
  std::vector<AccessLogSinkSelectionConfig> sinks;
  bool operator==(const AccessLogServiceConfig&) const = default;
};

// Matches a track the way AuthConfig::AnonymousScope does.
struct ActiveTrackRule {
  std::optional<std::vector<std::string>> namespaceSegments; // nullopt matches any namespace
  auth::MatchRuleType namespaceMatchMode{auth::MatchRuleType::Exact};
  std::optional<std::string> trackName; // nullopt matches any track
  auth::MatchRuleType trackMatchMode{auth::MatchRuleType::Exact};
  bool operator==(const ActiveTrackRule&) const = default;
};

struct ServiceConfig {
  struct MatchEntry {
    struct ExactAuthority {
      std::string value;
      bool operator==(const ExactAuthority&) const = default;
    };
    struct WildcardAuthority {
      std::string pattern; // e.g. "*.example.com"
      bool operator==(const WildcardAuthority&) const = default;
    };
    struct AnyAuthority {
      bool operator==(const AnyAuthority&) const = default;
    };

    struct ExactPath {
      std::string value;
      bool operator==(const ExactPath&) const = default;
    };
    struct PrefixPath {
      std::string value;
      bool operator==(const PrefixPath&) const = default;
    };
    using PathMatcher = std::variant<ExactPath, PrefixPath>;

    std::variant<ExactAuthority, WildcardAuthority, AnyAuthority> authority;
    PathMatcher path; // PrefixPath{"/"} matches any path
    bool operator==(const MatchEntry&) const = default;
  };

  std::vector<MatchEntry> match;
  // Listener names; empty binds the service to none. Absent in YAML resolves to every listener.
  std::vector<std::string> listeners;
  CacheConfig cache;
  std::optional<UpstreamConfig> upstream; // set if this service chains to an upstream relay
  AuthConfig auth;
  std::vector<UpstreamConfig> upstreams; // exclusive with upstream
  uint32_t maxSubscriptionBufferKb{0};   // 0 = unlimited
  AccessLogServiceConfig accessLog;
  std::vector<ActiveTrackRule> activeTracks;
  bool operator==(const ServiceConfig&) const = default;
};

inline uint64_t subscriptionBufferBytes(const ServiceConfig& svc) {
  return uint64_t(svc.maxSubscriptionBufferKb) * 1024;
}

struct AdminConfig {
  folly::SocketAddress address;
  std::optional<TlsConfig> tls;
  bool trackMetricsEnabled{false};
  uint32_t trackMetricsLimit{10};
  uint32_t trackMetricsMaxLimit{1000};
  std::vector<AccessLogSinkSelectionConfig> accessLogSinks;
  bool operator==(const AdminConfig&) const = default;
};

struct MLogConfig {
  std::string dir;        // output directory; empty = disabled
  float sampleRate{1.0f}; // 1.0 = log all sessions, 0.0 = none
  bool operator==(const MLogConfig&) const = default;
};

struct QLogConfig {
  std::string dir;        // output directory; empty = disabled
  float sampleRate{1.0f}; // fraction of connections to log (0.0–1.0); mvfst only
  bool operator==(const QLogConfig&) const = default;
};

// Each output type is its own config key.
struct AccessLogFileOutput {
  std::string path; // "-" = stdout
  bool operator==(const AccessLogFileOutput&) const = default;
};
struct AccessLogOtlpOutput {
  std::string endpoint;
  uint32_t timeoutMs{5000};
  std::vector<std::string> fields; // empty = every variable that applies
  bool operator==(const AccessLogOtlpOutput&) const = default;
};
using AccessLogOutput = std::variant<AccessLogFileOutput, AccessLogOtlpOutput>;

// Template texts are validated by the resolver and parsed again when the sinks are built.
struct AccessLogSinkConfig {
  std::string name;
  AccessLogOutput output;
  uint32_t batchRecords{256};
  uint32_t flushMs{1000};
  std::map<std::string, std::string> classFormats; // class name -> template
  std::map<std::string, std::string> eventFormats; // event name -> template
  bool operator==(const AccessLogSinkConfig&) const = default;
};

struct AccessLogConfig {
  uint32_t queueLimit{65536};
  std::map<std::string, std::string> vars; // name -> value, printed by $name
  std::vector<AccessLogSinkConfig> sinks;
  // For sessions without a service.
  AccessLogServiceConfig serviceDefaults;
  bool operator==(const AccessLogConfig&) const = default;
};

struct LoggingConfig {
  std::optional<MLogConfig> mlog;
  std::optional<QLogConfig> qlog;
  std::optional<AccessLogConfig> access;
  bool operator==(const LoggingConfig&) const = default;
};

struct Config {
  std::vector<ListenerConfig> listeners;
  folly::F14FastMap<std::string, ServiceConfig> services;
  std::optional<AdminConfig> admin;
  std::string relayID; // always set: from config or randomly generated
  uint32_t threads{1};
  bool useRelayThread{true};
  bool useLocalForwarders{false};
  bool mvfstBpfSteering{true};
  std::optional<LoggingConfig> logging;
  std::optional<ClusterConfig> cluster; // unset when MoQ Cluster is disabled
  std::optional<FabricConfig> fabric;   // set when the fabric block selects moq-fabric
};

} // namespace openmoq::moqx::config
