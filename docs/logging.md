# Logging

moqx and every layer of its stack (moxygen, fizz, wangle, mvfst, picoquic transport, and over time proxygen and folly itself) emit debug logs through **folly's XLOG framework**. A single CLI flag controls the entire stack uniformly:

```
--logging=<config-string>
```

## TL;DR

| You want… | Run this |
|---|---|
| Default quiet (just `INFO`+ from each layer) | `moqx --config c.yaml` (no flag — that's the baseline) |
| See moqx's per-subscribe/per-cache decisions | `moqx … --logging=moqx=DBG4` |
| Trace one MoQ session class | `moqx … --logging=moxygen.MoQSession=DBG4` |
| QUIC, all stacks | `moqx … --logging=quic=DBG1` |
| picoquic internal events | `moqx … --logging=quic.picoquic=DBG3` |
| mvfst | `moqx … --logging=quic.mvfst=DBG2` |
| Crank everything (firehose) | `moqx … --logging=DBG4` |
| Log to a file as well as stderr | `moqx … --logging=INFO:default:file --log-handler=file=file:path=/var/log/moqx/moqx.log` (see [Handlers](#handlers)) |
| Send the log to an OpenTelemetry collector | `moqx … --logging=INFO:default:otel --log-handler=otel=otlp:endpoint=http://collector:4318/v1/logs` (see [OTLP handler](#otlp-handler)) |

The bare-level form (`--logging=INFO`, `--logging=DBG4`) is shorthand for `--logging=.=INFO`. Both work. Use `--log-handler=…` for output/async settings; both flags can be repeated and moqx combines them, so you never have to shell-quote `;`.

## Config string grammar

A config string has up to two blocks separated by a single semicolon:

```
<categories-block> ; <handler-block>
```

Inside each block, items are comma-separated:

| | Separator | Example |
|---|---|---|
| Between category specs | `,` | `moqx=DBG4,moxygen=DBG3,quic=INFO` |
| Cats block ↔ handler block | `;` (exactly one) | `.=INFO;default:async=false` |
| Between handler options | `,` | `default:async=true,sync_level=WARN` |

- `CATEGORY=LEVEL` — sets the threshold for that category and all its children. `.` (single dot) is the root.
- A bare level (no `=`) in the categories block — shorthand for `.=LEVEL`. `--logging=DBG4` ≡ `--logging=.=DBG4`.
- `CATEGORY=LEVEL:HANDLER:HANDLER` — also sets the handlers of the category, replacing the ones it had.
- `default:option=value` — handler options (async, sync_level, etc.).
- `NAME=TYPE:option=value` — define a handler, or replace one, such as `default`. The types are `stream`, `file` and `otlp`; see [Handlers](#handlers).

### `--logging` and `--log-handler` — two flags

Because `;` is a shell command separator, putting it in a single `--logging` value would need quoting. moqx splits the grammar into two flags so neither needs quotes, and both can be repeated:

| Flag | What it accepts | Multiples joined with |
|---|---|---|
| `--logging` | category specs (folly-native) | `,` |
| `--log-handler` | handler configs (moqx-specific) | `;` |

```bash
moqx --logging=INFO --logging=moxygen=DBG4 --log-handler=default:async=false
```

becomes the composite `INFO,moxygen=DBG4;default:async=false` before folly sees it. `--log-handler` is moqx-only; standalone moxygen binaries take the single quoted form.

### Environment variables (no command line)

When you can't pass flags — a container image's fixed `ENTRYPOINT`, a systemd
unit, a `docker run` — set the level via the environment instead:

| Var | Owner | Notes |
|---|---|---|
| `MOQX_LOGGING` | moqx | The knob to reach for. Same grammar as `--logging` (`DBG2`, `INFO,quic=WARN`, even `<cats>;<handlers>`). No shell-quoting worries — it's an env value. |
| `FOLLY_LOGGING` | folly | folly's own var (`folly::Init` reads it). Works, but it's not moqx-namespaced. |

`MOQX_LOGGING` is a thin alias: on startup moqx copies it into `FOLLY_LOGGING`
(before `folly::Init`) **only if `FOLLY_LOGGING` isn't already set**. So the full
precedence, lowest to highest:

```
compiled-in default  <  MOQX_LOGGING  <  FOLLY_LOGGING  <  --logging flag
```

i.e. a `--logging=…` flag overrides any env var, and an explicit `FOLLY_LOGGING`
overrides `MOQX_LOGGING`. In the Docker image, `MOQX_LOGGING` is the documented knob
(`docker run -e MOQX_LOGGING=DBG2 …`, or `MOQX_LOGGING=` in `docker/.env`).

## The category hierarchy

Each XLOG call derives its category from the source file path at compile time, with build-system prefix stripping. `--logging=<category>=<level>` then targets a category and its children.

**Setting the root works today** (`--logging=DBG2`, `--logging=WARN`, etc.) — that's how you crank or quiet the entire stack.

**Per-category targeting is currently inconsistent across the stack.** Each layer (moqx, moxygen, fizz, wangle, mvfst) has its own `FOLLY_XLOG_STRIP_PREFIXES` set when it was compiled, and those prefixes don't always reduce the source paths to short names. Empirically:

- moqx's own sources land under the `moqx.*` prefix in build configurations where `-fmacro-prefix-map=src=moqx` is applied (see `CMakeLists.txt`).
- moxygen sources currently land under the full absolute build path (e.g. `home.…moqx.deps.moxygen.moxygen.MoQServer`) because moxygen's strip-prefix references moqx's source root rather than moxygen's.
- The QUIC stacks (mvfst, picoquic) similarly carry compile-time-specific prefixes.

Until the cross-project category derivation is normalized (tracked as a follow-up to [#339](https://github.com/openmoq/moqx/issues/339)), the reliable operational pattern is:

```bash
--logging=DBG2          # everything at DBG2 (works regardless of category prefixes)
--logging=WARN          # mute everything to WARN
--logging=INFO,quic=WARN   # bare-level root + a coarse subtree mute
```

Coarse subtree mutes like `quic=WARN` work whenever the actual category starts with that prefix — they're the safest per-layer knob today.

moq-fabric's own log lines go to the `moq-fabric` category, with the library's file and line. A `name=LEVEL` spec can make a category more verbose than its parent but not quieter, so quiet it with `:=`, which stops it inheriting the root's level:

```bash
--logging=moq-fabric:=WARN   # only moq-fabric's warnings and errors
```

**Discovering the actual category for a log line:** moqx's default handler uses folly's `GlogStyleFormatter`, which shows `file:line` but not the category name. A follow-up issue tracks adding a category-aware formatter option so operators can see categories at runtime.

## Severity ladder

```
DBG9  …  DBG1  DBG0  →  INFO  WARN  ERR  CRITICAL  DFATAL  FATAL
 1990     1998  1999    2000  3000  4000  5000      ~∞       ~∞
```

`DBG0` is the *least* verbose debug level (just below INFO); `DBG9` is the most verbose. The convention across the stack:

| level | what it means | steady-state frequency |
|---|---|---|
| `FATAL` / `CRITICAL` | Unrecoverable, abort (`XCHECK` failures, `XLOG(FATAL)`) | Never |
| `ERR` | Actionable error logged | Rare |
| `WARN` | Unexpected but handled | Occasional |
| `INFO` | State transitions (session connect/disconnect, subscribe accepted, ALPN negotiated) | Per-event |
| `DBG1`–`DBG2` | Per-request / per-session detail | When debugging |
| `DBG3`–`DBG5` | Per-packet / per-object detail | Deep tracing |
| `DBG6`–`DBG9` | Byte-level, executor tasks, queue stats | Forensic |

If you see `ERR` in steady state, file a bug. Steady `WARN` hints at an edge case the system is handling.

## The compile-time baseline

Set in [`src/main.cpp`](../src/main.cpp) via `FOLLY_INIT_LOGGING_CONFIG(...)`. Today's baseline:

```cpp
FOLLY_INIT_LOGGING_CONFIG(".=INFO;default:async=true,sync_level=WARN");
```

- `.=INFO` — root at INFO.
- `default:async=true` — the default handler runs asynchronously: writes go onto a queue, a background thread drains them. Per-packet `DBG3` doesn't degrade relay throughput.
- `sync_level=WARN` — lines at WARN+ bypass the queue and write synchronously, so they survive crashes. DBG lines are best-effort.

Runtime `--logging` / `--log-handler` and the `FOLLY_LOGGING` env var **merge** into this baseline (folly uses `LoggerDB::updateConfig`, not reset). So `--logging=DBG4` raises the root level but leaves `async=true,sync_level=WARN` in place. To change the handler, use `--log-handler=…`.

Different binaries can ship different defaults — edit `FOLLY_INIT_LOGGING_CONFIG` in `src/main.cpp`, or define it via `target_compile_definitions(moqx PRIVATE FOLLY_INIT_LOGGING_CONFIG=\"...\")` in CMake. The baseline doesn't strip out call sites; every `XLOG(DBG9)` is still compiled in. Separately, the **category-name derivation** *is* compile-time — `FOLLY_XLOG_STRIP_PREFIXES` in [`CMakeLists.txt`](../CMakeLists.txt) rewrites `__FILE__` so `src/MoqxRelay.cpp` becomes `moqx.MoqxRelay`.

## Common operator patterns

| Scenario | Command |
|---|---|
| Quiet (default) | `moqx --config c.yaml` |
| Trace one class | `moqx … --logging=moxygen.MoQSession=DBG4` |
| Trace a whole layer | `moqx … --logging=moqx=DBG4` |
| Trace a connection across the stack | `moqx … --logging=DBG2` |
| Mute QUIC, keep app | `moqx … --logging=INFO,quic=WARN` |
| Multi-layer session investigation | `moqx … --logging=INFO,moqx.MoqxRelay=DBG3,moxygen.MoQSession=DBG3,quic=DBG1` |
| Log to a file as well | `moqx … --logging=INFO:default:file --log-handler=file=file:path=/var/log/moqx/moqx.log` |
| Log to file (stderr redirect) | `moqx … 2>> /var/log/moqx.log` |
| Disable async (durable, slower) | `moqx … --log-handler=default:async=false` |
| Via env var (systemd / Docker / k8s) | `FOLLY_LOGGING=.=INFO,moqx=DBG2 moqx --config c.yaml` |

CLI flags win over the env var if both are set.

## Handlers

A handler writes the messages of the categories it is attached to. moqx registers three handler
types:

| Type | Writes to |
|---|---|
| `stream` | stderr or stdout. The `default` handler is a `stream` handler on stderr. |
| `file` | A file, opened in append mode. |
| `otlp` | An OpenTelemetry collector, over OTLP/HTTP. See [OTLP handler](#otlp-handler). |

The logging config comes only from the command line and the environment; the admin API cannot
change it. A `file` handler opens its path with the relay's own permissions, so the user the
relay runs as, file permissions and mounts decide what it can write.

To add a handler, define it with `--log-handler=NAME=TYPE:OPTION=VALUE,…` and attach it to a
category with `CATEGORY=LEVEL:HANDLER:HANDLER`. A category's handler list replaces the one it
had, so list `default` too, or the messages stop going to stderr:

```bash
# stderr and a file
moqx --config c.yaml --logging=INFO:default:file \
  --log-handler=file=file:path=/var/log/moqx/moqx.log,async=true

# stderr and an OpenTelemetry collector
MOQX_OTLP_HEADERS='authorization=Bearer <token>' \
moqx --config c.yaml --logging=INFO:default:otel \
  --log-handler=otel=otlp:endpoint=https://collector.example:4318/v1/logs,headers_env=MOQX_OTLP_HEADERS
```

The same in one environment variable:

```bash
MOQX_LOGGING='INFO:default:otel;otel=otlp:endpoint=http://collector:4318/v1/logs'
```

A `file` handler takes the `stream` handler's options (`async`, `sync_level`, `formatter` and
so on) and `path`. It does not rotate the file. Shell, systemd or container redirection of
stderr still works:

```bash
moqx --config c.yaml 2>> /var/log/moqx.log         # shell
StandardError=append:/var/log/moqx.log              # systemd unit
```

### OTLP handler

An `otlp` handler sends each message as an OpenTelemetry log record, in batches of OTLP/HTTP
JSON POSTs. It is a folly `StandardLogHandler` whose writer is an async log writer: logging
threads queue the formatted record, folly's writer thread hands what has queued to the handler's
own export thread, and that thread sends, one POST at a time.

| Option | Default | Meaning |
|---|---|---|
| `endpoint` | required | OTLP/HTTP logs URL, `http://` or `https://`, such as `http://collector:4318/v1/logs`. |
| `headers_env` | none | The name of an environment variable that holds the request headers as `name=value,name2=value2`, the format of `OTEL_EXPORTER_OTLP_HEADERS`. Names and values are percent-decoded. The headers are not an option themselves, since command-line flags show in `ps`. |
| `ca_cert` | system trust store | PEM CA bundle that verifies an `https://` collector instead of the system trust store, as for the access log's [`otlp.ca_cert`](config.md#sinks). |
| `client_cert`, `client_key` | none | PEM files with the certificate chain and its unencrypted private key for an `https://` collector that asks for a client certificate. Set both. As for the access log's [`otlp.client_cert`](config.md#otlp-sinks), a renewed pair takes effect without a restart. |
| `timeout_ms` | `5000` | Time limit for one POST, including the connection. |
| `batch_records` | `512` | Most messages in one POST. A drop report, when there is one, goes in the same POST as one more record. |
| `flush_ms` | `1000` | After a POST that sent fewer than `batch_records` messages, how long the handler waits for more before the next. |
| `max_buffer_size` | `67108864` (64 MB) | Bytes of records waiting to be sent, as for folly's `file` handler. |
| `level` | none | folly's handler option: the least severe level this handler sends, such as `WARN`. The category levels still apply. |

An unknown option, a missing `endpoint`, an unset `headers_env` variable or a certificate or key
file that does not load stops the relay at startup with an error. The handler refuses `sync_level`, which on
folly handlers writes messages at or above a level synchronously: here that would make the
logging thread wait for the collector. It also refuses `formatter`, since it writes its own
records.

Each record has:

- `timeUnixNano`, the time the message was logged, and `body`, the message text.
- `severityNumber` and `severityText`: `DBG3` and more verbose are `DEBUG` (5), `DBG2` is 6,
  `DBG1` is 7, `DBG0` is 8, `INFO` is `INFO` (9), `WARN` is `WARN` (13), `ERR` is `ERROR` (17),
  and `CRITICAL`, `DFATAL` and `FATAL` are `FATAL` (21).
- Attributes `code.filepath`, `code.lineno`, `code.function` (when known), `thread.id` and
  `log.category`, the folly category, such as `moqx.MoqxRelay`.

The scope is `moqx.log`. The resource carries `service.name` (`moqx`), `service.instance.id`
(the relay ID), `service.version`, `host.name`, `moqx.boot_id` and the access log
[`vars`](config.md#loggingaccess_log). These are the access log's resource attributes, so the two
streams can be joined on `moqx.boot_id`.

The relay ID and `vars` are known only once the config file is loaded, after the logging config.
Until then the handler holds messages and sends nothing. A flush sends them without
`service.instance.id`, as happens when the relay exits before the config loads, for example on a
config error.

Logging never waits for the collector. A message that arrives while `max_buffer_size` bytes of
records are waiting is dropped. While the collector is unreachable or answers `429`, `502`, `503`
or `504`, the handler retries the batch, after 1 s and then doubling to 30 s, or after
`Retry-After`. Another error response drops the batch. A `WARN` record in the handler's own
output counts the messages dropped since the last one. It has `eventName` `LOG_DROPPED`,
`log.category` `moqx.logging.otlp` and the count in the attribute `dropped`, the same event name
and attribute as the access log's [`LOG_DROPPED`](config.md#otlp-sinks) records, so one
collector rule can match both. Messages that the handler's own sending logs, such as the HTTP
client's, are not sent through it.

When every POST has failed for 60 seconds, a `WARN` message with the endpoint and the last error
goes to the other handlers, such as `default`, at most once a minute, and an `INFO` message when
a POST succeeds again.

A flush, which folly runs on `FATAL`, and shutdown cut every wait short, but let a POST that is
already running finish, up to `timeout_ms`. A batch that then fails is dropped. If it failed
in a way that would otherwise be retried (a timeout, a connection error, or a 429, 502, 503 or
504), the other batches of that flush are dropped without a POST, so a flush takes at most about
`timeout_ms` when the collector is down or overloaded. A batch the collector refuses does not
stop the others.

### Shipping stderr

Some lines never reach an `otlp` handler: the fatal signal handler's crash dump, which it writes
straight to stderr, and anything logged before the handler starts or after it stops. Keep
stderr, and let an [OpenTelemetry Collector](https://opentelemetry.io/docs/collector/) ship it
alongside the OTLP records:

- Under systemd, stderr goes to the journal, and the Collector's `journald` receiver reads it
  (`units: [moqx.service]`).
- With stderr redirected to a file, or in a container whose runtime writes logs to files, the
  `filelog` receiver reads it. A crash dump is many lines, so set `multiline.line_start_pattern`
  to the start of a log line, such as `'^[VIWECF]\d{4} '`, to keep each dump with the line
  before it.

At startup the relay logs one `INFO` line with its `relay_id` and `boot_id`. Join stderr to the
access log and the OTLP records on those.

## qlog (separately, for structured QUIC analysis)

XLOG and qlog have different jobs:

- **XLOG** is the ad-hoc operator/dev surface — code-embedded clues, controlled by `--logging`. Good for "what just went wrong."
- **qlog** is the IETF-standard structured QUIC log — JSON consumed by external tooling like [qvis](https://qvis.quictools.info/) for packet timelines, congestion control, stream events. Good for "trace a single session" investigations.

Independent channels — enabling one doesn't suppress the other.

qlog covers mvfst listeners only; picoquic listeners write none. Setting a directory enables it:

```yaml
logging:
  qlog:
    dir: /var/log/moqx/qlog
    sample_rate: 0   # fraction of all new connections; 0 = on-demand captures only
```

Each connection's file is `<dir>/<dcid>.qlog`, where `dcid` is the client's original destination connection ID. Every logged event is serialized on the connection's IO thread, so keep `sample_rate` low on a loaded relay and prefer on-demand captures.

### On-demand capture

With a directory set, the admin API qlogs the next N new connections:

```bash
curl -X POST 'localhost:8000/qlog/capture?count=2&seconds=60&mode=cc'   # arm
curl localhost:8000/qlog/capture                                        # status + newest files
curl -o c.qlog 'localhost:8000/logs?connection_id=<id>&type=qlog'       # fetch one
curl -X DELETE localhost:8000/qlog/capture                              # disarm
```

- `count` (default 1, max 64) and `seconds` (default 60, max 600) bound the capture.
- Arming while a capture is in progress returns 409. `replace=1` replaces the capture configuration; connections already being captured keep logging.
- `mode=cc` (default) keeps congestion control, RTT, loss and pacing events and drops per-packet and per-stream events. `mode=full` keeps everything; use it for short windows.
- Each captured connection logs `qlog capture: connection <id> (<mode>)` at INFO, so captures line up with the rest of the relay log.
- `GET /qlog/capture` lists the newest 100 qlog files by connection ID. It scans at most 10,000 directory entries; `"truncated": true` means it stopped early and may have missed newer files.

Open the files in [qvis](https://qvis.quictools.info/); it parses them in the browser.

## Troubleshooting

**Set `--logging=foo=DBG4`, see no extra output.** Category doesn't exist by that exact name. Run `--logging=DBG0` briefly to see what folly emits; you probably want `moxygen.foo` or `moqx.foo`.

**Output garbled / missing newlines.** Async logger lines can interleave with raw `printf` from non-XLOG C deps. `--log-handler=default:async=false` confirms whether that's the cause.

**`INFO`-level chatter at very high rates.** Per-request events should be `DBG1`–`DBG2`. If a layer is chattering at `INFO`, file a bug — it's a misleveled call site.

**`WARN`/`ERR` vanish on crash.** The baseline forces `sync_level=WARN` so this shouldn't happen. If you've overridden with `default:sync_level=ERR` or `async=true` without a sync level, queued lines won't flush.

**Per-file levels not taking effect.** Use the stripped category, not the absolute path: `moxygen/MoQSession.cpp` → `moxygen.MoQSession`.

## Reference

- folly logging docs: `folly/logging/docs/` (Overview.md, LogLevels.md, Config.md, LogCategories.md, LogHandlers.md, Usage.md) in folly's source tree.
- moqx baseline: `src/main.cpp` — search for `FOLLY_INIT_LOGGING_CONFIG`.
- Master spec: [openmoq/moqx#339](https://github.com/openmoq/moqx/issues/339).
