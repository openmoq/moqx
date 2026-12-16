# Targets: `relay` (default), `relay-portable` and `interop-client`. relay and
# interop-client consume the one moxygen prefix built by the `moxygen` stage, so
# the two images can never disagree about which moxygen they carry.
# relay-portable ships a release's moqx-linux-<arch>.tar.gz unchanged.
#
# ── moxygen prefix ───────────────────────────────────────────────────────
# Keyed on the pin and the build system, never on src/, so a source-only commit
# reuses this layer and only a MOXYGEN_REV bump pays for it. That is the whole
# reason moqx's sources are copied in the stage below and not this one.
FROM debian:bookworm AS moxygen

WORKDIR /src

# System libraries through the shared installer, so a new moqx dependency needs
# no second package list here. Image-only extras after it: ca-certificates for
# the configure-time downloads, libdwarf/libaio for the prebuilt proxygen link.
COPY scripts/install-system-deps.sh scripts/
RUN scripts/install-system-deps.sh \
    && apt-get install -y --no-install-recommends \
        ca-certificates libdwarf-dev libaio-dev \
    && rm -rf /var/lib/apt/lists/*

COPY cmake/ cmake/
COPY superbuild/ superbuild/

# The ladder `scripts/configure.sh --moxygen prebuilt-with-fallback` runs, driven
# here by the standalone fetch: configure.sh needs src/ and this stage must not.

# The token is a secret mount, not an ARG, which image history records. Optional —
# it only buys GitHub API rate limit (cmake/FetchMoxygenPrebuilt.cmake).
RUN --mount=type=cache,target=/root/.cache/moqx \
    --mount=type=secret,id=github_token \
    set -eu; \
    export MOQX_DEPS_CACHE=/root/.cache/moqx; \
    export GITHUB_TOKEN="$(cat /run/secrets/github_token 2>/dev/null || true)"; \
    if cmake -DOUT=/tmp/prefix -P cmake/fetch-moxygen-prebuilt.cmake; then \
        echo "==> moxygen: published prebuilt for the pin"; \
    else \
        echo "==> moxygen: no prebuilt for the pin — compiling it"; \
        cmake -S superbuild -B /tmp/sb -G Ninja; \
        CMAKE_BUILD_PARALLEL_LEVEL="$(nproc)" cmake --build /tmp/sb -j"$(nproc)"; \
        printf %s /tmp/sb/moxygen-install > /tmp/prefix; \
    fi; \
    cp -a "$(cat /tmp/prefix)" /opt/moxygen

# ── moqx ─────────────────────────────────────────────────────────────────
FROM moxygen AS builder

# The build context excludes .git, so cmake cannot derive the version here;
# CI passes it in. Empty falls back to the static project version.
ARG MOQX_VERSION_STRING=""

# PREBUILT=OFF so a prefix that failed to arrive is an error here rather than a
# silent second download that ignores the stage above.
#
# The default preset is RelWithDebInfo (-O2 -g) on purpose, so gdb can decode a
# crash in a running image down to source lines. The portable tarballs build
# Release (-O3). An optimized release image ships that tarball through
# relay-portable and skips this stage.
COPY CMakeLists.txt CMakePresets.json ./
COPY src/ src/
RUN --mount=type=cache,target=/root/.cache/moqx \
    MOQX_DEPS_CACHE=/root/.cache/moqx \
    cmake -S . -B _build --preset default \
        -DMOQX_VERSION_STRING="${MOQX_VERSION_STRING}" \
        -DMOQX_BUILD_TESTS=OFF \
        -DMOQX_MOXYGEN_PREBUILT=OFF \
        -DCMAKE_PREFIX_PATH=/opt/moxygen \
    && cmake --build _build -j$(nproc) \
    && cmake --install _build --prefix /install

# ── interop client: moxygen's own binary, no moqx in the image ───────────
# Env-driven (RELAY_URL, TESTCASE, TLS_DISABLE_VERIFY, VERBOSE) to match the
# moq-interop-runner convention, so it needs no entrypoint wrapper.
FROM debian:bookworm-slim AS interop-client

RUN apt-get update && apt-get install -y --no-install-recommends \
        libunwind8 libsodium23 libboost-context1.74.0 \
        libgoogle-glog0v6 libgflags2.2 libdouble-conversion3 \
        libevent-2.1-7 libatomic1 \
        ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY --from=moxygen /opt/moxygen/bin/moq_interop_client /usr/local/bin/moq_interop_client

# Offer only the drafts the relay accepts, newest first. A runner that sets
# MOQT_VERSIONS or passes --versions overrides this.
ENV MOQT_VERSIONS=22,18,16

# Non-root, UID 1000 by interop-runner convention.
RUN useradd -u 1000 -m interop
USER interop

ENTRYPOINT ["moq_interop_client"]

# ── relay runtime, shared by the two relay targets below ─────────────────
FROM debian:bookworm-slim AS relay-base

# ca-certificates: the system trust store, for upstream and OTLP TLS without a ca_cert.
RUN apt-get update && apt-get install -y --no-install-recommends \
        libunwind8 libsodium23 libboost-context1.74.0 \
        libgoogle-glog0v6 libgflags2.2 libdouble-conversion3 \
        libevent-2.1-7 libatomic1 \
        libc-ares2 \
        libjemalloc2 \
        ca-certificates \
        curl gettext-base \
    && rm -rf /var/lib/apt/lists/*

# Same value the binary reports, as image metadata: `docker inspect` and
# registry UIs can identify an image without pulling or running it.
# ARGs do not cross stages, so it is redeclared here.
ARG MOQX_VERSION_STRING=""
LABEL org.opencontainers.image.title="moqx" \
      org.opencontainers.image.description="C++ relay server for Media over QUIC Transport (MoQT), over QUIC and WebTransport" \
      org.opencontainers.image.version="${MOQX_VERSION_STRING}" \
      org.opencontainers.image.url="https://github.com/openmoq/moqx" \
      org.opencontainers.image.documentation="https://github.com/openmoq/moqx/blob/main/RUNNING.md#docker" \
      org.opencontainers.image.source="https://github.com/openmoq/moqx" \
      org.opencontainers.image.vendor="OpenMOQ" \
      org.opencontainers.image.licenses="Apache-2.0"

COPY docker/entrypoint.sh /usr/local/bin/entrypoint.sh
COPY docker/config.docker.yaml /usr/local/share/moqx/config.docker.yaml
RUN chmod +x /usr/local/bin/entrypoint.sh
# The default config's qlog directory: moqx exits if it can't create it, and
# the container may run as any uid.
RUN install -d -m 1777 /var/log/moqx/qlog

ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]

# ── relay-portable: a release's moqx-linux-<arch>.tar.gz, unchanged ───────
# version-release builds this when optimize is on, so the image carries the
# same optimized binary as the tarball. ADD extracts bin/ and lib/ (rpath
# $ORIGIN/../lib) under /opt/moqx; the symlinks keep entrypoint.sh's paths.
FROM relay-base AS relay-portable

ARG MOQX_PORTABLE_TARBALL
ADD ${MOQX_PORTABLE_TARBALL} /opt/moqx/
RUN test -x /opt/moqx/bin/moqx && test -x /opt/moqx/bin/moqx-issuer \
    && ln -s /opt/moqx/bin/moqx /usr/local/bin/moqx \
    && ln -s /opt/moqx/bin/moqx-issuer /usr/local/bin/moqx-issuer

# ── relay: the published moqx image. Last, so it is the default target. ──
FROM relay-base AS relay

COPY --from=builder /install/bin/moqx /usr/local/bin/moqx
COPY --from=builder /install/bin/moqx-issuer /usr/local/bin/moqx-issuer
