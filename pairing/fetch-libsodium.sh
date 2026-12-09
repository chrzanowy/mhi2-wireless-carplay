#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Fetches libsodium at a pinned release, checks its sha256, builds a static library for the HOST into build/sodium (build/ is not committed).
# The licence (ISC) is kept in vendor/libsodium-LICENSE. Needs curl (or wget), tar, make and a C compiler.
# Cross-build for the unit (not done yet): same tarball, ./configure --host=<qnx armv7 triplet> --disable-shared --enable-minimal, see README.
set -eu
VER=1.0.20
SHA256=ebb65ef6ca439333c2bb41a0c1990587288da07f6c7fd07cb3a18cc18d30ce19
URL="https://download.libsodium.org/libsodium/releases/libsodium-$VER.tar.gz"
H=$(cd "$(dirname "$0")" && pwd)
B="$H/build"
mkdir -p "$B/dl" "$B/src"
T="$B/dl/libsodium-$VER.tar.gz"
if [ ! -f "$T" ]; then
    if command -v curl >/dev/null; then curl -fsSL -m 300 -o "$T.part" "$URL"; else wget -q -T 300 -O "$T.part" "$URL"; fi
    mv "$T.part" "$T"
fi
if command -v sha256sum >/dev/null; then got=$(sha256sum "$T" | cut -d' ' -f1); else got=$(shasum -a 256 "$T" | cut -d' ' -f1); fi
if [ "$got" != "$SHA256" ]; then echo "fetch-libsodium: sha256 mismatch ($got), file removed" >&2; rm -f "$T"; exit 1; fi
rm -rf "$B/src/libsodium-$VER"
tar -xzf "$T" -C "$B/src"
cmp -s "$B/src/libsodium-$VER/LICENSE" "$H/vendor/libsodium-LICENSE" || { echo "fetch-libsodium: licence file differs from vendor/libsodium-LICENSE" >&2; exit 1; }
( cd "$B/src/libsodium-$VER" && ./configure --prefix="$B/sodium" --disable-shared >"$B/configure.log" 2>&1 && make -j4 >"$B/make.log" 2>&1 && make install >"$B/install.log" 2>&1 ) \
    || { echo "fetch-libsodium: build failed, see $B/*.log" >&2; exit 1; }
echo "libsodium $VER built into $B/sodium"
