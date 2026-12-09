#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Wireless CarPlay: cross-build the two car probes for MU1161 (QNX 6.5 ARMv7): wlcp_nvsstest (unit/nvsstest, H.264 on the CarPlay video
# layer through the unit's NVIDIA libraries) and wlcp_textprobe (unit/textprobe, run-time code change from RAM and from the card).
# Each is built twice; both builds must be byte-identical.
#
#   build-probes.sh <out dir>
#
# Needs docker with the qnx65-armv7-toolchain:8.5 image (as wlcpd/build.sh). OUT must not exist. Result: <out>/wlcp_nvsstest and
# <out>/wlcp_textprobe plus sha256, size and NEEDED libraries on stdout (copy to prebuilt/ and SHA256SUMS on purpose). The test clip
# prebuilt/testclip-800x480.h264 is not built here: it was made once with the ffmpeg line of unit/nvsstest/README.md and is pinned.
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
$P-gcc -O2 -std=gnu99 -Wall -Wextra -Werror nvsstest/wlcp_nvsstest.c -o /out/wlcp_nvsstest
$P-gcc -O2 -std=gnu99 -Wall -Wextra -Werror textprobe/wlcp_textprobe.c -o /out/wlcp_textprobe
for f in wlcp_nvsstest wlcp_textprobe; do
    $P-strip --strip-debug /out/$f
    $P-readelf -d /out/$f | grep NEEDED > /out/$f.needed || true
done'
done
for f in wlcp_nvsstest wlcp_textprobe; do
    cmp -s "$OUT/build1/$f" "$OUT/build2/$f" || fail "$f differs between two builds"
    cp "$OUT/build1/$f" "$OUT/$f"
    cp "$OUT/build1/$f.needed" "$OUT/$f.needed"
done
rm -rf "$OUT/build1" "$OUT/build2"
(cd "$OUT" && for f in wlcp_nvsstest wlcp_textprobe; do shasum -a 256 $f; wc -c < $f; cat $f.needed; done)
