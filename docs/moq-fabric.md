# moq-fabric

moqx can peer through a [moq-fabric](https://github.com/Quicr/moq-fabric) node
instead of MoQ Cluster. The node binds a UDP port, dials the configured peers
when the process starts, and exchanges namespace and track announcements with
them. This guide is the configuration reference. The field names follow
`moq::fabric::Config`.

## Cluster or fabric

Define either a `cluster` block or a `fabric` block, not both. The block you
define is the interconnect the process uses. With neither block, MoQ Cluster is
on. A config that sets both is rejected at load, even with
`cluster.enabled: false`.

```yaml
# This relay uses fabric. MoQ Cluster stays off.
fabric:
  listen_port: 33434
  tls:
    cert_file: /etc/moqx/cert.pem
    key_file: /etc/moqx/key.pem
```

A config that sets `fabric` and gives any service an `upstream` or `upstreams`
entry is rejected at load. MoQ Cluster upstream links are how a cluster mesh is
built; a fabric mesh is the `fabric.peers` list.

## Configuration

### One peer

An edge that dials a single via:

```yaml
relay_id: edge-sea-1

fabric:
  node_id: edge-sea-1       # optional; defaults to relay_id
  node_type: edge           # edge (default), via, or stub
  node_metric: 100          # cost advertised for this node
  listen_port: 33434        # UDP port for inbound peering
  tls:
    cert_file: /etc/moqx/cert.pem
    key_file: /etc/moqx/key.pem
  peers:
    - host: via-1.example.com
      port: 33434
      metric: 50            # optional; used when greater than node_metric
  object_ttl_ms: 5000
  check_interval_ms: 5000
  debug: false
```

The via names this edge in its own `peers` list, or accepts the connection
without dialing it back. One side has to dial. Dialing both ways is safe: a
peer that is already accepted is remembered instead of opened a second time.

### Several peers

A via that dials two edges and another via. Omit `metric` on a peer to
advertise `node_metric` for that session.

```yaml
relay_id: via-1

fabric:
  node_id: via-1
  node_type: via
  node_metric: 100
  listen_port: 33434
  tls:
    cert_file: /etc/moqx/cert.pem
    key_file: /etc/moqx/key.pem
  peers:
    - host: edge-sea-1.example.com
      port: 33434
    - host: edge-sea-2.example.com
      port: 33434
      metric: 200
    - host: "2001:db8::10"    # brackets around an IPv6 address are optional
      port: 33440
      metric: 80
```

The list is limited to 128 peers. Each `host` and `port` pair must be unique.
Hosts are compared after normalization: IP addresses in canonical form and
hostnames in lowercase, so `[2001:DB8:0::10]` and `2001:db8::10` are the same
peer. A peer whose host is `localhost` or a loopback address and whose port is
this node's `listen_port` is rejected, because that entry would dial this
process.

### Accept only

Omit `peers`, or set it to an empty list, to bind the listen port and accept
connections without dialing anyone:

```yaml
fabric:
  node_id: via-1
  node_type: via
  listen_port: 33434
  tls:
    cert_file: /etc/moqx/cert.pem
    key_file: /etc/moqx/key.pem
```

### Options

| Field | Default | Description |
|---|---|---|
| `node_id` | `relay_id` | Contact label, 1–128 printable ASCII characters with no spaces. The numeric node id is the hash of this string. Give every node a distinct label. |
| `node_type` | `edge` | Role advertised to peers: `edge`, `via`, or `stub`. |
| `node_metric` | `100` | Cost advertised for this node. Lower path sums are preferred. |
| `listen_port` | `33434` | UDP port for inbound peering, from 1 to 65535. A port that is also a MoQT listener port loads with a warning. |
| `peers` | none | Peers dialed when the process starts. At most 128. |
| `peers[].host` | — | IP address or hostname, not a URL. Brackets around an IPv6 address are optional. A hostname is 1–253 characters of letters, digits, `-`, `_`, and `.`. Private and loopback addresses are allowed. |
| `peers[].port` | — | Peer UDP port, from 1 to 65535. |
| `peers[].metric` | `node_metric` | Session metric. It is used when it is greater than `node_metric`. |
| `tls.cert_file` | — | PEM certificate chain this node presents. Required. |
| `tls.key_file` | — | Matching unencrypted PEM private key. Required. |
| `object_ttl_ms` | `5000` | TTL in milliseconds attached when a subgroup stream finishes. |
| `check_interval_ms` | `5000` | How often a disconnected outbound peer is dialed again, from 2000 to 10000. Shutdown can wait up to half of it. |
| `init_queue_size` | `5000` | Accepted by moq-fabric and not read by the current library. Must be at least 1 when set. |
| `debug` | `false` | Log extra subscriber-node-set detail. |

`tls.cert_file` and `tls.key_file` are filesystem paths. moqx loads them the
same way it loads a listener certificate: the key must be unencrypted and must
match the certificate. A key readable by group or others produces a warning;
restrict it to the relay user (`0600`). The private key is not written into
the admin `/config` dump. That dump shows `fabric` at the top level, with
`tls.key_file` as a path. PKCS#12 bundles are not supported for fabric yet.

moq-fabric does not validate the peer's certificate. Treat the peering network
as trusted, or terminate it where the packets are already authenticated.

`fabric` is read once at startup. Changing it requires a restart.

## Announcements and objects

moq-fabric does not make a client request wait for a peer connection or for
its announcements. A request can arrive before a route from a peer is known.
When a peer connects or reconnects, moq-fabric refreshes the announcement and
subscription information for that session. Routes and objects become available
as that information is exchanged.

A client's `PUBLISH_NAMESPACE` is announced to peers as a namespace, and a
client's `PUBLISH` is announced as a track. moqx announces in `moqt-18` and
sends objects to peers in that draft, whatever draft the client uses. Objects
from a peer are read in the draft its announcement carries: `moqt-16`,
`moqt-18`, or `moqt-22`. An announcement in any other draft is ignored. When a peer subscribes
to a track under a `PUBLISH_NAMESPACE`, the relay that received it subscribes
that track from the client, and does not forward the `PUBLISH_NAMESPACE`.
Withdrawing either message withdraws the
announcement. A peer's namespace announcement is published into every service
relay, so a local `SUBSCRIBE_NAMESPACE` receives it. A peer's track
announcement is published as a `PUBLISH` alone, so a local `SUBSCRIBE_TRACKS`
receives it, and other tracks in its namespace do not route to the peer. Names
learned from a peer are not announced back.

Services share one track namespace on the fabric. A track that is announced or
published in one service is reachable from every service on every node.

Objects use that same split. When a peer subscribes to a locally published
track, each object the publisher writes is sent on the peering session with
the same MoQT framing a client session uses. A new subgroup stream starts with
the subgroup header, and each following object on that stream is a MoQT
object. A datagram is a MoQT datagram. When a local subscriber wants a track a
peer announced, moqx subscribes on the peering session, parses those bytes
with the client stream parser, and writes them into that publish, so the local
subscriber gets them. A QUIC stream id is unique only on the peering session
that carries it. Closing one session resets the subgroups that session was
delivering. A later session that reuses the same stream id starts a new
subgroup. Objects that arrived from a peer are not sent back out. The payload
cap is 1MiB. `FETCH` stays on MoQT sessions.
