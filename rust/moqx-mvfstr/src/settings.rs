// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Settings translation: moqx's `QuicConfig` and `MvfstrConfig` values, as C++ passes them in
//! [`WorkerConfig`](crate::ffi::WorkerConfig), to the worker's own copy ([`Settings`]) and
//! from there to mvfstr's configs.

use std::fmt;
use std::sync::Arc;
use std::time::Duration;

use mvfstr_io::MmsgOptions;
use mvfstr_io::SocketOptions;
use mvfstr_proto::AckPolicy;
use mvfstr_proto::CongestionControl;
use mvfstr_proto::DatagramSize;
use mvfstr_proto::EndpointConfig;
use mvfstr_proto::TransportConfig;

use crate::ffi::MOQX_MVFSTR_CC_BBR3;
use crate::ffi::MOQX_MVFSTR_CC_CUBIC;
use crate::ffi::MOQX_MVFSTR_CC_NEWRENO;
use crate::ffi::MOQX_MVFSTR_STEERING_CID;
use crate::ffi::MOQX_MVFSTR_STEERING_TUPLE;
use crate::ffi::MOQX_MVFSTR_TXTIME_AUTO;
use crate::ffi::MOQX_MVFSTR_TXTIME_OFF;
use crate::ffi::MOQX_MVFSTR_TXTIME_ON;

/// The largest DATAGRAM frame the crate takes: mvfst's `kMaxDatagramFrameSize`, which moqx's mvfst
/// listeners advertise.
pub const MAX_DATAGRAM_FRAME_SIZE: u64 = 65_535;

/// Datagrams waiting to be sent per connection; queuing one more drops the oldest, as moqx's mvfst
/// listeners do (`MoqxRelayServer.cpp`).
pub const DATAGRAM_SEND_QUEUE: usize = 500;

/// Received datagrams waiting per connection, as moxygen's `MoQServer` reads them.
pub const DATAGRAM_RECV_QUEUE: usize = 1_024;

/// The socket buffer size a `udp_socket_buffer_bytes` of 0 asks for: 16 MiB, room for one
/// object's fan-out burst.
pub const DEFAULT_UDP_SOCKET_BUFFER_BYTES: u64 = 16 << 20;

/// The longest build horizon: mvfstr's backend holds a datagram at most 1 s ahead
/// (`MmsgOptions::txtime_horizon`), far inside fq's 10 s drop horizon.
pub const MAX_BUILD_HORIZON_US: u32 = 1_000_000;

/// The longest release hold, refused above it as the build horizon is.
pub const MAX_RELEASE_HOLD_US: u32 = 1_000_000;

// The three sizes below are those of moqx's mvfst listeners. Among mvfst's size settings moqx sets
// only `canIgnorePathMTU`, from `ignore_path_mtu` (moqx `src/MoqxRelayServer.cpp`), and moxygen
// sets none, so the rest are mvfst's defaults.

/// The max_udp_payload_size the crate advertises: mvfst's `maxRecvPacketSize` default
/// (`quic/state/TransportSettings.h`), `kDefaultUDPReadBufferSize` (`quic/QuicConstants.h`), which
/// an mvfst server advertises as max_udp_payload_size
/// (`quic/server/handshake/ServerTransportParametersExtension.h`).
pub const MAX_UDP_PAYLOAD_SIZE: u16 = 1_500;

/// The size of the datagrams an mvfst server sends from its first: the `udpSendPacketLen` default
/// (`quic/state/StateData.h`), `kDefaultUDPSendPacketLen` (`quic/QuicConstants.h`), the smaller of
/// mvfst's IPv4 and IPv6 sizes. Every datagram without `ignore_path_mtu`; with it, the size until
/// the client's transport parameters are processed. `MOQX_MVFSTR_UDP_SEND_PACKET_LEN` in the
/// header, which the C++ send-path line prints.
pub const UDP_SEND_PACKET_LEN: u16 = 1_232;

/// The largest datagram with `ignore_path_mtu`: mvfst's `kDefaultMaxUDPPayload`
/// (`quic/QuicConstants.h`), the cap that an mvfst server with `canIgnorePathMTU` and no
/// `maxUdpSendPayloadSize` puts on the client's max_udp_payload_size to get its send size
/// (`quic/server/state/ServerStateMachine.cpp`, the `canIgnorePathMTU` block).
/// `MOQX_MVFSTR_MAX_UDP_SEND_PAYLOAD` in the header.
pub const MAX_UDP_SEND_PAYLOAD: u16 = 1_452;

/// A socket's buffer sizes as the kernel reports them (SO_SNDBUF and SO_RCVBUF), which is twice
/// what a setsockopt was granted.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SocketBuffers {
    /// SO_SNDBUF in bytes.
    pub send: usize,
    /// SO_RCVBUF in bytes.
    pub recv: usize,
}

/// The congestion controller (`WorkerConfig::cc_algo`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CcAlgo {
    /// BBRv3 (`MOQX_MVFSTR_CC_BBR3`).
    Bbr3,
    /// CUBIC (`MOQX_MVFSTR_CC_CUBIC`).
    Cubic,
    /// NewReno (`MOQX_MVFSTR_CC_NEWRENO`).
    NewReno,
}

impl TryFrom<u8> for CcAlgo {
    type Error = SettingsError;

    fn try_from(value: u8) -> Result<Self, SettingsError> {
        match value {
            MOQX_MVFSTR_CC_BBR3 => Ok(Self::Bbr3),
            MOQX_MVFSTR_CC_CUBIC => Ok(Self::Cubic),
            MOQX_MVFSTR_CC_NEWRENO => Ok(Self::NewReno),
            _ => Err(SettingsError::Enum {
                field: "cc_algo",
                value,
            }),
        }
    }
}

/// The kernel release mode (`WorkerConfig::txtime`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Txtime {
    /// Kernel release when fq is on every routed egress device (`MOQX_MVFSTR_TXTIME_AUTO`).
    Auto,
    /// Kernel release, or fail (`MOQX_MVFSTR_TXTIME_ON`).
    On,
    /// Userspace pacing (`MOQX_MVFSTR_TXTIME_OFF`).
    Off,
}

impl TryFrom<u8> for Txtime {
    type Error = SettingsError;

    fn try_from(value: u8) -> Result<Self, SettingsError> {
        match value {
            MOQX_MVFSTR_TXTIME_AUTO => Ok(Self::Auto),
            MOQX_MVFSTR_TXTIME_ON => Ok(Self::On),
            MOQX_MVFSTR_TXTIME_OFF => Ok(Self::Off),
            _ => Err(SettingsError::Enum {
                field: "txtime",
                value,
            }),
        }
    }
}

/// How new connections are spread over the workers (`WorkerConfig::steering`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SteeringMode {
    /// mvfstr `Steering` by connection ID (`MOQX_MVFSTR_STEERING_CID`).
    Cid,
    /// Reuseport hashing, migration off (`MOQX_MVFSTR_STEERING_TUPLE`).
    Tuple,
}

impl TryFrom<u8> for SteeringMode {
    type Error = SettingsError;

    fn try_from(value: u8) -> Result<Self, SettingsError> {
        match value {
            MOQX_MVFSTR_STEERING_CID => Ok(Self::Cid),
            MOQX_MVFSTR_STEERING_TUPLE => Ok(Self::Tuple),
            _ => Err(SettingsError::Enum {
                field: "steering",
                value,
            }),
        }
    }
}

/// A worker's settings, owned: everything [`WorkerConfig`] carries, decoded. Its derived `Debug`
/// prints the private key and the stateless reset secret, so a `Settings` is never logged.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Settings {
    /// PEM certificate chain.
    pub cert_chain_pem: Vec<u8>,
    /// PEM private key.
    pub private_key_pem: Vec<u8>,
    /// ALPN names, in moqx's preference order.
    pub alpn: Vec<Vec<u8>>,
    /// Connection receive window.
    pub initial_max_data: u64,
    /// Receive window of locally opened bidirectional streams.
    pub initial_max_stream_data_bidi_local: u64,
    /// Receive window of peer-opened bidirectional streams.
    pub initial_max_stream_data_bidi_remote: u64,
    /// Receive window of unidirectional streams.
    pub initial_max_stream_data_uni: u64,
    /// Bidirectional streams the peer may open.
    pub initial_max_streams_bidi: u64,
    /// Unidirectional streams the peer may open.
    pub initial_max_streams_uni: u64,
    /// Idle timeout in milliseconds.
    pub idle_timeout_ms: u64,
    /// Requested UDP socket buffer size in bytes.
    pub udp_socket_buffer_bytes: u64,
    /// Congestion window cap in MSS.
    pub max_cwnd_in_mss: u64,
    /// Maximum ACK delay in microseconds.
    pub max_ack_delay_us: u32,
    /// Kernel-release build horizon in microseconds.
    pub build_horizon_us: u32,
    /// Work budget per EventBase iteration in microseconds; 0 disables it.
    pub work_budget_us: u32,
    /// Messages per `sendmmsg`.
    pub tx_batch: u32,
    /// Transmit slots.
    pub tx_slots: u32,
    /// Unsent bytes per connection, in KiB.
    pub max_unsent_kb: u32,
    /// Messages per `recvmmsg`.
    pub rx_batch: u32,
    /// Unshared segments below this many bytes are copied.
    pub inline_copy_threshold: u32,
    /// How long, in microseconds, the server socket with kernel release may hold the runs of
    /// connections that build ahead so that one flush carries many (mvfstr's
    /// `EndpointDriverBuilder::release_hold`); 0 is off.
    pub release_hold_us: u32,
    /// Congestion controller.
    pub cc_algo: CcAlgo,
    /// Kernel release mode.
    pub txtime: Txtime,
    /// Worker placement mode.
    pub steering: SteeringMode,
    /// Pacing on.
    pub pacing: bool,
    /// Send as an mvfst server with `canIgnorePathMTU` does: 1,232-byte datagrams until the
    /// client's transport parameters are processed, then the smaller of its max_udp_payload_size
    /// and 1,452 bytes (`DatagramSize::PeerMaximum`). Off, every datagram is 1,232 bytes
    /// (`DatagramSize::Fixed`), as an mvfst server sends by default.
    pub ignore_path_mtu: bool,
    /// UDP GSO on.
    pub gso: bool,
    /// UDP GRO on.
    pub gro: bool,
    /// The listener's stateless reset secret, which
    /// [`endpoint_config`](Self::endpoint_config) makes the endpoint's reset key.
    pub stateless_reset_secret: Option<[u8; 32]>,
}

// `Settings::from_ffi`, which reads the record's byte ranges, is in `ffi.rs`.
impl Settings {
    /// The transport config of every connection the worker accepts: moqx's windows, stream
    /// limits, idle timeout (0: none), ACK delay and congestion controller, the window cap, the
    /// datagram sizes and advertised max_udp_payload_size of moqx's mvfst listeners under
    /// `ignore_path_mtu`, and their DATAGRAM frame size and queues. With `Tuple` steering the
    /// connection asks the peer not to migrate.
    pub fn transport_config(&self) -> Result<Arc<TransportConfig>, SettingsError> {
        let congestion_control = match self.cc_algo {
            CcAlgo::Bbr3 => CongestionControl::Bbr3,
            CcAlgo::Cubic => CongestionControl::Cubic,
            CcAlgo::NewReno => CongestionControl::NewReno,
        };
        let datagram_size = if self.ignore_path_mtu {
            DatagramSize::PeerMaximum {
                initial: UDP_SEND_PACKET_LEN,
                cap: MAX_UDP_SEND_PAYLOAD,
            }
        } else {
            DatagramSize::Fixed(UDP_SEND_PACKET_LEN)
        };
        let max_window = u32::try_from(self.max_cwnd_in_mss).map_err(|_| {
            SettingsError::Invalid(format!("max_cwnd_in_mss: {}", self.max_cwnd_in_mss))
        })?;
        let idle_timeout =
            (self.idle_timeout_ms > 0).then(|| Duration::from_millis(self.idle_timeout_ms));
        TransportConfig::builder()
            .max_data(self.initial_max_data)
            .max_stream_data_bidi_local(self.initial_max_stream_data_bidi_local)
            .max_stream_data_bidi_remote(self.initial_max_stream_data_bidi_remote)
            .max_stream_data_uni(self.initial_max_stream_data_uni)
            .max_streams_bidi(self.initial_max_streams_bidi)
            .max_streams_uni(self.initial_max_streams_uni)
            .idle_timeout(idle_timeout)
            .ack_policy(AckPolicy {
                max_ack_delay: Duration::from_micros(u64::from(self.max_ack_delay_us)),
                ..AckPolicy::default()
            })
            .congestion_control(congestion_control)
            .pacing(self.pacing)
            .max_window(max_window)
            .max_udp_payload_size(MAX_UDP_PAYLOAD_SIZE)
            .datagram_size(datagram_size)
            .disable_active_migration(self.steering == SteeringMode::Tuple)
            .max_datagram_frame_size(MAX_DATAGRAM_FRAME_SIZE)
            .datagram_send_queue(DATAGRAM_SEND_QUEUE)
            .datagram_recv_queue(DATAGRAM_RECV_QUEUE)
            .build()
            .map_err(|error| SettingsError::Invalid(format!("transport config: {error}")))
    }
}

impl Settings {
    /// How far ahead connections build and stamp their packets when the backend releases them in
    /// the kernel. mvfstr takes the smaller of it and the backend's release horizon, which is 0
    /// without kernel release, so it is harmless under userspace pacing.
    pub fn build_horizon(&self) -> Duration {
        Duration::from_micros(u64::from(self.build_horizon_us))
    }

    /// The worker's endpoint config: the build horizon, and as the stateless reset key the
    /// listener's secret when C++ passed one, so the workers of the listener derive the same reset
    /// tokens, and so do those of the next process that serves the listener with the same secret.
    /// Without one, the key is `random_key`.
    pub fn endpoint_config(
        &self,
        random_key: [u8; 32],
    ) -> Result<Arc<EndpointConfig>, SettingsError> {
        EndpointConfig::builder(self.stateless_reset_secret.unwrap_or(random_key))
            .build_horizon(self.build_horizon())
            .build()
            .map_err(|error| SettingsError::Invalid(format!("endpoint config: {error}")))
    }

    /// The release hold the worker gives mvfstr's `EndpointDriverBuilder::release_hold`: `None`
    /// for 0, which leaves it unset, and refused above [`MAX_RELEASE_HOLD_US`].
    pub fn release_hold(&self) -> Result<Option<Duration>, SettingsError> {
        match self.release_hold_us {
            0 => Ok(None),
            us if us > MAX_RELEASE_HOLD_US => Err(SettingsError::Invalid(format!(
                "release_hold_us: {us} is past {MAX_RELEASE_HOLD_US}"
            ))),
            us => Ok(Some(Duration::from_micros(u64::from(us)))),
        }
    }

    /// The socket buffer size `udp_socket_buffer_bytes` asks for; 0 asks for the default.
    pub fn udp_socket_buffer(&self) -> u64 {
        match self.udp_socket_buffer_bytes {
            0 => DEFAULT_UDP_SOCKET_BUFFER_BYTES,
            bytes => bytes,
        }
    }

    /// One line to log at WARN when a socket's buffers, as the kernel reports them, hold less than
    /// [`udp_socket_buffer`](Self::udp_socket_buffer) asks for. The kernel reports twice what a
    /// setsockopt was granted, and grants at most `net.core.wmem_max` and `net.core.rmem_max`.
    pub fn socket_buffer_warning(&self, buffers: SocketBuffers) -> Option<String> {
        let asked = self.udp_socket_buffer();
        let granted = |reported: usize| reported as u64 / 2;
        (granted(buffers.send) < asked || granted(buffers.recv) < asked).then(|| {
            format!(
                "udp_socket_buffer_bytes asks for {asked}-byte socket buffers, but the socket has \
                 SO_SNDBUF {} and SO_RCVBUF {} bytes (the kernel reports twice what it grants): \
                 raise net.core.wmem_max and net.core.rmem_max",
                buffers.send, buffers.recv
            )
        })
    }

    /// The server socket's backend options: the transmit and receive batches, the transmit slots,
    /// the per-connection unsent cap, GRO, the build horizon as the release horizon, kernel
    /// release when `txtime` is `On`, and IP_RECVERR. The worker decides `Auto` with the fq check of
    /// [`rtnetlink`](crate::rtnetlink). Socket buffer sizes are set on the socket by its creator,
    /// before the worker gets it. The backend's default slot sizes stay: 1,500-byte transmit slots
    /// hold the largest datagram the crate sends ([`MAX_UDP_SEND_PAYLOAD`]), and 65,536-byte
    /// receive buffers take the largest it advertises ([`MAX_UDP_PAYLOAD_SIZE`]).
    pub fn mmsg_options(&self) -> Result<MmsgOptions, SettingsError> {
        let narrow = |field: &str, value: u32| {
            u16::try_from(value).map_err(|_| SettingsError::Invalid(format!("{field}: {value}")))
        };
        let max_unsent = self.max_unsent_kb.checked_mul(1024).ok_or_else(|| {
            SettingsError::Invalid(format!("max_unsent_kb: {}", self.max_unsent_kb))
        })?;
        if self.build_horizon_us > MAX_BUILD_HORIZON_US {
            return Err(SettingsError::Invalid(format!(
                "build_horizon_us: {} is past {MAX_BUILD_HORIZON_US}",
                self.build_horizon_us
            )));
        }
        Ok(MmsgOptions {
            socket: SocketOptions {
                gro: self.gro,
                ..SocketOptions::default()
            },
            tx_slots: self.tx_slots,
            tx_batch: narrow("tx_batch", self.tx_batch)?,
            max_unsent,
            rx_batch: narrow("rx_batch", self.rx_batch)?,
            txtime: self.txtime == Txtime::On,
            txtime_horizon: self.build_horizon(),
            // The relay's server socket takes IP_RECVERR, so a send whose datagrams a qdisc drops
            // is reported as a drop and counted in tx_enobufs or tx_partial, which /metrics
            // exports, rather than taken as flushed.
            recv_errors: true,
            ..MmsgOptions::default()
        })
    }
}

/// Why settings could not be decoded or translated.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SettingsError {
    /// An enum byte with no meaning.
    Enum {
        /// The `WorkerConfig` field.
        field: &'static str,
        /// Its value.
        value: u8,
    },
    /// A value mvfstr does not take.
    Invalid(String),
}

impl fmt::Display for SettingsError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Enum { field, value } => write!(f, "{field}: no meaning for {value}"),
            Self::Invalid(message) => f.write_str(message),
        }
    }
}

impl std::error::Error for SettingsError {}
