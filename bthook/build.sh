#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Wireless CarPlay: build the four LD_PRELOAD libraries for btstack of one firmware (libwlcp_bthook.so log only, libwlcp_bthook_probe.so level
# 1.5 self-test, libwlcp_bthook_reg.so levels 2a/2b, libwlcp_bthook_bridge.so level 2c). Built twice; both builds must be byte-identical.
#
#   [WLCP_FIRMWARE=MU1161] build.sh <out dir>      (the firmware: firmware/<NAME>/)
#
# Needs docker with the qnx65-armv7-toolchain:8.5 image (luka-dev/qnx65-armv7-toolchain, as aa/hook/build.sh). If that
# firmware's btstack is at WLCP_BTSTACK (needed for every firmware but the MU1161), the generated headers are checked against it first.
set -euo pipefail

OUT=${1:?out dir}; FW=${WLCP_FIRMWARE:-MU1161}
H=$(cd "$(dirname "$0")" && pwd)
FWDIR=$(cd "$H/../firmware" && pwd)/$FW
IMAGE=qnx65-armv7-toolchain:8.5
BIN="${WLCP_BTSTACK:-}"

fail() { echo "FAIL: $*" >&2; exit 1; }
[ ! -e "$OUT" ] || fail "out dir exists: $OUT"
python3 -I "$H/gen_ids.py" --firmware "$FW" --set addrs --check
python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import fw_profile; fw_profile.load(sys.argv[2]).check_headers()' "$H/../firmware" "$FW"
if [ -f "$BIN" ]; then for s in base reg text client page; do python3 -I "$H/gen_ids.py" --firmware "$FW" --set $s --btstack "$BIN" --check; done
elif [ "$FW" = MU1161 ]; then echo "note: WLCP_BTSTACK not found, the $FW headers are not checked against the binary" >&2
else fail "WLCP_BTSTACK: the btstack of $FW is needed to check its addresses"; fi
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

# The logCV interposer of libwlcp_bthook_reg.so is a hand written ARM tail-jump thunk (variadic function); check_thunk.py checks its
# disassembly (no stack frame in the fast path, r0-r3 untouched) and writes the listing to <out dir>/logcv_thunk.dis.
# Four libraries from one source: libwlcp_bthook.so (stage 3a, log only, exports nothing), libwlcp_bthook_probe.so (level 1.5, built with
# -DWLCP_BTHOOK_PROBE, exports only its decoy function wlcp_probe_decoy, interposes nothing) and libwlcp_bthook_reg.so (stage 3b register
# modes, built with -DWLCP_BTHOOK_REGISTER, exports exactly the two interposed C++ symbols: tracing::Channel::logCV and the
# tracing::Channel constructor; links libsocket for the daemon bridge) and libwlcp_bthook_bridge.so (level 2c, as reg plus
# -DWLCP_BTHOOK_BRIDGE: a process without the tracing library is left alone instead of ending, review B-S7; same exports, same checks).
for n in 1 2; do
    mkdir "$OUT/build$n"
    docker run --rm --platform=linux/amd64 -v "$H":/w:ro -v "$FWDIR":/fw:ro -v "$OUT/build$n":/out -w /w "$IMAGE" bash -c '
set -e
export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH QNX_HOST=/opt/qnx650/host/linux/x86 QNX_TARGET=/opt/qnx650/target/qnx6
P=arm-unknown-nto-qnx6.5.0eabi
STD="^(_init|_fini|__bss|_edata|_end|__end__|_bss_end__|__bss_start__|__bss_end__|__data_start|__exidx_start|__exidx_end|_btext|_stack)"
chk() {
    bad=$($P-nm -D --defined-only "$1" | awk "{print \$3}" | grep -Ev "$STD" | grep -Ev "$2" || true)
    [ -z "$bad" ] || { echo "foreign exports in $1: $bad"; exit 1; }
    [ "$($P-nm "$1" | grep -ci emutls || true)" = 0 ] || { echo "emutls in $1"; exit 1; }
    $P-readelf -d "$1" | grep NEEDED || true
}
$P-gcc -O2 -Wall -Wextra -Werror -shared -fPIC -I. -I/fw wlcp_bthook.c -Wl,--exclude-libs,ALL -o /out/libwlcp_bthook.so
$P-strip --strip-debug /out/libwlcp_bthook.so
chk /out/libwlcp_bthook.so "^\$"
$P-gcc -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden -DWLCP_BTHOOK_PROBE -I. -I/fw wlcp_bthook.c -Wl,--exclude-libs,ALL -o /out/libwlcp_bthook_probe.so
$P-strip --strip-debug /out/libwlcp_bthook_probe.so
chk /out/libwlcp_bthook_probe.so "^wlcp_probe_decoy\$"
$P-gcc -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden -DWLCP_BTHOOK_REGISTER -I. -I/fw wlcp_bthook.c -Wl,--exclude-libs,ALL -lsocket -o /out/libwlcp_bthook_reg.so
$P-strip --strip-debug /out/libwlcp_bthook_reg.so
$P-objdump -d /out/libwlcp_bthook_reg.so > /out/reg.dis
$P-nm -D --undefined-only /out/libwlcp_bthook_reg.so > /out/reg.imports
chk /out/libwlcp_bthook_reg.so "^(_ZN7tracing7Channel5logCVEsPKcz|_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj)\$"
$P-gcc -O2 -Wall -Wextra -Werror -shared -fPIC -fvisibility=hidden -DWLCP_BTHOOK_REGISTER -DWLCP_BTHOOK_BRIDGE -I. -I/fw wlcp_bthook.c -Wl,--exclude-libs,ALL -lsocket -o /out/libwlcp_bthook_bridge.so
$P-strip --strip-debug /out/libwlcp_bthook_bridge.so
$P-objdump -d /out/libwlcp_bthook_bridge.so > /out/bridge.dis
$P-nm -D --undefined-only /out/libwlcp_bthook_bridge.so > /out/bridge.imports
chk /out/libwlcp_bthook_bridge.so "^(_ZN7tracing7Channel5logCVEsPKcz|_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj)\$"'
done
for f in libwlcp_bthook.so libwlcp_bthook_probe.so libwlcp_bthook_reg.so libwlcp_bthook_bridge.so; do
    cmp -s "$OUT/build1/$f" "$OUT/build2/$f" || fail "$f differs between two builds"
    cp "$OUT/build1/$f" "$OUT/$f"
done
cmp -s "$OUT/build1/reg.dis" "$OUT/build2/reg.dis" || fail "reg.dis differs between two builds"
cmp -s "$OUT/build1/bridge.dis" "$OUT/build2/bridge.dis" || fail "bridge.dis differs between two builds"
# every function the register library imports (bound lazily at first use) must be on the probe's list, which the unit resolves at level 1.5
# (the bridge library too: its client open mode adds imports of its own)
missing=$(cat "$OUT/build1/reg.imports" "$OUT/build1/bridge.imports" | awk '$1 == "U" { print $2 }' | sort -u | while read -r sym; do grep -q "\"$sym\"" "$H/wlcp_bthook.c" || echo "$sym"; done)
[ -z "$missing" ] || fail "the register / bridge library imports functions that the probe does not check: $missing"
# the variadic logCV thunk (ARM assembly) is verified by disassembly only: structural check, fails the build
python3 -I "$H/check_thunk.py" "$FW" "$OUT/build1/reg.dis" "$OUT/logcv_thunk.dis" || fail "logCV thunk check"
python3 -I "$H/check_thunk.py" "$FW" "$OUT/build1/bridge.dis" "$OUT/logcv_thunk_bridge.dis" || fail "logCV thunk check (bridge library)"
rm -rf "$OUT/build1" "$OUT/build2"
(cd "$OUT" && shasum -a 256 libwlcp_bthook.so libwlcp_bthook_probe.so libwlcp_bthook_reg.so libwlcp_bthook_bridge.so && wc -c libwlcp_bthook.so libwlcp_bthook_probe.so libwlcp_bthook_reg.so libwlcp_bthook_bridge.so)
