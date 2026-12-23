<!-- Version headings are setext h1, sections ATX h2; MD003 has no style for that. -->
<!-- markdownlint-disable-file MD003 MD041 -->
<!-- markdownlint-configure-file { "no-duplicate-heading": { "siblings_only": true } } -->

All notable changes to moqx are recorded here.
The format follows [Keep a Changelog 1.1.0](https://keepachangelog.com/en/1.1.0/), and versions follow [Semantic Versioning 2.0.0](https://semver.org/spec/v2.0.0.html).
How to add an entry: see [CONTRIBUTING.md](/CONTRIBUTING.md#changelog).

[Unreleased]
============

Entries for the next release are in [changelog.d/](/changelog.d/README.md).

[0.4.0] - 2026-12-23
====================

- moqx can peer over [moq-fabric](/docs/moq-fabric.md) instead of MoQ Cluster.
- **Breaking:** [`auth`](/docs/config.md#authentication-and-authorization) accepts only C4M draft 02 tokens, now including ES256-signed ones. Existing clients need new tokens.
- The relay can [drain](/docs/config.md#draining): `POST /drain` moves clients off a service or the whole relay. **Breaking:** `SIGTERM` and `SIGINT` now drain before exiting.

## Added

**moq-fabric**

- moqx can peer over [moq-fabric](https://github.com/Quicr/moq-fabric) instead of MoQ Cluster when the top-level [`fabric`](/docs/moq-fabric.md) block is set. A config that sets `fabric` together with `cluster` or with a service upstream fails to load. A standalone `FETCH` or a `TRACK_STATUS` for a peer's track is sent to its origin node over [node channels](/docs/moq-fabric.md#fetch-and-track_status). The requesting node opens that session in the newest MoQT draft moqx supports, and the serving node answers in it. Subscribers on other nodes see the subgroup header flags the publisher wrote, and get `PUBLISH_DONE` when the publisher ends the track with `TRACK_ENDED`. If moq-fabric cannot start, for example because `fabric.listen_port` is in use, moqx exits with an error that names the cause. ([#1139](https://github.com/openmoq/moqx/pull/1139), [#1150](https://github.com/openmoq/moqx/pull/1150), [#1226](https://github.com/openmoq/moqx/pull/1226), [#1228](https://github.com/openmoq/moqx/pull/1228), [#1236](https://github.com/openmoq/moqx/pull/1236), [#1288](https://github.com/openmoq/moqx/pull/1288))
- A service's [`scope_id`](/docs/config.md#scope-id) is its moq-fabric scope. A service reaches only the services with the same `scope_id` on other nodes, and a service without one does not peer over fabric. Two services on one node cannot share a `scope_id` while `fabric` is set. ([#1184](https://github.com/openmoq/moqx/pull/1184))
- The admin server reports moq-fabric peer sessions at `GET /fabric` and adds, removes, restarts, and sets the metric of peers through [`/fabric` POST routes](/docs/moq-fabric.md#admin-api). ([#1143](https://github.com/openmoq/moqx/pull/1143))

**Auth**

- [`auth`](/docs/config.md#authentication-and-authorization) now supports ES256 public-key verification (`es256_keys`), `audiences` and `issuers` checks for the `aud` and `iss` claims, and `moqt-reval` revalidation that ends only the affected action when its token expires, except that an expired `publish_namespace` or `subscribe_tracks` also ends the subscriptions the relay started under it (`min_revalidation_interval_seconds`, [details](/docs/config.md#revalidation-moqt-reval)). `moqx-issuer` now accepts `--auth_revalidate_seconds`, `--auth_private_key_file`, `--auth_audience` and `--auth_issuer`. ([#1020](https://github.com/openmoq/moqx/pull/1020), [#1021](https://github.com/openmoq/moqx/pull/1021), [#1106](https://github.com/openmoq/moqx/pull/1106))
- When an expiring token authorizes a request, the relay reports the time left in the EXPIRES parameter of the request's OK, in each message where the negotiated draft allows it. ([#1201](https://github.com/openmoq/moqx/pull/1201))

**Reload and drain**

- `SIGHUP` and [`POST /config/reload`](/docs/config.md#endpoints) add the services in the `--config` file that are not running yet, without a restart; other changes, apart from listener certificates, are ignored until a restart. See [Reloading](/docs/config.md#reloading). ([#1076](https://github.com/openmoq/moqx/pull/1076))
- [`SIGHUP` and `POST /config/reload`](/docs/config.md#certificate-reload) reload the certificates of mvfst and QMUX listeners and report, per listener, whether the new certificate was applied, with the served certificate's SHA-256 fingerprint and expiry. ([#1091](https://github.com/openmoq/moqx/pull/1091))
- [`POST /drain`](/docs/config.md#draining) moves clients off one service or the whole relay without stopping it, optionally to another relay, and `GET /drain` reports progress. ([#1135](https://github.com/openmoq/moqx/pull/1135))

**Logging**

- `--log-handler` takes folly's `file` handler type, so the text log can go to a file as well as stderr, for example `--logging=INFO:default:file --log-handler=file=file:path=/var/log/moqx/moqx.log`. See [Handlers](/docs/logging.md#handlers). ([#1181](https://github.com/openmoq/moqx/pull/1181))
- The `otlp` log handler type sends the text log to an OpenTelemetry collector over OTLP/HTTP, with the relay ID, boot ID and access log `vars` on the resource, for example `--logging=INFO:default:otel --log-handler=otel=otlp:endpoint=http://collector:4318/v1/logs,headers_env=MOQX_OTLP_HEADERS`. See [OTLP handler](/docs/logging.md#otlp-handler). ([#1181](https://github.com/openmoq/moqx/pull/1181))
- Access log OTLP sinks take `sinks[].otlp.headers`, sent with every POST, such as an `authorization` token for a hosted collector, and `sinks[].otlp.ca_cert`, a CA bundle that verifies an `https://` collector instead of the system trust store. `GET /config` shows only the header names. See [Sinks](/docs/config.md#sinks). ([#1179](https://github.com/openmoq/moqx/pull/1179))
- Access log `file` sinks reopen their paths on `SIGUSR1` or `POST /reopen_logs`, so logrotate can move the files away. See [Rotation](/docs/config.md#rotation). ([#1084](https://github.com/openmoq/moqx/pull/1084))
- On draft 18 and later, the relay's SETUP to each client carries `SESSION_UID` (provisional option `0xA11C1C`), a random 64-bit integer per session. The new access log variable `session_uid` prints the same ID as hex; built-in templates leave it out, and `otlp` sinks send it only when `fields` lists it. See [Session ID in SETUP](/docs/config.md#session-id-in-setup). ([#1188](https://github.com/openmoq/moqx/pull/1188), [#1193](https://github.com/openmoq/moqx/pull/1193))
- The new access log variable [`tid`](/docs/config.md#data-and-transport-variables) prints the OS thread ID of the IO thread that runs the session, to match sessions with per-thread CPU use. Built-in templates leave it out, and `otlp` sinks send it by default. ([#1276](https://github.com/openmoq/moqx/pull/1276))

**Caching and delivery**

- [`services.<name>.active_tracks`](/docs/config.md#active-tracks) keeps listed tracks unpaused upstream, with or without subscribers, until their publisher ends them, so a standby relay's cache stays warm. A PUBLISH with FORWARD=0 waits for its first forwarding subscriber. ([#1079](https://github.com/openmoq/moqx/pull/1079))
- [`mvfst.batch_writes_across_connections`](/docs/config.md#mvfst-settings) sends the GSO batches of a worker thread's connections together, up to eight per `sendmmsg`, instead of one system call per connection. The container image sets it with `MOQX_BATCH_WRITES`. It is off by default and works only on Linux with `enable_gso`. ([#1191](https://github.com/openmoq/moqx/pull/1191))

**Metrics**

- [`/metrics/track`](/docs/metrics.md#per-track-metrics) reports `moqx_track_active`, 1 when the track matches `active_tracks`. ([#1079](https://github.com/openmoq/moqx/pull/1079))
- [`/metrics/track`](/docs/metrics.md#per-track-metrics) reports `moqx_track_cached_bytes`, the object payload bytes the cache holds for each track. ([#1123](https://github.com/openmoq/moqx/pull/1123))
- `moqx_quicPacketLossByTimeout_total` and `moqx_quicPacketLossByReorder_total` count mvfst packets declared lost by the loss timeout and by the reordering threshold. See [QUIC counters](/docs/metrics.md#quic-transport-layer--counters). ([#1222](https://github.com/openmoq/moqx/pull/1222))

**Deploy and release tooling**

- `docker/setup-host.sh --deploy-tools` also installs the AWS CLI, certbot and certbot's Route53 plugin, which the `deploy relay` workflow uses for the relay's DNS record and certificate. ([#1144](https://github.com/openmoq/moqx/pull/1144))
- Performance dashboard: `version release` measures each release's `moqx-linux-amd64.tar.gz` (input `perf_test`, on by default) and publishes the average of three runs on main's graphs as a point marked with the tag, outside the nightly trend and comparison baseline. A manual `perf test` run on main publishes with `publish`. See [perf tracking](/docs/perf-tracking.md#release-runs). ([#1206](https://github.com/openmoq/moqx/pull/1206), [#1261](https://github.com/openmoq/moqx/pull/1261))

## Changed

- **Breaking:** [`auth`](/docs/config.md#authentication-and-authorization) now accepts only C4M draft 02 tokens (COSE_Mac0/HMAC-SHA256 or COSE_Sign1/ES256), sent with token type `1`. CAT4MOQ tokens are rejected, so existing clients need new C4M tokens. A restriction claim the relay does not enforce is always rejected, including under the default `strict_claims: false`. `request_update` and `subscribe_tracks` each require their own grant. A scope that restricts the track does not grant namespace actions, and one whose namespace list ends in `nil` does not grant `subscribe_namespace` or `subscribe_tracks`; sessions without the matching grant get `UNAUTHORIZED`. A request refused because its token expired now fails with `EXPIRED_AUTH_TOKEN`, and one refused because its token could not be decoded with `MALFORMED_AUTH_TOKEN`, instead of `UNAUTHORIZED`. Tokens are limited to 3,200 bytes (0.3.9 accepted payloads up to 1 MiB), with further [limits](/docs/config.md#authentication-and-authorization) on scopes, namespace fields and audiences. The `moqt` and `moqt-reval` claim labels are provisional private-use values. ([#1020](https://github.com/openmoq/moqx/pull/1020), [#1022](https://github.com/openmoq/moqx/pull/1022), [#1106](https://github.com/openmoq/moqx/pull/1106), [#1118](https://github.com/openmoq/moqx/pull/1118))
- **Breaking:** `SIGTERM` and `SIGINT` now drain the relay before it exits. It sends GOAWAY to open sessions, refuses new ones, and exits when the open sessions have closed, or after [`drain.timeout_ms`](/docs/config.md#draining) (default 5 s). Allow for it in the stop timeout of your process supervisor. Set `drain.timeout_ms: 0` to stop at once, as before. ([#1135](https://github.com/openmoq/moqx/pull/1135))
- **Breaking:** `session_uid` and `tid` are now built-in access log variables, so [`logging.access_log.vars`](/docs/config.md#loggingaccess_log) can no longer define a variable of either name, and a config that does fails to load. Before upgrading, rename the variable in `vars` and every use of it in templates to the new name. ([#1188](https://github.com/openmoq/moqx/pull/1188), [#1276](https://github.com/openmoq/moqx/pull/1276))
- Listeners on every QUIC stack accept a WebTransport session on any path and route it by the services' [match rules](/docs/config.md#matching-rules), including prefix paths and authorities on picoquic. ([#1081](https://github.com/openmoq/moqx/pull/1081))
- picoquic listeners in the `moqx-linux-*` tarballs and the release image accept the post-quantum hybrid key exchange X25519MLKEM768, which current Chrome and Firefox offer. ([#1256](https://github.com/openmoq/moqx/pull/1256))
- Access log OTLP sinks send free text, such as `reason`, as UTF-8: only bytes that are not valid UTF-8 print as `\xHH`. Before, every byte outside printable ASCII and the backslash were escaped. See [OTLP sinks](/docs/config.md#otlp-sinks). ([#1180](https://github.com/openmoq/moqx/pull/1180))
- The container image labels now describe the relay and link to its documentation (`org.opencontainers.image.description`, `url`, `documentation`, `vendor`); see `docker inspect`. ([#1110](https://github.com/openmoq/moqx/pull/1110))

## Deprecated

- **Breaking:** [`auth.token_type`](/docs/config.md#authentication-and-authorization) is deprecated and ignored, with a warning. Tokens always use the C4M CAT token type `1`, so a service that set another type now rejects clients that send that type. With `--strict_config`, remove it before upgrading: the warning stops the relay from starting. ([#1223](https://github.com/openmoq/moqx/pull/1223))
- [`listeners.<name>.endpoint`](/docs/config.md#listeners), `moqx-run.sh --endpoint` and the docker image's `MOQX_ENDPOINT` are ignored, and the config warns when `endpoint` is set. With `--strict_config`, remove `endpoint` before upgrading: the warning stops the relay from starting. ([#1081](https://github.com/openmoq/moqx/pull/1081))

## Fixed

**FETCH and cache**

- A FETCH of a cached track with an end group of 2^64-1 crashed the relay. ([#1295](https://github.com/openmoq/moqx/pull/1295))
- A FETCH that started at Object ID 2^62 or higher, past the end of a cached group, hung a relay thread. A draft 22 client could send one by continuing from the End Location of an earlier FETCH_OK. The relay now serves it from the next group. ([#1293](https://github.com/openmoq/moqx/pull/1293))
- A FETCH could hang a relay thread when a publisher had sent an Object ID of 2^62-1 or higher, or a Prior Object ID Gap that crossed it, in the requested range. ([#1294](https://github.com/openmoq/moqx/pull/1294))
- A FETCH in descending group order of a partly cached track could return Objects outside the requested range, return an Object twice, or leave out group 0. ([#1298](https://github.com/openmoq/moqx/pull/1298))
- A FETCH running past the last cached Object of a track nothing subscribes to, such as an open-ended FETCH of an init segment or catalog track, failed with INVALID_RANGE once the relay had cached the track. It now ends at the publisher's last Object. ([#1271](https://github.com/openmoq/moqx/pull/1271))
- A FETCH that the relay cache answered, or forwarded upstream in descending group order, got a FETCH_OK without the track's properties, such as TIMESCALE. It now carries the properties the cache holds for the track. ([#1217](https://github.com/openmoq/moqx/pull/1217))
- The relay cache now ends a group at a subgroup or datagram marked last in its group. Before, a FETCH that crossed the group boundary went upstream, and it failed when the publisher does not serve FETCH. ([#999](https://github.com/openmoq/moqx/pull/999))
- A joining FETCH sent before its SUBSCRIBE's SUBSCRIBE_OK could fail when that SUBSCRIBE was the track's first and [`use_local_forwarders`](/docs/config.md#threading) was on. ([#1112](https://github.com/openmoq/moqx/pull/1112), [#1113](https://github.com/openmoq/moqx/pull/1113))
- [`cache.max_groups_per_track`](/docs/config.md#cache) kept one group more than configured on each track. Raise it by one to keep as many groups as before. ([#1134](https://github.com/openmoq/moqx/pull/1134))

**Subscriptions and namespaces**

- A subscriber that resumes a paused subscription, or subscribes while the relay is resuming a paused publisher, now gets the publisher's current Largest Object in its REQUEST_UPDATE_OK or SUBSCRIBE_OK, so it can FETCH the objects published during the pause. ([#876](https://github.com/openmoq/moqx/pull/876), [#877](https://github.com/openmoq/moqx/pull/877))
- A SUBSCRIBE with Next Group Start that pulled the track from upstream received the rest of the group in progress. ([#1237](https://github.com/openmoq/moqx/pull/1237))
- When a track was published again while an earlier publication of it was still live, top-N subscribers missed the new publication, and the earlier publisher's later PUBLISH_DONE removed it from the relay and from the rankings. ([#1098](https://github.com/openmoq/moqx/pull/1098))
- A publisher that sent PUBLISH_NAMESPACE again for a namespace it already published lost every subscription that the relay had made to it under that namespace. Those subscriptions now stay. ([#1278](https://github.com/openmoq/moqx/pull/1278))
- A namespace whose `PUBLISH_NAMESPACE` was cancelled while the relay handled it, for example because the publisher's session closed, stayed routed to that publisher, and the relay could crash when it later stopped. ([#1189](https://github.com/openmoq/moqx/pull/1189))

**Connections and TLS**

- Safari could not connect over WebTransport to mvfst listeners: Apple's Network.framework recognizes reset_stream_at only under its earlier transport parameter codepoint, which mvfst no longer sent by default. Listeners now send both. ([#1264](https://github.com/openmoq/moqx/issues/1264)) ([#1282](https://github.com/openmoq/moqx/pull/1282))
- An upstream link redialed at once, in a loop, when the upstream relay refused its session at SETUP, for example while draining. A session that ends within a second of connecting is now redialed with the same backoff as a failed connect. ([#1218](https://github.com/openmoq/moqx/pull/1218))
- Packet encryption in the `moqx-linux-*` tarballs and the release image scales with the number of IO threads. They carry OpenSSL 3.5.10 instead of 3.0.2, whose encryption throughput stopped growing at about 8 threads. This affects picoquic listeners, and mvfst listeners on arm64. ([#1256](https://github.com/openmoq/moqx/pull/1256))
- The moqx image had no CA certificates, so an [upstream](/docs/config.md#upstreams) without `tls.ca_cert`, or an `https://` OTLP endpoint without `ca_cert`, failed certificate verification. ([#1207](https://github.com/openmoq/moqx/pull/1207))
- Access log OTLP sinks with an `https://` endpoint failed every POST on hosts without `/etc/pki/tls/cert.pem`, such as Debian, Ubuntu and the moqx image. They now check the collector against the system trust store. See [OTLP sinks](/docs/config.md#otlp-sinks). ([#1179](https://github.com/openmoq/moqx/pull/1179))

**Auth**

- An `anonymous_claim` `namespace_match` with `suffix` or `contains` could match inside one namespace segment whose bytes held a length and the configured segment. It now compares whole segments. ([#1121](https://github.com/openmoq/moqx/pull/1121))

**Crashes at shutdown**

- With the [access log](/docs/config.md#loggingaccess_log) on, a relay could crash if it was stopped while connecting to an upstream that had not let it open its control stream. Such an attempt now fails at once and is retried. ([#1152](https://github.com/openmoq/moqx/pull/1152))
- The relay could crash at shutdown if a cached track was still registered. ([#1122](https://github.com/openmoq/moqx/pull/1122))

## Dependencies

- moxygen [5568ab9](https://github.com/openmoq/moxygen/commit/5568ab9463a5a4c20c048357a735cde6e955fd94)
- catapult [dd2066d](https://github.com/Quicr/catapult/commit/dd2066d316c920f94a91afe1b3ce930df1a9a4c6)
- moq-fabric [v0.3.1-dev](https://github.com/gmarzot/moq-fabric/releases/tag/v0.3.1-dev) (gmarzot/moq-fabric: Quicr/moq-fabric v0.3.0 with fixes not yet in an upstream release)
- yaml-cpp [yaml-cpp-0.9.0](https://github.com/jbeder/yaml-cpp/releases/tag/yaml-cpp-0.9.0)
- reflect-cpp [v0.27.1](https://github.com/getml/reflect-cpp/releases/tag/v0.27.1)
- OpenSSL [3.5.10](https://github.com/openssl/openssl/releases/tag/openssl-3.5.10)

[0.3.9] - 2026-11-30
====================

- **Breaking:** on MoQT draft 22 sessions, three encodings now follow the draft, so a draft 22 client built to match 0.3.8 must change too. Sessions on earlier drafts are unaffected. ([#997](https://github.com/openmoq/moqx/pull/997))
  - FILL_PARAMETERS starts with a parameter count, as moq-dev and moqtail write it, so fills work with those clients.
  - TRACK_NAMESPACE_PREFIX is a bare tuple, and the relay reads a peer's prefix updates.
  - FETCH_OK's End Location is inclusive.
- An operator access log, off unless configured: [`logging.access_log`](/docs/config.md#loggingaccess_log) writes a record for each session and each MoQT request once its outcome is known, with nginx-style templates and per-service sampling. ([#969](https://github.com/openmoq/moqx/pull/969))
  - A sink writes to a file, to stdout, or to an OpenTelemetry collector over OTLP/HTTP; see [OTLP sinks](/docs/config.md#otlp-sinks). Each sink writes on its own, so a slow output delays only its own records. ([#1053](https://github.com/openmoq/moqx/pull/1053), [#1055](https://github.com/openmoq/moqx/pull/1055))
  - Each service picks the records for each sink by event, peer class (`participant` or `relay-peer`) and errors only. Errors bypass session sampling unless a sink sets `unsampled_errors: false`. See [choosing records per service](/docs/config.md#choosing-records-per-service).
  - `SUB_STATS` records report each sampled subscription's objects, bytes, acks and QUIC transport stats every `periodic_interval_ms`. ([#1031](https://github.com/openmoq/moqx/pull/1031))
  - A request that the relay sends on behalf of a peer's request, such as an upstream SUBSCRIBE or the FETCH for a fill, names that request when that request's session is logged; see [request links](/docs/config.md#request-links). OTLP records of one chain share a trace ID. ([#1062](https://github.com/openmoq/moqx/pull/1062), [#1063](https://github.com/openmoq/moqx/pull/1063))
  - [`admin.access_log`](/docs/config.md#admin-requests) writes a record for each admin API request to the same sinks. ([#1052](https://github.com/openmoq/moqx/pull/1052))
  - The access log does not hold up the relay: a full queue or a stalled sink drops records, which `LOG_DROPPED` records and the `moqx_access_log_dropped_total` metric count. ([#1057](https://github.com/openmoq/moqx/pull/1057))
- A restarted relay can tell its clients at once. With [`quic.stateless_reset_secret_file`](/docs/config.md#quic-settings), mvfst and picoquic listeners keep their stateless reset secret across restarts, so clients of the old process learn of the restart at their next packet and can reconnect right away. Each listener must keep its address and port. ([#1001](https://github.com/openmoq/moqx/pull/1001))

## Added

- [`cc_algo: bbr3`](/docs/config.md#quic-settings) on mvfst listeners selects mvfst's BBRv3. As with the other BBR versions, `pacing_enabled: false` is refused with it. ([#1049](https://github.com/openmoq/moqx/pull/1049))
- [`config.schema.json`](/docs/config.md#tooling), the config's JSON schema, ships in the repo. Editors with YAML schema support load it by path, or by its raw GitHub URL at the release tag. ([#1006](https://github.com/openmoq/moqx/pull/1006))
- Performance dashboard: nightly runs record object latency at p50, p90, p95, p99, p99.9 and max. The dashboard charts p99 for each profile and p95, p99 and max for each stack, and comparison reports flag increases in average, p95 and p99 latency. See [perf tracking](/docs/perf-tracking.md#tracked-metrics). ([#1002](https://github.com/openmoq/moqx/pull/1002))
- Performance dashboard: chart points mark runs whose test parameters changed from the previous run, with an expandable list of the changes. See [triggering](/docs/perf-tracking.md#triggering). ([#921](https://github.com/openmoq/moqx/pull/921))

## Changed

- The schema that [`moqx dump-config-schema`](/docs/config.md#tooling) prints follows JSON Schema 2020-12, with definitions under `$defs` instead of `definitions`, and lists only required fields as required. ([#1005](https://github.com/openmoq/moqx/pull/1005))
- The MOQT_IMPLEMENTATION setup parameter that the relay sends is `openmoq moxygen draft-N`, naming the negotiated draft. ([#1000](https://github.com/openmoq/moqx/pull/1000), [#1016](https://github.com/openmoq/moqx/pull/1016))

## Fixed

- The relay ignores SIGPIPE: when the process reading its stdout or stderr closes the pipe, the write fails and the relay keeps running. ([#981](https://github.com/openmoq/moqx/pull/981))
- A draft 22 SUBSCRIBE with a fill receives each object once: the fill ends at the upstream's Largest Object, and later objects arrive live. ([#997](https://github.com/openmoq/moqx/pull/997))
- A subscriber's NEW_GROUP_REQUEST in SUBSCRIBE or REQUEST_UPDATE reaches the publisher, and the relay sends its own NEW_GROUP_REQUEST upstream once. From draft 18, NEW_GROUP_REQUEST on a message that does not allow it is a protocol violation. ([#1000](https://github.com/openmoq/moqx/pull/1000))
- Objects on the relay's FETCH streams carry the publisher's priority, and a fill's objects its subscription's, so a fill matches the live objects of its track unless the publisher varies priority by subgroup. ([#1010](https://github.com/openmoq/moqx/pull/1010))
- When a REQUEST_UPDATE fails, the relay's PUBLISH_DONE carries the real stream count, so the subscription ends without waiting for a stream count timeout. ([#1016](https://github.com/openmoq/moqx/pull/1016))
- The relay keeps a subscriber's SUBGROUP_DELIVERY_TIMEOUT out of its upstream SUBSCRIBE, which serves every subscriber of the track. ([#1018](https://github.com/openmoq/moqx/pull/1018))
- A subscriber that pauses a subscription, with REQUEST_UPDATE or, before draft 22, with PUBLISH_OK, stays subscribed even when the relay is sending to it as the pause arrives. ([#1032](https://github.com/openmoq/moqx/pull/1032))
- When a publisher replaces another on the same track, late events from the old publication stay with it: the new publisher's forwarding is left as is, and it gets no stray new-group requests. ([#1060](https://github.com/openmoq/moqx/pull/1060))
- A FETCH that starts after the Largest Object of a track the relay is receiving gets REQUEST_ERROR with INVALID_RANGE. ([#1066](https://github.com/openmoq/moqx/pull/1066))

## Dependencies

- moxygen [v0.3.9](https://github.com/openmoq/moxygen/releases/tag/v0.3.9)
- reflect-cpp [v0.22.0](https://github.com/getml/reflect-cpp/releases/tag/v0.22.0)

[0.3.8] - 2026-11-14
====================

- **Breaking:** TRACK_FILTER is now the Top Tracks Filter from [moq-transport#1981](https://github.com/moq-wg/moq-transport/pull/1981): parameter 0x31 instead of 0x30, carried on SUBSCRIBE_TRACKS instead of SUBSCRIBE_NAMESPACE from draft 18, and capped by the relay's MAX_TOP_TRACKS of 100, so update clients along with the relay. ([#984](https://github.com/openmoq/moqx/pull/984))
- **Breaking:** the config [load](/docs/config.md#top-level-structure) fails on a repeated key within a YAML mapping, such as two services with the same name, and on an empty or repeated listener name. ([#923](https://github.com/openmoq/moqx/pull/923), [#926](https://github.com/openmoq/moqx/pull/926))
- MoQT draft 22: [`moqt_versions`](/docs/config.md#listeners) accepts 22, and the docker image and `moqx-run.sh` now offer 16, 18 and 22, in that order of preference. Support is partial: moxygen implements only part of the draft, including the Location Filter and fill fetch. A config without `moqt_versions` still offers only 16. ([#996](https://github.com/openmoq/moqx/pull/996))
- Config: [`listeners`](/docs/config.md#listeners) is now a map keyed by listener name, and [`services.<name>.listeners`](/docs/config.md#listener-binding) makes a service available on only the listeners it names. ([#923](https://github.com/openmoq/moqx/pull/923), [#926](https://github.com/openmoq/moqx/pull/926))
- A release cut with `optimize` also profile-guides and link-time optimizes the `linux-arm64` tarball and the arm64 image, so Graviton and Ampere hosts get the optimized relay. See [PGO and LTO](/BUILD.md#pgo-and-lto). ([#914](https://github.com/openmoq/moqx/pull/914))

## Added

- [Host and relay tuning guide](/docs/tuning.md) and [`scripts/host-check.sh`](/scripts/host-check.sh), a read-only report of the UDP sysctls, limits, jemalloc and NIC settings on a host or a running relay. `host-check.sh --strict` exits 1 if a sysctl is below the recommended value. Each perf-test run also tries to save the report for both VMs in `run-*.host.txt`; a failed check doesn't stop the run. ([#910](https://github.com/openmoq/moqx/pull/910))
- [`mvfst.adaptive_loss_time_threshold`](/docs/config.md#mvfst-settings) raises the loss time threshold after spurious losses. On a subscriber's path with delay jitter or reordering, this can cut throughput reductions caused by losses that were not real. It is off by default. ([#985](https://github.com/openmoq/moqx/pull/985))

## Changed

- `docker/setup-host.sh` installs the recommended UDP sysctls from [`scripts/host/99-moqx-quic.conf`](/scripts/host/99-moqx-quic.conf), the values `moqx-run.sh` checks for. Re-running it sets `rmem_default`/`wmem_default` to 4 MB (was 1 MB), `netdev_max_backlog` to 65536 (was 10000), `optmem_max` to 1 MB (was 64 KB) and `udp_rmem_min` to 256 KB. These replace the host's current values, even higher ones. ([#910](https://github.com/openmoq/moqx/pull/910))

## Deprecated

- Config: the list form of [`listeners`](/docs/config.md#listeners) is still supported but deprecated: it warns at startup, and `--strict_config` rejects it. ([#923](https://github.com/openmoq/moqx/pull/923))

## Removed

- Releases no longer include `moqx-macos-15-arm64.tar.gz`. On macOS, build from source: see [Build](/BUILD.md#build). ([#979](https://github.com/openmoq/moqx/pull/979))

## Fixed

- A WebTransport session on an mvfst listener no longer closes after 60 s of inactivity. [`mvfst.h3_txn_timeout_ms`](/docs/config.md#listeners) sets an idle timeout; 0 (the default) disables it. ([#882](https://github.com/openmoq/moqx/pull/882))
- With `use_local_forwarders`, a subscriber could miss a track's last objects after the publisher's PUBLISH_DONE, and its stream was reset instead of ending normally. ([#912](https://github.com/openmoq/moqx/pull/912))
- The relay could abort when two upstream FETCHes for the same track started at the same location. ([#913](https://github.com/openmoq/moqx/pull/913))
- With `use_relay_thread` or `use_local_forwarders`, the relay could destroy a session, or call into it, off the session's own thread. ([#937](https://github.com/openmoq/moqx/pull/937))
- Stopping the relay while an [upstream](/docs/config.md#upstreams) connection was still in setup could use the freed connection and crash, or wait out the connect timeout. ([#939](https://github.com/openmoq/moqx/pull/939))
- When a session closed while the relay was registering its SUBSCRIBE_NAMESPACE or SUBSCRIBE_TRACKS, the relay kept sending to the closed session and could crash at shutdown. ([#956](https://github.com/openmoq/moqx/pull/956))
- A [`quic_stack: proxygen_qmux`](/docs/config.md#listeners) listener with `tls.pkcs12_file` failed to start with "no certificates read"; it now loads the bundle, and a failed PEM cert/key load names the files. ([#978](https://github.com/openmoq/moqx/pull/978))

## Dependencies

- moxygen [v0.3.8](https://github.com/openmoq/moxygen/releases/tag/v0.3.8)

[0.3.7] - 2026-10-31
====================

- **Breaking:** [MoQ Cluster](/docs/moq-cluster.md) replaces relay hops for relay-to-relay routing.
  - A service can peer with several [`upstreams`](/docs/config.md#upstreams), and each new subscription takes the best route by path and cost.
  - Loop protection needs every relay in a cycle on this version, so upgrade peered relays together.
  - Upstream links use MoQT draft 18; each upstream's listener must include 18 in `moqt_versions`.
- **Breaking:** every service must set [`max_subscription_buffer_kb`](/docs/config.md#services), or the relay does not start. The shipped configs use 51200 (50 MB).
  - Slow subscribers and slow FETCHes can no longer make the relay buffer without limit, and the cache stays within its size limit on long-lived tracks.
- Upstream TLS is enforced. [`upstream.tls.ca_cert`](/docs/config.md#upstreams) used to be ignored; upstream certificates must now chain to it and match the URL's host, and the relay does not start if the file cannot be loaded.
- The `linux-amd64` release tarball and the amd64 image are profile-guided and link-time optimized. In our benchmarks the optimized relay used about 20% less CPU on mvfst and 13% less on picoquic at the same throughput. See [PGO and LTO](/BUILD.md#pgo-and-lto).
- Stability: crash and leak fixes around upstream connections and PUBLISH, correct FETCH results from the cache after a publisher restart or a concurrent miss, and `SIGHUP` no longer stops the relay.

## Added

- Admin API: [`/qlog/capture`](/docs/logging.md#on-demand-capture) qlogs the next N new mvfst connections on a running relay. ([#779](https://github.com/openmoq/moqx/pull/779))
- A release cut with the `version release` workflow's `optimize` input ships a profile-guided, link-time-optimized `linux-amd64` relay, in the tarball and the image, that uses less CPU at the same throughput. See [PGO and LTO](/BUILD.md#pgo-and-lto). ([#804](https://github.com/openmoq/moqx/pull/804))
- [`cluster`](/docs/config.md#cluster) config: `enabled: false` turns MoQ Cluster negotiation off, and `hop_id` sets a stable Hop ID, with 0 for an anonymous relay. ([#837](https://github.com/openmoq/moqx/pull/837))
- A service can peer with several relays through an [`upstreams`](/docs/config.md#upstreams) list, and each upstream link takes a `relay_cost`. `/state` reports a list's links under `upstreams`. ([#838](https://github.com/openmoq/moqx/pull/838))
- A relay keeps every MoQ Cluster advertisement of a namespace and routes a new subscription over the best one, by path and cost. ([#840](https://github.com/openmoq/moqx/pull/840))
- A namespace subscriber is told the best route it may use and gets an update when that route changes. A change of publisher withdraws the namespace before advertising it again. ([#840](https://github.com/openmoq/moqx/pull/840))
- PUBLISH_NAMESPACE accepts REQUEST_UPDATE for its `HOP_PATH` and `ROUTE_COST`. ([#840](https://github.com/openmoq/moqx/pull/840))
- Admin API: [`/state`](/docs/moq-cluster.md#verify-the-deployment) lists every route of each namespace, best first, with its hop path and cost. ([#893](https://github.com/openmoq/moqx/pull/893))

## Changed

- **Breaking:** an [`upstream`](/docs/config.md#upstreams) connection uses MoQT draft 18, so the upstream relay's listener must include 18 in `moqt_versions`. Peering also carries tracks that publishers push with PUBLISH. ([#833](https://github.com/openmoq/moqx/pull/833))
- **Breaking:** [MoQ Cluster](/docs/moq-cluster.md) ([draft-01](https://datatracker.ietf.org/doc/draft-lcurley-moq-cluster/01/)) replaces relay hops. Advertisements now carry `ROUTE_COST`. Loop protection requires every relay in a cycle to run this version. ([#836](https://github.com/openmoq/moqx/pull/836))
- A repeated NAMESPACE from the same origin keeps the namespace's subscriptions running instead of tearing them down. ([#840](https://github.com/openmoq/moqx/pull/840))
- **Breaking:** every service must set [`max_subscription_buffer_kb`](/docs/config.md#services), directly or in `service_defaults`. It limits the maximum number of KB the relay holds for one subscription; past it the relay ends the subscription with `TOO_FAR_BEHIND`. On mvfst the count includes bytes sent but not yet acknowledged. The shipped configs use 51200 (50 MB), and 0 removes the limit. Before this, a slow subscriber could make the relay buffer without limit. ([#866](https://github.com/openmoq/moqx/pull/866))
- With [`strict_claims`](/docs/config.md#authentication-and-authorization) on, the relay rejects a token that carries a claim other than `exp` and `moqt`, repeats a claim, or has an `exp` that is not an unsigned integer. ([#868](https://github.com/openmoq/moqx/pull/868))

## Fixed

- With an [`upstream`](/docs/config.md#upstreams) configured, the relay could crash while waiting for the upstream connection or while shutting down. ([#821](https://github.com/openmoq/moqx/pull/821))
- The relay could crash when a new PUBLISH replaced a track that a TRACK_FILTER subscription was ranking. ([#823](https://github.com/openmoq/moqx/pull/823))
- With an [`upstream`](/docs/config.md#upstreams) configured, the relay could crash when it shut down just as the upstream connection completed. ([#825](https://github.com/openmoq/moqx/pull/825))
- Docker: the relay image starts with its default config under a non-root uid; `/var/log/moqx/qlog` is created writable. ([#827](https://github.com/openmoq/moqx/pull/827))
- The relay leaked memory each time a subscriber rejected a track that the relay pushed with PUBLISH. ([#831](https://github.com/openmoq/moqx/pull/831))
- The relay could serve a MoQ Cluster peer's SUBSCRIBE, FETCH, or TRACK_STATUS over a route that runs back through that peer. ([#840](https://github.com/openmoq/moqx/pull/840))
- After a publisher restarted a track, a FETCH that the relay answered from its cache stopped at the previous session's Largest Object and did not return the newer objects. ([#849](https://github.com/openmoq/moqx/pull/849))
- A track that a publisher pushed with PUBLISH had the same stale-Largest FETCH problem after a restart, and its publisher-set cache duration was ignored in favor of the [cache](/docs/config.md#cache) default. ([#850](https://github.com/openmoq/moqx/pull/850))
- When a SUBSCRIBE and a FETCH both missed the cache for the same object, the cached copy could be corrupted and served to later subscribers. A FETCH that skipped caching could also make later FETCHes come back empty or wait indefinitely. ([#860](https://github.com/openmoq/moqx/pull/860))
- [`upstream.tls.ca_cert`](/docs/config.md#upstreams) was ignored, so upstream certificates were checked against the system trust store. The relay now requires them to chain to that CA and match the URL's host, and it does not start if the file cannot be loaded. ([#865](https://github.com/openmoq/moqx/pull/865))
- A slow FETCH subscriber made the relay read the whole requested range from the publisher and hold it in memory. The relay now stops reading from the publisher until the subscriber catches up. ([#870](https://github.com/openmoq/moqx/pull/870))
- The [cache](/docs/config.md#cache) kept gap markers of evicted groups on a long-lived track, using memory outside its size limit. ([#875](https://github.com/openmoq/moqx/pull/875))
- A client sending sparse FETCHes could grow the [cache](/docs/config.md#cache)'s gap markers without bound; each track now keeps at most 256. ([#880](https://github.com/openmoq/moqx/pull/880))
- `SIGHUP` no longer ends the relay; it logs that config [reload](/docs/config.md#reloading) is not supported. ([#884](https://github.com/openmoq/moqx/pull/884))
- With `use_local_forwarders`, a subscriber on the publisher's I/O thread could have its joining FETCH refused with "Session has no active subscribe". ([#899](https://github.com/openmoq/moqx/pull/899))

## Dependencies

- moxygen [v0.3.7](https://github.com/openmoq/moxygen/releases/tag/v0.3.7)

[0.3.6] - 2026-10-10
====================

- **Breaking:** dropped MoQT draft-14 support. ([#761](https://github.com/openmoq/moqx/pull/761))
  - A config with [`moqt_versions`](/docs/config.md#listeners) containing 14 fails at startup.

## Added

- Draft-18 SUBSCRIBE rendezvous timeout. ([#549](https://github.com/openmoq/moqx/pull/549), [#652](https://github.com/openmoq/moqx/pull/652), [#728](https://github.com/openmoq/moqx/pull/728))
- The picoquic listener uses all I/O threads. ([#721](https://github.com/openmoq/moqx/pull/721))
- Docker image: congestion control (`MOQX_CC`, `MOQX_PICO_CC`, `MOQX_BBR_SKIP_PROBE_RTT`) and qlog sampling (`MOQX_QLOG_SAMPLE`, `MOQX_QLOG_DIR`). ([#778](https://github.com/openmoq/moqx/pull/778))

## Changed

- Performance dashboard: the overview shows relay CPU, throughput per core, average latency, and RSS per session for each profile. ([#859](https://github.com/openmoq/moqx/pull/859))
- Docker image: the mvfst listener defaults to bbr2 congestion control (`MOQX_CC`). ([#801](https://github.com/openmoq/moqx/pull/801))
- A draft-18 SUBSCRIBE_NAMESPACE or SUBSCRIBE_TRACKS matching more than 1000 namespaces and tracks fails with NAMESPACE_TOO_LARGE. ([#667](https://github.com/openmoq/moqx/pull/667))
- `POST /cache/purge` purges one service, named by `service`; it is required when several services are configured. ([#794](https://github.com/openmoq/moqx/pull/794))
- Docker interop client image: offers drafts 18 and 16 only. ([#770](https://github.com/openmoq/moqx/pull/770))

## Fixed

- A thread could spin at 100% CPU during cache eviction. ([#720](https://github.com/openmoq/moqx/pull/720))
- A large object re-delivered in chunks tore down the subscription. ([#699](https://github.com/openmoq/moqx/pull/699))
- With `use_local_forwarders`, a track could lose its upstream subscription. ([#722](https://github.com/openmoq/moqx/pull/722))
- With `use_local_forwarders`, concurrent SUBSCRIBEs for one track could fail. ([#723](https://github.com/openmoq/moqx/pull/723))
- The relay requested objects from upstream with no forwarding subscriber. ([#742](https://github.com/openmoq/moqx/pull/742))
- The relay stopped reconnecting after an upstream dropped mid-handshake. ([#737](https://github.com/openmoq/moqx/pull/737))
- FETCH served from the cache could return wrong or missing objects. ([#734](https://github.com/openmoq/moqx/pull/734), [#735](https://github.com/openmoq/moqx/pull/735), [#736](https://github.com/openmoq/moqx/pull/736), [#750](https://github.com/openmoq/moqx/pull/750), [#755](https://github.com/openmoq/moqx/pull/755))
- Crashes in multi-threaded mode. ([#733](https://github.com/openmoq/moqx/pull/733), [#793](https://github.com/openmoq/moqx/pull/793))
- A shutdown error log for relays with an upstream. ([#746](https://github.com/openmoq/moqx/pull/746))
- A peer's namespace subscription outlived its session. ([#775](https://github.com/openmoq/moqx/pull/775))
- An upstream connect failure is logged only once. ([#744](https://github.com/openmoq/moqx/pull/744))
- With `use_local_forwarders`, a joining FETCH pipelined behind its SUBSCRIBE resolved against a stale or missing Largest. ([#783](https://github.com/openmoq/moqx/pull/783))
- FETCH served from the cache scrambled the payload of an object that arrived in three or more chunks. ([#808](https://github.com/openmoq/moqx/pull/808))
- Cache eviction could drop a live track's newest group, such as a catalog written once, so late joiners missed it. ([#739](https://github.com/openmoq/moqx/pull/739))
- picoquic WebTransport clients could not connect to the mvfst listener, which did not advertise `reset_stream_at`. ([#797](https://github.com/openmoq/moqx/pull/797))

## Dependencies

- moxygen [v0.3.6](https://github.com/openmoq/moxygen/releases/tag/v0.3.6)

[0.3.5] - 2026-09-11
====================

## Dependencies

- moxygen [v0.3.5](https://github.com/openmoq/moxygen/releases/tag/v0.3.5)

[0.3.4] - 2026-09-05
====================

- [Per-track QoS metrics](/docs/metrics.md#per-track-metrics) and dashboards. ([#539](https://github.com/openmoq/moqx/pull/539), [#640](https://github.com/openmoq/moqx/pull/640))
- `/state` is streamed and reports correct per-track counts. ([#627](https://github.com/openmoq/moqx/pull/627), [#630](https://github.com/openmoq/moqx/pull/630), [#632](https://github.com/openmoq/moqx/pull/632), [#633](https://github.com/openmoq/moqx/pull/633))

## Changed

- FETCH validates its requested range. ([#662](https://github.com/openmoq/moqx/pull/662))

## Fixed

- Crashes in multi-threaded mode. ([#653](https://github.com/openmoq/moqx/pull/653), [#654](https://github.com/openmoq/moqx/pull/654), [#677](https://github.com/openmoq/moqx/pull/677), [#683](https://github.com/openmoq/moqx/pull/683))
- FETCH served from the cache reported the wrong End Location. ([#678](https://github.com/openmoq/moqx/pull/678), [#679](https://github.com/openmoq/moqx/pull/679))
- The datagram `lastInGroup` flag was dropped. ([#681](https://github.com/openmoq/moqx/pull/681))
- SUBSCRIBE and FETCH failed past namespace nodes with no publisher. ([#684](https://github.com/openmoq/moqx/pull/684))
- FETCH preferred a namespace publisher over an exact-track upstream. ([#685](https://github.com/openmoq/moqx/pull/685))
- Draft-18 rejected empty namespaces. ([#687](https://github.com/openmoq/moqx/pull/687))

## Dependencies

- moxygen [v0.3.4](https://github.com/openmoq/moxygen/releases/tag/v0.3.4)

[0.3.1] - 2026-08-23
====================

## Fixed

- The release container image reports the release version. ([#637](https://github.com/openmoq/moqx/pull/637))

[0.3.0] - 2026-08-23
====================

- [Relay hops](/docs/relay-hops.md): namespace loops across relays are dropped. ([#502](https://github.com/openmoq/moqx/pull/502))
- [Per-track counters](/docs/metrics.md#per-track-metrics) at `/metrics/track`. ([#532](https://github.com/openmoq/moqx/pull/532), [#533](https://github.com/openmoq/moqx/pull/533), [#561](https://github.com/openmoq/moqx/pull/561))
- [Anonymous auth claims](/docs/config.md#anonymous-claim). ([#553](https://github.com/openmoq/moqx/pull/553))
- `/logs` admin endpoint. ([#491](https://github.com/openmoq/moqx/pull/491))

## Added

- [`/info`](/RUNNING.md#health-check) reports start time and uptime. ([#572](https://github.com/openmoq/moqx/pull/572))
- [`omit_metadata`](/docs/metrics.md#omitting-metadata) on the metrics endpoint. ([#604](https://github.com/openmoq/moqx/pull/604))
- Multiple AUTHORIZATION_TOKEN parameters per message. ([#552](https://github.com/openmoq/moqx/pull/552))
- Version reporting in the published artifacts. ([#505](https://github.com/openmoq/moqx/pull/505))

## Changed

- PUBLISH counters are named by relay role. ([#528](https://github.com/openmoq/moqx/pull/528))

## Fixed

- With `use_local_forwarders`, subscribers were accepted before the upstream answered. ([#545](https://github.com/openmoq/moqx/pull/545))
- With `use_local_forwarders`, a track's subscribers could split across forwarders. ([#546](https://github.com/openmoq/moqx/pull/546))
- A crash at shutdown. ([#587](https://github.com/openmoq/moqx/pull/587))
- The runtime Docker images lacked libevent. ([#598](https://github.com/openmoq/moqx/pull/598))

## Dependencies

- moxygen [v0.3.0](https://github.com/openmoq/moxygen/releases/tag/v0.3.0)

[0.2.1] - 2026-07-23
====================

There is no 0.2.0 release; this is the first release with these changes.

- Multi-threaded relay with [`threads`](/docs/config.md#top-level-structure). ([#361](https://github.com/openmoq/moqx/pull/361), [#362](https://github.com/openmoq/moqx/pull/362), [#364](https://github.com/openmoq/moqx/pull/364), [#365](https://github.com/openmoq/moqx/pull/365))
- Draft-18 SUBSCRIBE_TRACKS. ([#411](https://github.com/openmoq/moqx/pull/411))
- proxygen [qmux listener](/docs/config.md#listeners). ([#420](https://github.com/openmoq/moqx/pull/420))
- [CAT token authorization](/docs/config.md#authentication-and-authorization). ([#264](https://github.com/openmoq/moqx/pull/264), [#286](https://github.com/openmoq/moqx/pull/286), [#468](https://github.com/openmoq/moqx/pull/468))

## Added

- PKCS#12 TLS bundles. ([#460](https://github.com/openmoq/moqx/pull/460))
- [`GET /config`](/docs/config.md#endpoints) admin endpoint. ([#453](https://github.com/openmoq/moqx/pull/453))
- [`--logging` and `--log-handler`](/docs/logging.md) flags. ([#437](https://github.com/openmoq/moqx/pull/437))
- [qlog](/docs/logging.md#qlog-separately-for-structured-quic-analysis) for mvfst. ([#464](https://github.com/openmoq/moqx/pull/464))
- [mlog](/docs/config.md#loggingmlog) structured logging. ([#306](https://github.com/openmoq/moqx/pull/306))
- More listener options. ([#301](https://github.com/openmoq/moqx/pull/301), [#374](https://github.com/openmoq/moqx/pull/374), [#421](https://github.com/openmoq/moqx/pull/421))
- [QUIC transport metrics](/docs/metrics.md). ([#283](https://github.com/openmoq/moqx/pull/283), [#294](https://github.com/openmoq/moqx/pull/294), [#295](https://github.com/openmoq/moqx/pull/295))
- Subgroup-reset and object-ack-latency metrics. ([#462](https://github.com/openmoq/moqx/pull/462), [#478](https://github.com/openmoq/moqx/pull/478))
- Docker image: `MOQX_ENDPOINT` and a config template. ([#319](https://github.com/openmoq/moqx/pull/319), [#428](https://github.com/openmoq/moqx/pull/428))

## Changed

- The published image uses jemalloc and ships a stats stack. ([#480](https://github.com/openmoq/moqx/pull/480))
- A [max cache duration](/docs/config.md#cache) of 0 disables caching. ([#302](https://github.com/openmoq/moqx/pull/302))
- Default `moqt_versions` is 14 and 16; draft 18 is opt-in. ([#405](https://github.com/openmoq/moqx/pull/405))
- Bidirectional NAMESPACE forwarding requires draft 16+. ([#406](https://github.com/openmoq/moqx/pull/406))
- Faster UDP receive on mvfst. ([#337](https://github.com/openmoq/moqx/pull/337), [#350](https://github.com/openmoq/moqx/pull/350), [#371](https://github.com/openmoq/moqx/pull/371))
- [Log categories](/docs/logging.md#the-category-hierarchy) are rooted under `moqx.*`. ([#370](https://github.com/openmoq/moqx/pull/370))
- The datagram send queue is deeper and drops oldest-first. ([#450](https://github.com/openmoq/moqx/pull/450))

## Fixed

- The `quicActiveStreams` metric could go negative. ([#256](https://github.com/openmoq/moqx/pull/256))
- Crashes in the cache and in stats collection. ([#303](https://github.com/openmoq/moqx/pull/303), [#325](https://github.com/openmoq/moqx/pull/325))
- A memory leak in stats collection. ([#423](https://github.com/openmoq/moqx/pull/423))
- Shutdown could hang. ([#359](https://github.com/openmoq/moqx/pull/359))
- An unreadable TLS certificate aborted the relay. ([#434](https://github.com/openmoq/moqx/pull/434))
- A bad bind address gave no clean error. ([#461](https://github.com/openmoq/moqx/pull/461))
- With `use_local_forwarders`, races in track status, fetch and eviction. ([#443](https://github.com/openmoq/moqx/pull/443), [#445](https://github.com/openmoq/moqx/pull/445), [#451](https://github.com/openmoq/moqx/pull/451), [#452](https://github.com/openmoq/moqx/pull/452))

## Dependencies

- moxygen [v0.2.0](https://github.com/openmoq/moxygen/releases/tag/v0.2.0)
- catapult [2bbf479](https://github.com/Quicr/catapult/commit/2bbf479fe2e65e425624316d335443a8c0fc0507)

[0.1.4] - 2026-05-04
====================

The first tagged release.

- The relay, forked from moxygen's MoQRelay. ([#16](https://github.com/openmoq/moqx/pull/16))
- [Multi-service routing](/docs/config.md#services) by authority and path. ([#58](https://github.com/openmoq/moqx/pull/58))
- [Relay peering](/docs/config.md#upstreams) through per-service upstreams. ([#80](https://github.com/openmoq/moqx/pull/80))
- [Multiple listeners](/docs/config.md#listeners), each on mvfst or picoquic. ([#109](https://github.com/openmoq/moqx/pull/109), [#111](https://github.com/openmoq/moqx/pull/111), [#119](https://github.com/openmoq/moqx/pull/119), [#135](https://github.com/openmoq/moqx/pull/135))
- TRACK_FILTER top-N track selection. ([#160](https://github.com/openmoq/moqx/pull/160), [#161](https://github.com/openmoq/moqx/pull/161), [#162](https://github.com/openmoq/moqx/pull/162), [#164](https://github.com/openmoq/moqx/pull/164), [#165](https://github.com/openmoq/moqx/pull/165), [#166](https://github.com/openmoq/moqx/pull/166), [#169](https://github.com/openmoq/moqx/pull/169))
- [HTTP admin API](/docs/config.md#admin-server). ([#34](https://github.com/openmoq/moqx/pull/34), [#46](https://github.com/openmoq/moqx/pull/46), [#118](https://github.com/openmoq/moqx/pull/118), [#146](https://github.com/openmoq/moqx/pull/146), [#220](https://github.com/openmoq/moqx/pull/220))

## Added

- [YAML config](/docs/config.md).
- [QUIC transport settings](/docs/config.md#quic-settings) per listener. ([#113](https://github.com/openmoq/moqx/pull/113), [#131](https://github.com/openmoq/moqx/pull/131))
- Upstream NEW_GROUP_REQUEST forwarding. ([#149](https://github.com/openmoq/moqx/pull/149))
- [Cache config](/docs/config.md#cache). ([#140](https://github.com/openmoq/moqx/pull/140))
- [Prometheus metrics](/docs/metrics.md). ([#49](https://github.com/openmoq/moqx/pull/49), [#93](https://github.com/openmoq/moqx/pull/93), [#130](https://github.com/openmoq/moqx/pull/130), [#137](https://github.com/openmoq/moqx/pull/137))
- Graceful shutdown on SIGTERM and SIGINT. ([#34](https://github.com/openmoq/moqx/pull/34), [#112](https://github.com/openmoq/moqx/pull/112))
- Docker images on GHCR, and a rolling snapshot release. ([#38](https://github.com/openmoq/moqx/pull/38), [#40](https://github.com/openmoq/moqx/pull/40))

## Dependencies

- moxygen [v0.1.4](https://github.com/openmoq/moxygen/releases/tag/v0.1.4)
- yaml-cpp [0.8.0](https://github.com/jbeder/yaml-cpp/releases/tag/0.8.0)
- reflect-cpp [v0.18.0](https://github.com/getml/reflect-cpp/releases/tag/v0.18.0)
