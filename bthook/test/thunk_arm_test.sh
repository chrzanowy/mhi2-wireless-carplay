#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs the REAL ARM assembly of the two interposers (bthook/logcv_thunk.h) on an ARM machine: builds test/thunk_arm_harness.c freestanding
# with the QNX cross compiler (docker image qnx65-armv7-toolchain:8.5, as bthook/build.sh) and runs the result in a linux/arm/v7 container
# (docker emulation on an arm64 or x86 host). Exit 0 = passed, 77 = skipped (docker or one of the two images is not available; nothing is
# pulled by this script), anything else = failed.
set -u
H=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=qnx65-armv7-toolchain:8.5
RUNIMG=${WLCP_ARM_RUN_IMAGE:-debian:bookworm-slim}
command -v docker >/dev/null 2>&1 || { echo "skip  thunk test: no docker"; exit 77; }
docker image inspect "$IMAGE" >/dev/null 2>&1 || { echo "skip  thunk test: docker image $IMAGE not found"; exit 77; }
docker image inspect "$RUNIMG" >/dev/null 2>&1 || { echo "skip  thunk test: docker image $RUNIMG not found (needed for linux/arm/v7)"; exit 77; }
W=$(mktemp -d /tmp/wlcp-thunk-test.XXXXXX)
trap 'rm -rf "$W"' EXIT
cp "$H/logcv_thunk.h" "$H/../firmware/MU1161/bthook_addrs.h" "$W/"; mkdir "$W/test"; cp "$H/test/thunk_arm_harness.c" "$W/test/"
if ! docker run --rm --platform=linux/amd64 -v "$W":/w -w /w "$IMAGE" bash -c '
set -e
export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH QNX_HOST=/opt/qnx650/host/linux/x86 QNX_TARGET=/opt/qnx650/target/qnx6
arm-unknown-nto-qnx6.5.0eabi-gcc -O2 -marm -Wall -ffreestanding -fno-builtin -nostdlib -static -fno-stack-protector \
    -Wl,--section-start=.callsites=0x11ec00 -Wl,-Ttext=0x400000 -Wl,-e,_start test/thunk_arm_harness.c -o thunk_arm_test' > "$W/build.out" 2>&1; then
    echo "FAIL: building the thunk test"; cat "$W/build.out"; exit 1
fi
# the call sites really are where the thunk looks for them
if ! docker run --rm --platform=linux/amd64 -v "$W":/w -w /w "$IMAGE" bash -c '
export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH
arm-unknown-nto-qnx6.5.0eabi-objdump -d thunk_arm_test' > "$W/dis.txt" 2>&1; then echo "FAIL: objdump"; exit 1; fi
for a in 11ed10 11edac 11ee10; do
    grep -Eq "^ *$a:.*bl" "$W/dis.txt" || { echo "FAIL: no bl at 0x$a in the test image"; exit 1; }
done
out=$(docker run --rm --pull never --platform=linux/arm/v7 -v "$W":/w "$RUNIMG" /w/thunk_arm_test 2>&1); rc=$?
[ $rc = 0 ] && echo "$out" | grep -q "THUNK TEST OK" && { echo "ok    ARM thunk and constructor interposer executed on armv7: arguments, registers, sites, slow path, unresolvable real"; exit 0; }
echo "$out" | sed 's/^/       | /'
echo "FAIL: ARM thunk test (exit $rc)"; exit 1
