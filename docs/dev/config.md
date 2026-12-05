# Config System

For user-facing configuration reference, see [docs/config.md](../config.md).

## Overview

Config goes through three stages:

```
YAML file  →  ParsedConfig  →  resolveConfig()  →  Config (via ResolvedConfig)
               (Loader.h)       (ConfigResolver.h)    (Config.h)
```

1. **Load & parse** — `loadConfig()` reads a YAML file and deserializes it into `ParsedConfig` structs using reflect-cpp (`rfl::yaml::read`). This handles syntax and type checking. Optional `strict` mode rejects unknown fields.

2. **Validate & resolve** — `resolveConfig()` takes a `ParsedConfig` and applies semantic validation (e.g. "port must be non-zero", "cert required when not insecure"). It transforms the parsed representation into the final `Config` types and collects warnings for non-fatal issues.

3. **Use** — The rest of the codebase only sees `Config` (and its nested types like `ListenerConfig`, `CacheConfig`). These are plain C++ structs with no reflect-cpp dependency.

The split between `ParsedConfig` and `Config` exists because the YAML-facing shape (flat fields, optionals, description annotations) differs from what the application needs (e.g. `folly::SocketAddress`, `std::variant<Insecure, TlsConfig>`).

`loadAndResolveConfig(configPath, strictConfig)` (`ConfigInit.h`) is the shared entry point that runs stages 1 and 2 back to back: `loadConfig()` (exceptions are caught) followed by `resolveConfig()`. It does no printing and never exits; on failure it returns `folly::Expected` holding a `std::vector<std::string>` of error lines. A load or resolve failure yields a single message. With `strictConfig` (`--strict_config`), any warning collected by `resolveConfig()` is also treated as an error: the result is a header line (`Config warnings treated as errors (--strict_config):`) followed by one entry per warning. Without strict mode, warnings are kept in `ResolvedConfig::warnings`. `handleConfigSubcommand()` calls it and does the printing/exit-code handling (`validate-config` prints the warnings and `Config is valid.`).

## Key files

| File | Role |
|---|---|
| `src/config/loader/ParsedConfig.h` | YAML-facing config structs with `rfl::Description` annotations |
| `src/config/Config.h` | Final config types used by the application |
| `src/config/ResolvedConfig.h` | `ResolvedConfig` — wraps `Config` + warnings |
| `src/config/loader/Loader.h` | `loadConfig()`, `generateSchema()` |
| `src/config/Loader.cpp` | Load & parse implementation |
| `src/config/loader/ConfigResolver.h` | `resolveConfig()` |
| `src/config/ConfigResolver.cpp` | Validation & resolution logic |
| `src/config/loader/ConfigInit.h` | CLI subcommand handling (`validate-config`, `dump-config-schema`) and `loadAndResolveConfig()` |
| `src/config/ConfigInit.cpp` | Subcommand orchestration; shared load-and-resolve step (`loadAndResolveConfig()`) |
| `src/config/loader/StringLiteral.h` | Compile-time string utilities for descriptions |
| `config.example.yaml` | Example config file |
| `config.schema.json` | Generated JSON schema, checked by `ConfigSchema.CommittedSchemaIsCurrent` |

## How to add a new config field

### 1. Add to `ParsedConfig` (`src/config/loader/ParsedConfig.h`)

Add a field to the appropriate `Parsed*Config` struct. Every field is wrapped in `rfl::Description<"...", T>` which serves double duty: the string becomes the JSON schema description, and the type `T` is what gets deserialized from YAML.

```cpp
struct ParsedCacheConfig {
  rfl::Description<"Enable relay cache", std::optional<bool>> enabled;
  rfl::Description<"Max cached tracks, ignored when disabled", std::optional<uint32_t>> max_tracks;
  // New field:
  rfl::Description<"Max cached groups per track, ignored when disabled", std::optional<uint32_t>> max_groups_per_track;
};
```

Use `std::optional<T>` for fields that can be omitted in the YAML file:

```cpp
rfl::Description<"Optional timeout in ms", std::optional<uint32_t>> timeout_ms;
```

Field names use `snake_case` — reflect-cpp maps them directly to YAML keys.

**Accessing values:** `rfl::Description` wraps the inner type, accessed via `.value()`. For `std::optional` fields that's two levels: `field.value()` returns the `std::optional`, then `.value()` or `.value_or()` unwraps it.

### 2. Add to `Config` (`src/config/Config.h`)

Add the corresponding field to the final config struct. Use concrete types — no reflect-cpp wrappers, no optionals (resolve defaults in step 3).

```cpp
struct CacheConfig {
  size_t maxCachedTracks; // 0 when cache disabled
  // New field:
  size_t maxCachedGroupsPerTrack;
};
```

### 3. Validate and resolve (`src/config/ConfigResolver.cpp`)

In `resolveConfig()`:
- Add validation rules to the validation section (push errors/warnings as needed).
- Map the parsed field to the final `Config` field in the resolution section.

```cpp
// Validation
if (parsed.max_groups_per_track.value().value_or(0) == 0) {
  errors.push_back("cache.max_groups_per_track must be >= 1");
}

// Resolution
CacheConfig cacheConfig{
    .maxCachedTracks = parsed.max_tracks.value().value_or(0),
    .maxCachedGroupsPerTrack = parsed.max_groups_per_track.value().value_or(1),
};
```

A resolved list can be empty only because the field was omitted, so give "omitted"
its meaning there and make validation reject an explicit `[]`. The auth claim lists
work this way: with `audiences` empty the relay rejects any token carrying `aud`,
while with `issuers` empty it does not check `iss`.

A numeric setting where `0` means "off" takes its default only when the field is
omitted, so resolve it with `value_or(<default>)` and let an explicit `0` through.
`auth.min_revalidation_interval_seconds` works this way (default 10).

When a new field has a default, a rule that compares it with another field should
check only a value the operator wrote, or an upgrade can reject a config that was
valid before. `auth.dpop_token_type` (default 17) must differ from `token_type`
only when it is set.

### 4. Serialize it (`src/config/ConfigSerializer.h`)

Add the field to the matching `serialize*()` helper. This walk is the single
source of truth the `/config` admin endpoint dumps (and any future YAML/log
dump) — it's format-agnostic and calls back into a `ConfigSink`, so you only
add the field once regardless of output format.

```cpp
inline void serializeCache(ConfigSink& s, const CacheConfig& c) {
  s.beginObject("cache");
  s.uintField("max_cached_groups_per_track", c.maxCachedGroupsPerTrack); // new field
  ...
```

If you forget, `test/config/ConfigSerializerTest.cpp` fails to compile: a
`rfl::num_fields` static_assert pins each struct's field count, so adding a
field breaks the build until you bump the count and update the serializer.
Redact secrets (e.g. HMAC keys) here — the serializer emits `"<redacted>"` so
no sink can leak them.

### 5. Update `config.example.yaml` and `config.schema.json`

Add the new field with a comment explaining it.

Regenerate `config.schema.json`: `moqx dump-config-schema > config.schema.json`.
`ConfigSchema.CommittedSchemaIsCurrent` fails while it is stale.

### 6. Adding a new config section

If you need a new top-level section (not just a field), also:
- Create a new `Parsed*Config` struct in `ParsedConfig.h` and add it to `ParsedConfig`.
- Create a new final struct in `Config.h` and add it to `Config`.
- Handle it in `resolveConfig()`.
- Add a `serialize*()` helper in `ConfigSerializer.h` and a field-count assert in `ConfigSerializerTest.cpp`.

## reflect-cpp notes

- We use reflect-cpp v0.22.0 for YAML deserialization and JSON schema generation.
- `rfl::Description<"text", T>` annotates fields for schema generation. Access the inner value with `.value()`.
- `rfl::yaml::read<T>()` deserializes; `rfl::yaml::read<T, rfl::NoExtraFields>()` for strict mode.
- `rfl::json::to_schema<T>()` generates JSON schema from the type structure.
- Compile-time string utilities in `StringLiteral.h` help build description strings from constants.
