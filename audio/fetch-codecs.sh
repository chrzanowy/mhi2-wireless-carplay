#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Fetches libopus and FAAD2 at pinned releases, checks their sha256 and licence files (against vendor/), and compiles the needed .c
# files DIRECTLY with one compiler command line and our own config headers (codec-config/): no configure script, no makefile and
# no CMake of the libraries is run. Output: build/<target>/libopus.a, libfaad.a and include/ (build/ is not committed).
#   libopus 1.5.2 (BSD-3-Clause): fixed point, decoder + encoder, portable C (codec-config/opus/config.h)
#   FAAD2 2.11.4 (GPL-2.0-or-later): AAC-LC decoder only, fixed point (codec-config/faad/config.h)
# Usage: ./fetch-codecs.sh [--offline]     (--offline: use the tarballs already in build/dl, never download)
# Cross build for the unit (same command lines, other compiler), for example:
#   CC=ntoarmv7-gcc AR=ntoarmv7-ar CODEC_TARGET=qnx-armv7 CODEC_CFLAGS="-O2 -mcpu=cortex-a9 -mfloat-abi=softfp -mfpu=vfpv3-d16" ./fetch-codecs.sh
# Needs curl (or wget), tar, a C compiler and ar.
set -eu
H=$(cd "$(dirname "$0")" && pwd)
B="$H/build"
CC=${CC:-cc}
AR=${AR:-ar}
TARGET=${CODEC_TARGET:-host}
CFLAGS_C=${CODEC_CFLAGS:--O2}
OUT="$B/$TARGET"
OFFLINE=0; [ "${1:-}" = --offline ] && OFFLINE=1

OPUS_VER=1.5.2
OPUS_SHA=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
OPUS_URL="https://downloads.xiph.org/releases/opus/opus-$OPUS_VER.tar.gz"
FAAD_VER=2.11.4
FAAD_SHA=ee479ccbae4a8387ab696e6f21a481bd83fe3881471cafa81b4ae59d7d3aed43
FAAD_URL="https://github.com/knik0/faad2/archive/refs/tags/$FAAD_VER.tar.gz"

die() { echo "fetch-codecs: $*" >&2; exit 1; }
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
fetch() {   # URL SHA FILE
    local t="$B/dl/$3"
    if [ ! -f "$t" ]; then
        [ $OFFLINE = 1 ] && die "$3 missing in build/dl (offline)"
        if command -v curl >/dev/null; then curl -fsSL -m 300 -o "$t.part" "$1"; else wget -q -T 300 -O "$t.part" "$1"; fi
        mv "$t.part" "$t"
    fi
    local got; got=$(sha "$t")
    [ "$got" = "$2" ] || { rm -f "$t"; die "sha256 mismatch for $3 ($got), file removed"; }
}
# Source list of an automake fragment: the lines after "VAR = \" up to the first line without a trailing backslash.
mk_list() { awk -v v="$2" '$1 == v && $2 == "=" { on = 1; next } on { s = $1; if (s != "" && s != "\\") print s; if ($0 !~ /\\[ \t]*$/) exit }' "$1"; }
compile() {   # OBJDIR FLAGS... -- FILES...
    local od=$1; shift; local fl=()
    while [ "$1" != -- ]; do fl+=("$1"); shift; done; shift
    mkdir -p "$od"
    for f in "$@"; do
        o="$od/$(echo "$f" | sed 's|/|_|g; s|\.c$|.o|')"
        "$CC" $CFLAGS_C "${fl[@]}" -c "$f" -o "$o" 2>>"$OUT/compile.log" || die "compile of $f failed, see $OUT/compile.log"
    done
}

mkdir -p "$B/dl" "$B/src"
fetch "$OPUS_URL" "$OPUS_SHA" "opus-$OPUS_VER.tar.gz"
fetch "$FAAD_URL" "$FAAD_SHA" "faad2-$FAAD_VER.tar.gz"
rm -rf "$B/src/opus-$OPUS_VER" "$B/src/faad2-$FAAD_VER" "$OUT"
tar -xzf "$B/dl/opus-$OPUS_VER.tar.gz" -C "$B/src"
tar -xzf "$B/dl/faad2-$FAAD_VER.tar.gz" -C "$B/src"
cmp -s "$B/src/opus-$OPUS_VER/COPYING" "$H/vendor/opus-COPYING" || die "opus licence differs from vendor/opus-COPYING"
cmp -s "$B/src/faad2-$FAAD_VER/COPYING" "$H/vendor/faad2-COPYING" || die "faad2 licence differs from vendor/faad2-COPYING"
mkdir -p "$OUT/include/opus" "$OUT/include/faad"
: > "$OUT/compile.log"

# ---- libopus: CELT + SILK (common + fixed) + the single-stream API
S="$B/src/opus-$OPUS_VER"
cd "$S"
OPUS_FILES=$( { mk_list celt_sources.mk CELT_SOURCES; mk_list silk_sources.mk SILK_SOURCES; mk_list silk_sources.mk SILK_SOURCES_FIXED;
                echo src/opus.c src/opus_decoder.c src/opus_encoder.c src/extensions.c src/repacketizer.c | tr ' ' '\n'; } )
[ "$(echo "$OPUS_FILES" | wc -l)" -gt 100 ] || die "opus source lists not found"
compile "$OUT/obj-opus" -std=gnu99 -DHAVE_CONFIG_H -DOPUS_BUILD -I"$H/codec-config/opus" -Iinclude -Icelt -Isilk -Isilk/fixed -- $OPUS_FILES
"$AR" rcs "$OUT/libopus.a" "$OUT"/obj-opus/*.o
cp include/opus.h include/opus_defines.h include/opus_types.h "$OUT/include/opus/"

# ---- FAAD2: every libfaad/*.c (the LC-only switches compile the rest to nothing)
S="$B/src/faad2-$FAAD_VER"
cd "$S"
cp "$H/codec-config/faad/config.h" "$S/config.h"
compile "$OUT/obj-faad" -std=gnu99 -DHAVE_CONFIG_H -Iinclude -Ilibfaad -- libfaad/*.c
"$AR" rcs "$OUT/libfaad.a" "$OUT"/obj-faad/*.o
cp include/neaacdec.h "$OUT/include/faad/"

echo "codecs built into $OUT: libopus $OPUS_VER ($(ls "$OUT"/obj-opus | wc -l | tr -d ' ') files), FAAD2 $FAAD_VER ($(ls "$OUT"/obj-faad | wc -l | tr -d ' ') files)"
