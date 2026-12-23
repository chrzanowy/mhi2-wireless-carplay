#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Wireless CarPlay: cross-build airplayd (route B receiver) for MU1161 (QNX 6.5 ARMv7), statically linked against libsodium and the
# codecs (libopus, FAAD2), with pairing/, cluster/ (pmcp-contract producer), audio/ (incl. sink_nvaudio) and the MFi signer of
# wlcpd/ (auth_signer = mfi, the QNX default). Built twice from scratch; both builds must be byte-identical.
#
#   build.sh <out dir>
#
# Needs docker with the qnx65-armv7-toolchain:8.5 image (as wlcpd/build.sh). OUT must not exist. The pinned tarballs are taken from
# pairing/build/dl and audio/build/dl when present, else downloaded into <out>/dl; their sha256 and licence files are checked in the
# container. The source tree is mounted read-only; everything is built in the container's own /tmp. Result: <out>/airplayd plus the
# sha256, size, NEEDED libraries and ELF header lines on stdout, and <out>/sodium-configure.txt (the configure flags used). Copy
# to prebuilt/ and SHA256SUMS on purpose; nothing here installs anything.
#   libsodium 1.0.20: its own configure (--host, static, --enable-minimal), only libsodium.a is used.
#   codecs: audio/fetch-codecs.sh --offline with the QNX compiler (fixed file lists, no configure).
set -euo pipefail

OUT=${1:?out dir}
H=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=qnx65-armv7-toolchain:8.5
SODIUM_TGZ=libsodium-1.0.20.tar.gz
SODIUM_URL=https://download.libsodium.org/libsodium/releases/$SODIUM_TGZ
OPUS_TGZ=opus-1.5.2.tar.gz
OPUS_URL=https://downloads.xiph.org/releases/opus/$OPUS_TGZ
FAAD_TGZ=faad2-2.11.4.tar.gz
FAAD_URL=https://github.com/knik0/faad2/archive/refs/tags/2.11.4.tar.gz

fail() { echo "FAIL: $*" >&2; exit 1; }
[ ! -e "$OUT" ] || fail "out dir exists: $OUT"
mkdir -p "$OUT/dl"
OUT=$(cd "$OUT" && pwd)

get() {   # FILE LOCAL-DIR URL (the hash is checked in the container)
    if [ -f "$2/$1" ]; then cp "$2/$1" "$OUT/dl/$1"
    else curl -fsSL -m 300 -o "$OUT/dl/$1" "$3" || fail "download of $1 failed"; fi
}
get "$SODIUM_TGZ" "$H/pairing/build/dl" "$SODIUM_URL"
get "$OPUS_TGZ" "$H/audio/build/dl" "$OPUS_URL"
get "$FAAD_TGZ" "$H/audio/build/dl" "$FAAD_URL"

for n in 1 2; do
    mkdir "$OUT/build$n"
    docker run --rm --platform=linux/amd64 -v "$H":/w:ro -v "$OUT/dl":/dl:ro -v "$OUT/build$n":/out -w /tmp "$IMAGE" bash -c '
set -e
export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH QNX_HOST=/opt/qnx650/host/linux/x86 QNX_TARGET=/opt/qnx650/target/qnx6
P=arm-unknown-nto-qnx6.5.0eabi
B=/tmp/b
mkdir -p $B/src $B/mfi
log() { echo "[build] $*" >&2; }

# ---- libsodium (static, minimal)
echo "ebb65ef6ca439333c2bb41a0c1990587288da07f6c7fd07cb3a18cc18d30ce19  /dl/libsodium-1.0.20.tar.gz" | sha256sum -c --quiet
tar -xzf /dl/libsodium-1.0.20.tar.gz -C $B/src
cmp -s $B/src/libsodium-1.0.20/LICENSE /w/pairing/vendor/libsodium-LICENSE || { echo "libsodium licence differs" >&2; exit 1; }
SCONF="--host=$P --prefix=$B/sodium --disable-shared --enable-static --enable-minimal --disable-ssp --disable-pie --disable-asm"
# -include stddef.h: with this QNX 6.5 sysroot <stddef.h> after <limits.h> does not define size_t (as noted in airplayd_main.c)
SCFLAGS="-O2 -include stddef.h"
echo "./configure $SCONF CC=$P-gcc CFLAGS=\"$SCFLAGS\"" > /out/sodium-configure.txt
log "libsodium: configure $SCONF"
( cd $B/src/libsodium-1.0.20 && ./configure $SCONF CC=$P-gcc AR=$P-ar RANLIB=$P-ranlib CFLAGS="$SCFLAGS" >$B/sodium-configure.log 2>&1 \
    && make -j4 >$B/sodium-make.log 2>&1 && make install >$B/sodium-install.log 2>&1 ) \
    || { for l in $B/sodium-*.log; do tail -n 30 $l >&2; done; exit 1; }

# ---- codecs: fetch-codecs.sh on a copy (it writes next to itself), offline with the pinned tarballs
mkdir -p $B/audio/build/dl
cp -r /w/audio/fetch-codecs.sh /w/audio/codec-config /w/audio/vendor $B/audio/
cp /dl/opus-1.5.2.tar.gz /dl/faad2-2.11.4.tar.gz $B/audio/build/dl/
CC=$P-gcc AR=$P-ar CODEC_TARGET=qnx-armv7 CODEC_CFLAGS=-O2 bash $B/audio/fetch-codecs.sh --offline >&2

# ---- MFi signer of wlcpd (flags as wlcpd/build.sh)
for f in mfi_signer mfi_i2c_qnx; do
    $P-gcc -O2 -std=gnu99 -Wall -Wextra -Werror -Wno-unused-parameter -I/w/wlcpd -I/w/common -c /w/wlcpd/$f.c -o $B/mfi/$f.o
done

# ---- airplayd: its own Makefile, QNX compiler, no sanitizer
make -s -f /w/airplayd/Makefile OUT=$B/ap CC=$P-gcc AR=$P-ar CFLAGS=-O2 SAN= SODIUM=$B/sodium CODECS=$B/audio/build/qnx-armv7 \
    EXTRA_LIBS="$B/mfi/mfi_signer.o $B/mfi/mfi_i2c_qnx.o -lsocket" $B/ap/airplayd
cp $B/ap/airplayd /out/airplayd
$P-strip --strip-debug /out/airplayd
$P-readelf -d /out/airplayd | grep NEEDED > /out/needed.txt || true
$P-readelf -h /out/airplayd | grep -E "Class|Type|Machine|Flags" > /out/elf.txt
$P-nm -u /out/airplayd | awk "{print \$2}" | sort > /out/undefined.txt
$P-strings -a /out/airplayd | grep -E "^lib[A-Za-z0-9_]+\.so" | sort -u > /out/dlopen.txt || true'
done
cmp -s "$OUT/build1/airplayd" "$OUT/build2/airplayd" || fail "airplayd differs between two builds"
for f in airplayd needed.txt elf.txt undefined.txt dlopen.txt sodium-configure.txt; do cp "$OUT/build1/$f" "$OUT/$f"; done
rm -rf "$OUT/build1" "$OUT/build2"
echo "two builds identical"
(cd "$OUT" && shasum -a 256 airplayd && wc -c airplayd && cat needed.txt elf.txt && echo "library names in the binary:" && cat dlopen.txt)
