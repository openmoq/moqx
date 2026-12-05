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

## Announcements and objects

moq-fabric does not make a client request wait for a peer connection or for
its announcements. A request can arrive before a route from a peer is known.
When a peer connects or reconnects, moq-fabric refreshes the announcement and
subscription information for that session. Routes and objects become available
as that information is exchanged.

A client's `PUBLISH_NAMESPACE` is announced to peers as a namespace, and a
client's `PUBLISH` is announced as a track. The announcement carries that
client's MoQT draft (`moqt-16`, `moqt-18`, or `moqt-22`). A publish keeps the
first draft. Objects sent to peers and objects received from peers use that
draft. An announcement encoded as `moqt-23` is ignored. The relay that
received `PUBLISH_NAMESPACE` subscribes matching tracks from that client when
a local subscribe or a peered subscribe covers the namespace, and does not
forward the `PUBLISH_NAMESPACE`. Withdrawing either message withdraws the
announcement. A peer's namespace announcement is published into every service
relay, so a local `SUBSCRIBE_NAMESPACE` receives it. A peer's track
announcement is published the same way, so a local `SUBSCRIBE_TRACKS` receives
the `PUBLISH`. Names learned from a peer are not announced back.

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

## Admin API

These routes are on the [admin listener](config.md#admin-server). The examples
assume `admin.address: "::1"`, `admin.port: 8080`, and `plaintext: true`.
Point curl at the address in your config. Keep that listener on a trusted
network: `add-peer` dials the host you name.

`GET /state` and `GET /peering` work for either method. The POST routes answer
`409` with `{"error":"peering method is cluster"}` when this process started
with MoQ Cluster.

### Read state

`GET /peering` returns the method this process started and, for fabric,
the local node and every session from `PeerManager::Peers`.

```bash
curl --fail 'http://[::1]:8080/peering'
```

```json
{
  "method": "fabric",
  "node_id": "1.0:2.0",
  "contact": "edge-sea-1",
  "node_type": "edge",
  "node_metric": 100,
  "listen_port": 33434,
  "peers": [
    {
      "session_id": 7,
      "origin": "dialed",
      "status": "connected",
      "host": "192.0.2.10",
      "port": 33440,
      "identified": true,
      "node_id": "9.0:1.0",
      "contact": "via-1",
      "node_type": "via",
      "srtt_us": 1500,
      "metric": 150,
      "node_metric": 150,
      "connect_time_us": 10,
      "subscribe_tracks": 2,
      "publishes": 3,
      "active_streams": 4
    }
  ]
}
```

`node_id` is the numeric id. `contact` is the `fabric.node_id` label. `origin`
is `dialed` or `accepted`. `status` is `connecting`, `connected`, or
`disconnected`. `srtt_us` is the smoothed round trip in microseconds.
`subscribe_tracks`, `publishes`, and `active_streams` are the session's open
counts. `identified` is false until the peer has presented its node id.
Values that do not fit in a signed 64-bit integer are decimal strings.

`GET /state` is the same peering object, plus relay sessions, the namespace
tree, and cache stats. The body is `Transfer-Encoding: chunked`.

```bash
curl --fail 'http://[::1]:8080/state'
```

On a cluster process, `GET /peering` is smaller. `hop_id` is present only when
MoQ Cluster is on:

```json
{"method": "cluster", "enabled": true, "hop_id": 1001}
```

### Add a peer

`POST /peering/add-peer` dials `host` and `port`, or remembers the address when
that peer is already accepted. `metric` is optional. The body is a JSON object
of at most 4096 bytes. Unknown fields are rejected. `host` is a hostname or an
IP literal, including a private address, and not a URL. Brackets around an
IPv6 address are optional.

```bash
curl --fail -X POST 'http://[::1]:8080/peering/add-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"192.0.2.10","port":33434,"metric":150}'
```

A second edge, without a session metric:

```bash
curl --fail -X POST 'http://[::1]:8080/peering/add-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"edge-sea-2.example.com","port":33434}'
```

Success is HTTP 200. A duplicate peer, a missing peer, or any other refusal
from moq-fabric is HTTP 409. Both bodies have the same fields. `metric` is
JSON `null` when the result has no metric. `action` and `message` are the text
moq-fabric returned for that call.

```json
{
  "ok": true,
  "host": "192.0.2.10",
  "port": 33434,
  "metric": 150,
  "action": "<library action>",
  "message": "<library message>"
}
```

### Remove a peer

`POST /peering/remove-peer` disconnects `host` and `port` and drops that
peer's forwarding state. `metric` is not accepted.

```bash
curl --fail -X POST 'http://[::1]:8080/peering/remove-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"192.0.2.10","port":33434}'
```

A peer that is not connected answers `409`.

### Restart a peer

`POST /peering/restart-peer` drops the connection and its forwarding state. A
peer this node dialed is connected again. `metric` is not accepted.

```bash
curl --fail -X POST 'http://[::1]:8080/peering/restart-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"192.0.2.10","port":33434}'
```

### Set a session metric

`POST /peering/set-peer-metric` sets the metric advertised on one session when
it is greater than the node metric. `metric` is required and must be zero or
greater.

```bash
curl --fail -X POST 'http://[::1]:8080/peering/set-peer-metric' \
  -H 'Content-Type: application/json' \
  -d '{"host":"192.0.2.10","port":33434,"metric":200}'
```

### Errors

| Status | When |
|---|---|
| `400` | The body is missing or not a JSON object, `host` or `port` is missing or invalid, `metric` is the wrong type, or the object has an unknown field. |
| `409` | The process is running MoQ Cluster, or moq-fabric refused the command (duplicate peer, unknown peer, or another library error). The body is `{"error":"..."}` for the wrong method, and the `ok` / `action` / `message` object for a library refusal. |
| `413` | The body is larger than 4096 bytes. |
| `415` | `Content-Type` is present and is not `application/json`. A missing `Content-Type` is treated as JSON. |
| `503` | moq-fabric is not running. |

```bash
curl -i -X POST 'http://[::1]:8080/peering/add-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"http://192.0.2.10/path","port":33434}'
```

That request answers `400` because `host` is a URL:

```json
{"error": "peer host contains a character that is not allowed"}
```
