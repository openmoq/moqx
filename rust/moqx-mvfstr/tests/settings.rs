// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Settings tests. First `MvfstrConfig.ignore_path_mtu`, translated both ways to the datagram
//! sizes and advertised max_udp_payload_size of moqx's mvfst listeners, in the config and end to
//! end through a capturing relay on the loopback path. The rest of the settings translation
//! (windows, stream limits, idle timeout, `max_ack_delay`, the congestion controller, the window
//! cap, steering and the backend options) is checked field by field after them, then
//! `release_hold_us` (settings parsing and bounds), and the stateless reset secret last.

mod support;

use std::sync::Arc;
use std::time::Duration;

use moqx_mvfstr::ffi::*;
use moqx_mvfstr::settings::CcAlgo;
use moqx_mvfstr::settings::MAX_RELEASE_HOLD_US;
use moqx_mvfstr::settings::Settings;
use moqx_mvfstr::settings::SettingsError;
use moqx_mvfstr::settings::SteeringMode;
use moqx_mvfstr::settings::Txtime;
use mvfstr_io::MmsgOptions;
use mvfstr_proto::CongestionControl;
use mvfstr_proto::ConnectionId;
use mvfstr_proto::DatagramSize;
use mvfstr_proto::Dir;
use mvfstr_proto::Initiator;
use mvfstr_proto::TransportConfig;
use mvfstr_proto::reset_token;
use support::client::Cmd;
use support::lab::Lab;
use support::lab::LabOptions;
use support::lab::base_settings;
use support::lab::client_transport;
use support::lab::server_uni;
use support::ops::Part;
use support::ops::Stage;
use support::ops::pattern;

const LONG: Duration = Duration::from_secs(30);

/// The `WorkerConfig` C++ would pass for `settings`, viewing `alpn` (the length-prefixed list)
/// and the settings' PEM bytes.
fn record(settings: &Settings, alpn: &mut Vec<u8>) -> WorkerConfig {
    alpn.clear();
    for name in &settings.alpn {
        alpn.push(u8::try_from(name.len()).expect("a short ALPN"));
        alpn.extend_from_slice(name);
    }
    WorkerConfig {
        cert_chain_pem: settings.cert_chain_pem.as_ptr(),
        cert_chain_pem_len: settings.cert_chain_pem.len(),
        private_key_pem: settings.private_key_pem.as_ptr(),
        private_key_pem_len: settings.private_key_pem.len(),
        alpn: alpn.as_ptr(),
        alpn_len: alpn.len(),
        initial_max_data: settings.initial_max_data,
        initial_max_stream_data_bidi_local: settings.initial_max_stream_data_bidi_local,
        initial_max_stream_data_bidi_remote: settings.initial_max_stream_data_bidi_remote,
        initial_max_stream_data_uni: settings.initial_max_stream_data_uni,
        initial_max_streams_bidi: settings.initial_max_streams_bidi,
        initial_max_streams_uni: settings.initial_max_streams_uni,
        idle_timeout_ms: settings.idle_timeout_ms,
        udp_socket_buffer_bytes: settings.udp_socket_buffer_bytes,
        max_cwnd_in_mss: settings.max_cwnd_in_mss,
        max_ack_delay_us: settings.max_ack_delay_us,
        build_horizon_us: settings.build_horizon_us,
        work_budget_us: settings.work_budget_us,
        tx_batch: settings.tx_batch,
        tx_slots: settings.tx_slots,
        max_unsent_kb: settings.max_unsent_kb,
        rx_batch: settings.rx_batch,
        inline_copy_threshold: settings.inline_copy_threshold,
        release_hold_us: settings.release_hold_us,
        cc_algo: match settings.cc_algo {
            CcAlgo::Bbr3 => MOQX_MVFSTR_CC_BBR3,
            CcAlgo::Cubic => MOQX_MVFSTR_CC_CUBIC,
            CcAlgo::NewReno => MOQX_MVFSTR_CC_NEWRENO,
        },
        txtime: match settings.txtime {
            Txtime::Auto => MOQX_MVFSTR_TXTIME_AUTO,
            Txtime::On => MOQX_MVFSTR_TXTIME_ON,
            Txtime::Off => MOQX_MVFSTR_TXTIME_OFF,
        },
        steering: match settings.steering {
            SteeringMode::Cid => MOQX_MVFSTR_STEERING_CID,
            SteeringMode::Tuple => MOQX_MVFSTR_STEERING_TUPLE,
        },
        pacing: u8::from(settings.pacing),
        ignore_path_mtu: u8::from(settings.ignore_path_mtu),
        gso: u8::from(settings.gso),
        gro: u8::from(settings.gro),
        has_stateless_reset_secret: u8::from(settings.stateless_reset_secret.is_some()),
        stateless_reset_secret: settings.stateless_reset_secret.unwrap_or_default(),
        _pad: [0; 4],
    }
}

/// Translates a `WorkerConfig` with `ignore_path_mtu` as given, through `Settings`, to the
/// transport config and the backend options.
fn translate(ignore_path_mtu: bool) -> (Settings, Arc<TransportConfig>, MmsgOptions) {
    let mut settings = base_settings();
    settings.ignore_path_mtu = ignore_path_mtu;
    let mut alpn = Vec::new();
    let config = record(&settings, &mut alpn);
    // SAFETY: the record's byte ranges view `settings` and `alpn`, which outlive the call.
    let decoded = unsafe { Settings::from_ffi(&config) }.expect("the record decodes");
    let transport = decoded.transport_config().expect("the settings translate");
    let mmsg = decoded.mmsg_options().expect("the settings translate");
    assert!(
        mmsg.recv_errors,
        "the server socket takes IP_RECVERR, so a qdisc drop is counted as one"
    );
    (decoded, transport, mmsg)
}

/// `ignore_path_mtu` false sends what moqx's mvfst listeners send without `canIgnorePathMTU`: every
/// datagram at the mvfst server's `kDefaultUDPSendPacketLen`, 1,232 bytes, whatever the peer
/// advertises, and advertises mvfst's `maxRecvPacketSize` default (`kDefaultUDPReadBufferSize`,
/// 1,500) as max_udp_payload_size. The receive buffers take a 1,500-byte datagram and the transmit
/// slots a 1,232-byte one.
#[test]
fn ignore_path_mtu_false_sends_fixed_1232_byte_datagrams_and_advertises_1500() {
    let (settings, transport, mmsg) = translate(false);
    assert!(!settings.ignore_path_mtu, "the flag byte decodes");
    assert_eq!(transport.datagram_size(), DatagramSize::Fixed(1_232));
    assert_eq!(transport.max_udp_payload_size(), 1_500);
    assert!(mmsg.rx_buffer >= 1_500, "receive buffer {}", mmsg.rx_buffer);
    assert!(
        mmsg.max_datagram >= 1_232,
        "transmit slot {}",
        mmsg.max_datagram
    );
}

/// `ignore_path_mtu` true sends what moqx's mvfst listeners send with `canIgnorePathMTU` and no
/// `maxUdpSendPayloadSize`: 1,232 bytes until the client's transport parameters are processed, then
/// the smaller of the client's max_udp_payload_size and 1,452
/// (`DatagramSize::PeerMaximum { initial: 1232, cap: 1452 }`), and advertises 1,500 as
/// max_udp_payload_size. The receive buffers take a 1,500-byte datagram and the transmit slots a
/// 1,452-byte one.
#[test]
fn ignore_path_mtu_true_sends_the_peers_maximum_from_1232_up_to_1452_and_advertises_1500() {
    let (settings, transport, mmsg) = translate(true);
    assert!(settings.ignore_path_mtu, "the flag byte decodes");
    assert_eq!(
        transport.datagram_size(),
        DatagramSize::PeerMaximum {
            initial: 1_232,
            cap: 1_452,
        }
    );
    assert_eq!(transport.max_udp_payload_size(), 1_500);
    assert!(mmsg.rx_buffer >= 1_500, "receive buffer {}", mmsg.rx_buffer);
    assert!(
        mmsg.max_datagram >= 1_452,
        "transmit slot {}",
        mmsg.max_datagram
    );
}

/// Connects 3 clients advertising a 1,500-byte max_udp_payload_size through the capturing relay,
/// sends 20,000 bytes to each, and returns the size of every worker datagram that a short-header
/// (1-RTT) packet leads.
fn one_rtt_sizes_on_the_wire(ignore_path_mtu: bool) -> Vec<usize> {
    let mut settings = base_settings();
    settings.ignore_path_mtu = ignore_path_mtu;
    let mut lab = Lab::with(LabOptions {
        settings,
        client: client_transport().build().expect("client transport"),
        relay: true,
    });
    lab.connect(3);
    let mut stage = Stage::new();
    for client in &lab.clients {
        stage.open(client.key, server_uni(0), false);
        stage.write(
            client.key,
            server_uni(0),
            &[Part::Inline(&pattern(0, 20_000))],
            true,
            false,
        );
    }
    lab.pump(stage);
    assert!(
        lab.run_until(LONG, |lab| lab.clients.iter().all(|c| c
            .state
            .borrow()
            .streams
            .get(&server_uni(0))
            .is_some_and(|s| s.fin && s.received.len() == 20_000))),
        "every client receives its 20,000 bytes"
    );
    let relay = lab.relay.as_ref().expect("the relay");
    relay
        .down_sizes
        .iter()
        .zip(&relay.down_first)
        .filter(|(_, first)| *first & 0x80 == 0)
        .map(|(size, _)| *size)
        .collect()
}

/// End to end: a relay connection's full 1-RTT datagrams to a client that advertises 1,500 bytes
/// are 1,452 bytes with `ignore_path_mtu` (min(the client's 1,500, the 1,452 cap)) and 1,232 bytes
/// without (mvfst's server send size), as moqx's mvfst listeners send them.
#[test]
fn full_1rtt_datagrams_are_1452_bytes_with_ignore_path_mtu_and_1232_without() {
    let full = |sizes: &[usize]| {
        let max = sizes
            .iter()
            .copied()
            .max()
            .expect("captured 1-RTT datagrams");
        (max, sizes.iter().filter(|s| **s == max).count())
    };
    let (with_max, with_full) = full(&one_rtt_sizes_on_the_wire(true));
    let (without_max, without_full) = full(&one_rtt_sizes_on_the_wire(false));
    assert_eq!(
        (with_max, without_max),
        (1_452, 1_232),
        "the full 1-RTT datagram size with and without ignore_path_mtu"
    );
    assert!(
        with_full >= 10 && without_full >= 10,
        "{with_full} and {without_full} full-size 1-RTT datagrams carried the 60,000 bytes"
    );
}

/// `settings` decoded from the `WorkerConfig` C++ would pass for them.
fn decode(settings: &Settings) -> Settings {
    let mut alpn = Vec::new();
    let config = record(settings, &mut alpn);
    // SAFETY: the record's byte ranges view `settings` and `alpn`, which outlive the call.
    unsafe { Settings::from_ffi(&config) }.expect("the record decodes")
}

/// moqx's windows, stream limits, idle timeout and `max_ack_delay`, the window cap
/// (`max_cwnd_in_mss`, 860,000 datagrams) and pacing each reach their own transport field. Every
/// value differs from the others, so a swap shows.
#[test]
fn windows_limits_timeouts_and_the_window_cap_reach_their_transport_fields() {
    let mut settings = base_settings();
    settings.initial_max_data = 50_000_000;
    settings.initial_max_stream_data_bidi_local = 1_000_001;
    settings.initial_max_stream_data_bidi_remote = 1_000_002;
    settings.initial_max_stream_data_uni = 1_000_003;
    settings.initial_max_streams_bidi = 101;
    settings.initial_max_streams_uni = 1_001;
    settings.idle_timeout_ms = 12_345;
    settings.max_ack_delay_us = 24_000;
    settings.max_cwnd_in_mss = 860_000;
    settings.pacing = true;
    let decoded = decode(&settings);
    assert_eq!(decoded, settings, "every field decodes as given");
    let transport = decoded.transport_config().expect("the settings translate");
    assert_eq!(transport.max_data(), 50_000_000);
    assert_eq!(transport.max_stream_data_bidi_local(), 1_000_001);
    assert_eq!(transport.max_stream_data_bidi_remote(), 1_000_002);
    assert_eq!(transport.max_stream_data_uni(), 1_000_003);
    assert_eq!(transport.max_streams_bidi(), 101);
    assert_eq!(transport.max_streams_uni(), 1_001);
    assert_eq!(
        transport.idle_timeout(),
        Some(Duration::from_millis(12_345))
    );
    assert_eq!(
        transport.ack_policy().max_ack_delay,
        Duration::from_micros(24_000)
    );
    assert_eq!(
        transport.max_window(),
        860_000,
        "datagrams, as max_cwnd_in_mss"
    );
    assert!(transport.pacing());

    settings.pacing = false;
    let transport = decode(&settings)
        .transport_config()
        .expect("the settings translate");
    assert!(!transport.pacing());
}

/// An idle timeout of 0 means none; a window cap past `u32` is refused.
#[test]
fn a_zero_idle_timeout_is_none_and_a_window_cap_past_u32_is_refused() {
    let mut settings = base_settings();
    settings.idle_timeout_ms = 0;
    let transport = decode(&settings)
        .transport_config()
        .expect("the settings translate");
    assert_eq!(transport.idle_timeout(), None);

    settings.max_cwnd_in_mss = u64::from(u32::MAX) + 1;
    assert!(
        decode(&settings).transport_config().is_err(),
        "max_cwnd_in_mss over u32 is refused"
    );
}

/// Each `cc_algo` byte selects its congestion controller; `bbr3` is BBRv3, as `cc_algo: bbr3`
/// selects on mvfst listeners.
#[test]
fn each_cc_algo_byte_selects_its_congestion_controller() {
    for (algo, expected) in [
        (CcAlgo::Bbr3, CongestionControl::Bbr3),
        (CcAlgo::Cubic, CongestionControl::Cubic),
        (CcAlgo::NewReno, CongestionControl::NewReno),
    ] {
        let mut settings = base_settings();
        settings.cc_algo = algo;
        settings.pacing = true;
        let decoded = decode(&settings);
        assert_eq!(decoded.cc_algo, algo, "the byte decodes");
        let transport = decoded.transport_config().expect("the settings translate");
        assert_eq!(transport.congestion_control(), expected, "{algo:?}");
    }
}

/// Tuple steering cannot route a migrated flow, so the connection asks the peer not to migrate;
/// CID steering leaves migration on.
#[test]
fn tuple_steering_disables_active_migration_and_cid_steering_does_not() {
    for (steering, disabled) in [(SteeringMode::Tuple, true), (SteeringMode::Cid, false)] {
        let mut settings = base_settings();
        settings.steering = steering;
        let decoded = decode(&settings);
        assert_eq!(decoded.steering, steering, "the byte decodes");
        let transport = decoded.transport_config().expect("the settings translate");
        assert_eq!(
            transport.disable_active_migration(),
            disabled,
            "{steering:?}"
        );
    }
}

/// The backend options: the transmit and receive batches, the transmit slots, the unsent cap in
/// bytes, GRO, kernel release only when `txtime` is `on` (the worker decides `auto`), and the
/// error queue (IP_RECVERR) in every `txtime` mode.
#[test]
fn the_backend_options_carry_batches_slots_the_unsent_cap_gro_and_txtime() {
    let mut settings = base_settings();
    settings.tx_batch = 48;
    settings.rx_batch = 24;
    settings.tx_slots = 4_096;
    settings.max_unsent_kb = 96;
    settings.gro = true;
    for (txtime, on) in [
        (Txtime::On, true),
        (Txtime::Auto, false),
        (Txtime::Off, false),
    ] {
        settings.txtime = txtime;
        let decoded = decode(&settings);
        assert_eq!(decoded.txtime, txtime, "the byte decodes");
        let mmsg = decoded.mmsg_options().expect("the settings translate");
        assert_eq!(mmsg.tx_batch, 48);
        assert_eq!(mmsg.rx_batch, 24);
        assert_eq!(mmsg.tx_slots, 4_096);
        assert_eq!(mmsg.max_unsent, 96 * 1_024);
        assert!(mmsg.socket.gro);
        assert_eq!(mmsg.txtime, on, "{txtime:?}");
        assert!(mmsg.recv_errors, "{txtime:?}");
    }
    settings.gro = false;
    let mmsg = decode(&settings)
        .mmsg_options()
        .expect("the settings translate");
    assert!(!mmsg.socket.gro);

    settings.tx_batch = 70_000;
    assert!(
        decode(&settings).mmsg_options().is_err(),
        "a tx_batch past u16 is refused"
    );
}

/// The build horizon is how far ahead the worker builds under kernel release, so the backend's
/// release horizon is the same value; mvfstr's backend holds a datagram at most 1 s, so a longer
/// horizon is refused. A `udp_socket_buffer_bytes` of 0 asks for the default, 16 MiB.
#[test]
fn the_build_horizon_is_the_release_horizon_up_to_1_s_and_a_zero_buffer_size_asks_for_16_mib() {
    let mut settings = base_settings();
    for (us, horizon) in [
        (2_000, Duration::from_millis(2)),
        (20_000, Duration::from_millis(20)),
        (1_000_000, Duration::from_secs(1)),
    ] {
        settings.build_horizon_us = us;
        let decoded = decode(&settings);
        assert_eq!(decoded.build_horizon(), horizon);
        let mmsg = decoded.mmsg_options().expect("the settings translate");
        assert_eq!(mmsg.txtime_horizon, horizon, "{us} us");
    }
    settings.build_horizon_us = 1_000_001;
    assert!(
        decode(&settings).mmsg_options().is_err(),
        "a build horizon past 1 s is refused"
    );

    settings.udp_socket_buffer_bytes = 0;
    assert_eq!(decode(&settings).udp_socket_buffer(), 16 << 20);
    settings.udp_socket_buffer_bytes = 4 << 20;
    assert_eq!(decode(&settings).udp_socket_buffer(), 4 << 20);
}

/// `release_hold_us` crosses the C ABI as it was set, and is the release hold the worker gives
/// mvfstr: 0 (the default) is no hold, so the builder's is left unset; 1 us up to 1 s is a hold of
/// that many microseconds; past 1 s it is refused, as the build horizon is.
#[test]
fn the_release_hold_crosses_the_abi_and_is_none_at_0_and_refused_past_1_s() {
    let mut settings = base_settings();
    assert_eq!(settings.release_hold_us, 0, "the lab's default is off");
    assert_eq!(decode(&settings).release_hold_us, 0);
    assert_eq!(
        decode(&settings).release_hold(),
        Ok(None),
        "0 leaves the builder's hold unset"
    );
    assert_eq!(MAX_RELEASE_HOLD_US, 1_000_000);
    for (us, hold) in [
        (1, Duration::from_micros(1)),
        (50, Duration::from_micros(50)),
        (100, Duration::from_micros(100)),
        (1_000_000, Duration::from_secs(1)),
    ] {
        settings.release_hold_us = us;
        let decoded = decode(&settings);
        assert_eq!(decoded.release_hold_us, us, "the record carries {us} us");
        assert_eq!(decoded.release_hold(), Ok(Some(hold)), "{us} us");
    }
    settings.release_hold_us = 1_000_001;
    let decoded = decode(&settings);
    assert_eq!(
        decoded.release_hold_us, 1_000_001,
        "decoding does not clamp"
    );
    let refused = decoded.release_hold();
    assert!(
        matches!(&refused, Err(SettingsError::Invalid(why)) if why.contains("release_hold_us")),
        "a release hold past 1 s is refused, naming the field: {refused:?}"
    );
}

/// The listener's stateless reset secret crosses the C ABI and is the reset key of the endpoint
/// config the worker builds, in place of the worker's random key. Without one, the endpoint takes
/// the random key. A presence byte other than 0 or 1 is refused.
#[test]
fn the_stateless_reset_secret_crosses_the_abi_and_is_the_endpoints_reset_key() {
    let secret: [u8; 32] = std::array::from_fn(|i| 0xa0 + i as u8);
    let mut settings = base_settings();
    settings.stateless_reset_secret = Some(secret);
    let decoded = decode(&settings);
    assert_eq!(decoded.stateless_reset_secret, Some(secret));
    let endpoint = decoded
        .endpoint_config([7; 32])
        .expect("the settings translate");
    assert_eq!(
        endpoint.reset_key(),
        &secret,
        "the secret, not the random key"
    );
    assert_eq!(
        endpoint.build_horizon(),
        Duration::from_micros(u64::from(settings.build_horizon_us)),
        "the endpoint keeps the build horizon"
    );

    let decoded = decode(&base_settings());
    assert_eq!(decoded.stateless_reset_secret, None);
    let endpoint = decoded
        .endpoint_config([7; 32])
        .expect("the settings translate");
    assert_eq!(endpoint.reset_key(), &[7; 32]);

    let settings = base_settings();
    let mut alpn = Vec::new();
    let mut config = record(&settings, &mut alpn);
    config.has_stateless_reset_secret = 2;
    // SAFETY: the record's byte ranges view `settings` and `alpn`, which outlive the call.
    let refused = unsafe { Settings::from_ffi(&config) };
    assert_eq!(
        refused,
        Err(SettingsError::Enum {
            field: "has_stateless_reset_secret",
            value: 2
        })
    );
}

/// Two workers of a listener draw different random keys, but with the listener's stateless reset
/// secret they derive the same reset token for a connection ID, so a reset from either of them
/// verifies at the client. Without the secret the tokens differ. Each config is the one mvfstr's
/// driver builds for worker `index` of 2 (`EndpointDriverBuilder::worker`).
#[test]
fn two_workers_with_the_listeners_secret_derive_the_same_reset_token_for_a_connection_id() {
    let cid =
        ConnectionId::new(&[0x3c, 0x01, 0x9e, 0x47, 0xd2, 0x58, 0xa6, 0x0b]).expect("8 bytes");
    let worker = |settings: &Settings, index: u16, random_key: [u8; 32]| {
        let config = settings
            .endpoint_config(random_key)
            .expect("the settings translate")
            .to_builder()
            .worker(index, 2)
            .build()
            .expect("a worker of 2");
        assert_eq!(config.worker(), (index, 2));
        config
    };
    let mut settings = base_settings();
    settings.stateless_reset_secret = Some([0x5a; 32]);
    let decoded = decode(&settings);
    assert_eq!(
        reset_token(&worker(&decoded, 0, [1; 32]), &cid),
        reset_token(&worker(&decoded, 1, [2; 32]), &cid),
        "one secret, one token"
    );

    let decoded = decode(&base_settings());
    assert_ne!(
        reset_token(&worker(&decoded, 0, [1; 32]), &cid),
        reset_token(&worker(&decoded, 1, [2; 32]), &cid),
        "each worker's own random key"
    );
}

/// A worker restarted on its address with the listener's stateless reset secret, as a relay
/// restarted with the same `stateless_reset_secret_file` is, answers the next packet of a
/// connection its predecessor served with a stateless reset that the client verifies, and the
/// client closes. Without a secret each worker draws its own key, so the client drops the restarted
/// worker's reset and keeps its connection.
#[test]
fn a_worker_restarted_with_the_secret_resets_old_connections_and_one_without_it_does_not() {
    for secret in [Some([0x5a; 32]), None] {
        let with = if secret.is_some() { "with" } else { "without" };
        let settings = Settings {
            stateless_reset_secret: secret,
            ..base_settings()
        };
        let mut lab = Lab::with(LabOptions {
            settings: settings.clone(),
            relay: true,
            ..LabOptions::default()
        });
        lab.connect(1);
        lab.restart_worker(&settings);
        let worker_datagrams = |lab: &Lab| lab.relay.as_ref().expect("a relay").down_sizes.len();
        let before = worker_datagrams(&lab);
        lab.clients[0].command(Cmd::Open {
            dir: Dir::Uni,
            len: 1_000,
            fin: true,
        });
        assert!(
            lab.run_until(LONG, |lab| worker_datagrams(lab) > before),
            "the worker restarted {with} a secret answers the client's packet"
        );
        let closed = |lab: &Lab| lab.clients[0].state.borrow().closed;
        if secret.is_some() {
            assert!(
                lab.run_until(LONG, closed),
                "the client closes on the reset"
            );
            assert_eq!(
                lab.clients[0].state.borrow().close_initiator,
                Some(Initiator::StatelessReset)
            );
        } else {
            lab.run_for(Duration::from_millis(200));
            assert!(
                !closed(&lab),
                "the client drops a reset made with another key: {:?}",
                lab.clients[0].state.borrow().close_initiator
            );
        }
    }
}
