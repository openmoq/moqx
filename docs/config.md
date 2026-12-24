# Configuration Reference

moqx is configured via a YAML file passed with `--config <path>`. This document
describes all configuration options, how they interact, and how to structure
multi-relay deployments.

For the config system internals (how to add fields, the parse/resolve pipeline),
see [dev/config.md](dev/config.md).

## Tooling

```
moqx validate-config --config <path>    # validate without starting
moqx dump-config-schema                 # print JSON schema
moqx --config <path> --strict_config    # reject unknown fields,
                                        # promote warnings to errors
```

[`config.schema.json`](../config.schema.json) holds the schema.
An editor with YAML schema support picks it up from the `yaml-language-server: $schema=` comment in [`config.example.yaml`](../config.example.yaml).
A config outside the repo may use the following form:

```yaml
# yaml-language-server: $schema=https://raw.githubusercontent.com/openmoq/moqx/v<version>/config.schema.json
```

## Top-Level Structure

```yaml
relay_id: "my-relay"       # optional; auto-generated if absent
threads: 1                 # optional; IO worker threads, default 1 (see Threading)

cluster:                   # optional; MoQ Cluster (on unless fabric is set)
  { ... }

fabric:                    # optional; moq-fabric instead of MoQ Cluster (not with cluster)
  { ... }                  # see moq-fabric.md

listener_defaults:         # optional; QUIC defaults inherited by all listeners
  quic: { ... }
  mvfst: { ... }           # mvfst listeners only

listeners:                 # required; at least one
  main: { ... }

service_defaults:          # optional; defaults inherited by all services
  cache: { ... }
  auth: { max_tokens_per_message: 4 }
  max_subscription_buffer_kb: 51200   # required here or on each service
  access_log: { ... }      # see logging.access_log

services:                  # required; at least one
  my-service:
    listeners: [ ... ]     # optional; default: all listeners
    match: [ ... ]
    cache: { ... }
    upstream: { ... }
    access_log: { ... }
    active_tracks: [ ... ] # optional
    scope_id: 1            # optional; with fabric, the service peers in this scope

admin:                     # optional; omit to disable the admin server
  { ... }

drain:                     # optional; see Draining
  { ... }

analytics:                 # optional; see Analytics
  { ... }
```

**Duplicate keys** in any YAML mapping (two map-form listeners or two services
with the same name, a field written twice) fail the load.

---

## Threading

| Field | Default | Notes |
|---|---|---|
| `threads` | 1 | IO worker threads. Must be ≥ 1; more than 1 requires `use_relay_thread: true`. |
| `use_relay_thread` | `true` | One dedicated thread per service holds that service's relay state. |
| `use_local_forwarders` | `false` | Forward to each subscriber from its own IO thread, cutting cross-thread hops on the data path. Requires `use_relay_thread`. |
| `mvfst_bpf_steering` | `true` | BPF reuseport filter that steers each packet to the mvfst worker named in its connection ID. Linux and mvfst only; `false` leaves distribution to the kernel. |

`moqx-run.sh` and the Docker image run 4 threads, with local forwarders on and
BPF steering off; see [tuning.md](tuning.md#relay-config).

---

## Listeners

Each listener binds a port and accepts connections: MOQT over native QUIC and
over HTTP/3 WebTransport, or, with `quic_stack: proxygen_qmux`, MOQT over QMux
on TCP at the `udp.socket` address. HTTP/2 WebTransport is planned
([#152](https://github.com/openmoq/moqx/issues/152)).

`listeners` is a map keyed by listener name:

```yaml
listeners:
  main:
    udp:
      socket:
        address: "::"
        port: 4433
    tls:
      cert_file: /etc/moqx/cert.pem
      key_file:  /etc/moqx/key.pem
    quic_stack: mvfst         # optional; mvfst (default), picoquic or proxygen_qmux
    moqt_versions: []         # optional; empty = default [16]
    quic: { ... }             # optional; overrides listener_defaults.quic
    mvfst: { ... }            # optional; overrides listener_defaults.mvfst
```

**TLS:** For development only, `tls: {insecure: true}` skips certificate
verification. This is incompatible with `quic_stack: picoquic`.

**moqt_versions:**: Supports 16, 18 and 22; any other value is rejected. Order is server ALPN preference: the relay picks the first listed draft the client also offers.
Draft 22 support is partial: moxygen implements only part of the draft,
including the Location Filter and fill fetch.

**Duplicate listeners** (same address+port combination) are rejected.

**WebTransport paths:** a listener accepts a WebTransport session on any path,
on every QUIC stack. The services' [match rules](#matching-rules) route it.
The `endpoint` field is deprecated and ignored. Setting it is a warning.

**WebTransport idle timeout (mvfst):** `mvfst.h3_txn_timeout_ms` (per listener
or in `listener_defaults`) closes a WebTransport session after that many ms
without new streams, stream data or datagrams. 0 (default) disables it; the
maximum is a year.

### QUIC Settings

Set under `listener_defaults.quic` (global defaults) or `listeners.<name>.quic`
(per-listener override).

| Field | Default | Notes |
|---|---|---|
| `max_data` | 67108864 (64 MB) | Connection-level flow control window. Must be ≥ `max_stream_data`. |
| `max_stream_data` | 16777216 (16 MB) | Per-stream flow control window. |
| `max_uni_streams` | 8192 | Max concurrent unidirectional streams. Warning if < 100. |
| `max_bidi_streams` | 16 | Max concurrent bidirectional streams. Warning if < 16. |
| `idle_timeout_ms` | 30000 | QUIC idle timeout in ms. Warning if < 5000. |
| `max_ack_delay_us` | 25000 | Max ACK delay (μs). mvfst ignores this (logs at DBG1). |
| `min_ack_delay_us` | 1000 | Min ACK delay (μs). Must be ≤ `max_ack_delay_us`. |
| `default_stream_priority` | 2 | Default stream priority. |
| `default_datagram_priority` | 1 | Default datagram priority. |
| `cc_algo` | `bbr` | Congestion control algorithm (see below). |
| `stateless_reset_secret_file` | none | File holding the stateless reset secret (see below). qmux listeners ignore it. |

**Congestion control algorithms by stack:**
- `mvfst`: `bbr`, `bbr2`, `bbr2modular`, `bbr3`, `copa`, `cubic`, `newreno`
- `picoquic`: `bbr`, `bbr1`, `c4`, `cubic`, `dcubic`, `fast`, `newreno`,
`prague`, `reno`

**Stateless reset secret:** a relay that has lost a connection's state, for
example after a restart, answers the client's next packet with a stateless
reset. The client accepts it only if the relay derives the same token as
before, which needs the same secret. Without `stateless_reset_secret_file`,
mvfst and picoquic pick a random secret at each start, so clients of a
restarted relay wait for their idle timeout instead.

```bash
openssl rand -hex 32 > /etc/moqx/reset.key
```

- The file holds 64 hex digits (32 bytes); surrounding whitespace is ignored.
  moqx reads it at load, and a missing or malformed file fails the load.
- Each listener derives its own secret from the file and its configured
  address and port, so several listeners can share one file. The restarted
  relay must keep each listener's address and port.
- picoquic listeners with `threads` above 1 give each thread its own secret,
  and the kernel picks the thread from each packet's addresses and ports. The
  restarted relay must run the same `threads` on the same host, without a
  reboot and in the same network namespace (a restarted container usually
  gets a new one), or the packet can reach a thread whose reset the client
  rejects.
- A client learns of the restart only when it next sends a packet. An idle
  subscriber with no keepalive still waits for its idle timeout.
- Anyone holding the secret and seeing a connection's packets can close that
  connection. The secret plays no part in TLS, so it cannot decrypt or alter
  traffic. Keep the file readable only by the relay's user.
- Each stateless reset reveals its token, and a persistent secret keeps those
  tokens valid until the secret changes. Replace the file now and then, for
  example at upgrades; only the restart that follows loses valid resets.

### mvfst Settings

Set under `listener_defaults.mvfst` or `listeners[n].mvfst`. Only mvfst
listeners use them; picoquic listeners ignore the block.

| Field | Default | Notes |
|---|---|---|
| `udp_socket_buffer_bytes` | 0 | UDP socket send and receive buffer. 0 = moxygen's 1 MB. The kernel caps it at `net.core.wmem_max`/`rmem_max`; see [tuning.md](tuning.md#socket-buffers-the-relay-asks-for). |
| `enable_gso` | `true` | Send with GSO; falls back to `sendmmsg` if unavailable. Disable only where GSO is advertised but broken. |
| `max_conn_packets_sent_per_loop` | 48 | Packets written per connection per event-loop pass. |
| `use_recvmmsg` | `true` | Read several packets per syscall. |
| `max_server_recv_packets_per_loop` | 64 | Incoming packets handled per read callback; 0 = unlimited. |
| `num_gro_buffers` | 1 | UDP GRO receive buffers; 1 = off, up to 64. |
| `ignore_path_mtu` | `false` | Send full-size packets without path MTU discovery. Only for networks with a known MTU. |
| `adaptive_loss_time_threshold` | `false` | After a spurious loss, raise the loss time threshold past that packet's lateness. Helps on paths with delay jitter. |
| `batch_writes_across_connections` | `false` | Send the GSO batches of a worker thread's connections together, up to eight per `sendmmsg`. Packets can leave up to one event-loop pass late. Linux only; ignored with `enable_gso: false`. |
| `max_cwnd_in_mss` | 860000 | Congestion window cap, in MSS. |
| `pacing_enabled` | `true` | Required for `bbr`, `bbr2`, `bbr2modular` and `bbr3`. |

Congestion control tunables nest under `bbr`, `bbr2`, `cubic`, `copa` and `l4s`;
`moqx dump-config-schema` lists them with descriptions.

### Session ID in SETUP

On every listener, on draft 18 and later, the relay's SETUP to a client carries the
`SESSION_UID` option. Its value is the relay's ID for the session, so a client can report it and
an operator can find the session in the relay's logs. Draft 16 sessions don't get it: that draft
encodes setup integers as 62-bit QUIC varints, which cannot hold the 64-bit ID.

| Option | Type | Value |
|---|---|---|
| `SESSION_UID` | `0xA11C1C` (provisional) | A 64-bit integer, a random ID per session, opaque to the client. In hex, it is the access log's [`session_uid`](#session-id). |

The relay does not send `SESSION_UID` on sessions it opens to an upstream, and it ignores one in
a client's SETUP. A client that does not know the option ignores it.

---

## Services

Services define how incoming connections are routed. Each service has one or
more match rules, an optional list of listeners it is available on, optional
cache settings, and an optional upstream.

```yaml
services:
  live:
    listeners: [public, internal]   # optional; default: all listeners
    match:
      - authority: {exact: "live.example.com"}
        path:      {prefix: "/"}
    cache:
      enabled: true
      max_tracks: 1000
      max_groups_per_track: 10
    upstream:
      url: moqt://origin.example.com:4433/moq-relay
      tls: {insecure: false}
    max_subscription_buffer_kb: 51200
```

`max_subscription_buffer_kb` is required, set on the service or in
`service_defaults`. It limits the maximum number of KB the relay holds for one
subscription across all of its streams. When a write would exceed it, the relay
ends the subscription with PUBLISH_DONE TOO_FAR_BEHIND. 0 removes the limit.
The limit applies to client sessions and to this service's upstream sessions.
FETCH responses do not count toward it.

What counts as held depends on the QUIC stack:

- `mvfst` (including every upstream session): bytes written to the transport
  that the peer has not yet acknowledged. In-flight bytes count, so the limit
  must cover the subscription's bitrate times the downstream RTT plus its
  largest object. For example, a 20 Mbps stream holds about 1.25 MB per 500 ms
  of RTT, and one keyframe can add 5 MB.
- `picoquic`: bytes that picoquic has not yet put into a packet, which means
  bytes waiting on flow control, congestion control, or pacing. Sent bytes
  stop counting before the peer acknowledges them.

The shipped configs use 51200 (50 MB). The limit is a last resort against a
subscriber that falls far behind, so it should not trip for a subscriber
that keeps up.

### Matching Rules

Each service has a `match` list. A connection matches the first service whose
authority and path rules both match.

**Authority matchers (highest to lowest precedence):**
1. `{exact: "live.example.com"}` — exact hostname
2. `{wildcard: "*.example.com"}` — single-label subdomains only;
`a.example.com` matches but `a.b.example.com` and `example.com` do not
3. `{any: true}` — catch-all

**Path matchers (within the matched authority tier):**
1. `{exact: "/moq-relay"}` — exact path match
2. `{prefix: "/live/"}` — longest prefix wins; `{prefix: "/"}` matches
any path

Duplicate (authority, path) combinations within a service are rejected.
Across services, they are rejected when the services share a listener.

Authority rules compare the authority as the client sent it: the `:authority`
of a WebTransport CONNECT, or the AUTHORITY setup parameter of a raw QUIC
session. Clients include a port other than the default, so an exact rule for
clients of `https://live.example.com:4433/` is `{exact: "live.example.com:4433"}`.

### Listener Binding

`listeners` names the listeners a service is available on. Omit it to make the
service available on every listener.

- Matching runs per listener, over only the services bound to it. A service
  that is not bound to a listener does not exist there: the next-best bound
  match wins, and a session with no bound match is rejected.
- A service bound to several listeners is one service: a publisher on one
  listener feeds subscribers on another.
- An unknown listener name, or one listed twice, is a config error.
- `listeners: []` is a warning: no incoming session can select the service.
  Its upstreams still connect.
- A listener that no service is bound to is a warning: it rejects every session.
- On [reload](#reloading), a new service binds only to listeners that are
  running. Other bindings are dropped; the service is ignored if none remain.

```yaml
listeners:
  public: { ... }
  internal: { ... }
services:
  live:
    listeners: [public, internal]
    match:
      - authority: {any: true}
        path: {exact: "/moq-relay"}
  ops:
    listeners: [internal]
    match:
      - authority: {any: true}
        path: {exact: "/ops"}
```

`/config` reports each service's resolved `listeners`. `/state` reports the
listener each downstream peer connected on.

### Active Tracks

`active_tracks` lists tracks the relay keeps unpaused upstream, with or without
subscribers, until their publisher ends them, so a standby relay's cache stays
warm. Other tracks are paused upstream while no subscriber forwards them.

```yaml
services:
  contribution:
    active_tracks:
      - namespace_match: {prefix: ["contrib"]}
      - namespace_match: {exact: ["live", "cam1"]}
        track_match: {prefix: "video"}
```

- Entries take the `namespace_match` and `track_match` forms of
  [`anonymous_claim`](#anonymous-claim). An omitted field matches anything.
- A PUBLISH is answered unpaused; one with FORWARD=0 waits for its first
  forwarding subscriber. A TRACK_FILTER subscriber counts once it selects the
  track. A SUBSCRIBE, even a paused one, pulls the track unpaused. Once
  flowing, the track keeps flowing after its subscribers pause or leave.
- [Cache](#cache) limits apply as usual. With the cache disabled, objects no
  subscriber takes are dropped.
- Any authorized subscriber can start a pulled active track, so list only the
  namespaces that need a standby.

### Scope ID

`scope_id` names the scope of a service's tracks, an unsigned 64-bit integer.
With [`fabric`](moq-fabric.md) set, it is the service's moq-fabric scope: the
service reaches only the services with the same `scope_id` on other nodes. A
service without one does not peer over fabric and serves only its own
clients. Two services on one node cannot use the same `scope_id` while
`fabric` is set. Without `fabric`, the relay does not use it. Changing it
takes a restart.

At startup the relay logs each service's scope, and
[`GET /fabric`](moq-fabric.md#admin-api) lists it, so a service that is not
peering is easy to spot.

```yaml
services:
  tenant-a:
    scope_id: 1
  tenant-b:
    scope_id: 2
  local-only: {}    # does not peer over fabric
```

---

## Authentication and Authorization

Authentication is configured per service under `services.<name>.auth`. When
enabled, moqx expects MOQT `AUTHORIZATION_TOKEN` parameters whose token type
is the C4M CAT type `1`. The token value is a CAT/CWT token signed
with an HMAC key shared by the token issuer and the relay.

```yaml
services:
  live:
    match:
      - authority: {exact: "live.example.com"}
        path: {exact: "/moq-relay"}
    auth:
      enabled: true
      hmac_keys:
        - id: "cat-dev"
          secret: "replace-with-long-random-secret"
      require_setup_token: true
      allow_request_token_override: true
      strict_claims: false
      max_tokens_per_message: 4
      anonymous_claim:
        - actions: [subscribe, fetch]
          namespace_match: {prefix: ["live"]}
```

| Field | Default | Notes |
|---|---|---|
| `enabled` | `false` | Enables C4M draft-02 bearer-token authorization for this service. When `false`, nothing is enforced and the other `auth` fields have no effect. |
| `token_type` | | Deprecated and ignored, with a warning. Tokens use the C4M CAT token type `1`. |
| `hmac_keys` | empty | HMAC verification secrets. Each entry needs a non-empty `id` and `secret`. At least one HMAC or ES256 key is required when enabled. |
| `es256_keys` | empty | ES256 public keys: `{id, public_key_file}`. Each file must contain a PEM P-256 public key, loaded once when service auth is initialized. IDs must be unique across both key lists. Private keys and other curves are rejected. Paths resolve from the process working directory. Public-only services need no HMAC secret. |
| `require_setup_token` | `true` | Requires a valid setup token authorizing `client_setup` during session setup. If `false`, clients can connect without setup grants; per-request actions still need an authorized token or a matching `anonymous_claim` entry. |
| `allow_request_token_override` | `true` | Lets a token on a request count as one more candidate grant for that request, alongside the session's setup-token grants and `anonymous_claim`. If `false`, request tokens are ignored and authorization uses only the setup token grants and `anonymous_claim`. |
| `audiences` | none | CWT `aud` values this relay accepts. When set, a token must carry `aud` (a string or array of strings) and at least one value must equal an entry, otherwise it is rejected. When omitted, any token carrying `aud` is rejected. Entries must be non-empty. |
| `issuers` | none | CWT `iss` values this relay accepts. When set, a token must carry a matching `iss`. When omitted, `iss` is informational. Entries must be non-empty. |
| `min_revalidation_interval_seconds` | `10` | Smallest `moqt-reval` interval, in seconds, that tokens may request. A token with a shorter interval is rejected, and `0` rejects every token carrying a nonzero `moqt-reval` (the draft's "unable to revalidate" case). See [Revalidation](#revalidation-moqt-reval). |
| `strict_claims` | `false` | Also rejects informational `iss` (when `issuers` is unset), `sub`, `iat`, and `cti` claims. Unsupported restrictions and repeated claims are always rejected, regardless of this setting. |
| `max_tokens_per_message` | none | Required when `enabled: true`, directly or via `service_defaults.auth.max_tokens_per_message`. Caps how many `AUTHORIZATION_TOKEN` params of the CAT token type a single SETUP or request message may carry; a message over the cap is rejected outright, not truncated. Params of other token types are not counted. Bounds per-message verification cost against a client attaching many tokens to one message. Must be >= 1. |
| `anonymous_claim` | empty | Statically-granted scopes applied to every request on this service, regardless of what token (if any) authenticated it. See [Anonymous Claim](#anonymous-claim) below. |

The relay only verifies tokens; it does not call an external grant handler.
Grant decisions are encoded by the issuer using
[`draft-ietf-moq-c4m-02`](ref/draft-ietf-moq-c4m-02.txt). Tokens are decoded,
verified and matched by [catapult](https://github.com/Quicr/catapult), pinned in
`cmake/dependencies.cmake`. The relay accepts COSE_Mac0 with HMAC-SHA256
(algorithm 5) and COSE_Sign1 with ES256 (algorithm -7), with or without the COSE
tag, and optionally inside the CWT tag (61). A protected `typ`, when present,
must be `CAT`. The legacy CAT4MOQ token format is rejected; existing clients
must obtain new tokens and send them with token type `1`.

The `moqt` and `moqt-reval` claim labels are still unassigned. moqx uses the
appendix's Private Use placeholders `-65537` and `-65538`, respectively; these
are provisional interoperability values, not IANA assignments.

C4M scopes are matched as follows:

- Each namespace field is matched on its own. An exact match is a byte string;
  a prefix or suffix match is `[1, bytes]` or `[2, bytes]`.
- A namespace list also matches longer namespaces that start with the listed
  fields, unless it ends in `nil`, which limits it to exactly that many fields.
- A track match is one exact, prefix, or suffix rule. Compound and contains
  rules are not supported.
- `setup` is granted by the action alone; the scope's namespace and track are
  ignored.
- `publish_namespace`, `subscribe_namespace`, and `subscribe_tracks` reach every
  track in a namespace, so a scope that restricts the track does not grant
  them. The draft's Appendix A.5 example, which grants `publish_namespace` that
  way, is refused.
- `subscribe_namespace` and `subscribe_tracks` also reach longer namespaces, so
  a scope ending in `nil` does not grant them.
- A track action always needs a track.

This is a bearer-token subset, not full draft-02 conformance. `exp` and `nbf`
are enforced and may be integer or floating-point NumericDates. Optional `catv`
must be `1`. `catreplay` `0` is accepted; a nonzero value is rejected, because
the relay keeps no replay state. Composites, network and geographic
restrictions, and every claim not named in this section are rejected, as are
repeated claims and map keys. `aud` is rejected unless `audiences` is configured.

### Revalidation (`moqt-reval`)

A token with `moqt-reval` N (seconds, at least
`min_revalidation_interval_seconds` and at most 365 days) and an `exp` stays good
for an ongoing action only until it expires. Nothing else the relay validates can
change while a token is live, so it does not poll: it arms one timer for the
expiry and then ends only that action. When the protocol has a way to tell the
peer whose token expired, the relay sends PUBLISH_DONE `EXPIRED` or resets the
stream with `EXPIRED_AUTH_TOKEN`, depending on the action. The table lists the
exceptions: the signals that drafts before 18 use instead, and the cases where
the peer does not get an end message. Subscribers of an ended publication are
still authorized, so they get `INTERNAL_ERROR`.

| Action | What happens |
|---|---|
| `subscribe` | The relay unsubscribes and sends PUBLISH_DONE `EXPIRED` for that subscription. |
| `fetch` | The fetch is cancelled and its stream is reset with `EXPIRED_AUTH_TOKEN`. Before draft 18 the reset uses `CANCELLED`, because those drafts do not have a code for an expired token. |
| `subscribe_namespace` | The relay stops sending NAMESPACE updates for that subscription. On draft 18 and later it resets the request stream with `EXPIRED_AUTH_TOKEN`. Before draft 18 the request shares the control stream, and the subscriber does not get an end message. Before draft 18, the PUBLISHes the subscription asked for also end with PUBLISH_DONE `EXPIRED`. |
| `subscribe_tracks` | The relay ends that SUBSCRIBE_TRACKS, resetting its request stream with `EXPIRED_AUTH_TOKEN`, and the PUBLISHes it sent the subscriber under it: each is unsubscribed and the subscriber gets PUBLISH_DONE `EXPIRED`. |
| `publish_namespace` | The namespace is withdrawn from the relay, then the publisher is told: on draft 18 and later by resetting the request stream with `EXPIRED_AUTH_TOKEN`, before that by PUBLISH_NAMESPACE_CANCEL with `EXPIRED_AUTH_TOKEN`. The relay's SUBSCRIBEs to that publisher under the namespace are ended too: it unsubscribes and sends the tracks' subscribers PUBLISH_DONE `INTERNAL_ERROR`, since they are still authorized, so a publisher that ignores the cancel cannot keep feeding open subscriptions. A SUBSCRIBE that another live PUBLISH_NAMESPACE from the same session covers, such as one that re-announced the namespace, carries on. Tracks the publisher sent with PUBLISH end with their own `publish` authorization. |
| `publish` | The relay unsubscribes from the publisher's track and sends the track's subscribers PUBLISH_DONE `INTERNAL_ERROR`, since they are still authorized. The publisher is not sent a separate error. |

The session and every other action on it are left alone. An action is ended only
when everything that authorizes it has expired: if it is also covered by a token
without `moqt-reval`, a token that never expires, or an `anonymous_claim`, it
continues. When several revalidated tokens cover it, it ends after the latest
expiry. New requests after expiry are refused by the normal expiry check. A
SUBSCRIBE or FETCH still being set up at expiry is refused with
`EXPIRED_AUTH_TOKEN` once the setup succeeds.

A token sent in `REQUEST_UPDATE` replaces the earlier one when it covers the
action itself (`subscribe` for a subscription, and so on), not only the update.
Once the update succeeds, the deadline is recalculated from that token and the
session's grants, so it can move later or earlier, or go away if the new token
does not ask for revalidation. A refused update, an update without a token, or a
token that does not cover the action leaves the deadline as it was.

The relay logs each ending at INFO (`revalidation: the token authorizing a ... is no
longer acceptable; ending it`).

Limits: `setup` is not revalidated. A `setup` token that expires does not close
the session, but the grants it supplied stop authorizing new requests. The timer
for a `publish` starts when PUBLISH_OK arrives, so a refused PUBLISH never gets
one. A token that carries `moqt-reval` without `exp` never changes, so there is
nothing to end. N may be an integer or a float; a fraction is dropped.

DPoP (draft section 4) is not supported: tokens carrying `cnf` or `catdpop` are
rejected.
`iss`/`sub`/`iat`/`cti` are informational and do not authenticate identities.
Tokens must be strict, definite-length CBOR of at most 3,200 bytes, COSE
envelope and signature included (catapult's CTA-5007-B limit). `exp` and `nbf`
must be at most 9223372036 (2262-04-11 23:47:16 UTC). A token may carry at most
100 `moqt` scopes, 32 actions per scope, 32 namespace fields per scope and 100
audiences. Unsupported encodings are rejected.

HMAC keys are derived from configured secrets using the existing HKDF-SHA256
scheme (`salt=moqx-catapult-v1`, `info=moqx-catapult-hmac-token-verify`, 32 output
bytes). Those strings remain fixed for configured-secret continuity; independent
issuers must derive the same key. They are local deployment conventions, not
requirements of C4M. `moqx-issuer` writes `kid` as a byte string in the
protected header; the relay also accepts a text-string `kid`, and a `kid` in the
unprotected header. A configured key is never used with a different algorithm,
even if its `kid` matches. Tokens without `kid` are tried only against keys of
the algorithm named in their protected header.

A message (SETUP or any per-request message) may carry more than one
`AUTHORIZATION_TOKEN` of the CAT token type, up to
`max_tokens_per_message`; a message carrying more than that is rejected
outright. Within the cap, a request is authorized if
any one of the tokens present verifies and covers the action; a token that
fails to verify is simply not counted as a candidate rather than failing the
request outright, as long as some other token, the session's setup grants, or
`anonymous_claim` covers it.

### Anonymous Claim

`anonymous_claim` grants a floor of access to every request on the service,
whether or not the request carries a token at all, whether or not a setup
token was presented, and regardless of what any presented token grants. It
never authorizes `setup`/`client_setup` — connecting still needs a
valid setup token whenever `require_setup_token: true`; the claim only ever
widens what an already-connected session (or an anonymous one, when
`require_setup_token: false`) can do per request.

```yaml
auth:
  enabled: true
  hmac_keys: [{id: "cat-dev", secret: "replace-with-long-random-secret"}]
  require_setup_token: true
  max_tokens_per_message: 4
  anonymous_claim:
    - actions: [subscribe, fetch]
      namespace_match: {prefix: ["live"]}
      track_match: {exact: "video"}
```

Each entry:
- `actions` — one or more action names from the table below (aliases and
  numeric IDs accepted, same as `moqx-issuer`'s `--auth-actions`).
  `setup`/`client_setup` are rejected. The obsolete `server_setup` name is not accepted.
- `namespace_match` — optional; a list of namespace segments matched by
  `exact`, `prefix`, `suffix`, or `contains`. Omit to match any namespace.
- `track_match` — optional; a single track name matched by `exact`, `prefix`,
  `suffix`, or `contains`. Omit to match any track.

Anonymous policies are local configuration, separate from C4M token scopes.
Their existing whole-namespace matching and exact/prefix/suffix/contains modes
remain available; they are not serialized into tokens.
### Issuing Tokens

Use the standalone `moqx-issuer` binary as the deployment/operator tool. For
production-like deployments, point it at the same config file used by the relay
so the selected service key is read from one place:

```bash
moqx-issuer \
  --config /etc/moqx/config.yaml \
  --auth-service live \
  --auth-key-id cat-dev \
  --auth-actions setup,publish_namespace,publish \
  --auth-namespace live/event/main \
  --auth-track video \
  --auth-ttl-seconds 3600
```

`--auth_revalidate_seconds` must be 0 to 31536000. A relay also rejects a nonzero
value below its
[`min_revalidation_interval_seconds`](#authentication-and-authorization), and
rejects every nonzero value when that setting is 0.
`--auth_issuer` adds an `iss` claim and `--auth_audience` (comma-separated for several
audiences) adds an `aud` claim, for relays that configure `issuers`/`audiences`.

The default output is `base64:<token>`, which is suitable for tools that accept
a base64-prefixed CAT token string. Use `--auth-output base64`, `hex`, or `raw`
when integrating with software that expects a different representation.

For local development, the command can issue from an explicit secret without
reading relay config:

```bash
moqx-issuer \
  --auth-key-id cat-dev \
  --auth-secret replace-with-long-random-secret \
  --auth-actions setup,publish_namespace,publish \
  --auth-namespace live/event/main \
  --auth-track video
```

For ES256, keep the private key on the issuer and distribute only the public key
to relays. Generate a P-256 key pair on the issuer host:

```bash
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out issuer-private.pem
openssl pkey -in issuer-private.pem -pubout -out issuer-public.pem
```

Configure the relay without a signing secret:

```yaml
auth:
  enabled: true
  es256_keys:
    - id: issuer-main
      public_key_file: /etc/moqx/issuer-public.pem
  max_tokens_per_message: 4
```

Sign on the issuer host:

```bash
moqx-issuer \
  --auth-private-key-file /secure/issuer-private.pem \
  --auth-key-id issuer-main \
  --auth-actions setup,publish_namespace,publish \
  --auth-namespace live/event/main \
  --auth-track video
```

`--auth-private-key-file` and `--auth-secret` are mutually exclusive. The private
key must be unencrypted PEM P-256; encrypted files are rejected without prompting.
With `--config` and `--auth-service`, ES256 mode selects an `es256_keys` ID and
checks that the private key produces tokens verifiable with that public key
before printing a token. With no explicit ID it selects the first configured
ES256 key; HMAC mode selects the first HMAC key. Tokens are signed with HMAC-SHA256 or
ES256, the two algorithms the draft defines; PS256 tokens are not supported.
This implements the ES256 signing/verification requested in
[issue #971](https://github.com/openmoq/moqx/issues/971).

Supported action names are:

| Name | Draft action |
|---|---|
| `setup` or `client_setup` | `SETUP` (1) |
| `publish_namespace` or `announce` | `PUBLISH_NAMESPACE` (2) |
| `subscribe_namespace` | `SUBSCRIBE_NAMESPACE` |
| `subscribe` | `SUBSCRIBE` |
| `request_update` or `subscribe_update` | `REQUEST_UPDATE` (5) |
| `publish` | `PUBLISH` |
| `fetch` | `FETCH` |
| `track_status` | `TRACK_STATUS` (8) |
| `subscribe_tracks` | `SUBSCRIBE_TRACKS` (9) |

The CLI also accepts the numeric draft action values `1` through `9`.
`--auth-actions` defaults to `setup,publish_namespace,publish`, which is
the common publisher case. The issuer refuses to create a token over the
relay's 3,200-byte limit. The `setup` grant is unconstrained. Namespace
actions are scoped by `--auth-namespace`, and track actions are scoped by
`--auth-namespace` plus `--auth-track` when a track is provided. Namespace
segments are slash-separated on the CLI, for example `live/event/main`.
`publish_namespace` and track actions are limited to exactly the supplied
namespace; `subscribe_namespace` and `subscribe_tracks` cover it and every
namespace under it. Without `--auth-track`, `request_update` has the same
prefix reach when requested with either subscription action. With
`--auth-track`, `request_update` is limited to the named track in the exact
namespace. A namespace update requires a grant without a track restriction.
The issuer refuses claims the relay's decoder would reject. A track restriction
without a supplied namespace is limited to the zero-field namespace.
`SUBSCRIBE_TRACKS` requires its own grant. `REQUEST_UPDATE` requires a grant
for the original request target. A
REQUEST_UPDATE that carries `TRACK_NAMESPACE_PREFIX`, even one repeating the
current prefix, is refused with `NOT_SUPPORTED` by this initial core.

A REQUEST_UPDATE that carries a fill (`FILL_PARAMETERS`) is authorized like any
other.

### Client Integration

Clients must send the binary CWT in `AUTHORIZATION_TOKEN` with token type `1`
(or the explicitly configured private type). Base64 is an application transport
representation; decode it before forming the MOQT parameter.

Use the sibling moqxr publisher for media interoperability testing. Passing a
token minted by `moqx-issuer` to `openmoq-publisher` with
`--auth-profile c4m-01 --auth-token-file <file>` (token type 1) has been
verified for HMAC tokens over MoQT draft 18 and WebTransport: the relay accepts
a correctly scoped publisher, rejects a missing or wrong-scope token, and
delivers media to a subscriber. Its legacy CAT4MOQ issuer/wrapper must not be
assumed compatible: action IDs, claim labels, namespace matching, COSE tags, and
MAC context have changed.

### Docker Usage

The container entrypoint routes an `issue-cat-token` argument to the bundled
`moqx-issuer` binary, so operators can generate tokens from the same image used
to run the relay:

```bash
docker run --rm \
  -v "$PWD/moqx-auth.yaml:/etc/moqx/config.yaml:ro" \
  moqx:tag issue-cat-token \
  --config /etc/moqx/config.yaml \
  --auth-service live \
  --auth-key-id cat-dev \
  --auth-actions setup,publish_namespace,publish \
  --auth-namespace live/event/main \
  --auth-track video
```

### Operational Notes

- Keep HMAC secrets out of source control and local shell history.
- Rotate keys by adding a new `hmac_keys` entry, issuing new tokens with that
key ID, waiting for old tokens to expire, then removing the old key.
- A token signed with an unknown key ID, wrong secret, expired grant, wrong
namespace, or wrong track is rejected.
- Auth is currently service-local. Upstream relay connections still have no
application-level credential exchange beyond TLS.
- `max_tokens_per_message` is inheritable from `service_defaults.auth`

---

## Cache

Cache settings can be specified as global defaults under
`service_defaults.cache` and overridden per service under
`services.<name>.cache`. Overrides are applied field-by-field; any field not set
at the service level inherits from `service_defaults`.

| Field | Default | Notes |
|---|---|---|
| `enabled` | — | Required (after merge). Enable or disable the cache for this service. |
| `max_tracks` | — | Required (after merge). Maximum number of tracks held in cache. |
| `max_groups_per_track` | — | Required (after merge). Must be ≥ 1. Max cached groups per track. |
| `max_cached_mb` | 16 | Total cache size limit in MB across all tracks. Must not be 0. |
| `min_eviction_kb` | 64 | Eviction batch floor in KB. When the cache exceeds `max_cached_mb`, LRU tracks are evicted until usage falls to `max_cached_mb − min_eviction_kb`. |
| `max_cache_duration_s` | 86400 (1 day) | Hard cap on how long any track can be cached. Must not be 0. Publisher-set durations are clamped to this value. Also used as the default track duration when `default_max_cache_duration_s` is absent. |
| `default_max_cache_duration_s` | absent | Default TTL for tracks that don't carry a publisher-set duration. **absent** → use `max_cache_duration_s`. **0** → do not cache unless the publisher explicitly sets a duration (opt-in caching). **N** → cache for N seconds by default. |

---

## Upstreams

An upstream connects this relay to another relay in the network. Despite the
name, the connection is fully bidirectional: publishers and subscribers can be
on either side. When a client subscribes to a track that has no local publisher,
moqx forwards the subscription upstream; when a client publishes a track, that
track becomes available to subscribers on any relay in the connected network.

moqx maintains the upstream connection at all times, reconnecting automatically
with exponential backoff up to 60 seconds on failure.

The upstream connection uses MoQT draft 18, so the upstream relay's listener must
include 18 in [`moqt_versions`](#listeners).

```yaml
services:
  live:
    match:
      - authority: {any: true}
        path:      {prefix: "/"}
    upstream:
      url: moqt://hub.example.com:4433/moq-relay
      tls:
        insecure: false      # set true only for development
        # ca_cert: /etc/moqx/ca.pem  # optional custom CA;
                                     # mutually exclusive with insecure: true
      connect_timeout_ms: 5000       # optional; default 5000
      idle_timeout_ms: 5000          # optional; default 5000
```

To peer with several relays, list them under `upstreams` instead. Each entry
takes the same fields as `upstream`, and a service cannot set both:

```yaml
    upstreams:
      - url: moqt://hub-a.example.com:4433/moq-relay
        relay_cost: 0                # optional; default 1
      - url: moqt://hub-b.example.com:4433/moq-relay
```

**`relay_cost`** is the MoQ Cluster `RELAY_COST` that this relay declares on
the link. It prices what this relay sends to that upstream: 0 makes the link
free, and the default 1 ranks routes by hop count. It is only sent when
[`cluster`](#cluster) is enabled.

**`tls.insecure: true`** skips certificate verification. It cannot be
combined with `ca_cert`.

**`ca_cert`** pins a custom CA certificate, a PEM file. The upstream's
certificate must chain to it and match the URL's host. The relay does not
start if the file cannot be loaded. Omit to use the system trust store.

### Relay Architectures

Together, a set of connected moqx relays acts as a single logical MOQT relay:
publishers and subscribers can connect to any node, and track routing is
transparent across the network.

Upstream relationships are configured per-service, not per-server. Because track
namespaces and caches cannot be shared across services, each service forms its
own independent upstream graph. Two services on the same physical server can
peer with completely different upstream servers.

Tree topologies remain the simplest deployment model. A service may also contain
a relay cycle when every relay in that cycle negotiates MoQ Cluster by declaring
the `HOP_ID` setup option. moqx assigns one random Hop ID to the running relay
context, retains the origin-to-relay path on namespace advertisements, appends
its own ID when forwarding, and drops an advertisement if its own ID is already
present. It does not advertise a path to a peer whose Hop ID is on that path.

```
          relay-a ─┐
          relay-b ──── relay-root (no upstream)
relay-c ──── relay-d ─┘
relay-e ─┘
```

Publishers and subscribers can connect to any relay. Subscriptions are forwarded
up toward the root as needed, and data flows back down to wherever subscribers
are.

MoQ Cluster negotiation is automatic between supporting moqx peers. The optional
[`cluster`](#cluster) block can disable it or set the Hop ID. An advertisement
from a non-negotiated session gets the anonymous path `[0]`. When it next
crosses a negotiated relay link, the outgoing path is `[0, local-relay]`. A
non-negotiated subscriber receives NAMESPACE without HOP_PATH or ROUTE_COST.

Loop prevention is only end-to-end across links that negotiated MoQ Cluster.
Keep any graph segment containing a relay without MoQ Cluster acyclic, because
that relay cannot preserve the path needed to recognize a returning
advertisement.

### Cluster or fabric

Define either a [`cluster`](#cluster) block or a [`fabric`](moq-fabric.md)
block, not both. The block you define is the interconnect the process uses;
with neither, MoQ Cluster is on. A config that sets both is rejected at load,
even with `cluster.enabled: false`. A config that sets `fabric` and gives any
service an upstream is also rejected.

With `fabric`, the process starts a
[moq-fabric](https://github.com/Quicr/moq-fabric) node. Its fields are in
[moq-fabric.md](moq-fabric.md).

### Cluster

```yaml
cluster:
  enabled: true   # optional; default true
  hop_id: 1001    # optional; random if absent, 0 is anonymous
```

With `enabled: false`, listeners and upstream connections do not declare
`HOP_ID`, so no link negotiates MoQ Cluster. This lets the relay peer with a
relay or relay network that does not support MoQ Cluster, or that implements an
incompatible version of it. A negotiated link closes the session on a malformed
`HOP_PATH`, so an incompatible peer otherwise cannot stay connected.

Disabling MoQ Cluster leaves loop prevention to the operator:

- Neither this relay nor its peers can detect an advertisement that returns
  through it. Keep the part of the graph that contains this relay a tree. Relays
  peer in both directions, so two paths between any pair of relays form a
  cycle.
- Peers see this relay's advertisements as anonymous, without its path or
  ROUTE_COST, so they cannot rank routes through it.

The Hop ID applies to every service, and each relay needs its own. Two relays
with the same `hop_id` drop each other's advertisements as loops, so they cannot
peer. A relay with Hop ID 0 withholds its identity and cannot detect loops
through itself. See [moq-cluster.md](moq-cluster.md).

### Limitations

- **Routes are chosen once.** When several upstreams advertise the same
namespace over MoQ Cluster, a new subscription takes the best route: one
without an anonymous hop, then the lowest cost, then the shortest path. An
existing subscription stays on its route, and failover and load balancing
across upstreams are not currently supported. A link that did not negotiate MoQ
Cluster still replaces any earlier such advertisement of the namespace.
- **Cycles need MoQ Cluster on every relay.** Negotiated moqx peers detect
returning namespace advertisements, but a relay without MoQ Cluster cannot carry
the hop path through the graph.
- **No upstream authentication.** Upstreams are connected without any
application-level credential exchange beyond TLS.
- **Upstreams are chosen by namespace, not per track.** A track routes to the
upstream session that advertised its namespace. The configuration does not
route individual tracks.

---

## Logging

### `logging.mlog`

Enables MoQ-level (mlog) structured logging of control messages and protocol
events, one file per session.

```yaml
logging:
  mlog:
    dir: "/var/log/moqx/mlog"   # required to enable; empty string disables
    sample_rate: 0.01            # log 1% of sessions (default: 0.0 = none)
```

| Field | Type | Default | Description |
|---|---|---|---|
| `dir` | `string` | — (disabled) | Output directory. Each session writes to `<dir>/<dcid>.mlog`. If empty, mlog is disabled. |
| `sample_rate` | `float` | `0.0` | Fraction of sessions to log, in `[0.0, 1.0]`. `0.0` logs none; `1.0` logs all sessions; `0.01` logs ~1%. |


#### Lifecycle

| Field | Lifecycle |
|---|---|
| `dir`, `sample_rate` | Static — requires restart |

### `logging.access_log`

Writes an operator-facing access log: one line per session event and per request, written
when the outcome is known. Each entry under `logging.access_log.sinks` is an output with its own templates.
Each service's `access_log` block chooses which of its records go to which sinks.

```yaml
logging:
  access_log:
    vars: { region: us-east-1, pop: iad3, tier: edge }  # printed by $region, $pop, $tier
    queue_limit: 65536              # records queued for the writer; overflow drops them
    sinks:
      - name: control
        file: /var/log/moqx/control.log  # "-" writes to stdout
        batch: { records: 256, flush_ms: 1000 }
        format:
          request: "$schema $time $event pop=$pop $session $dir $req $ftn $status $latency_ms"
          event:
            FETCH: "$schema $time $event pop=$pop $session $req $ftn $status $end_reason $fetch_ms"
      - name: data
        file: /var/log/moqx/data.log
        batch: { records: 1024, flush_ms: 5000 }
      - name: errors
        file: /var/log/moqx/access-errors.log
      - name: acme
        file: /var/log/moqx/acme.log
      - name: otel
        otlp:
          endpoint: http://otel-collector:4318/v1/logs
          timeout_ms: 5000
          fields: [session, peer, req, ftn, status, latency_ms, bytes]
          headers: { authorization: "Bearer <token>" }

service_defaults:
  access_log:
    sample: { session: 0.05, periodic: 0.1 }
    periodic_interval_ms: 5000
    sinks:
      - { name: control, events: [session, request] }
      - { name: data, events: [periodic] }
      - { name: errors, errors_only: true }
      - { name: otel }

services:
  acme:
    # match, cache, ...
    access_log:
      sample: { session: 1.0 }        # overrides service_defaults key by key
      sinks:                          # replaces the service_defaults list
        - { name: control, events: [session, request] }
        - { name: errors, errors_only: true }
        - { name: acme, events: [SETUP, SESSION_END, SUBSCRIBE], peer_classes: [participant] }
        - { name: otel }
```

#### Sinks

| Field | Type | Default | Description |
|---|---|---|---|
| `vars` | `{string: string}` | none | Template variables that every sink can print, for fleet identity such as region or pop. `$name` prints the value as written. A name uses `a-z`, `0-9` and `_`, and must not be a built-in variable. A value must not contain spaces or control bytes. |
| `queue_limit` | `uint32` | `65536` | Records waiting for the writer. A record that arrives when the queue is full is dropped and counted, and each sink later writes a `LOG_DROPPED` line. |
| `sinks[].name` | `string` | required | Unique sink name. |
| `sinks[].file` | `string` | one output required | Write lines to a file opened in append mode, or `-` for stdout. |
| `sinks[].otlp.endpoint` | `string` | one output required | Export records to an OpenTelemetry collector, as OTLP/HTTP JSON POSTs to this `http://` or `https://` logs endpoint. See [OTLP sinks](#otlp-sinks). |
| `sinks[].otlp.timeout_ms` | `uint32` | `5000` | Time limit for one POST, including the connection. A POST that runs out of time is retried. |
| `sinks[].otlp.fields` | `[string]` | most variables | The variables to send as attributes. By default, every variable that applies to the record's class, except three kinds. `path_raw` is left out because its query can include a token, and `session_uid` because it links the session across systems (see [Session ID](#session-id)). `time`, `msec`, `event`, `schema`, `relay_id`, `boot_id`, `host` and `moqx_version` are left out because the record and resource fields under [OTLP sinks](#otlp-sinks) hold their values. |
| `sinks[].otlp.headers` | `{string: string}` | none | HTTP headers sent with every POST, such as `authorization` for a hosted collector. A name is an HTTP token, and a value must not contain CR, LF or other control bytes. The relay sets `Content-Type`, `Content-Length`, `Host`, `Connection` and `Transfer-Encoding` itself, and refuses the connection headers that HTTP/2 does not send, such as `Keep-Alive` and `Upgrade`. [`GET /config`](#admin-server) shows the names with the values replaced by `<redacted>`, and the relay never logs the values. |
| `sinks[].otlp.ca_cert` | `string` | system trust store | A PEM file of CA certificates, as for [`upstreams[].tls.ca_cert`](#upstreams). The collector's certificate is checked against these instead of the system trust store. Requires an `https://` endpoint, and the file must load when the config is loaded. |
| `sinks[].batch.records`, `sinks[].batch.flush_ms` | `uint32` | `256`, `1000` | A sink writes when it has this many records, or when its oldest record has waited this long. |
| `sinks[].format.{session,request,periodic,admin}` | `string` | built in | Template for each record class. Variables are `$name` or `${name}`. Every template must include `$event`, and all of a sink's templates must be identical up to and including `$event`, so `$event` is in the same column on every line. Variables that apply to only some classes must come after it. |
| `sinks[].format.event.<EVENT>` | `string` | — | Template for one event, replacing its class template. |

While a sink writes or waits to retry, records that arrive wait behind the write, up to
64 MB per sink. Past that, the sink drops the oldest waiting records, and its next
`LOG_DROPPED` line counts them.

In a rendered line, `-` means the field does not apply to the record or is not known, and
`0` is a real zero. Names use the `safeName()` form (`ns1-ns2--track`), and free text
escapes space, `"`, `\` and non-printable bytes as `\xHH`.

#### Rotation

The relay does not rotate the access log. Every `file` sink reopens its path when the relay
receives `SIGUSR1` or a `POST /reopen_logs` on the [admin server](#admin-server). The
reopen creates a new file when logrotate has moved the old one away. Stdout and OTLP sinks
do not change. A logrotate config:

```
/var/log/moqx/*.log {
    daily
    rotate 7
    compress
    delaycompress
    postrotate
        kill -USR1 $(pidof moqx)
    endscript
}
```

`delaycompress` keeps the newest rotated file uncompressed. The relay can write one more
batch to that file before the reopen.

#### OTLP sinks

An `otlp` sink sends each record as an OpenTelemetry log record. A sink with `otlp` does
not take a `format`.

- `eventName` is the event, such as `SUBSCRIBE`, and `timeUnixNano` is the record's time.
- Every record of one request has the same `spanId`. A request and the requests that name it
  in `parent_session` and `parent_req` have the same `traceId`. The IDs are hashes of the
  boot ID, `session` and `req`, so they do not match across relays.
- `severityText` is `INFO` for an `ok` status or a record without a status, `WARN` for
  `rejected` and `LOG_DROPPED`, and `ERROR` for `error` and `aborted`.
- Each variable in `fields` that applies to the record is an attribute with the variable's
  name. Counts are `intValue`, flags are `boolValue`, and the rest are `stringValue`. Free
  text keeps valid UTF-8, and a byte that is not part of a UTF-8 sequence prints as `\xHH`.
- The resource carries `service.name` (`moqx`), `service.instance.id` (the relay ID),
  `service.version`, `host.name`, `moqx.boot_id`, `moqx.schema` and the `vars`.

An `https://` endpoint's certificate must be valid for the host or IP address in the URL and
chain to the system trust store, or to `ca_cert` when it is set. Every POST carries the
`headers`.

Each POST carries at most `batch.records` records. A `429`, `502`, `503` or `504` response,
a timeout or a connection error retries the batch, after a `Retry-After` delay in seconds
when the collector sends one. Any other error response drops the batch. When a connection
to the collector fails to open, the next POST looks up the collector's name again. Records
that a `partialSuccess` response rejects count as dropped. Dropped records show up in the next
`LOG_DROPPED` record and in `moqx_access_log_dropped_total`.

#### Request links

A request that the relay sends while it handles a peer's request names that request in
`parent_session` and `parent_req`: an upstream `SUBSCRIBE`, each `FETCH` that fills a
subscription or a cached `FETCH`, and each `PUBLISH` forwarded to a namespace subscriber. A
`SUBSCRIBE` that joins an existing subscription does not cause an upstream `SUBSCRIBE`, so
only its own fill names it.

When the `rx` request's session is not logged to any sink, the parent session ID and request ID
are empty. If sampling omits the parent's line, the `tx` request has a parent session ID and
request ID that do not match any line in the log.

| Variable | Classes | Meaning |
|---|---|---|
| `parent_session`, `parent_req` | request, periodic | On a `tx` request, the `session` and `req` of the `rx` request that caused it. |

#### Session ID

Every record of a session can carry `session_uid`, the relay's ID for the session. A session
that a client opened on draft 18 or later gets the same ID in the relay's SETUP, as
[`SESSION_UID`](#session-id-in-setup), so the client can report it. Draft 16 sessions and the
sessions that the relay opened upstream have an ID too, which the relay does not send.

| Variable | Classes | Meaning |
|---|---|---|
| `session_uid` | all | 16 lowercase hex digits. |

The ID links the session across systems, so no built-in template prints it, and an `otlp` sink
sends it only when `fields` lists it. Add it to a template or to `fields` where that link is
wanted.

#### Data and transport variables

A request's end line, `FETCH` and `SUB_STATS` carry the request's data counts, and
`SUB_STATS` adds the change over its interval. `SESSION_END` and `SUB_STATS` carry the
session's QUIC transport stats.

| Variable | Classes | Meaning |
|---|---|---|
| `objects`, `bytes` | request, periodic | Data objects and their payload bytes, sent or received. Status objects do not count. |
| `groups`, `subgroups`, `open_subgroups` | request, periodic | Groups and subgroups of the request's data, and the subgroup streams open now. |
| `datagrams` | request, periodic | Data datagrams. A status datagram counts in `status_objects`. |
| `status_objects` | request, periodic | Status objects, such as end of group. |
| `resets`, `last_reset_code` | request, periodic | Subgroup and fetch streams that either side reset, and the last reset code. |
| `ttfo_ms` | request, periodic | Time to the first object: from the reply for a subscription, and from the request for a `FETCH`. |
| `age_ms` | request, periodic | Time since the reply. |
| `namespace_msgs`, `namespace_done_msgs`, `publish_blocked_msgs` | request | `NAMESPACE`, `NAMESPACE_DONE` and `PUBLISH_BLOCKED` messages within a `SUBSCRIBE_NAMESPACE` or `SUBSCRIBE_TRACKS`, on its end line. They count every message, including those of sinks that do not write the message lines. |
| `bytes_queued`, `payload_bytes_queued` | request, periodic | Stream bytes queued to send, headers included, and the payload within them. Send only. |
| `bytes_written`, `bytes_acked` | request, periodic | Stream bytes written to QUIC, and the bytes the peer acked. Send only. |
| `bytes_dropped` | request, periodic | Queued bytes discarded by a reset or a write error before they were written. Send only. |
| `bytes_cancelled` | request, periodic | Written bytes cancelled by a reset before the peer acked them. Send only. |
| `objects_written` | request, periodic | Data objects written, datagrams included. Send only. |
| `objects_acked`, `ack_us_avg`, `ack_us_max` | request, periodic | Acked data objects, and the average and maximum time from queueing an object to its ack. They count only when the track has a delivery callback or a delivery timeout, or the session has an object-ack stats callback. Datagrams are not acked. Send only. |
| `interval_start`, `interval_ms` | periodic | Start time and length of the `SUB_STATS` interval. The first interval starts at the reply, so it is shorter. |
| `d_objects`, `d_bytes`, `d_groups`, `d_subgroups`, `d_datagrams`, `d_status_objects`, `d_resets` | periodic | Change in the matching count over the interval. |
| `d_bytes_queued`, `d_payload_bytes_queued`, `d_bytes_written`, `d_bytes_acked`, `d_objects_written`, `d_objects_acked` | periodic | Change in the matching count over the interval. Send only. |
| `d_ack_us_avg` | periodic | Average time from queueing to ack for the objects acked in the interval. Send only. |
| `srtt_us`, `min_rtt_us`, `cwnd`, `inflight` | session, periodic | Smoothed and minimum RTT, congestion window and bytes in flight, when the line is written. |
| `pkts_sent`, `pkts_lost`, `bytes_retx` | session, periodic | Packets sent and declared lost, and bytes retransmitted, over the session so far. |
| `tid` | all | OS thread ID of the IO thread that runs the session, as in `/proc/<pid>/task/<tid>`, to match sessions with per-thread CPU use. No built-in template prints it. |

Send-only variables apply to data that the relay sends, such as the objects of a
subscription that a peer made to the relay. They print `-` on data that the relay
receives. The transport variables print `-` until the connection has an RTT sample.

#### Choosing records per service

`service_defaults.access_log` applies to every service, and to sessions that do not match a
service. A service's own `access_log` overrides `sample` and `periodic_interval_ms` key by key,
and its `sinks` list replaces the default list. Without a `sinks` list anywhere, every sink
takes every class of events. An empty `sinks` list turns off the access log for the service.

| Field | Type | Default | Description |
|---|---|---|---|
| `access_log.sample.session` | `double` | `1.0` | Fraction of sessions whose non-error records are written. The choice is a hash of the session ID, so a session sampled at one rate is also sampled at every higher rate. Errors bypass sampling, except on sinks that set `unsampled_errors: false`. |
| `access_log.sample.periodic` | `double` | `1.0` | Fraction of a sampled session's subscriptions with `SUB_STATS` records. The choice is a hash of the session and request IDs. |
| `access_log.periodic_interval_ms` | `uint32` | `5000` | Interval between a subscription's `SUB_STATS` records. Intervals end on wall-clock multiples of the interval. |
| `access_log.sinks[].name` | `string` | required | A sink from `logging.access_log.sinks`, listed at most once. |
| `access_log.sinks[].events` | `[string]` | every session class | Classes (`session`, `request`, `periodic`) and event names (`SETUP`, `SUBSCRIBE`, `FETCH`, ...). `NAMESPACE`, `NAMESPACE_DONE` and `PUBLISH_BLOCKED` are written only to sinks that list them by name or by `messages`. |
| `access_log.sinks[].peer_classes` | `[string]` | all | Only sessions of these peer classes. A session is `relay-peer` when the relay opened it upstream, or when its CLIENT_SETUP carries a MoQ Cluster HOP_ID and [`cluster`](#cluster) is enabled. Every other session is `participant`. |
| `access_log.sinks[].errors_only` | `bool` | `false` | Write only error records. |
| `access_log.sinks[].unsampled_errors` | `bool` | `true` | Write error records from sessions that `sample.session` did not sample. With `false`, the sink does not write any record for those sessions. The relay does not install the access log filters on an unsampled session whose sinks all set `false`. |

#### Admin requests

`admin.access_log.sinks` writes one `ADMIN` line per [admin server](#admin-server) request
to the listed sinks. A service cannot select the `admin` class. Admin requests are not
sampled. A request that failed, or got a 4xx or 5xx status, is an error record. The relay's own
log also gets one line per admin request.

```yaml
admin:
  # address, port, ...
  access_log:
    sinks:
      - { name: control }
      - { name: errors, errors_only: true }
```

The default `admin` line is `$schema $time $event $peer $method $path $http_status $status
$latency_ms $bytes_in $bytes_out $error_class`, with the sink's prefix up to `$event`.

| Variable | Classes | Meaning |
|---|---|---|
| `method`, `path` | admin | The HTTP method, and the path without its query. |
| `http_status` | admin | The response status. proxygen answers a request that it could not read with 400, and one that timed out with 408. |
| `status`, `latency_ms` | session, request, admin | On an `ADMIN` line, `ok` or `error`, and the time from the request headers to the end of the request. |
| `bytes_in`, `bytes_out` | admin | Request and response body bytes. |
| `error_class` | session, request, admin | On an `ADMIN` line, the proxygen error that ended the request, such as `Read` or `Timeout`. |

| Field | Type | Default | Description |
|---|---|---|---|
| `admin.access_log.sinks[].name` | `string` | required | A sink from `logging.access_log.sinks`, listed at most once. |
| `admin.access_log.sinks[].errors_only` | `bool` | `false` | Write only error records. |

#### Lifecycle

| Field | Lifecycle |
|---|---|
| `logging.access_log`, `access_log`, `admin.access_log` | Static — requires restart |

---

## Analytics

The session-level track `.session/analytics` carries analytics reports in both directions. The
relay can serve its own reports about a session to that session's client, and it can collect the
reports that clients send and export them itself to an OpenTelemetry collector. Everything here
is off unless configured.

```yaml
analytics:
  serve: true
  report_interval_ms: 2000
  collect: publish
  session_uid: false
  otlp:
    endpoint: http://otel-collector:4318/v1/logs
    headers: { authorization: "Bearer <token>" }
```

| Field | Type | Default | Description |
|---|---|---|---|
| `analytics.serve` | `bool` | `false` | Serve the relay's reports about each session to a client that subscribes to `.session/analytics`. See [Reports to clients](#reports-to-clients). |
| `analytics.report_interval_ms` | `uint` | `2000` | Time between two reports to a client. At least 1000. |
| `analytics.collect` | `string` | `off` | How the relay collects clients' reports: `publish`, `subscribe` or `publish-then-subscribe`. See [Collecting clients' reports](#collecting-clients-reports). Needs `analytics.otlp`; the publish modes also need `analytics.serve`. |
| `analytics.client_sets` | `[string]` | every client set | The sets the relay asks clients to report in the publish modes: any of `session`, `requests`, `transport`, `outbound-track`, `inbound-track`, `subscription`, `media-source`, `inbound-media`, `playback`, `environment`. |
| `analytics.session_uid` | `bool` | `false` | Send each report's [`session_uid`](#session-id) as an attribute. Whoever has it can report in the session's name, so turn it on only for a private collector. |
| `analytics.otlp.endpoint` | `string` | required | An OTLP/HTTP logs endpoint, `http://` or `https://`. |
| `analytics.otlp.timeout_ms` | `uint` | `5000` | Time limit for one POST, including the connection. |
| `analytics.otlp.headers` | `map` | none | HTTP headers sent with every POST. `/config` prints their values as `<redacted>`. |
| `analytics.otlp.ca_cert` | `string` | system trust store | A PEM CA bundle that verifies an `https://` endpoint. |

A change to `analytics` requires a restart.

### Session-level tracks

Tracks in a namespace whose first element is `.session` belong to one session. The relay does not
route, cache or list them, whether or not `analytics` is configured:

- A client's SUBSCRIBE, FETCH or TRACK_STATUS for one is answered with `DOES_NOT_EXIST`. The one
  exception is a SUBSCRIBE to `.session/analytics` when the relay [serves it](#reports-to-clients).
- A client's SUBSCRIBE_NAMESPACE or SUBSCRIBE_TRACKS for a prefix in such a namespace is answered
  with `DOES_NOT_EXIST`.
- A client's PUBLISH or PUBLISH_NAMESPACE of one is refused with `UNINTERESTED`.

This applies to client sessions. Upstream and moq-fabric links are not filtered.

The session goes on after either.

### Reports to clients

With `serve: true`, a client on draft 18 or later can subscribe to `.session/analytics`, and gets
one report about its own session per `report_interval_ms`. With authorization on, the client's
token must permit the SUBSCRIBE, as for any track. On draft 16 the track does not exist.

A report is a JSON object:

```json
{"version":"draft-00","reporter":{"id":"edge-1.3f9a2b7c","relay":true},
 "generatedAt":1797800000000,"sequence":4,
 "sets":[{"type":"session","id":"session:812","timestamp":1797800000000,
          "state":"established","sessionUid":"0123456789abcdef"}],
 "reportRequest":{"reportInterval":2000}}
```

| Member | Value |
|---|---|
| `reporter.id` | [`relay_id`](#top-level-structure), with every character other than letters, digits, `.`, `_` and `-` as `_`, then `.` and 8 hex digits that are random at each start. |
| `generatedAt`, `timestamp` | Milliseconds since the epoch. |
| `sequence` | Counts the reports of one subscription from 0. |
| `sets[].id` | `session:N`, where N is the access log's `session`. |
| `state` | `established`, or `draining` in the last report before the relay's GOAWAY. |
| `sessionUid` | The session's [`session_uid`](#session-id). |
| `reportRequest` | Present while the relay [collects](#collecting-clients-reports) this client's reports: the interval it asks the client to report at and, in the publish modes, the sets (`metricSets`). `{}` in the last report before GOAWAY. |

How the reports are delivered:

- The reports of a subscription are the objects of one group on one stream, with Object IDs
  counting up from 0. The Group ID is the `generatedAt` of the group's first report.
- A subscription that is paused (Forward State 0) gets no reports. Its group ends, and the first
  report after it resumes starts a new group on a new stream. A failed write also starts a new
  group. Nothing is sent again.
- The first report follows the SUBSCRIBE at once, and the second comes within one interval, so
  that sessions that subscribed together do not report together.
- Reports have publisher priority 255, the lowest. While a report is still waiting to be written
  to the stream, the next one is skipped.
- A session has one subscription to the track at a time; a second gets `DUPLICATE_SUBSCRIPTION`.
- When the relay sends GOAWAY, it sends a last report with `state` `draining` and ends the track
  with PUBLISH_DONE (`GOING_AWAY`), so the subscription does not hold the session open.

### Collecting clients' reports

The relay collects from client sessions of draft 18 or later. It does not ask relay peers or
upstreams, and it does not ask draft 16 sessions. A session's reports come by the client's
PUBLISH or by the relay's SUBSCRIBE, never both.

| `collect` | How |
|---|---|
| `publish` | The relay's [reports to the client](#reports-to-clients) carry a `reportRequest` with the sets of `client_sets` and the interval. A client that follows it PUBLISHes `.session/analytics`, and the relay accepts that PUBLISH. |
| `subscribe` | The relay sends the client a SUBSCRIBE for `.session/analytics` once SETUP completes. A client's PUBLISH of the track is refused. |
| `publish-then-subscribe` | As `publish`. To a client that has not PUBLISHed two intervals after SETUP, the relay sends a SUBSCRIBE. A PUBLISH that comes later takes over, and the relay ends its SUBSCRIBE. |

The interval the relay asks for is `report_interval_ms`.

- A session has one PUBLISH of the track at a time; a second gets `DUPLICATE_SUBSCRIPTION`. After
  the client ends its PUBLISH, it may PUBLISH again.
- A client that refuses the relay's SUBSCRIBE, or ends it, is not asked again on that session.
- On a PUBLISH, the relay takes up to 4 reports back to back, then one per half the interval it
  asked for. The rest are dropped and counted.
- An object over 256 KiB is dropped and counted; the first one on a session is logged. So is an
  object that would take the session's unfinished objects, over all its streams, past 1 MiB.
- Of a report, the relay reads only its `reportRequest`, the client's own request to the relay.
  It does not change the report.

The client's `reportRequest`:

- A `reportInterval` longer than `report_interval_ms` slows the relay's reports to that client. A
  shorter one is ignored.
- `{}` withdraws the request. A report without `reportRequest` keeps the one in effect, and a
  value that is not a JSON map is ignored.
- A report that the rate cap drops still has its request applied. One that the size cap drops
  does not.

When the relay sends GOAWAY:

- Its last report carries `reportRequest: {}`, which asks the client to stop reporting.
- It ends its own SUBSCRIBE at once.
- It gives the client one interval, at most 2 seconds, to end its PUBLISH, then ends that PUBLISH
  itself, so the collection does not hold the draining session open.

### Exported records

Each report object is one OTLP log record. The records carry the same resource attributes as the
access log's [OTLP sinks](#otlp-sinks), so a collector finds the relay in `service.instance.id`.

| Record field | Value |
|---|---|
| Scope | `moq.analytics` |
| Event name | `moq.metric_report` |
| Time | When the report arrived. |
| Body | The report as received. A byte that is not valid UTF-8 is written as `\xHH`. |
| `report.relay` | `false` |
| `relay.session.id` | The relay's number for the session, the access log's `session`. |
| `session_uid` | With `analytics.session_uid`, 16 lowercase hex digits. |

The export runs on the relay's main thread, not on the threads that carry media. While the
collector is slow or down, the relay holds up to 16,384 records or 32 MiB, then drops the oldest.

- Records go in batches of up to 256, one second after the first is queued.
- A batch is sent again after a timeout, a connection error or a 429, 502, 503 or 504, for up to
  5 minutes. Any other error drops it.
- Lost records are counted in a `LOG_DROPPED` record with a `dropped` attribute, and in a warning
  in the relay's log, at most once a minute.
- On exit the relay sends what it holds for up to 2 seconds. Nothing is kept on disk.

---

## Admin Server

The admin server exposes an HTTP management API. It is optional; omit the
`admin` section to disable it.

```yaml
admin:
  address: "::1"
  port: 8080
  plaintext: true      # OR tls (mutually exclusive)
  # tls:
  #   cert_file: /etc/moqx/admin-cert.pem
  #   key_file:  /etc/moqx/admin-key.pem
  #   alpn: [h2, "http/1.1"]
  # track_metrics_enabled: true                 # per-track counting and /metrics/track
  # track_metrics_endpoint_default_limit: 10    # default tracks per /metrics/track scrape
  # track_metrics_endpoint_max_limit: 1000      # ceiling on the ?limit= parameter
```

Either `plaintext: true` or a `tls` block must be set, but not both.

`track_metrics_enabled` defaults to `false`, which leaves the counting filters
out of the data path entirely — nothing is installed, so there is no per-object
cost — and `/metrics/track` answers `503` rather than an empty scrape that would
read as "no live tracks".

`track_metrics_endpoint_default_limit` and `track_metrics_endpoint_max_limit`
bound `/metrics/track`; the default must not exceed the max. The limit is a
guard rail, not a selection rule: a query matching more tracks than the limit is
rejected rather than truncated, because an arbitrary subset would give
Prometheus a series set that reshuffles between scrapes.  See [docs/metrics.md] (metrics.md).

### Endpoints

| Method | Path | Description |
|---|---|---|
| `GET` | `/info` | Returns `{"service":"moqx","version":"...","start_time":<epoch seconds>,"uptime_seconds":<n>}`. |
| `GET` | `/metrics` | Prometheus-format metrics. See [docs/metrics.md](metrics.md) (pending PR #137). |
| `GET` | `/metrics/track` | Per-track Prometheus metrics for live tracks. See [docs/metrics.md](metrics.md). |
| `POST` | `/reopen_logs` | Reopens the access log's `file` sinks, as `SIGUSR1` does. See [Rotation](#rotation). Returns `{}`. |
| `POST` | `/drain` | Moves clients off one service or all of them. See [Draining](#draining). |
| `GET` | `/drain` | Drain status of every service. See [Drain endpoint](#drain-endpoint). |
| `GET` | `/state` | Relay state: active subscriptions, namespace tree, cache stats, and peering status. The top-level `peering` object identifies the selected method. For `cluster`, service state includes downstream peers and upstream links. For `fabric`, `peering` includes the node, peer sessions and per-service scopes also returned by `/fabric`. Always `Transfer-Encoding: chunked`, streamed as the walk produces it. Per-subscription counters are ingress-side (`total_groups_received`, `total_objects_received`, `largest`), counted on the relay executor; for subscriber counts use `moqx_track_subscribers` from `/metrics/track`. `active` marks a track listed in [`active_tracks`](#active-tracks). |
| `GET` | `/config` | The running config as JSON, after resolution: defaults are filled in, so each listener's `moqt_versions` lists the drafts it offers. It differs from the file when a reload ignored a change; see [Reloading](#reloading). |
| `POST` | `/config/reload` | Re-reads the `--config` file, reloads listener certificates and adds new services; see [Reloading](#reloading). `200` with `{"generation","applied","ignored","errors","warnings"}` whenever the file loaded, including when changes were ignored, a new service failed to start or a certificate was rejected (check `errors`, `ignored` and `certificates`). The `200` body also has `certificates` when a listener started with TLS; see [Certificate reload](#certificate-reload). `400` with the same body, without `certificates`, when the file did not load. `409` while another reload runs. `503` once shutdown has begun. Takes no body. |
| `GET` | `/fabric` | The peering method this process started. `cluster` returns `enabled` and, when MoQ Cluster is on, `hop_id`. `fabric` returns the local node, each peer session, and each service with its `scope_id` (`null` when it does not peer). |
| `POST` | `/fabric/add-peer` | fabric only. Dial a peer, or remember the address when that peer is already accepted. |
| `POST` | `/fabric/remove-peer` | fabric only. Disconnect a peer and drop its forwarding state. |
| `POST` | `/fabric/restart-peer` | fabric only. Drop the connection and its forwarding state. A dialed peer is connected again. |
| `POST` | `/fabric/set-peer-metric` | fabric only. Set the metric advertised on one session when it is greater than the node metric. |

Request bodies, status codes, and curl examples for the moq-fabric routes are in [moq-fabric.md](moq-fabric.md#admin-api). A `/fabric` POST while the method is `cluster` answers `409`.

The admin endpoints are unauthenticated. `POST /config/reload` makes the relay act on whatever file
is at the configured path, and `POST /drain` can take a service down and send its clients to any
address. Bind the admin listener to loopback or a management network only.

---

## Draining

A drain moves clients off the relay before it stops, or off one of its services. Draining one
service does not affect the others, even on the same listener. A drained service stays drained until
the relay restarts.

| Trigger | Drains | Afterwards |
|---|---|---|
| `SIGTERM` or `SIGINT` | Every service | The relay exits once every service has drained. A second signal stops it at once. |
| [`POST /drain`](#drain-endpoint) | One service, or all of them | The relay keeps running, so a controller can watch the drain finish before it sends `SIGTERM`. |

```yaml
drain:
  timeout_ms: 5000
```

| Field | Default | Description |
|---|---|---|
| `drain.timeout_ms` | `5000` | How long open sessions may stay, at most `86400000` (1 day). `0` makes a signal stop the relay at once, without GOAWAY, and makes `timeout_ms` required in `POST /drain`. |

The field is static: a change requires a restart. A signal drains without a destination; only
[`POST /drain`](#drain-endpoint) can name one. A service that is already draining to a destination
when the signal arrives keeps sending new clients there until the relay stops.

### What clients see

| | With a destination | Without a destination |
|---|---|---|
| Session open when the drain starts | GOAWAY with the new URI | GOAWAY without a URI, so the client reconnects to the URI it used |
| New session | SETUP completes, then GOAWAY with the new URI. No request is served. | Closed with `NO_ERROR` at SETUP. No GOAWAY. |

- **Open sessions:** accepted subscriptions, publications and fetches continue. The session closes
  when the last one ends. A session that has none, for example a publisher that has only announced a
  namespace, closes as soon as the GOAWAY is delivered.
- **New requests on an open session** get `GOING_AWAY`, or `INTERNAL_ERROR` on draft 16, which has
  no such code.
- **Deadline:** a session that is still open after `timeout_ms` is closed with `GOAWAY_TIMEOUT`,
  including one that is only waiting for the client to acknowledge the GOAWAY. On draft 18 and
  later the GOAWAY carries a timeout: the time left on the drain for a session that was open, or
  2 s for a new session that is redirected.
- **`picoquic` listeners:** the relay cannot tell when a client has received data on this stack, so a
  session without open requests usually closes before its GOAWAY arrives. New clients are then
  refused rather than redirected. Open subscribers do get the GOAWAY.
- **Relay links:** a moqx relay that dialed this one gets the GOAWAY too, but only logs it. It
  redials the same URI after the session closes. The links that this relay dialed stay up while its
  clients drain.

### Drain endpoint

```sh
curl -X POST http://localhost:8080/drain -d '{"service": "live", "timeout_ms": 30000, "destination": "moqt://relay-b.example.com:4433"}'
curl -X POST http://localhost:8080/drain
curl http://localhost:8080/drain
```

| Field | Description |
|---|---|
| `service` | The service to drain. Without it every service drains, and a [reload](#reloading) cannot add services after that. |
| `timeout_ms` | Overrides `drain.timeout_ms`, from 1 to `86400000`. |
| `destination` | Where to send clients: a `moqt://` URI without userinfo or a fragment, sent as it is. Clients add their own credentials. Without it, open sessions get a GOAWAY without a URI and new sessions are refused. |

`POST` returns the status of the services it selected, once they accept no new sessions. `GET`
returns the status of every service:

```json
{"services": {"chat": {"state": "accepting"}, "live": {"state": "draining", "sessions": 12, "remaining_ms": 18400, "forced": 0}}}
```

| Field | Description |
|---|---|
| `state` | `accepting`, `draining`, or `drained` once `sessions` reaches 0. |
| `sessions` | How many of the sessions that were open when the drain started are still open. |
| `remaining_ms` | Time until the deadline. |
| `forced` | Sessions closed by the deadline. |

Repeating a request changes nothing and returns the current status. After `SIGTERM` during a drain,
draining ends within `drain.timeout_ms` plus 1 s of the signal, even if the earlier drain has a later
deadline. [Teardown](#stop-timeout) follows and closes any session still open. An invalid body gets
`400`, and an unknown service `404`.

### Stop timeout

After the drain, teardown can take up to 10 s before the relay forces its exit. Set the stop timeout
of the process supervisor (for example `docker stop -t`) to at least `drain.timeout_ms` plus 11 s.

---

## Reloading

Send `SIGHUP` to re-read the file given by `--config`. The relay reloads certificates on
supported listeners and adds every service the file contains that is not already running.
New sessions can use these changes at once. Existing sessions and services continue, and the
process keeps its PID.

Everything else a reload finds is reported and ignored, never applied: a changed or removed
service, a changed or added listener apart from its certificate, and every global setting. A new
service is ignored too if its route rules collide with a running service on a shared listener, as a
renamed service's do, or if it names an access log sink that is not running, or if its access log
settings differ from the running `service_defaults`. Each ignored change is logged as a warning
naming its path and the reason. The running value, for example `threads`, stays in
effect until the relay restarts. The file is compared with what is *running*, not with the
previous file, so an ignored change is reported again on every reload until a restart. A new
service that fails to start, for example
because its upstream CA file cannot be read, is skipped and logged as an error; the other new
services still apply, and the skipped one is tried again on the next reload. A `SIGHUP` that
arrives during a reload is dropped and logged as an error, not queued; send it again once the
reload has finished.

A file that does not load (a syntax or validation error, or a warning under `--strict_config`)
changes nothing, and the error is logged. `GET /config` shows the running config, which differs
from the file whenever something was ignored.

To change a running relay, write the complete new file beside the active one, check it with
`moqx validate-config --config <replacement-file>`, rename it over the configured path, and send
the signal. Do not edit the active file in place. Removing a service, or any other change in the
list above, needs a restart.

`--config` must stay on a local filesystem. The relay reads and resolves the file on its main
event loop, so a slow read or resolution blocks signal handling, including shutdown signals.
`moqx validate-config` does not avoid this cost, because the relay reads the file again when it
handles the signal.

`POST /config/reload` on the admin server does the same and returns the result as JSON; see
[Endpoints](#endpoints). It answers `409` while a reload is already running instead of queueing
another.

### Certificate reload

A reload re-reads the certificate and key of each secure `mvfst` and `proxygen_qmux` listener:
its PEM files, even at unchanged paths, or its PKCS#12 bundle. Write complete, matching files
before triggering it. New handshakes get the new certificate and established sessions continue.
Tickets issued before the reload still resume while the certificate's subject name is unchanged.
A PEM certificate that does not load, or a key that does not match it, leaves that listener on its
current certificate, and the other listeners still reload. A PKCS#12 bundle is opened while the
config file loads, so one that cannot be opened fails the whole reload: no listener gets a new
certificate, and `POST` answers `400`. Picoquic listeners keep their startup certificate. Turning
TLS on or off for a listener needs a restart.

When the file loads, the response lists each listener that started with TLS under `certificates`:

| Field | Meaning |
|---|---|
| `listener` | Listener name. |
| `status` | `applied`; `rejected`, when the listener keeps its current certificate; or `unsupported` for picoquic. |
| `fingerprint_sha256`, `expires_at` | The certificate the listener now serves: lowercase SHA-256 of the leaf DER, and its expiry in UTC. `null` when `unsupported`. |
| `error` | Why the certificate was not applied, or `null`. It names no file path or key material. |

HTTP 200 means the file was processed, so check each listener's `status`. `GET /config` shows the
new certificate source of each applied listener.

`SIGUSR1` reopens the access log files, as [Rotation](#rotation) describes.
