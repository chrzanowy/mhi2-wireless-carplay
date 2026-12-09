#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Wireless CarPlay: cross-build wlcp-bonjour for MU1161 (QNX 6.5 ARMv7). Built twice; both builds must be byte-identical.
#
#   build.sh <out dir>
#
# Needs docker with the qnx65-armv7-toolchain:8.5 image (as wlcpd/build.sh). OUT must not exist. The DNS-SD library is loaded with
# dlopen at run time (libdns_sd.so.1, then libdns_sd.so), so only -lsocket is linked. Same warning flags as the Makefile. Result:
# <out>/wlcp-bonjour plus the sha256, size, NEEDED libraries and ELF header lines on stdout (copy to prebuilt/ and SHA256SUMS on
# purpose; nothing here installs anything).
set -euo pipefail

OUT=${1:?out dir}
H=$(cd "$(dirname "$0")" && pwd)
IMAGE=qnx65-armv7-toolchain:8.5

fail() { echo "FAIL: $*" >&2; exit 1; }
[ ! -e "$OUT" ] || fail "out dir exists: $OUT"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

for n in 1 2; do
    mkdir "$OUT/build$n"
    docker run --rm --platform=linux/amd64 -v "$H":/w:ro -v "$OUT/build$n":/out -w /w "$IMAGE" bash -c '
set -e
export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH QNX_HOST=/opt/qnx650/host/linux/x86 QNX_TARGET=/opt/qnx650/target/qnx6
P=arm-unknown-nto-qnx6.5.0eabi
$P-gcc -O2 -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -D_QNX_SOURCE -pedantic -Wall -Wextra -Werror -Wshadow -Wconversion \
    -Wno-sign-conversion wlcp_bonjour.c wb_conf.c wb_log.c wb_util.c wb_ctrl.c wb_dl.c -lsocket -o /out/wlcp-bonjour
# device_id = auto reads the MAC through getifaddrs/AF_LINK: make sure that path is compiled in, not the fallback
$P-gcc -E -std=c99 -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -D_QNX_SOURCE wb_util.c | grep -q "sockaddr_dl \*dl" \
    || { echo "AF_LINK path not compiled" >&2; exit 1; }
$P-strip --strip-debug /out/wlcp-bonjour
$P-readelf -d /out/wlcp-bonjour | grep NEEDED > /out/needed.txt || true
$P-readelf -h /out/wlcp-bonjour | grep -E "Class|Type|Machine|Flags" > /out/elf.txt'
done
cmp -s "$OUT/build1/wlcp-bonjour" "$OUT/build2/wlcp-bonjour" || fail "wlcp-bonjour differs between two builds"
for f in wlcp-bonjour needed.txt elf.txt; do cp "$OUT/build1/$f" "$OUT/$f"; done
rm -rf "$OUT/build1" "$OUT/build2"
echo "two builds identical"
(cd "$OUT" && shasum -a 256 wlcp-bonjour && wc -c wlcp-bonjour && cat needed.txt elf.txt)
