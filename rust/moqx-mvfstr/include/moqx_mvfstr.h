/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

/*
 * C ABI of moqx's mvfstr crate (moqx/rust/moqx-mvfstr), mirrored in Rust by src/ffi.rs.
 *
 * Records use the natural alignment of an LP64 target and are never packed. The size and
 * alignment of every record, and the offset and width of every field, are asserted at the end of
 * this header, so every C or C++ translation unit that includes it fails to compile on a drift;
 * src/ffi.rs asserts the same numbers when the Rust side compiles. moqx_mvfstr_host,
 * moqx_mvfstr_worker and moqx_mvfstr_steering are opaque handles owned by Rust.
 */

#ifndef MOQX_MVFSTR_H
#define MOQX_MVFSTR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The ABI revision this header describes; moqx_mvfstr_version() returns the one the library was
 * built with. */
#define MOQX_MVFSTR_ABI_VERSION 2u

/* Buckets in moqx_mvfstr_counters.pump_duration_hist. */
#define MOQX_MVFSTR_PUMP_HIST_BUCKETS 64

/* Buckets in moqx_mvfstr_counters.release_lateness and moqx_mvfstr_counters.messages_per_call. */
#define MOQX_MVFSTR_TX_HIST_BUCKETS 8

/* Values of the enum and flag fields of the records below; src/ffi.rs mirrors each by name.
 * Operation, event and config enum values start at 1, so a zeroed record carries none; the
 * directions are QUIC's stream direction bit. */

/* moqx_mvfstr_op.kind */
#define MOQX_MVFSTR_OP_OPEN 1u
#define MOQX_MVFSTR_OP_WRITE 2u
#define MOQX_MVFSTR_OP_SET_ORDER 3u
#define MOQX_MVFSTR_OP_RESET 4u
#define MOQX_MVFSTR_OP_STOP_SENDING 5u
#define MOQX_MVFSTR_OP_CONSUME 6u
#define MOQX_MVFSTR_OP_ARM_CREDIT 7u
#define MOQX_MVFSTR_OP_ARM_STREAMS 8u
#define MOQX_MVFSTR_OP_DATAGRAM 9u
#define MOQX_MVFSTR_OP_CLOSE 10u
#define MOQX_MVFSTR_OP_RELEASE_CONN 11u

/* moqx_mvfstr_op.flags bits */
#define MOQX_MVFSTR_OP_FLAG_FIN 0x01u
#define MOQX_MVFSTR_OP_FLAG_TRACK 0x02u
#define MOQX_MVFSTR_OP_FLAG_BIDI 0x04u
#define MOQX_MVFSTR_OP_FLAG_INCREMENTAL 0x08u

/* moqx_mvfstr_part.kind_and_len: the kind in the bits from KIND_SHIFT up, the length in
 * LEN_MASK. */
#define MOQX_MVFSTR_PART_INLINE 1u
#define MOQX_MVFSTR_PART_PAYLOAD 2u
#define MOQX_MVFSTR_PART_KIND_SHIFT 28u
#define MOQX_MVFSTR_PART_LEN_MASK 0x0fffffffu

/* moqx_mvfstr_event.kind */
#define MOQX_MVFSTR_EVENT_NEW_CONN 1u
#define MOQX_MVFSTR_EVENT_STREAM_OPENED 2u
#define MOQX_MVFSTR_EVENT_STREAM_DATA 3u
#define MOQX_MVFSTR_EVENT_STREAM_RESET 4u
#define MOQX_MVFSTR_EVENT_STREAM_STOPPED 5u
#define MOQX_MVFSTR_EVENT_BYTES_ACKED 6u
#define MOQX_MVFSTR_EVENT_WRITE_CANCELED 7u
#define MOQX_MVFSTR_EVENT_STREAM_CREDIT 8u
#define MOQX_MVFSTR_EVENT_STREAM_CLOSED 9u
#define MOQX_MVFSTR_EVENT_STREAMS_AVAILABLE 10u
#define MOQX_MVFSTR_EVENT_DATAGRAM 11u
#define MOQX_MVFSTR_EVENT_PATH_MIGRATED 12u
#define MOQX_MVFSTR_EVENT_CONN_CLOSED 13u
#define MOQX_MVFSTR_EVENT_CONN_DRAINED 14u

/* moqx_mvfstr_event.flags bits */
#define MOQX_MVFSTR_EVENT_FLAG_FIN 0x01u

/* Stream direction: STREAMS_AVAILABLE's a (ARM_STREAMS carries it as the BIDI flag). */
#define MOQX_MVFSTR_DIR_BIDI 0u
#define MOQX_MVFSTR_DIR_UNI 1u

/* moqx_mvfstr_worker_config.cc_algo */
#define MOQX_MVFSTR_CC_BBR3 1u
#define MOQX_MVFSTR_CC_CUBIC 2u
#define MOQX_MVFSTR_CC_NEWRENO 3u

/* moqx_mvfstr_worker_config.txtime */
#define MOQX_MVFSTR_TXTIME_AUTO 1u
#define MOQX_MVFSTR_TXTIME_ON 2u
#define MOQX_MVFSTR_TXTIME_OFF 3u

/* moqx_mvfstr_worker_config.steering */
#define MOQX_MVFSTR_STEERING_CID 1u
#define MOQX_MVFSTR_STEERING_TUPLE 2u

/* A moqx_mvfstr_op.worker no worker has: moqx_mvfstr_worker_tag never returns it, so no worker
 * applies an op that carries it (C++ gives it to the ops of a freed worker that no pump has
 * taken). */
#define MOQX_MVFSTR_WORKER_NONE 255u

/* The datagram sizes a worker configures, in bytes (src/settings.rs's UDP_SEND_PACKET_LEN and
 * MAX_UDP_SEND_PAYLOAD; tests/abi_values.rs checks them). Without
 * moqx_mvfstr_worker_config.ignore_path_mtu every datagram is UDP_SEND_PACKET_LEN bytes; with it,
 * datagrams are UDP_SEND_PACKET_LEN bytes until the client's transport parameters are processed,
 * then the smaller of its max_udp_payload_size and MAX_UDP_SEND_PAYLOAD. */
#define MOQX_MVFSTR_UDP_SEND_PACKET_LEN 1232u
#define MOQX_MVFSTR_MAX_UDP_SEND_PAYLOAD 1452u

typedef struct moqx_mvfstr_host moqx_mvfstr_host;
typedef struct moqx_mvfstr_worker moqx_mvfstr_worker;
typedef struct moqx_mvfstr_steering moqx_mvfstr_steering;

typedef struct moqx_mvfstr_conn_key { /* 8 bytes; the driver slab's key shape */
  uint32_t index, gen;
} moqx_mvfstr_conn_key;

/* Rust calls these callbacks on the owner thread. register_fd with fd -1 releases the handlers of
 * that bit (Rust calls it before it closes the fd). The WRITE handler of watch_writable sets the
 * fd's own bit; Rust asks the kernel which of read and write the fd is ready for. watch_writable
 * arms nothing while the fd's WRITE handler is registered, so Rust may ask again while a watch is
 * pending; a WRITE handler the host cannot register is reported by setting the fd's bit in the next
 * loop iteration. */
typedef struct moqx_mvfstr_host_callbacks { /* 24 bytes; copied at host_new */
  int (*register_fd)(void* cpp_host, int fd, uint32_t bit); /* bit = its ready_mask bit */
  void (*watch_writable)(void* cpp_host, int fd);           /* one-shot WRITE handler */
  void (*iobuf_release)(void* owner);                       /* owner = heap folly::IOBuf* */
} moqx_mvfstr_host_callbacks;

typedef struct moqx_mvfstr_addr { /* 24 bytes; NEW_CONN: local at index b, peer at b + 1; */
  uint8_t ip[16];         /* PATH_MIGRATED: new peer at b. IPv6, or IPv4 in ip[0..4] */
  uint32_t scope_id;
  uint16_t port;        /* host byte order */
  uint8_t family, _pad; /* 4 or 6 */
} moqx_mvfstr_addr;

typedef struct moqx_mvfstr_pump_in { /* 80 bytes */
  uint64_t evb_iteration;   /* budget refill when it advances */
  uint64_t ready_mask;      /* fd bits set by C++ handlers since the last pump */
  const struct moqx_mvfstr_op* ops; /* staging order, all workers of the host */
  size_t n_ops;
  const struct moqx_mvfstr_part* parts;
  size_t n_parts;
  const struct moqx_mvfstr_payload* payloads;
  size_t n_payloads;
  const uint8_t* inline_bytes; /* headers and small unshared segments */
  size_t n_inline;
} moqx_mvfstr_pump_in;

typedef struct moqx_mvfstr_op { /* 40 bytes */
  uint8_t kind;
  uint8_t flags;
  uint8_t urgency, worker;
  uint32_t conn_index, conn_gen;
  uint32_t order; /* MoQ's 32-bit order (OPEN, SET_ORDER) */
  uint32_t parts_first, parts_count;
  uint64_t stream;
  uint64_t value; /* app error code, consumed byte count, armed credit limit, mirrored stream
                     limit (ARM_STREAMS; BIDI flag = direction), ... */
} moqx_mvfstr_op;

typedef struct moqx_mvfstr_part { /* 8 bytes */
  uint32_t kind_and_len;  /* INLINE (offset into inline_bytes) or PAYLOAD (index), 28-bit len */
  uint32_t offset_or_index;
} moqx_mvfstr_part;

/* 24 bytes; owner transfers to Rust at the pump call. Each payload belongs to the one worker whose
 * ops reference it, which returns the owner through iobuf_release once the stack drops its last
 * reference to the bytes: stream data once acknowledged or abandoned, a datagram once sent or
 * dropped, and within the pump for an op on a closed connection or a malformed op. A payload no op
 * references is returned only by a failed pump (moqx_mvfstr_pump). */
typedef struct moqx_mvfstr_payload {
  const uint8_t* data;
  uint32_t len;
  uint32_t _pad;
  void* owner; /* heap folly::IOBuf* */
} moqx_mvfstr_payload;

typedef struct moqx_mvfstr_pump_out {      /* 56 bytes */
  const struct moqx_mvfstr_event* events; /* Rust-owned, valid until next pump */
  size_t n_events;
  const struct moqx_mvfstr_segment* segments; /* ingress data and datagrams */
  size_t n_segments;
  const struct moqx_mvfstr_addr* addrs; /* NEW_CONN / PATH_MIGRATED addresses */
  size_t n_addrs;
  uint8_t more; /* tasks still ready: runInLoop(false) */
} moqx_mvfstr_pump_out;

/* 40 bytes. Per kind, a and b (others 0):
 *   NEW_CONN           a = moqx_mvfstr_conn_shared*, b = index of the local address (peer at b + 1)
 *   STREAM_DATA        a = first segment, b = segment count (0 with FIN only); FIN flag
 *   STREAM_RESET       a = application code, b = final size
 *   STREAM_STOPPED     a = application code
 *   BYTES_ACKED        a = satisfied_through: every TRACK write whose callback offset is at most a
 *                      is acknowledged; at most one per stream per pump
 *   WRITE_CANCELED     a = stream offset of the first canceled TRACK write; every TRACK write from
 *                      there on is canceled
 *   STREAM_CREDIT      a = the stream's absolute send limit
 *   STREAMS_AVAILABLE  a = direction (MOQX_MVFSTR_DIR_*), b = the peer's stream limit
 *   DATAGRAM           a = segment
 *   PATH_MIGRATED      b = index of the new peer address
 *   CONN_CLOSED        a = error code, b = initiator (0 local, 1 peer, 2 idle timeout, 3 stateless
 *                      reset, 4 PTO limit, 5 internal) plus 0x100 when a is a transport error code;
 *                      C++ derives the session-end code from a and b (closeCode in
 *                      src/transport/mvfstr/MvfstrWorker.cpp) */
typedef struct moqx_mvfstr_event {
  uint8_t kind, flags, worker, _pad0;
  uint32_t conn_index, conn_gen, _pad1;
  uint64_t stream, a, b;
} moqx_mvfstr_event;

typedef struct moqx_mvfstr_segment { /* 24 bytes; token = Box<Bytes>, freed by bytes_release */
  const uint8_t* data;
  uint64_t len;
  uint64_t token;
} moqx_mvfstr_segment;

/* 200 bytes; read only inside moqx_mvfstr_worker_new, which copies what it keeps, so no pointer
 * needs to outlive that call. Byte ranges first, then the moqx QuicConfig values, then the
 * MvfstrConfig fields widest first, then the enum and flag bytes, then the listener's stateless
 * reset secret. */
typedef struct moqx_mvfstr_worker_config {
  const uint8_t* cert_chain_pem; /* PEM */
  size_t cert_chain_pem_len;
  const uint8_t* private_key_pem; /* PEM */
  size_t private_key_pem_len;
  const uint8_t* alpn; /* length-prefixed names, in moqx's preference order */
  size_t alpn_len;
  uint64_t initial_max_data;
  uint64_t initial_max_stream_data_bidi_local;
  uint64_t initial_max_stream_data_bidi_remote;
  uint64_t initial_max_stream_data_uni;
  uint64_t initial_max_streams_bidi;
  uint64_t initial_max_streams_uni;
  uint64_t idle_timeout_ms;
  uint64_t udp_socket_buffer_bytes;
  uint64_t max_cwnd_in_mss;
  uint32_t max_ack_delay_us;
  uint32_t build_horizon_us;
  uint32_t work_budget_us; /* 0 disables */
  uint32_t tx_batch;
  uint32_t tx_slots;
  uint32_t max_unsent_kb;
  uint32_t rx_batch;
  uint32_t inline_copy_threshold;
  uint32_t release_hold_us;                  /* 0 = off */
  uint8_t cc_algo;                           /* enum */
  uint8_t txtime;                            /* enum */
  uint8_t steering;                          /* enum */
  uint8_t pacing, ignore_path_mtu, gso, gro; /* 0 or 1 */
  uint8_t has_stateless_reset_secret;        /* 0 or 1 */
  /* With has_stateless_reset_secret 1, the listener's stateless reset secret (moqx derives one per
   * listener from quic.stateless_reset_secret_file): the worker's reset key, so the workers of the
   * listener, and those of a later process given the same secret, derive the same reset tokens.
   * With 0, each worker draws a random key at its start. */
  uint8_t stateless_reset_secret[32];
  uint8_t _pad[4];
} moqx_mvfstr_worker_config;

/* 904 bytes; the per-worker counter block. Rust writes it at the end of each pump on the owner
 * thread; C++ reads it there outside pumps. C++ checks size against its own sizeof. New fields go
 * at the end only. */
typedef struct moqx_mvfstr_counters {
  uint32_t size;
  uint32_t _pad0;
  uint64_t sendmmsg_calls;
  uint64_t sendmmsg_messages;
  uint64_t multi_connection_calls;
  uint64_t dropped_initials;
  uint64_t steered_in;
  uint64_t steered_out;
  uint64_t txtime_enabled; /* 0 or 1 */
  uint64_t tx_enobufs;
  uint64_t tx_partial;
  uint64_t datagram_size_short; /* connections whose DATAGRAM room is 1,200 bytes or less */
  uint64_t datagram_room_min;   /* smallest DATAGRAM room; 0 before the first connection */
  uint64_t id_mismatch;
  uint64_t pumps;
  uint64_t ops;
  uint64_t payload_parts;
  uint64_t payloads;
  uint64_t write_ops;
  /* Bytes sent and received, packets received and packets lost: summed over the worker's
   * connections from their ConnStats deltas. Packets sent: the endpoint's EndpointStats. */
  uint64_t bytes_sent;
  uint64_t bytes_received;
  uint64_t packets_sent;
  uint64_t packets_received;
  uint64_t packets_lost;
  uint64_t pump_duration_hist[MOQX_MVFSTR_PUMP_HIST_BUCKETS]; /* bucket i: [2^i, 2^(i+1)) ns */
  uint64_t malformed_ops; /* WRITE/DATAGRAM ops with a part outside the pump's arrays, of an
                             unknown kind or longer than its payload; each closes its connection
                             with INTERNAL_ERROR */
  /* EndpointStats::release_lateness: accepted messages with a release time, by how late they
   * reached the kernel: 0 us or less, up to 10, 25, 50, 100, 250 and 1,000 us, over 1,000 us. */
  uint64_t release_lateness[MOQX_MVFSTR_TX_HIST_BUCKETS];
  /* EndpointStats::messages_per_call: sendmmsg calls by the messages the kernel accepted: 1, 2-3,
   * 4-7, 8-15, 16-31, 32-63, 64-127, 128 or more. */
  uint64_t messages_per_call[MOQX_MVFSTR_TX_HIST_BUCKETS];
  /* The release hold's counters, EndpointStats::hold_*; 0 without a hold. */
  uint64_t hold_flushes_age;
  uint64_t hold_flushes_stamp;
  uint64_t hold_stop_flushes;
  uint64_t hold_late;
  uint64_t hold_blocked;
  uint64_t hold_carried_flushes;
  /* The waiting queue's peaks since the start or the last reset of the peaks:
   * EndpointStats::waiting_peak_bytes, waiting_peak_datagrams, and waiting_longest in whole
   * microseconds. */
  uint64_t waiting_peak_bytes;
  uint64_t waiting_peak_datagrams;
  uint64_t waiting_longest_us;
} moqx_mvfstr_counters;

/* 128 bytes; one per connection, Rust-owned, from NEW_CONN (its a) until RELEASE_CONN. Rust
 * refreshes the counters at each application visit of the connection; the peer's initial limits
 * are written once, at Connected. C++ reads it on the owner thread outside pumps and never after
 * staging the connection's RELEASE_CONN, which frees it. */
typedef struct moqx_mvfstr_conn_shared {
  uint64_t srtt_us;
  uint64_t rttvar_us;
  uint64_t latest_rtt_us;
  uint64_t cwnd_bytes;
  uint64_t bytes_in_flight;
  uint64_t bytes_sent;
  uint64_t bytes_received;
  uint64_t packets_sent;
  uint64_t packets_received;
  uint64_t packets_lost;
  uint64_t peer_max_streams_bidi; /* the peer's limits at Connected: streams we may open, */
  uint64_t peer_max_streams_uni;
  uint64_t peer_initial_max_stream_data_bidi_local;  /* and its transport parameters 0x05, */
  uint64_t peer_initial_max_stream_data_bidi_remote; /* 0x06 */
  uint64_t peer_initial_max_stream_data_uni;         /* and 0x07, as the peer advertised them */
  uint32_t max_datagram_size; /* longest DATAGRAM payload the peer takes now; 0: none */
  uint32_t alpn_index;        /* negotiated protocol's place in moqx_mvfstr_worker_config.alpn */
} moqx_mvfstr_conn_shared;

/* 32 bytes; what a worker's start found, for C++ to log once per listener.
 * Rust-owned, at a fixed address from moqx_mvfstr_worker_new until moqx_mvfstr_worker_free, and
 * never changed. */
typedef struct moqx_mvfstr_worker_start_info {
  uint64_t socket_send_buffer; /* SO_SNDBUF as the kernel reported it at the start (twice what a
                                  setsockopt was granted) */
  uint64_t socket_recv_buffer; /* SO_RCVBUF, as socket_send_buffer */
  const uint8_t* warnings;     /* one WARN line each: UTF-8 lines, each ending in '\n'; NULL when
                                  there are none */
  size_t warnings_len;
} moqx_mvfstr_worker_start_info;

/* The ABI revision the library was built with; equals MOQX_MVFSTR_ABI_VERSION when the header and
 * the library match. */
uint32_t moqx_mvfstr_version(void);

/* The EventBase host: one per IO EventBase, made, pumped and freed on that
 * EventBase's thread. */

/* Creates the host. Rust copies *callbacks, registers each fd it watches through register_fd (its
 * eventfd and timerfds now, sockets later) and passes cpp_host back to every callback. Returns NULL
 * on failure. */
moqx_mvfstr_host* moqx_mvfstr_host_new(const moqx_mvfstr_host_callbacks* callbacks, void* cpp_host);

/* One pump: exactly one call per pump. Returns 0, or -1 on failure: the crate panicked outside a
 * task poll, out is not written, and the host is failed for good (every later pump returns -1 at
 * once). A failed pump drops every task of the host before it returns, so each worker's endpoint
 * driver ends (its fd released through register_fd(-1, bit) first) and its steering share goes, so
 * the listener's other workers hand it no new connection. Each worker's socket stays open and bound
 * at its index of its listener's reuseport group until moqx_mvfstr_worker_free, through the udp_fd
 * the worker keeps, so the listener's other workers keep their connections; nothing reads it any
 * more. What a failed worker loses until its listener stops: its established connections, and the
 * new connections whose first datagram reaches its socket (with steering cid, those whose
 * client-chosen first destination connection ID names it, about 1 in N on a listener of N workers;
 * with tuple, the new flows the kernel's hash puts on its socket). Either way the input's payload
 * owners are the crate's: a failed pump returns those no worker took through iobuf_release before it
 * returns, those the dropped tasks held with them, and the rest when the workers and the host are
 * freed. After a -1, C++ closes every worker's sessions and pumps the host no more. The exception
 * is a NULL host, in or out, which callers must not pass: -1 at once, no owner taken (all stay with
 * the caller) and the host not failed. */
int moqx_mvfstr_pump(
    moqx_mvfstr_host* host,
    const moqx_mvfstr_pump_in* in,
    moqx_mvfstr_pump_out* out
);

/* Frees the host and every task it still holds. NULL is ignored. */
void moqx_mvfstr_host_free(moqx_mvfstr_host* host);

/* Frees an ingress segment's token (moqx_mvfstr_segment.token) once its IOBuf is freed. Any thread;
 * once per token. */
void moqx_mvfstr_bytes_release(uint64_t token);

/* The listener workers: one per (listener, IO EventBase), made, used and freed on
 * that EventBase's thread, between its host's moqx_mvfstr_host_new and moqx_mvfstr_host_free. */

/* Starts a worker of host serving udp_fd (bound and nonblocking) with *config, which is read only
 * during the call. index and workers place it among the listener's workers; steering is the
 * listener's steering group, or NULL. The worker owns udp_fd once the call returns non-NULL, and
 * keeps it open until moqx_mvfstr_worker_free, after a failed pump too; on failure (NULL) the
 * caller still owns it, and when error is not NULL and error_capacity is above 0 the reason is
 * written there: UTF-8 text with a terminating NUL, cut at a character boundary to fit
 * error_capacity bytes ("panic" when the start panicked). */
moqx_mvfstr_worker* moqx_mvfstr_worker_new(
    moqx_mvfstr_host* host,
    const moqx_mvfstr_worker_config* config,
    int udp_fd,
    moqx_mvfstr_steering* steering,
    uint32_t index,
    uint32_t workers,
    char* error,
    size_t error_capacity
);

/* The worker's tag on its host: the moqx_mvfstr_op.worker of its ops and the
 * moqx_mvfstr_event.worker of its events. Unique among the host's live workers, never
 * MOQX_MVFSTR_WORKER_NONE; a freed worker's tag is given out again. MOQX_MVFSTR_WORKER_NONE for
 * NULL. */
uint8_t moqx_mvfstr_worker_tag(const moqx_mvfstr_worker* worker);

/* Starts a graceful shutdown: new connections are refused, and mvfstr closes those still open once
 * grace_ms has passed. NULL is ignored. */
void moqx_mvfstr_worker_quiesce(moqx_mvfstr_worker* worker, uint64_t grace_ms);

/* The worker's counter block, at a fixed address until moqx_mvfstr_worker_free; NULL for NULL. */
const moqx_mvfstr_counters* moqx_mvfstr_worker_counters(const moqx_mvfstr_worker* worker);

/* What the worker's start found, fixed until moqx_mvfstr_worker_free; NULL for NULL. */
const moqx_mvfstr_worker_start_info* moqx_mvfstr_worker_start(const moqx_mvfstr_worker* worker);

/* Starts a new span of the waiting queue's peaks (moqx_mvfstr_counters.waiting_peak_bytes,
 * waiting_peak_datagrams and waiting_longest_us), which the counter block shows zeroed at once.
 * Called outside pumps; NULL is ignored. */
void moqx_mvfstr_worker_reset_waiting_peaks(moqx_mvfstr_worker* worker);

/* Frees the worker and closes its udp_fd. Its driver ends in a later pump of the host, dropping
 * every connection it still has, and its tag is free again: its ops that no pump has taken must not
 * reach one (C++ gives them MOQX_MVFSTR_WORKER_NONE and frees their payload owners itself). NULL is
 * ignored. */
void moqx_mvfstr_worker_free(moqx_mvfstr_worker* worker);

/* A steering group for `steering: cid` (mvfstr's Steering): shared by the workers of one listener
 * on several EventBases. Any thread; freed after every worker that holds it. NULL on failure. */
moqx_mvfstr_steering* moqx_mvfstr_steering_new(uint32_t workers);

/* Frees the group; workers that hold it keep their share. NULL is ignored. */
void moqx_mvfstr_steering_free(moqx_mvfstr_steering* steering);

#ifdef __cplusplus
} /* extern "C" */
#define MOQX_MVFSTR_ASSERT_RECORD(T, size, align)                                                  \
  static_assert(sizeof(T) == (size) && alignof(T) == (align), #T ": layout differs from the ABI")
#define MOQX_MVFSTR_ASSERT_FIELD(T, f, offset, width)                                              \
  static_assert(                                                                                   \
      offsetof(T, f) == (offset) && sizeof(T::f) == (width),                                       \
      #T "." #f ": offset or width differs from the ABI"                                           \
  )
#else
#define MOQX_MVFSTR_ASSERT_RECORD(T, size, align)                                                  \
  _Static_assert(sizeof(T) == (size) && _Alignof(T) == (align), #T ": layout differs from the ABI")
#define MOQX_MVFSTR_ASSERT_FIELD(T, f, offset, width)                                              \
  _Static_assert(                                                                                  \
      offsetof(T, f) == (offset) && sizeof(((T*)0)->f) == (width),                                 \
      #T "." #f ": offset or width differs from the ABI"                                           \
  )
#endif

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_conn_key, 8, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_key, index, 0, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_key, gen, 4, 4);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_host_callbacks, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_host_callbacks, register_fd, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_host_callbacks, watch_writable, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_host_callbacks, iobuf_release, 16, 8);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_addr, 24, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_addr, ip, 0, 16);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_addr, scope_id, 16, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_addr, port, 20, 2);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_addr, family, 22, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_addr, _pad, 23, 1);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_pump_in, 80, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, evb_iteration, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, ready_mask, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, ops, 16, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, n_ops, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, parts, 32, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, n_parts, 40, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, payloads, 48, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, n_payloads, 56, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, inline_bytes, 64, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_in, n_inline, 72, 8);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_op, 40, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, kind, 0, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, flags, 1, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, urgency, 2, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, worker, 3, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, conn_index, 4, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, conn_gen, 8, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, order, 12, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, parts_first, 16, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, parts_count, 20, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, stream, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_op, value, 32, 8);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_part, 8, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_part, kind_and_len, 0, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_part, offset_or_index, 4, 4);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_payload, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_payload, data, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_payload, len, 8, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_payload, _pad, 12, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_payload, owner, 16, 8);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_pump_out, 56, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_out, events, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_out, n_events, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_out, segments, 16, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_out, n_segments, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_out, addrs, 32, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_out, n_addrs, 40, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_pump_out, more, 48, 1);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_event, 40, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, kind, 0, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, flags, 1, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, worker, 2, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, _pad0, 3, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, conn_index, 4, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, conn_gen, 8, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, _pad1, 12, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, stream, 16, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, a, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_event, b, 32, 8);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_segment, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_segment, data, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_segment, len, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_segment, token, 16, 8);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_worker_config, 200, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, cert_chain_pem, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, cert_chain_pem_len, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, private_key_pem, 16, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, private_key_pem_len, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, alpn, 32, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, alpn_len, 40, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, initial_max_data, 48, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, initial_max_stream_data_bidi_local, 56, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, initial_max_stream_data_bidi_remote, 64, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, initial_max_stream_data_uni, 72, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, initial_max_streams_bidi, 80, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, initial_max_streams_uni, 88, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, idle_timeout_ms, 96, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, udp_socket_buffer_bytes, 104, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, max_cwnd_in_mss, 112, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, max_ack_delay_us, 120, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, build_horizon_us, 124, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, work_budget_us, 128, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, tx_batch, 132, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, tx_slots, 136, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, max_unsent_kb, 140, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, rx_batch, 144, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, inline_copy_threshold, 148, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, release_hold_us, 152, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, cc_algo, 156, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, txtime, 157, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, steering, 158, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, pacing, 159, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, ignore_path_mtu, 160, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, gso, 161, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, gro, 162, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, has_stateless_reset_secret, 163, 1);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, stateless_reset_secret, 164, 32);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_config, _pad, 196, 4);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_counters, 904, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, size, 0, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, _pad0, 4, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, sendmmsg_calls, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, sendmmsg_messages, 16, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, multi_connection_calls, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, dropped_initials, 32, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, steered_in, 40, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, steered_out, 48, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, txtime_enabled, 56, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, tx_enobufs, 64, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, tx_partial, 72, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, datagram_size_short, 80, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, datagram_room_min, 88, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, id_mismatch, 96, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, pumps, 104, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, ops, 112, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, payload_parts, 120, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, payloads, 128, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, write_ops, 136, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, bytes_sent, 144, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, bytes_received, 152, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, packets_sent, 160, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, packets_received, 168, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, packets_lost, 176, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, pump_duration_hist, 184, 512);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, malformed_ops, 696, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, release_lateness, 704, 64);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, messages_per_call, 768, 64);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, hold_flushes_age, 832, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, hold_flushes_stamp, 840, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, hold_stop_flushes, 848, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, hold_late, 856, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, hold_blocked, 864, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, hold_carried_flushes, 872, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, waiting_peak_bytes, 880, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, waiting_peak_datagrams, 888, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_counters, waiting_longest_us, 896, 8);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_conn_shared, 128, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, srtt_us, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, rttvar_us, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, latest_rtt_us, 16, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, cwnd_bytes, 24, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, bytes_in_flight, 32, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, bytes_sent, 40, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, bytes_received, 48, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, packets_sent, 56, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, packets_received, 64, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, packets_lost, 72, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, peer_max_streams_bidi, 80, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, peer_max_streams_uni, 88, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, peer_initial_max_stream_data_bidi_local, 96, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, peer_initial_max_stream_data_bidi_remote, 104, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, peer_initial_max_stream_data_uni, 112, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, max_datagram_size, 120, 4);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_conn_shared, alpn_index, 124, 4);

MOQX_MVFSTR_ASSERT_RECORD(moqx_mvfstr_worker_start_info, 32, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_start_info, socket_send_buffer, 0, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_start_info, socket_recv_buffer, 8, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_start_info, warnings, 16, 8);
MOQX_MVFSTR_ASSERT_FIELD(moqx_mvfstr_worker_start_info, warnings_len, 24, 8);

#undef MOQX_MVFSTR_ASSERT_FIELD
#undef MOQX_MVFSTR_ASSERT_RECORD

#endif /* MOQX_MVFSTR_H */
