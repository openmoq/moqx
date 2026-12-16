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

services:
  live:
    scope_id: 1             # peers over fabric in scope 1
    match: [ ... ]
```

A service peers over fabric only when it sets a [`scope_id`](config.md#scope-id).

A config that sets `fabric` and gives any service an `upstream` or `upstreams`
entry is rejected at load. MoQ Cluster upstream links are how a cluster mesh is
built; a fabric mesh is the `fabric.peers` list and the
[admin peer routes](#admin-api).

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

Peers can also be added after startup. See [Admin API](#admin-api). A peer
added only through the admin API is gone after the process exits. Put a peer
in `fabric.peers` when it should be dialed on the next start.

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
| `node_id` | `relay_id` | Contact label, 1–128 printable ASCII characters with no spaces. The numeric node id is the hash of this string. The admin API prints that id as `high.high:low.low`. Give every node a distinct label. |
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
client's `PUBLISH` is announced as a track. moqx announces in `moqt-18` and
sends objects to peers in that draft, whatever draft the client uses. Objects
from a peer are read in the draft its announcement carries: `moqt-16`,
`moqt-18`, or `moqt-22`. An announcement in any other draft is ignored. When a peer subscribes
to a track under a `PUBLISH_NAMESPACE`, the relay that received it subscribes
that track from the client, and does not forward the `PUBLISH_NAMESPACE`.
Withdrawing either message withdraws the
announcement. A peer's namespace announcement is published into the service
relay in its scope, so a local `SUBSCRIBE_NAMESPACE` receives it. A peer's track
announcement is published as a `PUBLISH` alone, so a local `SUBSCRIBE_TRACKS`
receives it, and other tracks in its namespace do not route to the peer. Names
learned from a peer are not announced back.

Each service with a [`scope_id`](config.md#scope-id) peers in the moq-fabric
scope it names. A track announced or published in a service is reachable only
from services with the same `scope_id` on other nodes. Two services on one node
cannot share a scope. A service without a `scope_id` does not peer.

Objects use that same split. When a peer subscribes to a locally published
track, each object the publisher writes is sent on the peering session with
the same MoQT framing a client session uses. A new subgroup stream starts with
the subgroup header, and each following object on that stream is a MoQT
object. A datagram is a MoQT datagram. moqx does not track peering sessions:
when a session closes mid-subgroup, the rest of that subgroup is not sent to
the peers it reached, and the next subgroup starts a new stream. When a local subscriber wants a track a
peer announced, moqx subscribes on the peering session, parses those bytes
with the client stream parser, and writes them into that publish, so the local
subscriber gets them. moq-fabric names each arriving stream with an id that is
unique on the node, whichever peering session carries it. When a session
closes, moq-fabric resets the streams it was delivering, and moqx resets their
subgroups. Objects that arrived from a peer are not sent back out. The payload
cap is 1MiB.

A subgroup header carries the end-of-group and first-object flags its
publisher wrote, so a subscriber on another node knows which objects to expect.
When the publisher ends a track a peer subscribed to under a
`PUBLISH_NAMESPACE`, moqx does not subscribe to it again: that would start the
track over. moq-fabric has no message for a track's end, so moqx sends a stream
in group 2^62-1 holding one `END_OF_TRACK` object. A node that receives it sends
`PUBLISH_DONE` to its subscribers once the track's open subgroups end. Only a
`PUBLISH_DONE` with `TRACK_ENDED` ends the track this way. When the publisher
goes away without one, moqx subscribes again, so peers can get the track from
a publisher that moved to another node. moqx does not send a publisher's
objects in that group to peers. The stream can
arrive before a subgroup that has not started yet, and that subgroup is then
lost.

## FETCH and TRACK_STATUS

A standalone `FETCH` or a `TRACK_STATUS` for a track a peer announced goes to
the node that publishes it. moqx asks moq-fabric for the track's origin nodes,
preferring the node that announced the track over one that announced a
namespace above it, and sends the request to that node over moq-fabric node
channels, which are routed through the peering sessions like objects. When a
node does not take the request, because it refuses the channel, or the channel
closes or the reply times out before anything came back from that node, moqx
tries the next origin node. A request that a node answered is not sent to
another.

- Each node holds one control channel to each peer node, per scope, opened on
  its first request and reused by every later one. Requests and replies travel
  on the control channels as MoQT messages, each behind a small header that
  carries a transaction number, so a request and its reply share one channel
  each way. A `TRACK_STATUS` uses nothing else.
- The node that serves the request opens its control channel back on its first
  reply, and one new channel for each `FETCH` response. The response carries
  the objects as a MoQT fetch stream.
- Control channels go ahead of objects. A response channel has the `FETCH`'s
  subscriber priority, on the same scale as an object's priority, so a
  `FETCH` at the default priority does not go ahead of objects at the default
  priority.
- A response stops writing while 1MiB of objects and channel data waits to be
  handed to moq-fabric, and resumes as it drains, so live objects do not queue
  behind a whole `FETCH` response.
- Cancelling a `FETCH` stops its response channel and tells the serving node,
  which cancels the `FETCH` in its relay.
- A request waits 5 seconds for its reply (`FETCH_OK`, the `TRACK_STATUS`
  reply, or `REQUEST_ERROR`).
  Then it is cancelled at the serving node and fails with "moq-fabric node did
  not reply within 5000ms", or goes to the next origin node if nothing came
  back from that node yet. The objects that follow `FETCH_OK` have no time
  limit.
- When the consumer on the requesting node reports that it is blocked, the
  requesting node holds the rest of the response, in order, and delivers it once
  the consumer is ready. A response channel cannot pause, so this is where
  backpressure ends: when more than 1MiB of one `FETCH`'s response is held, the
  `FETCH` is reset. The consumer is reset, the response channel is stopped and
  the serving node cancels the `FETCH`.

A node opens its control channels in the newest MoQT draft moqx supports (the
drafts are listed under [`moqt_versions`](config.md#listeners)), whatever its
listeners offer clients. The first bytes of each channel name the draft and the
scope. A node that has no control channel back yet answers in the requester's
draft. A node that does not support the draft refuses the channel and logs a
warning, and the requester tries the next origin node. That can happen while a
cluster runs two moqx releases that support different drafts.

The serving node hands the request to its relay as the moq-fabric participant,
without authorization, because peers are trusted. The relay answers from its
cache or from the local publisher, and does not send the request on to other
peers. A node refuses the control channel for a scope it has no service in. A
joining `FETCH` is refused with `NOT_SUPPORTED`, because the subscription it
joins exists only on the node that received it. When a peer stops a control
channel, or the node becomes unreachable, both control channels with it close,
its pending requests fail and the `FETCH` responses it is serving stop. The
next request opens new control channels.

## Admin API

These routes are on the [admin listener](config.md#admin-server). The examples
assume `admin.address: "::1"`, `admin.port: 8080`, and `plaintext: true`.
Point curl at the address in your config. Keep that listener on a trusted
network: `add-peer` dials the host you name.

`GET /state` and `GET /fabric` work for either method. The POST routes answer
`409` with `{"error":"peering method is cluster"}` when this process started
with MoQ Cluster.

### Read state

`GET /fabric` returns the method this process started and, for fabric,
the local node, every session from `PeerManager::Peers`, and each service's
scope.

```bash
curl --fail 'http://[::1]:8080/fabric'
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
  ],
  "services": [
    {"service": "live", "scope_id": 1},
    {"service": "local-only", "scope_id": null}
  ]
}
```

`node_id` is the numeric id. `contact` is the `fabric.node_id` label. `origin`
is `dialed` or `accepted`. `status` is `connecting`, `connected`, or
`disconnected`. `srtt_us` is the smoothed round trip in microseconds.
`subscribe_tracks`, `publishes`, and `active_streams` are the session's open
counts. `identified` is false until the peer has presented its node id.
A service's `scope_id` is `null` when it does not peer over fabric.
Values that do not fit in a signed 64-bit integer are decimal strings.

`GET /state` is the same peering object, plus relay sessions, the namespace
tree, and cache stats. The body is `Transfer-Encoding: chunked`.

```bash
curl --fail 'http://[::1]:8080/state'
```

On a cluster process, `GET /fabric` is smaller. `hop_id` is present only when
MoQ Cluster is on:

```json
{"method": "cluster", "enabled": true, "hop_id": 1001}
```

### Add a peer

`POST /fabric/add-peer` dials `host` and `port`, or remembers the address when
that peer is already accepted. `metric` is optional. The body is a JSON object
of at most 4096 bytes. Unknown fields are rejected. `host` is a hostname or an
IP literal, including a private address, and not a URL. Brackets around an
IPv6 address are optional.

```bash
curl --fail -X POST 'http://[::1]:8080/fabric/add-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"192.0.2.10","port":33434,"metric":150}'
```

A second edge, without a session metric:

```bash
curl --fail -X POST 'http://[::1]:8080/fabric/add-peer' \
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

### Which sessions a command reaches

`host` and `port` match a dialed peer exactly. An accepted peer connects from a
port it chose, so moq-fabric matches accepted sessions by `host` alone and
ignores `port`. When several accepted sessions come from one address,
`remove-peer`, `restart-peer`, and `set-peer-metric` act on all of them.

### Remove a peer

`POST /fabric/remove-peer` disconnects the matching sessions and drops their
forwarding state. A dialed peer is not dialed again. `metric` is not accepted.

```bash
curl --fail -X POST 'http://[::1]:8080/fabric/remove-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"192.0.2.10","port":33434}'
```

A dialed peer that is disconnected and waiting to redial is still removed and
answers `200`. A host and port that match no session answer `409`.

### Restart a peer

`POST /fabric/restart-peer` drops the connection and its forwarding state. A
peer this node dialed is connected again. `metric` is not accepted.

```bash
curl --fail -X POST 'http://[::1]:8080/fabric/restart-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"192.0.2.10","port":33434}'
```

### Set a session metric

`POST /fabric/set-peer-metric` sets the metric advertised on the matching
sessions when it is greater than the node metric. `metric` is required and must be zero or
greater.

```bash
curl --fail -X POST 'http://[::1]:8080/fabric/set-peer-metric' \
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
curl -i -X POST 'http://[::1]:8080/fabric/add-peer' \
  -H 'Content-Type: application/json' \
  -d '{"host":"http://192.0.2.10/path","port":33434}'
```

That request answers `400` because `host` is a URL:

```json
{"error": "peer host is not an IP address or a hostname"}
```
