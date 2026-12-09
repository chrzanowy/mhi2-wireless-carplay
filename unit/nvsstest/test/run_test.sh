#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host test of wlcp_nvsstest against a recording stand-in of the NVIDIA libraries. Needs ffmpeg for the clip.
set -u
H=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fails=0; ok() { echo "  ok   $1"; }; bad() { echo "  FAIL $1"; fails=$((fails+1)); }
cc -std=gnu99 -Wall -Wextra -Werror -o "$T/nvsstest" "$H/wlcp_nvsstest.c" || exit 1
cc -shared -fPIC -o "$T/libKD.so" "$H/test/fake_nv.c" && cp "$T/libKD.so" "$T/libnvss_video.so"
ffmpeg -loglevel error -f lavfi -i testsrc=size=800x480:rate=30 -t 1 -c:v libx264 -profile:v baseline -bf 0 -pix_fmt yuv420p -f h264 "$T/clip.h264" || exit 1
run() { : > "$T/log"; ( cd "$T" && FAKE_LOG="$T/log" DYLD_LIBRARY_PATH="$T" "$@" ) > "$T/out" 2>&1; echo $?; }
r=$(run ./nvsstest -l 2 -f 60 clip.h264)
[ "$r" = 0 ] && grep -q "RESULT OK" "$T/out" && ok "plays, exit 0" || { bad "plays (exit $r)"; cat "$T/out"; }
grep -q "^open out=0 b8=100 b9=1 layer=59 n=8$" "$T/log" && ok "open parameters (layer 59)" || bad "open parameters"
grep -q "^configure 800x480 fps=60$" "$T/log" && ok "configure" || bad "configure"
grep -q "^set valid=1 src=0,0,800,480 dst=0,0,800,480 apply=0 hide=0$" "$T/log" && ok "rectangles" || bad "rectangles"
grep -m1 "^decode " "$T/log" | grep -q "^decode flag=0 .* nal=7 " && ok "SPS/PPS first with flag 0" || bad "config first"
[ "$(grep -c '^decode flag=1 ' "$T/log")" = 60 ] && ok "60 frames (30 x 2 loops)" || bad "frame count $(grep -c '^decode flag=1 ' "$T/log")"
grep -q "apply=1 hide=0$" "$T/log" && ok "layer shown after the first frame" || bad "show"
tail -3 "$T/log" | grep -q "apply=1 hide=1$" && tail -2 "$T/log" | grep -q "^close" && tail -1 "$T/log" | grep -q "^kdTerminateNV" && ok "hide, close, terminate at the end" || bad "end order"
! grep -q dmdt "$T/out" && ok "no dmdt without -d" || bad "dmdt called"
r=$(run env FAKE_FAIL=open ./nvsstest clip.h264)
[ "$r" = 1 ] && grep -q "decoder not available" "$T/out" && ! grep -q "^close" "$T/log" && grep -q kdTerminateNV "$T/log" && ok "busy decoder: refuses, nothing closed" || bad "busy decoder"
r=$(run env FAKE_FAIL=decode ./nvsstest clip.h264)
[ "$r" = 1 ] && [ "$(grep -c '^decode flag=1 ' "$T/log")" = 10 ] && grep -q "^close" "$T/log" && ok "10 decode errors: stop, hide, close" || bad "decode errors"
r=$(run ./nvsstest -w 0 clip.h264); [ "$r" = 2 ] && ok "bad arguments refused" || bad "bad arguments"
echo "$fails failed"; exit $fails
