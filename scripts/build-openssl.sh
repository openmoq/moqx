#!/usr/bin/env bash
# build-openssl.sh — build the OpenSSL pinned in cmake/dependencies.cmake as
# static libraries, for Linux tarballs that carry their own.
#
# Usage: build-openssl.sh PREFIX
#   PREFIX must be new or empty. Export OPENSSL_ROOT_DIR=PREFIX before
#   scripts/configure.sh; the moxygen and moqx builds both read it.
# Env: CC and CFLAGS, as OpenSSL's Configure reads them.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

die() { echo "build-openssl.sh: $*" >&2; exit 1; }
[[ $# -eq 1 && "$1" != -* ]] || die "usage: build-openssl.sh PREFIX"
[[ "$(uname)" == Linux ]] || die "Linux only"

pin() { cmake -DPIN="$1" -P "$ROOT/cmake/print-pin.cmake"; }
VERSION="$(pin MOQX_OPENSSL_VERSION)"
SHA256="$(pin MOQX_OPENSSL_SHA256)"

mkdir -p "$1"
PREFIX="$(cd "$1" && pwd)"
[[ -z "$(ls -A "$PREFIX")" ]] || die "$PREFIX is not empty"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

TARBALL="openssl-$VERSION.tar.gz"
curl -fsSL --retry 5 --retry-all-errors -o "$TARBALL" \
  "https://github.com/openssl/openssl/releases/download/openssl-$VERSION/$TARBALL"
echo "$SHA256  $TARBALL" | sha256sum -c -
tar xzf "$TARBALL"
cd "openssl-$VERSION"

# Debian's and Ubuntu's paths, where the relay finds the host's CA certificates,
# openssl.cnf and provider modules.
LIBDIR="/usr/lib/$(uname -m)-linux-gnu"
./Configure no-shared no-tests no-apps no-docs -fno-omit-frame-pointer \
  --prefix=/usr --libdir="$LIBDIR" --openssldir=/usr/lib/ssl
make -s -j "$(nproc)" build_libs
make -s install_dev DESTDIR="$WORK/stage"

mkdir "$PREFIX/lib"
cp -a "$WORK/stage/usr/include" "$PREFIX/"
cp "$WORK/stage$LIBDIR"/lib{ssl,crypto}.a "$PREFIX/lib/"
echo "OpenSSL $VERSION installed to $PREFIX"
