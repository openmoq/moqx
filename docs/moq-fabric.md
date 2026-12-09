# moq-fabric

moqx can peer through a [moq-fabric](https://github.com/Quicr/moq-fabric) node
instead of MoQ Cluster. The node binds a UDP port, dials the configured peers
when the process starts, and exchanges namespace and track announcements with
them. This guide is the configuration and admin reference. The field names
follow `moq::fabric::Config`.

## Cluster and fabric

A process starts one interconnect. `peering.method` selects it:

| Method | What starts |
|---|---|
| `cluster` | MoQ Cluster on draft 18+ links. This is the default, including when `peering` is omitted. |
| `fabric` | The moq-fabric node. MoQ Cluster is not negotiated. |

The two do not run together. These combinations are rejected at load:

- `peering.method: fabric` with a `cluster` block whose `enabled` is `true` or omitted. Omit `cluster`, or set `cluster.enabled: false`.
- `peering.method: cluster`, including the default when `peering` is omitted, together with a `fabric` block. Remove `fabric`, or set `peering.method: fabric`.

```yaml
# This relay uses fabric. Cluster stays off.
peering:
  method: fabric

cluster:
  enabled: false

fabric:
  listen_port: 33434
  tls:
    cert_file: /etc/moqx/cert.pem
    key_file: /etc/moqx/key.pem
```

Service `upstream` entries are not dialed when `fabric` is selected. The
load warns and names each service that has one. MoQ Cluster upstream links are
how a cluster mesh is built; a fabric mesh is the `fabric.peers` list and the
admin peer routes below.

## Configuration

`fabric` is required when `peering.method` is `fabric`. `peering` itself
holds only `method`.

### One peer

An edge that dials a single via:

```yaml
relay_id: edge-sea-1

peering:
  method: fabric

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

peering:
  method: fabric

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
A peer whose host is `localhost`, `127.0.0.1`, or `::1` and whose port is this
node's `listen_port` is rejected, because that entry would dial this process.

Peers can also be added after startup. See [Admin API](#admin-api). A peer
added only through the admin API is gone after the process exits. Put a peer
in `fabric.peers` when it should be dialed on the next start.

### Accept only

Omit `peers`, or set it to an empty list, to bind the listen port and accept
connections without dialing anyone:

```yaml
peering:
  method: fabric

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
| `node_id` | `relay_id` | Contact label, 1–128 printable ASCII characters with no spaces. The numeric node id is the hash of this string. The admin API prints that id as `high.high:low.low`. Give every node a distinct label. |
| `node_type` | `edge` | Role advertised to peers: `edge`, `via`, or `stub`. |
| `node_metric` | `100` | Cost advertised for this node. Lower path sums are preferred. |
| `listen_port` | `33434` | UDP port for inbound peering, from 1 to 65535. A port that is also a MoQT listener port loads with a warning. |
| `peers` | none | Peers dialed when the process starts. At most 128. |
| `peers[].host` | — | Hostname or IP literal, not a URL. 1–253 characters after optional IPv6 brackets are removed. Letters, digits, `-`, `_`, `:`, `%`, and `.` are allowed. Private and loopback addresses are allowed. |
| `peers[].port` | — | Peer UDP port, from 1 to 65535. |
| `peers[].metric` | `node_metric` | Session metric. It is used when it is greater than `node_metric`. |
| `tls.cert_file` | — | PEM certificate this node presents. Required. |
| `tls.key_file` | — | Matching unencrypted PEM private key. Required. |
| `object_ttl_ms` | `5000` | TTL in milliseconds attached when a subgroup stream finishes. |
| `check_interval_ms` | `5000` | How often a disconnected outbound peer is dialed again. Values below 2000 are rejected. |
| `init_queue_size` | `5000` | Accepted by moq-fabric and not read by the current library. Must be at least 1 when set. |
| `debug` | `false` | Log extra subscriber-node-set detail. |

`tls.cert_file` and `tls.key_file` are filesystem paths. moqx checks that the
certificate is currently valid, that its key is RSA of at least 2048 bits or
EC of at least 256 bits, that the signature is not MD5 or SHA-1, and that the
key matches the certificate. A key readable by group or others produces a
warning; restrict it to the relay user (`0600`). The private key is not written
into the admin `/config` dump. That dump shows `fabric` at the top level, with
`tls.key_file` as a path.

moq-fabric does not validate the peer's certificate. Treat the peering network
as trusted, or terminate it where the packets are already authenticated. The
admin routes that dial a peer belong on the existing admin listener; keep that
listener on a trusted address.

The rest of `fabric` is read once at startup. Changing it requires a restart.
The peer set is the exception: [add, remove, and restart](#admin-api) take
effect on the running process.
