# moqx Metrics

moqx exposes a Prometheus metrics endpoint on the admin HTTP server.

## Endpoint

```
GET /metrics?omit_metadata=<bool>
```

**Content-Type:** `text/plain; version=0.0.4; charset=utf-8`

The response uses [Prometheus exposition format v0.0.4](https://prometheus.io/docs/instrumenting/exposition_formats/).
All metric names are prefixed with `moqx_`.

### Omitting metadata

`omit_metadata` drops the `# HELP` and `# TYPE` lines while leaving every sample
line unchanged; it applies to `/metrics` and `/metrics/track` alike. The metadata
is static and repeats on every scrape, so a scraper that already knows the
metric types can cut the response size substantially — most of a `/metrics/track`
response is metadata when few tracks match.

Accepted values are `1`, `true`, `0`, `false`, and a bare `?omit_metadata` with
no value (true). Anything else is rejected with 400. Default is false, so
scrapers that want the metadata need no change.

## Naming Conventions

| Kind | Prometheus type | Name pattern |
|------|----------------|--------------|
| Counter | `counter` | `moqx_<name>_total` |
| Gauge | `gauge` | `moqx_<name>` |
| Histogram | `histogram` | `moqx_<name>_microseconds` |
| Error breakdown | `counter` | `moqx_<name>_by_code_total{code="<label>"}` |

**Role prefixes** on MoQ metrics:
- `pub*` — relay acting as **publisher** (serving downstream subscribers)
- `sub*` — relay acting as **subscriber** (consuming from upstream publishers)
- `moq*` — unambiguously tied to one role (no prefix needed)

## MoQ Application Layer — Counters

### Publisher-side

| Metric | Description |
|--------|-------------|
| `moqx_pubSubscribeSuccess_total` | Downstream SUBSCRIBE requests accepted (SUBSCRIBE_OK sent) |
| `moqx_pubSubscribeError_total` | Downstream SUBSCRIBE requests rejected (SUBSCRIBE_ERROR sent) |
| `moqx_pubFetchSuccess_total` | FETCH requests accepted (FETCH_OK sent) |
| `moqx_pubFetchError_total` | FETCH requests rejected (FETCH_ERROR sent) |
| `moqx_pubPublishNamespaceSuccess_total` | PUBLISH_NAMESPACE_OK received from subscriber |
| `moqx_pubPublishNamespaceError_total` | PUBLISH_NAMESPACE_ERROR received from subscriber |
| `moqx_pubPublishNamespaceDone_total` | PUBLISH_NAMESPACE_DONE sent |
| `moqx_pubPublishNamespaceCancel_total` | PUBLISH_NAMESPACE_CANCEL received |
| `moqx_pubSubscribeNamespaceSuccess_total` | SUBSCRIBE_NAMESPACE_OK sent |
| `moqx_pubSubscribeNamespaceError_total` | SUBSCRIBE_NAMESPACE_ERROR sent |
| `moqx_pubUnsubscribeNamespace_total` | UNSUBSCRIBE_NAMESPACE received |
| `moqx_pubPublishDone_total` | PUBLISH_DONE sent to a downstream subscriber |
| `moqx_pubSubscriptionStreamOpened_total` | Subscription streams opened to downstream |
| `moqx_pubSubscriptionStreamClosed_total` | Subscription streams closed to downstream |
| `moqx_pubTrackStatus_total` | TRACK_STATUS requests handled |
| `moqx_pubRequestUpdate_total` | REQUEST_UPDATE messages received |

### Subscriber-side

| Metric | Description |
|--------|-------------|
| `moqx_subSubscribeSuccess_total` | Outgoing SUBSCRIBE accepted upstream (SUBSCRIBE_OK received) |
| `moqx_subSubscribeError_total` | Outgoing SUBSCRIBE rejected upstream (SUBSCRIBE_ERROR received) |
| `moqx_subFetchSuccess_total` | FETCH_OK received from upstream |
| `moqx_subFetchError_total` | FETCH_ERROR received from upstream |
| `moqx_subPublishNamespaceSuccess_total` | PUBLISH_NAMESPACE_OK sent to upstream |
| `moqx_subPublishNamespaceError_total` | PUBLISH_NAMESPACE_ERROR sent to upstream |
| `moqx_subPublishNamespaceDone_total` | PUBLISH_NAMESPACE_DONE received from upstream |
| `moqx_subPublishNamespaceCancel_total` | PUBLISH_NAMESPACE_CANCEL sent to upstream |
| `moqx_subSubscribeNamespaceSuccess_total` | SUBSCRIBE_NAMESPACE_OK received from upstream |
| `moqx_subSubscribeNamespaceError_total` | SUBSCRIBE_NAMESPACE_ERROR received from upstream |
| `moqx_subUnsubscribeNamespace_total` | UNSUBSCRIBE_NAMESPACE sent upstream |
| `moqx_subPublishDone_total` | PUBLISH_DONE received from upstream publisher |
| `moqx_subSubscriptionStreamOpened_total` | Subscription streams opened from upstream |
| `moqx_subSubscriptionStreamClosed_total` | Subscription streams closed from upstream |
| `moqx_subTrackStatus_total` | TRACK_STATUS requests sent upstream |
| `moqx_subRequestUpdate_total` | REQUEST_UPDATE messages sent upstream |

### PUBLISH handshake

The relay can act as a publisher by sending PUBLISH to an upstream; it can also
receive PUBLISH from an upstream publisher.

| Metric | Description |
|--------|-------------|
| `moqx_pubPublishSuccess_total` | Relay sent PUBLISH and received PUBLISH_OK back |
| `moqx_pubPublishError_total` | Relay sent PUBLISH and received PUBLISH_ERROR back |
| `moqx_subPublishSuccess_total` | Relay received PUBLISH and sent PUBLISH_OK back |
| `moqx_subPublishError_total` | Relay received PUBLISH and sent PUBLISH_ERROR back (rejected) |

## MoQ Application Layer — Gauges

| Metric | Description |
|--------|-------------|
| `moqx_moqActiveSessions` | Active MoQ sessions |
| `moqx_pubActiveSubscriptions` | Active downstream subscriptions |
| `moqx_pubActivePublishers` | Active publishers registered via PUBLISH (relay is publisher) |
| `moqx_pubActivePublishNamespaces` | Active PUBLISH_NAMESPACE streams (relay is publisher) |
| `moqx_pubActiveSubscribeNamespaces` | Active SUBSCRIBE_NAMESPACE streams (relay is publisher) |
| `moqx_pubActiveSubscriptionStreams` | Active subscription streams to downstream |
| `moqx_subActiveSubscriptions` | Active upstream subscriptions |
| `moqx_subActivePublishers` | Active upstream publishers (accepted via PUBLISH_OK) |
| `moqx_subActivePublishNamespaces` | Active PUBLISH_NAMESPACE streams (relay is subscriber) |
| `moqx_subActiveSubscribeNamespaces` | Active SUBSCRIBE_NAMESPACE streams (relay is subscriber) |
| `moqx_subActiveSubscriptionStreams` | Active subscription streams from upstream |

## MoQ Application Layer — Histograms

Latency from request to response, in microseconds.
Buckets: 10, 50, 100, 250, 500, 1000, 2000, 5000, 10000, 50000, 100000, +Inf.

Each histogram is exported as three series:

```
moqx_<name>_microseconds_bucket{le="<bound>"}
moqx_<name>_microseconds_sum
moqx_<name>_microseconds_count
```

| Base name | Description |
|-----------|-------------|
| `moqx_moqSubscribeLatency_microseconds` | Time from SUBSCRIBE request to SUBSCRIBE_OK/ERROR response (subscriber role) |
| `moqx_moqFetchLatency_microseconds` | Time from FETCH request to FETCH_OK/ERROR response (subscriber role) |
| `moqx_moqPublishNamespaceLatency_microseconds` | Time from PUBLISH_NAMESPACE to PUBLISH_NAMESPACE_OK/ERROR (publisher role) |
| `moqx_moqPublishLatency_microseconds` | Time from PUBLISH to PUBLISH_OK/ERROR (publisher role) |

## Error Code Breakdowns

For each error counter listed below, an additional labeled series is exported
that breaks the total down by `RequestErrorCode`:

```
moqx_<name>_by_code_total{code="<label>"}
```

| code label | RequestErrorCode |
|------------|-----------------|
| `internal_error` | INTERNAL_ERROR |
| `unauthorized` | UNAUTHORIZED |
| `timeout` | TIMEOUT |
| `not_supported` | NOT_SUPPORTED |
| `track_not_exist` | TRACK_NOT_EXIST |
| `invalid_range` | INVALID_RANGE |
| `going_away` | GOING_AWAY |
| `cancelled` | CANCELLED (also used for unknown/future codes) |

Counters with per-code breakdowns:

- `moqx_pubSubscribeError_by_code_total`
- `moqx_pubFetchError_by_code_total`
- `moqx_pubPublishNamespaceError_by_code_total`
- `moqx_pubSubscribeNamespaceError_by_code_total`
- `moqx_pubPublishError_by_code_total`
- `moqx_subSubscribeError_by_code_total`
- `moqx_subFetchError_by_code_total`
- `moqx_subPublishNamespaceError_by_code_total`
- `moqx_subSubscribeNamespaceError_by_code_total`
- `moqx_subPublishError_by_code_total`

## QUIC Transport Layer — Counters

| Metric | Description |
|--------|-------------|
| `moqx_quicPacketsReceived_total` | UDP packets received |
| `moqx_quicPacketsSent_total` | UDP packets sent |
| `moqx_quicPacketsDropped_total` | UDP packets dropped |
| `moqx_quicPacketLoss_total` | Packet loss events detected |
| `moqx_quicPacketRetransmissions_total` | Packets retransmitted |
| `moqx_quicConnectionsCreated_total` | QUIC connections created |
| `moqx_quicConnectionsClosed_total` | QUIC connections closed |
| `moqx_quicStreamsCreated_total` | QUIC streams created |
| `moqx_quicStreamsClosed_total` | QUIC streams closed |
| `moqx_quicStreamsReset_total` | QUIC streams reset |
| `moqx_quicConnFlowControlBlocked_total` | Times a connection was blocked by connection-level flow control (mvfst only) |
| `moqx_quicStreamFlowControlBlocked_total` | Times a stream was blocked by stream-level flow control (mvfst only) |
| `moqx_quicCwndBlocked_total` | Times sending was blocked by the congestion window |
| `moqx_quicBytesRead_total` | Bytes read from the network |
| `moqx_quicBytesWritten_total` | Bytes written to the network |
| `moqx_quicDatagramsDroppedOnWrite_total` | QUIC datagrams dropped on write |
| `moqx_quicDatagramsDroppedOnRead_total` | QUIC datagrams dropped on read |
| `moqx_quicPeerMaxUniStreamsLimitSaturated_total` | Times the peer's unidirectional stream limit was reached (mvfst only) |
| `moqx_quicPeerMaxBidiStreamsLimitSaturated_total` | Times the peer's bidirectional stream limit was reached (mvfst only) |

## QUIC Transport Layer — Gauges

| Metric | Description |
|--------|-------------|
| `moqx_quicActiveConnections` | Active QUIC connections |
| `moqx_quicActiveStreams` | Active QUIC streams across all connections |

## mvfstr Transport

These series are present only while the relay runs an mvfstr listener
(`quic_stack: mvfstr`, in a moqx built with `-DMOQX_WITH_MVFSTR=ON`; see
[docs/config.md](config.md#mvfstr-settings)). mvfstr listeners also feed the
shared QUIC transport series above: bytes read and written, packets sent and
received, packet loss, connections and streams created and closed, stream
resets, and the two active gauges. They also feed two shared QUIC histograms,
with one sample per live connection each second, taken only when the value is
above 0: `moqx_quicRttSample_milliseconds`, the connection's smoothed RTT in
milliseconds, and `moqx_quicInflightBytesSample_bytes`, its bytes in flight.
They add nothing to the other shared QUIC counters and histograms.

An mvfstr listener runs one worker on each IO thread. The relay reads each
worker's counters once a second, so the counters, the waiting-queue gauges and
`moqx_mvfstr_cwnd_bytes` advance in one-second steps.

| Metric | Type | Description |
|--------|------|-------------|
| `moqx_mvfstr_sendmmsg_calls_total` | counter | `sendmmsg` calls on the listeners' sockets, failed ones included |
| `moqx_mvfstr_sendmmsg_messages_total` | counter | Messages of those calls that the kernel accepted, each a GSO send or a single datagram |
| `moqx_mvfstr_multi_connection_calls_total` | counter | `sendmmsg` calls whose accepted messages carried the packets of more than one connection |
| `moqx_mvfstr_tx_enobufs_total` | counter | `sendmmsg` calls whose first message the kernel refused with ENOBUFS, which is how a qdisc drop shows; that message's datagrams are reported to their connection as dropped |
| `moqx_mvfstr_tx_partial_total` | counter | `sendmmsg` calls that sent fewer messages than they were given because a later message failed; the socket sends again from that message |
| `moqx_mvfstr_dropped_initials_total` | counter | Initial packets of new connections dropped because they did not fit the queue of those waiting for a later turn, or the inbox of the worker they were steered to |
| `moqx_mvfstr_steered_out_total` | counter | Datagrams of new connections that a worker handed to another worker of its listener |
| `moqx_mvfstr_steered_in_total` | counter | Datagrams that a worker took from the other workers of its listener |
| `moqx_mvfstr_datagram_size_short_total` | counter | Connections whose DATAGRAM room is 1200 bytes or less |
| `moqx_mvfstr_id_mismatch_total` | counter | Connections closed because a stream ID that moqx predicted did not match the stream mvfstr opened (an internal error) |
| `moqx_mvfstr_malformed_ops_total` | counter | Write and datagram operations with a part outside the pump's buffers, of an unknown kind or longer than its payload (an internal error); each closes its connection with INTERNAL_ERROR |
| `moqx_mvfstr_pumps_total` | counter | Pumps: calls from an IO thread's event loop into mvfstr, each handing over the operations staged since the last one and taking back mvfstr's events |
| `moqx_mvfstr_ops_total` | counter | Operations staged into pumps: stream writes, datagrams, and stream and connection control |
| `moqx_mvfstr_write_ops_total` | counter | Stream write operations among them |
| `moqx_mvfstr_payload_parts_total` | counter | Parts of write and datagram operations that reference a payload buffer instead of a copy |
| `moqx_mvfstr_payloads_total` | counter | Payload buffers mvfstr took over; a buffer that several operations of one pump reference counts once |
| `moqx_mvfstr_hold_flushes_age_total` | counter | With a release hold (`release_hold_us`), socket flushes because a held run of packets had waited the hold's bound |
| `moqx_mvfstr_hold_flushes_stamp_total` | counter | With a release hold, socket flushes because half the lead of a held run, its release time minus the time it was held, passed before the hold's bound |
| `moqx_mvfstr_hold_stop_flushes_total` | counter | With a release hold, socket flushes after send attempts that held their runs but filled their batch or were refused by the socket |
| `moqx_mvfstr_hold_late_total` | counter | Flushes counted in the two bound series above (age and lead) that ended after the bound they flushed for |
| `moqx_mvfstr_hold_blocked_total` | counter | Bounds of held runs that passed while an EAGAIN on the socket had stopped its flushes |
| `moqx_mvfstr_hold_carried_flushes_total` | counter | With a release hold, socket flushes after the send attempts of paced connections that do not build ahead, which also carried runs that other attempts held |
| `moqx_mvfstr_workers` | gauge | mvfstr workers whose counters the relay reads: one per mvfstr listener and IO thread |
| `moqx_mvfstr_txtime_enabled` | gauge | 1 when every mvfstr worker runs kernel release (see [docs/config.md](config.md#mvfstr-settings)), else 0 |
| `moqx_mvfstr_datagram_room_min` | gauge | Smallest DATAGRAM room of any mvfstr connection since the start, in bytes; absent before the first connection |
| `moqx_mvfstr_waiting_peak_bytes` | gauge | Most bytes that a worker's queue of new-connection datagrams waiting for a later turn held at once during its last second, largest over the workers |
| `moqx_mvfstr_waiting_peak_datagrams` | gauge | The same peak, in datagrams |
| `moqx_mvfstr_waiting_longest_microseconds` | gauge | Longest time a datagram waited in that queue during the same second, largest over the workers |
| `moqx_mvfstr_cwnd_bytes` | histogram | Congestion window of each live mvfstr connection, one sample per connection each second; `le` 4096, 65536, 262144, 1048576, 4194304, 16777216 and 67108864 bytes, with `_sum` and `_count` |
| `moqx_mvfstr_pump_duration_nanoseconds` | histogram | Pump duration: bucket `i` holds the pumps of 2^i to 2^(i+1) - 1 ns, so its `le` is 2^(i+1) - 1; `_bucket` and `_count` only, no `_sum` |
| `moqx_mvfstr_release_lateness_microseconds` | histogram | Messages with a release time that the kernel accepted, by how late they reached it: `le` 0, 10, 25, 50, 100, 250 and 1000 μs; `_bucket` and `_count` only, no `_sum` |
| `moqx_mvfstr_messages_per_call` | histogram | `sendmmsg` calls that sent at least one message, by the messages the kernel accepted: `le` 1, 3, 7, 15, 31, 63 and 127; `_bucket` and `_count` only, no `_sum` |

## Per-Track Metrics

```
GET /metrics/track?service=<name>&namespace=<a/b>&track=<name>&limit=<N>&omit_metadata=<bool>
```

Requires `admin.track_metrics_enabled: true` (default false). When it is false the
counting filters are never installed and this endpoint returns `503`.

Reports counters for **live tracks** — a track's series disappear when the track
goes away, and start from zero if it comes back.

| Parameter | Required | Description |
|---|---|---|
| `namespace` | no | Namespace prefix in the safe form below. Matches every track under the prefix unless `track` is given. Default: all namespaces. |
| `service` | no | Restrict to one service. Default: all services, each labeled. |
| `track` | no | Exact track name within the namespace. |
| `limit` | no | Max tracks to report. Default `admin.track_metrics_endpoint_default_limit` (10); a value above `admin.track_metrics_endpoint_max_limit` (1000) is rejected with 400. |
| `omit_metadata` | no | Drop the `# HELP` / `# TYPE` lines. See [Omitting metadata](#omitting-metadata). Default false. |

Every parameter is optional, so `GET /metrics/track?limit=20` reports every live
track when fewer than 20 match.

`limit` is a sanity guard, not a top-N selector. A query matching more tracks
than the limit returns **400** with the match count rather than truncating —
an arbitrary subset would give Prometheus a series set that reshuffles between
scrapes, producing gap-filled graphs that look like data. Narrow the namespace
or raise the limit. A query that matches nothing returns 200 with no series.

Every series carries `{service, namespace, track}` labels.

### Name encoding

Namespaces and track names are arbitrary bytes, so the `namespace` and `track`
values — both in labels and in the query parameters — use the form RECOMMENDED
by moq-transport, [Representing Namespace and Track
Names](https://datatracker.ietf.org/doc/html/draft-ietf-moq-transport#name-representing-namespace-and-t).
The namespace `conf.example.com` / `room 1` renders as
`conf.2eexample.2ecom-room.201`.

Two tracks can never collapse onto one label
set and produce duplicate series, and a scraped label value can be pasted
straight back into a query. Values outside the form — an unencoded `/` or space,
say — are rejected with 400 rather than silently matching something else.

| Metric | Type | Description |
|--------|------|-------------|
| `moqx_track_groups_received_total` | counter | Groups ingested |
| `moqx_track_subgroups_received_total` | counter | Subgroups ingested |
| `moqx_track_objects_received_total` | counter | Objects ingested |
| `moqx_track_datagrams_received_total` | counter | Objects ingested as datagrams (also counted in objects) |
| `moqx_track_bytes_received_total` | counter | Object payload bytes ingested |
| `moqx_track_groups_sent_total` | counter | Groups delivered, summed over subscribers |
| `moqx_track_subgroups_sent_total` | counter | Subgroups delivered, summed over subscribers |
| `moqx_track_objects_sent_total` | counter | Objects delivered, summed over subscribers |
| `moqx_track_datagrams_sent_total` | counter | Objects delivered as datagrams, summed over subscribers |
| `moqx_track_bytes_sent_total` | counter | Object payload bytes delivered, summed over subscribers |
| `moqx_track_subscribers` | gauge | Current downstream subscribers |
| `moqx_track_active` | gauge | 1 if the track matches [`active_tracks`](config.md#active-tracks), else 0 |
| `moqx_track_cached_bytes` | gauge | Object payload bytes held in the cache |
| `moqx_track_publish_start_timestamp_seconds` | gauge | Unix time the relay first saw the track |
| `moqx_track_last_object_timestamp_seconds` | gauge | Unix time of the most recent ingested object |

Group counters track the 3 most recently seen group IDs (LRU), so subgroups of
concurrently-open groups can arrive interleaved without inflating the count. A
group revisited after 3 *other* groups have been seen is counted again — the
window bounds per-filter state, and MOQT group IDs usually advance and high
concurrency is not expected, so this only shows up in pathological interleaving.

Byte counters measure **object payload bytes**, not wire bytes: no MOQT headers,
no QUIC or transport framing. For wire-level volume use `moqx_quicBytesRead_total`
and `moqx_quicBytesWritten_total`.

Sent counters are summed across subscribers, so one ingested object fanned out to
three subscribers increments `objects_sent` by 3. "Sent" means **passed to the
transport**, not acknowledged by the peer: objects dropped before the wire — by
`STOP_SENDING`, a delivery timeout, or session teardown — are still counted.

Timestamps are Unix seconds carrying millisecond precision (`1754236801.234`).
They are sampled from a coarse monotonic clock whose resolution is one kernel
tick, so the last digits quantize to 1–4ms depending on `CONFIG_HZ`.
