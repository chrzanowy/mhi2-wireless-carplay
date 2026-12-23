#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Wireless CarPlay: cross-build the wlcpd daemon for MU1161 (QNX 6.5 ARMv7). Built twice; both builds must be byte-identical.
#
#   build.sh <out dir>
#
# Needs docker with the qnx65-armv7-toolchain:8.5 image (as bthook/build.sh). OUT must not exist. Result: <out>/wlcpd plus the
# sha256, size and NEEDED libraries on stdout (copy to prebuilt/ and SHA256SUMS on purpose; nothing here installs anything).
set -euo pipefail

OUT=${1:?out dir}
R=$(cd "$(dirname "$0")/.." && pwd)   # the whole repository is mounted: ../common is used too
IMAGE=qnx65-armv7-toolchain:8.5

fail() { echo "FAIL: $*" >&2; exit 1; }
[ ! -e "$OUT" ] || fail "out dir exists: $OUT"
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

for n in 1 2; do
    mkdir "$OUT/build$n"
    docker run --rm --platform=linux/amd64 -v "$R":/w:ro -v "$OUT/build$n":/out -w /w/wlcpd "$IMAGE" bash -c '
set -e
export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH QNX_HOST=/opt/qnx650/host/linux/x86 QNX_TARGET=/opt/qnx650/target/qnx6
P=arm-unknown-nto-qnx6.5.0eabi
$P-gcc -O2 -std=gnu99 -Wall -Wextra -Werror -Wno-unused-parameter -I. -I../common \
    wlcpd_main.c wlcpd_core.c wlcp_app.c wlcp_rg.c wlcp_phase.c wlcp_wifi_rt.c wlcp_conf.c wlcp_log.c wlcp_btphone.c mfi_signer.c mfi_i2c_qnx.c \
    iap2_link.c iap2_msg.c iap2_auth.c iap2_ident.c iap2_carplay.c ../common/wl_file.c -lsocket -o /out/wlcpd
$P-strip --strip-debug /out/wlcpd
$P-readelf -d /out/wlcpd | grep NEEDED > /out/needed.txt || true
$P-readelf -h /out/wlcpd | grep -E "Machine|Class|Type" > /out/elf.txt'
done
cmp -s "$OUT/build1/wlcpd" "$OUT/build2/wlcpd" || fail "wlcpd differs between two builds"
cp "$OUT/build1/wlcpd" "$OUT/wlcpd"
cp "$OUT/build1/needed.txt" "$OUT/needed.txt"
rm -rf "$OUT/build1" "$OUT/build2"
(cd "$OUT" && shasum -a 256 wlcpd && wc -c wlcpd && cat needed.txt)
