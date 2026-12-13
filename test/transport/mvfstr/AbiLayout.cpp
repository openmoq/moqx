/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// C++ mirror of the mvfstr crate's C ABI record layouts. The Rust side asserts the same numbers in
// moqx/rust/moqx-mvfstr/src/layout_tests.rs; a drift on either side fails its build. Each record:
// size and alignment (the natural alignment of an LP64 target, no packed structs), then every field
// with its offset and width. The comment on a field is its C type.

#include "moqx_mvfstr.h"

#include <cstddef>
#include <type_traits>

#define ABI_RECORD(T, size, align)                                                                 \
  static_assert(std::is_standard_layout_v<T>, #T ": not standard layout");                         \
  static_assert(sizeof(T) == (size), #T ": size differs from the ABI");                            \
  static_assert(alignof(T) == (align), #T ": alignment differs from the ABI")

#define ABI_FIELD(T, f, offset, width)                                                             \
  static_assert(offsetof(T, f) == (offset), #T "." #f ": offset differs from the ABI");            \
  static_assert(sizeof(T::f) == (width), #T "." #f ": width differs from the ABI")

ABI_RECORD(moqx_mvfstr_conn_key, 8, 4);
ABI_FIELD(moqx_mvfstr_conn_key, index, 0, 4); // uint32_t
ABI_FIELD(moqx_mvfstr_conn_key, gen, 4, 4);   // uint32_t

ABI_RECORD(moqx_mvfstr_host_callbacks, 24, 8);
ABI_FIELD(moqx_mvfstr_host_callbacks, register_fd, 0, 8);    // int (*)(void*, int, uint32_t)
ABI_FIELD(moqx_mvfstr_host_callbacks, watch_writable, 8, 8); // void (*)(void*, int)
ABI_FIELD(moqx_mvfstr_host_callbacks, iobuf_release, 16, 8); // void (*)(void*)

ABI_RECORD(moqx_mvfstr_addr, 24, 4);
ABI_FIELD(moqx_mvfstr_addr, ip, 0, 16);       // uint8_t[16]
ABI_FIELD(moqx_mvfstr_addr, scope_id, 16, 4); // uint32_t
ABI_FIELD(moqx_mvfstr_addr, port, 20, 2);     // uint16_t
ABI_FIELD(moqx_mvfstr_addr, family, 22, 1);   // uint8_t
ABI_FIELD(moqx_mvfstr_addr, _pad, 23, 1);     // uint8_t

ABI_RECORD(moqx_mvfstr_pump_in, 80, 8);
ABI_FIELD(moqx_mvfstr_pump_in, evb_iteration, 0, 8); // uint64_t
ABI_FIELD(moqx_mvfstr_pump_in, ready_mask, 8, 8);    // uint64_t
ABI_FIELD(moqx_mvfstr_pump_in, ops, 16, 8);          // const struct moqx_mvfstr_op*
ABI_FIELD(moqx_mvfstr_pump_in, n_ops, 24, 8);        // size_t
ABI_FIELD(moqx_mvfstr_pump_in, parts, 32, 8);        // const struct moqx_mvfstr_part*
ABI_FIELD(moqx_mvfstr_pump_in, n_parts, 40, 8);      // size_t
ABI_FIELD(moqx_mvfstr_pump_in, payloads, 48, 8);     // const struct moqx_mvfstr_payload*
ABI_FIELD(moqx_mvfstr_pump_in, n_payloads, 56, 8);   // size_t
ABI_FIELD(moqx_mvfstr_pump_in, inline_bytes, 64, 8); // const uint8_t*
ABI_FIELD(moqx_mvfstr_pump_in, n_inline, 72, 8);     // size_t

ABI_RECORD(moqx_mvfstr_op, 40, 8);
ABI_FIELD(moqx_mvfstr_op, kind, 0, 1);         // uint8_t
ABI_FIELD(moqx_mvfstr_op, flags, 1, 1);        // uint8_t
ABI_FIELD(moqx_mvfstr_op, urgency, 2, 1);      // uint8_t
ABI_FIELD(moqx_mvfstr_op, worker, 3, 1);       // uint8_t
ABI_FIELD(moqx_mvfstr_op, conn_index, 4, 4);   // uint32_t
ABI_FIELD(moqx_mvfstr_op, conn_gen, 8, 4);     // uint32_t
ABI_FIELD(moqx_mvfstr_op, order, 12, 4);       // uint32_t
ABI_FIELD(moqx_mvfstr_op, parts_first, 16, 4); // uint32_t
ABI_FIELD(moqx_mvfstr_op, parts_count, 20, 4); // uint32_t
ABI_FIELD(moqx_mvfstr_op, stream, 24, 8);      // uint64_t
ABI_FIELD(moqx_mvfstr_op, value, 32, 8);       // uint64_t

ABI_RECORD(moqx_mvfstr_part, 8, 4);
ABI_FIELD(moqx_mvfstr_part, kind_and_len, 0, 4);    // uint32_t
ABI_FIELD(moqx_mvfstr_part, offset_or_index, 4, 4); // uint32_t

ABI_RECORD(moqx_mvfstr_payload, 24, 8);
ABI_FIELD(moqx_mvfstr_payload, data, 0, 8);   // const uint8_t*
ABI_FIELD(moqx_mvfstr_payload, len, 8, 4);    // uint32_t
ABI_FIELD(moqx_mvfstr_payload, _pad, 12, 4);  // uint32_t
ABI_FIELD(moqx_mvfstr_payload, owner, 16, 8); // void*

ABI_RECORD(moqx_mvfstr_pump_out, 56, 8);
ABI_FIELD(moqx_mvfstr_pump_out, events, 0, 8);      // const struct moqx_mvfstr_event*
ABI_FIELD(moqx_mvfstr_pump_out, n_events, 8, 8);    // size_t
ABI_FIELD(moqx_mvfstr_pump_out, segments, 16, 8);   // const struct moqx_mvfstr_segment*
ABI_FIELD(moqx_mvfstr_pump_out, n_segments, 24, 8); // size_t
ABI_FIELD(moqx_mvfstr_pump_out, addrs, 32, 8);      // const struct moqx_mvfstr_addr*
ABI_FIELD(moqx_mvfstr_pump_out, n_addrs, 40, 8);    // size_t
ABI_FIELD(moqx_mvfstr_pump_out, more, 48, 1);       // uint8_t

ABI_RECORD(moqx_mvfstr_event, 40, 8);
ABI_FIELD(moqx_mvfstr_event, kind, 0, 1);       // uint8_t
ABI_FIELD(moqx_mvfstr_event, flags, 1, 1);      // uint8_t
ABI_FIELD(moqx_mvfstr_event, worker, 2, 1);     // uint8_t
ABI_FIELD(moqx_mvfstr_event, _pad0, 3, 1);      // uint8_t
ABI_FIELD(moqx_mvfstr_event, conn_index, 4, 4); // uint32_t
ABI_FIELD(moqx_mvfstr_event, conn_gen, 8, 4);   // uint32_t
ABI_FIELD(moqx_mvfstr_event, _pad1, 12, 4);     // uint32_t
ABI_FIELD(moqx_mvfstr_event, stream, 16, 8);    // uint64_t
ABI_FIELD(moqx_mvfstr_event, a, 24, 8);         // uint64_t
ABI_FIELD(moqx_mvfstr_event, b, 32, 8);         // uint64_t

ABI_RECORD(moqx_mvfstr_segment, 24, 8);
ABI_FIELD(moqx_mvfstr_segment, data, 0, 8);   // const uint8_t*
ABI_FIELD(moqx_mvfstr_segment, len, 8, 8);    // uint64_t
ABI_FIELD(moqx_mvfstr_segment, token, 16, 8); // uint64_t

// Layout: byte ranges first, then the moqx QuicConfig values, then MvfstrConfig widest first, then
// the enum and flag bytes, then the listener's stateless reset secret. release_hold_us is the last
// 32-bit field, after inline_copy_threshold.
ABI_RECORD(moqx_mvfstr_worker_config, 200, 8);
ABI_FIELD(moqx_mvfstr_worker_config, cert_chain_pem, 0, 8);                       // const uint8_t*
ABI_FIELD(moqx_mvfstr_worker_config, cert_chain_pem_len, 8, 8);                   // size_t
ABI_FIELD(moqx_mvfstr_worker_config, private_key_pem, 16, 8);                     // const uint8_t*
ABI_FIELD(moqx_mvfstr_worker_config, private_key_pem_len, 24, 8);                 // size_t
ABI_FIELD(moqx_mvfstr_worker_config, alpn, 32, 8);                                // const uint8_t*
ABI_FIELD(moqx_mvfstr_worker_config, alpn_len, 40, 8);                            // size_t
ABI_FIELD(moqx_mvfstr_worker_config, initial_max_data, 48, 8);                    // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, initial_max_stream_data_bidi_local, 56, 8);  // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, initial_max_stream_data_bidi_remote, 64, 8); // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, initial_max_stream_data_uni, 72, 8);         // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, initial_max_streams_bidi, 80, 8);            // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, initial_max_streams_uni, 88, 8);             // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, idle_timeout_ms, 96, 8);                     // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, udp_socket_buffer_bytes, 104, 8);            // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, max_cwnd_in_mss, 112, 8);                    // uint64_t
ABI_FIELD(moqx_mvfstr_worker_config, max_ack_delay_us, 120, 4);                   // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, build_horizon_us, 124, 4);                   // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, work_budget_us, 128, 4);                     // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, tx_batch, 132, 4);                           // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, tx_slots, 136, 4);                           // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, max_unsent_kb, 140, 4);                      // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, rx_batch, 144, 4);                           // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, inline_copy_threshold, 148, 4);              // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, release_hold_us, 152, 4);                    // uint32_t
ABI_FIELD(moqx_mvfstr_worker_config, cc_algo, 156, 1);                            // uint8_t enum
ABI_FIELD(moqx_mvfstr_worker_config, txtime, 157, 1);                             // uint8_t enum
ABI_FIELD(moqx_mvfstr_worker_config, steering, 158, 1);                           // uint8_t enum
ABI_FIELD(moqx_mvfstr_worker_config, pacing, 159, 1);                             // uint8_t 0/1
ABI_FIELD(moqx_mvfstr_worker_config, ignore_path_mtu, 160, 1);                    // uint8_t 0/1
ABI_FIELD(moqx_mvfstr_worker_config, gso, 161, 1);                                // uint8_t 0/1
ABI_FIELD(moqx_mvfstr_worker_config, gro, 162, 1);                                // uint8_t 0/1
ABI_FIELD(moqx_mvfstr_worker_config, has_stateless_reset_secret, 163, 1);         // uint8_t 0/1
ABI_FIELD(moqx_mvfstr_worker_config, stateless_reset_secret, 164, 32);            // uint8_t[32]
ABI_FIELD(moqx_mvfstr_worker_config, _pad, 196, 4);                               // uint8_t[4]

// Layout: the leading size word, the send, steering, datagram and staging counters, the harvest's
// traffic sums, then 64 pump-duration buckets. New fields go at the end only: malformed_ops, then
// the hand-off lateness and messages-per-call buckets, the release hold counters and the waiting
// peaks.
ABI_RECORD(moqx_mvfstr_counters, 904, 8);
ABI_FIELD(moqx_mvfstr_counters, size, 0, 4);                     // uint32_t
ABI_FIELD(moqx_mvfstr_counters, _pad0, 4, 4);                    // uint32_t
ABI_FIELD(moqx_mvfstr_counters, sendmmsg_calls, 8, 8);           // uint64_t
ABI_FIELD(moqx_mvfstr_counters, sendmmsg_messages, 16, 8);       // uint64_t
ABI_FIELD(moqx_mvfstr_counters, multi_connection_calls, 24, 8);  // uint64_t
ABI_FIELD(moqx_mvfstr_counters, dropped_initials, 32, 8);        // uint64_t
ABI_FIELD(moqx_mvfstr_counters, steered_in, 40, 8);              // uint64_t
ABI_FIELD(moqx_mvfstr_counters, steered_out, 48, 8);             // uint64_t
ABI_FIELD(moqx_mvfstr_counters, txtime_enabled, 56, 8);          // uint64_t
ABI_FIELD(moqx_mvfstr_counters, tx_enobufs, 64, 8);              // uint64_t
ABI_FIELD(moqx_mvfstr_counters, tx_partial, 72, 8);              // uint64_t
ABI_FIELD(moqx_mvfstr_counters, datagram_size_short, 80, 8);     // uint64_t
ABI_FIELD(moqx_mvfstr_counters, datagram_room_min, 88, 8);       // uint64_t
ABI_FIELD(moqx_mvfstr_counters, id_mismatch, 96, 8);             // uint64_t
ABI_FIELD(moqx_mvfstr_counters, pumps, 104, 8);                  // uint64_t
ABI_FIELD(moqx_mvfstr_counters, ops, 112, 8);                    // uint64_t
ABI_FIELD(moqx_mvfstr_counters, payload_parts, 120, 8);          // uint64_t
ABI_FIELD(moqx_mvfstr_counters, payloads, 128, 8);               // uint64_t
ABI_FIELD(moqx_mvfstr_counters, write_ops, 136, 8);              // uint64_t
ABI_FIELD(moqx_mvfstr_counters, bytes_sent, 144, 8);             // uint64_t
ABI_FIELD(moqx_mvfstr_counters, bytes_received, 152, 8);         // uint64_t
ABI_FIELD(moqx_mvfstr_counters, packets_sent, 160, 8);           // uint64_t
ABI_FIELD(moqx_mvfstr_counters, packets_received, 168, 8);       // uint64_t
ABI_FIELD(moqx_mvfstr_counters, packets_lost, 176, 8);           // uint64_t
ABI_FIELD(moqx_mvfstr_counters, pump_duration_hist, 184, 512);   // uint64_t[64]
ABI_FIELD(moqx_mvfstr_counters, malformed_ops, 696, 8);          // uint64_t
ABI_FIELD(moqx_mvfstr_counters, release_lateness, 704, 64);      // uint64_t[8]
ABI_FIELD(moqx_mvfstr_counters, messages_per_call, 768, 64);     // uint64_t[8]
ABI_FIELD(moqx_mvfstr_counters, hold_flushes_age, 832, 8);       // uint64_t
ABI_FIELD(moqx_mvfstr_counters, hold_flushes_stamp, 840, 8);     // uint64_t
ABI_FIELD(moqx_mvfstr_counters, hold_stop_flushes, 848, 8);      // uint64_t
ABI_FIELD(moqx_mvfstr_counters, hold_late, 856, 8);              // uint64_t
ABI_FIELD(moqx_mvfstr_counters, hold_blocked, 864, 8);           // uint64_t
ABI_FIELD(moqx_mvfstr_counters, hold_carried_flushes, 872, 8);   // uint64_t
ABI_FIELD(moqx_mvfstr_counters, waiting_peak_bytes, 880, 8);     // uint64_t
ABI_FIELD(moqx_mvfstr_counters, waiting_peak_datagrams, 888, 8); // uint64_t
ABI_FIELD(moqx_mvfstr_counters, waiting_longest_us, 896, 8);     // uint64_t

ABI_RECORD(moqx_mvfstr_conn_shared, 128, 8);
ABI_FIELD(moqx_mvfstr_conn_shared, srtt_us, 0, 8);                                    // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, rttvar_us, 8, 8);                                  // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, latest_rtt_us, 16, 8);                             // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, cwnd_bytes, 24, 8);                                // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, bytes_in_flight, 32, 8);                           // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, bytes_sent, 40, 8);                                // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, bytes_received, 48, 8);                            // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, packets_sent, 56, 8);                              // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, packets_received, 64, 8);                          // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, packets_lost, 72, 8);                              // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, peer_max_streams_bidi, 80, 8);                     // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, peer_max_streams_uni, 88, 8);                      // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, peer_initial_max_stream_data_bidi_local, 96, 8);   // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, peer_initial_max_stream_data_bidi_remote, 104, 8); // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, peer_initial_max_stream_data_uni, 112, 8);         // uint64_t
ABI_FIELD(moqx_mvfstr_conn_shared, max_datagram_size, 120, 4);                        // uint32_t
ABI_FIELD(moqx_mvfstr_conn_shared, alpn_index, 124, 4);                               // uint32_t

ABI_RECORD(moqx_mvfstr_worker_start_info, 32, 8);
ABI_FIELD(moqx_mvfstr_worker_start_info, socket_send_buffer, 0, 8); // uint64_t
ABI_FIELD(moqx_mvfstr_worker_start_info, socket_recv_buffer, 8, 8); // uint64_t
ABI_FIELD(moqx_mvfstr_worker_start_info, warnings, 16, 8);          // const uint8_t*
ABI_FIELD(moqx_mvfstr_worker_start_info, warnings_len, 24, 8);      // size_t
