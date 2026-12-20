#!/usr/bin/env bash
# Build hacBrewPack (GPL-2.0) under external/. It is a tool, not a vendored
# dependency; the repository never contains it.
#
# hacBrewPack carries Mbed TLS 2.6.1, which is Apache-2.0 only; the FSF holds
# that Apache-2.0 code cannot go into a GPL-2.0 program. So it is built
# against Mbed TLS 2.16.12 instead, which is "Apache-2.0 OR GPL-2.0-or-later"
# in every file: the official release archive, checked against the SHA-256 in
# its release notes, with two settings of its own config.h turned on (see
# below; the AES-XTS hacBrewPack also needs is on by default). The copy in
# hacBrewPack's checkout is not compiled.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

SRC="$ROOT/external/hacBrewPack-src"
BIN="$ROOT/external/bin/hacbrewpack"
# A fixed commit: a release ships this binary with the source of exactly
# this commit (scripts/build-toolkit.py), as GPL-2.0 asks.
HBP_URL=https://github.com/gayhearts/hacBrewPack
HBP_COMMIT=1a5f378c1b5747c603f4a50a4a97d86cc7c05fd4
# The Mbed TLS it is built against (scripts/build-toolkit.py ships this
# archive in the source zip).
MBED_VERSION=2.16.12
MBED_URL=https://github.com/Mbed-TLS/mbedtls/archive/refs/tags/v$MBED_VERSION.tar.gz
MBED_SHA256=294871ab1864a65d0b74325e9219d5bcd6e91c34a3c59270c357bb9ae4d5c393
MBED_TAR="$ROOT/external/mbedtls-$MBED_VERSION.tar.gz"
MBED="$ROOT/external/mbedtls-src"

if [ -x "$BIN" ] && [ "$(cat "$BIN.commit" 2>/dev/null)" = "$HBP_COMMIT" ] \
        && [ "$(cat "$BIN.mbedtls" 2>/dev/null)" = "$MBED_VERSION" ]; then
    echo "hacbrewpack: already built at $BIN"
    exit 0
fi

command -v git >/dev/null || { echo "hacbrewpack: git is required" >&2; exit 1; }
command -v make >/dev/null || { echo "hacbrewpack: make is required" >&2; exit 1; }
command -v cc >/dev/null || { echo "hacbrewpack: a C compiler is required" >&2; exit 1; }
command -v curl >/dev/null || { echo "hacbrewpack: curl is required" >&2; exit 1; }
command -v sha256sum >/dev/null || command -v shasum >/dev/null ||
    { echo "hacbrewpack: sha256sum or shasum is required" >&2; exit 1; }
# SHA-256 of a file: sha256sum, or shasum where there is none (macOS before 15).
sum() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1 || shasum -a 256 "$1" | cut -d' ' -f1; }
JOBS=$(getconf _NPROCESSORS_ONLN)
# On macOS, the oldest system the shipped tools run on (the same as the
# translator's .NET 10); without it the compiler takes this computer's.
if [ "$(uname -s)" = Darwin ]; then
    export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-12.0}"
fi

mkdir -p "$ROOT/external/bin"
if [ ! -d "$SRC/.git" ]; then
    echo "hacbrewpack: fetching into external/hacBrewPack-src"
    git init --quiet "$SRC"
    git -C "$SRC" remote add origin "$HBP_URL"
fi
if [ "$(git -C "$SRC" rev-parse -q --verify HEAD 2>/dev/null)" != "$HBP_COMMIT" ]; then
    git -C "$SRC" fetch --quiet --depth 1 origin "$HBP_COMMIT"
    git -C "$SRC" checkout --quiet --force FETCH_HEAD
fi

if [ ! -f "$SRC/src/config.mk" ]; then
    cp "$SRC/src/config.mk.template" "$SRC/src/config.mk"
fi

# --- Mbed TLS -----------------------------------------------------------------
if [ ! -f "$MBED_TAR" ] || [ "$(sum "$MBED_TAR")" != "$MBED_SHA256" ]; then
    echo "hacbrewpack: fetching Mbed TLS $MBED_VERSION"
    curl -sSfL -o "$MBED_TAR.tmp" "$MBED_URL"
    if [ "$(sum "$MBED_TAR.tmp")" != "$MBED_SHA256" ]; then
        rm -f "$MBED_TAR.tmp"
        echo "hacbrewpack: the Mbed TLS archive does not have the pinned SHA-256" >&2
        exit 1
    fi
    mv -f "$MBED_TAR.tmp" "$MBED_TAR"
fi
rm -rf "${MBED:?}"
mkdir -p "$MBED"
tar -xzf "$MBED_TAR" -C "$MBED" --strip-components=1
CONFIG="$MBED/include/mbedtls/config.h"
# CMAC: hacBrewPack checks keyblob MACs with it when it derives keys from a
# keyset's encrypted keyblobs. The parameter checks: hacBrewPack calls
# mbedtls_cipher_finish without an output length, which 2.6.1 refused with
# an error and 2.16.12 checks only with MBEDTLS_CHECK_PARAMS (otherwise it
# writes through the null pointer). A failed check returns the error, as in
# 2.6.1. (-i with a suffix: GNU and BSD sed read it the same.)
sed -i.orig -e 's|^//#define MBEDTLS_CMAC_C$|#define MBEDTLS_CMAC_C|' \
    -e 's|^//#define MBEDTLS_CHECK_PARAMS$|#define MBEDTLS_CHECK_PARAMS|' \
    -e 's|^//#define MBEDTLS_PARAM_FAILED( cond ) *assert( cond )$|#define MBEDTLS_PARAM_FAILED( cond ) ((void) 0)|' \
    "$CONFIG"
rm -f "$CONFIG.orig"
for opt in MBEDTLS_CMAC_C MBEDTLS_CHECK_PARAMS MBEDTLS_CIPHER_MODE_XTS MBEDTLS_CIPHER_MODE_CTR \
        MBEDTLS_PKCS1_V21; do
    grep -q "^#define $opt\$" "$CONFIG" || {
        echo "hacbrewpack: Mbed TLS's config.h does not turn on $opt" >&2; exit 1; }
done
grep -q "^#define MBEDTLS_PARAM_FAILED( cond ) ((void) 0)$" "$CONFIG" || {
    echo "hacbrewpack: Mbed TLS's config.h does not set MBEDTLS_PARAM_FAILED" >&2; exit 1; }
make -C "$MBED" -j"$JOBS" lib >/dev/null

# --- hacBrewPack --------------------------------------------------------------
# Its own objects are rebuilt every time (they depend on the headers above).
( cd "$SRC/src" && rm -f ./*.o hacbrewpack )
make -C "$SRC/src" -j"$JOBS" hacbrewpack \
    INCLUDE="-I $MBED/include" LIBDIR="$MBED/library"
# Linked against the new Mbed TLS, not the copy in the checkout: the former
# has mbedtls_platform_zeroize, only the latter mbedtls_gf128mul_x_ble.
# (Mach-O symbol names start with an underscore.)
if command -v nm >/dev/null; then
    syms=$(nm "$SRC/src/hacbrewpack")
    if ! grep -Eq " T _?mbedtls_platform_zeroize$" <<<"$syms" \
            || grep -Eq " T _?mbedtls_gf128mul_x_ble$" <<<"$syms"; then
        echo "hacbrewpack: the binary is not linked against Mbed TLS $MBED_VERSION" >&2
        exit 1
    fi
fi
cp "$SRC/src/hacbrewpack" "$BIN.tmp"
chmod +x "$BIN.tmp"
mv -f "$BIN.tmp" "$BIN"
echo "$HBP_COMMIT" > "$BIN.commit"
echo "$MBED_VERSION" > "$BIN.mbedtls"
echo "hacbrewpack: built $BIN (commit ${HBP_COMMIT:0:12}, Mbed TLS $MBED_VERSION)"
