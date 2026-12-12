// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The harvest sums of a worker's counter block: traffic summed over the worker's connections from
//! their `ConnStats` deltas, and packets sent from the endpoint's `EndpointStats`. C++ reads the
//! block once a second and adds what grew since its last read.

use mvfstr_driver::EndpointStats;
use mvfstr_proto::ConnStats;

use crate::ffi::Counters;

/// Traffic summed over a worker's connections, each counted from the deltas between successive
/// readings of its `ConnStats`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct TrafficSums {
    /// Bytes sent in UDP payloads.
    pub bytes_sent: u64,
    /// Bytes received in UDP payloads.
    pub bytes_received: u64,
    /// Packets received and processed.
    pub packets_received: u64,
    /// Packets declared lost.
    pub packets_lost: u64,
}

impl TrafficSums {
    /// Adds one connection's progress from its reading `before` to its reading `after`; a
    /// connection's first reading is taken against `ConnStats::default()`.
    pub fn add(&mut self, before: &ConnStats, after: &ConnStats) {
        self.bytes_sent += after.sent_bytes.saturating_sub(before.sent_bytes);
        self.bytes_received += after.recv_bytes.saturating_sub(before.recv_bytes);
        self.packets_received += after.recv_packets.saturating_sub(before.recv_packets);
        self.packets_lost += after.lost_packets.saturating_sub(before.lost_packets);
    }

    /// Writes the harvest sums into `counters`: bytes sent and received, packets received and
    /// lost from these sums, packets sent from `endpoint`.
    pub fn fill(&self, endpoint: &EndpointStats, counters: &mut Counters) {
        counters.bytes_sent = self.bytes_sent;
        counters.bytes_received = self.bytes_received;
        counters.packets_sent = endpoint.sent_packets;
        counters.packets_received = self.packets_received;
        counters.packets_lost = self.packets_lost;
    }
}

/// Writes the endpoint's own counters into `counters`: `sendmmsg` calls and messages, the calls
/// that carried more than one connection, Initials dropped, datagrams steered in and out, the
/// calls the kernel refused with ENOBUFS or took in part, the hand-off lateness and
/// messages-per-call buckets, the release hold's counters, and the waiting queue's peaks since the
/// start or the last reset of the peaks (the longest wait in whole microseconds).
pub fn fill_endpoint(endpoint: &EndpointStats, counters: &mut Counters) {
    counters.sendmmsg_calls = endpoint.sendmmsg_calls;
    counters.sendmmsg_messages = endpoint.sendmmsg_messages;
    counters.multi_connection_calls = endpoint.multi_connection_calls;
    counters.dropped_initials = endpoint.dropped_initials;
    counters.steered_in = endpoint.steered_in;
    counters.steered_out = endpoint.steered_out;
    counters.tx_enobufs = endpoint.tx_enobufs;
    counters.tx_partial = endpoint.tx_partial;
    counters.release_lateness = endpoint.release_lateness;
    counters.messages_per_call = endpoint.messages_per_call;
    counters.hold_flushes_age = endpoint.hold_flushes_age;
    counters.hold_flushes_stamp = endpoint.hold_flushes_stamp;
    counters.hold_stop_flushes = endpoint.hold_stop_flushes;
    counters.hold_late = endpoint.hold_late;
    counters.hold_blocked = endpoint.hold_blocked;
    counters.hold_carried_flushes = endpoint.hold_carried_flushes;
    counters.waiting_peak_bytes = endpoint.waiting_peak_bytes;
    counters.waiting_peak_datagrams = endpoint.waiting_peak_datagrams;
    counters.waiting_longest_us =
        u64::try_from(endpoint.waiting_longest.as_micros()).unwrap_or(u64::MAX);
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use super::*;

    /// A reading of one connection's stats with these traffic counters.
    fn reading(
        sent: u64,
        received: u64,
        sent_packets: u64,
        recv_packets: u64,
        lost: u64,
    ) -> ConnStats {
        ConnStats {
            sent_bytes: sent,
            recv_bytes: received,
            sent_packets,
            recv_packets,
            lost_packets: lost,
            // Current values, not counters: they never add to a sum.
            cwnd: 90_000,
            bytes_in_flight: 30_000,
            smoothed_rtt: Duration::from_millis(12),
            latest_rtt: Duration::from_millis(15),
            rtt_var: Duration::from_millis(2),
            ..ConnStats::default()
        }
    }

    /// Known deltas produce the expected sums: each connection adds what grew between its
    /// successive readings, from `ConnStats::default()` at its first, and a reading that repeats
    /// the previous one adds nothing.
    #[test]
    fn known_conn_stats_deltas_give_the_expected_sums() {
        let mut sums = TrafficSums::default();
        let a0 = ConnStats::default();
        let a1 = reading(10_000, 2_000, 9, 4, 1);
        let a2 = reading(13_500, 2_600, 12, 6, 1);
        let b0 = ConnStats::default();
        let b1 = reading(5_000, 1_500, 4, 3, 0);
        let b2 = reading(7_000, 1_700, 6, 4, 2);

        sums.add(&a0, &a1);
        assert_eq!(
            sums,
            TrafficSums {
                bytes_sent: 10_000,
                bytes_received: 2_000,
                packets_received: 4,
                packets_lost: 1,
            }
        );
        sums.add(&b0, &b1);
        sums.add(&a1, &a2);
        sums.add(&a2, &a2);
        assert_eq!(
            sums,
            TrafficSums {
                bytes_sent: 13_500 + 5_000,
                bytes_received: 2_600 + 1_500,
                packets_received: 6 + 3,
                packets_lost: 1,
            }
        );
        sums.add(&b1, &b2);
        assert_eq!(
            sums,
            TrafficSums {
                bytes_sent: 13_500 + 7_000,
                bytes_received: 2_600 + 1_700,
                packets_received: 6 + 4,
                packets_lost: 1 + 2,
            }
        );
    }

    /// The block's harvest sums: bytes and packets received and lost from the connections'
    /// deltas, packets sent from the endpoint's `EndpointStats` (the driver's sum of its
    /// connections' `sent_packets`, current at each turn).
    #[test]
    fn the_counter_block_takes_traffic_sums_and_the_endpoints_packets_sent() {
        let sums = TrafficSums {
            bytes_sent: 1_234_567,
            bytes_received: 45_678,
            packets_received: 321,
            packets_lost: 7,
        };
        let mut endpoint = EndpointStats::default();
        endpoint.sent_packets = 912;
        endpoint.sent_datagrams = 905;
        let mut counters = Counters::default();
        sums.fill(&endpoint, &mut counters);
        assert_eq!(counters.bytes_sent, 1_234_567);
        assert_eq!(counters.bytes_received, 45_678);
        assert_eq!(counters.packets_received, 321);
        assert_eq!(counters.packets_lost, 7);
        assert_eq!(counters.packets_sent, 912);
    }

    /// The block's endpoint counters come from `EndpointStats` as they are, the ENOBUFS and
    /// partial-send counts included, and the traffic sums are left alone.
    #[test]
    fn the_counter_block_takes_the_endpoints_transmit_and_steering_counters() {
        let mut endpoint = EndpointStats::default();
        endpoint.sendmmsg_calls = 101;
        endpoint.sendmmsg_messages = 202;
        endpoint.multi_connection_calls = 303;
        endpoint.dropped_initials = 4;
        endpoint.steered_in = 55;
        endpoint.steered_out = 66;
        endpoint.tx_enobufs = 7;
        endpoint.tx_partial = 8;
        endpoint.sent_packets = 999;
        let mut counters = Counters {
            bytes_sent: 11,
            packets_sent: 12,
            ..Counters::default()
        };
        fill_endpoint(&endpoint, &mut counters);
        assert_eq!(counters.sendmmsg_calls, 101);
        assert_eq!(counters.sendmmsg_messages, 202);
        assert_eq!(counters.multi_connection_calls, 303);
        assert_eq!(counters.dropped_initials, 4);
        assert_eq!(counters.steered_in, 55);
        assert_eq!(counters.steered_out, 66);
        assert_eq!(counters.tx_enobufs, 7);
        assert_eq!(counters.tx_partial, 8);
        assert_eq!(counters.bytes_sent, 11);
        assert_eq!(counters.packets_sent, 12);
    }

    /// The block also takes mvfstr's hand-off lateness and messages-per-call buckets, the release
    /// hold's counters and the waiting queue's three peaks from `EndpointStats` as they are, the
    /// longest wait in whole microseconds (truncated), and the other counters are left alone.
    #[test]
    fn the_counter_block_takes_the_hand_off_buckets_hold_counters_and_waiting_peaks() {
        let mut endpoint = EndpointStats::default();
        endpoint.release_lateness = [11, 12, 13, 14, 15, 16, 17, 18];
        endpoint.messages_per_call = [21, 22, 23, 24, 25, 26, 27, 28];
        endpoint.hold_flushes_age = 31;
        endpoint.hold_flushes_stamp = 32;
        endpoint.hold_stop_flushes = 33;
        endpoint.hold_late = 34;
        endpoint.hold_blocked = 35;
        endpoint.hold_carried_flushes = 36;
        endpoint.waiting_peak_bytes = 40_800;
        endpoint.waiting_peak_datagrams = 34;
        endpoint.waiting_longest = Duration::from_nanos(1_234_999);
        let mut counters = Counters {
            bytes_sent: 11,
            pumps: 13,
            ..Counters::default()
        };
        fill_endpoint(&endpoint, &mut counters);
        assert_eq!(counters.release_lateness, [11, 12, 13, 14, 15, 16, 17, 18]);
        assert_eq!(counters.messages_per_call, [21, 22, 23, 24, 25, 26, 27, 28]);
        assert_eq!(counters.hold_flushes_age, 31);
        assert_eq!(counters.hold_flushes_stamp, 32);
        assert_eq!(counters.hold_stop_flushes, 33);
        assert_eq!(counters.hold_late, 34);
        assert_eq!(counters.hold_blocked, 35);
        assert_eq!(counters.hold_carried_flushes, 36);
        assert_eq!(counters.waiting_peak_bytes, 40_800);
        assert_eq!(counters.waiting_peak_datagrams, 34);
        assert_eq!(counters.waiting_longest_us, 1_234);
        assert_eq!(counters.bytes_sent, 11);
        assert_eq!(counters.pumps, 13);
    }
}
