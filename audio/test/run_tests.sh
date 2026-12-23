#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host tests of the audio relay. Exit 0 = passed, 77 = SKIPPED (codecs, libsodium or ffmpeg with aac + libopus missing), else failed.
#  1. reference streams made here with ffmpeg from a synthetic signal (sine sweep + tones), no network:
#     AAC-LC 48 kHz stereo (ADTS), Opus mono 16 kHz and 48 kHz (20 ms, Ogg), a 16 kHz mono microphone WAV; ffmpeg decodes them too
#  2. test_audio all: in-process tests over loopback UDP with a virtual clock (fake phone packetiser, relay, sinks, mic)
#  3. the microphone uplink decoded by ffmpeg and compared with its input
#  4. the daemon audio_relay in real time: fake phone -> relay -> WAV + route-A receiver, mic uplink, pid file, SIGTERM, log
#  2b. test_nvaudio: loop fuse, error cap and bounded close of the libnvaudio threads against test/fake_nva.c (real time, ~6 s)
#  5. memory: test_audio under the macOS leaks tool (when present) and built with -fsanitize=undefined
set -u
H=$(cd "$(dirname "$0")/.." && pwd)
CODECS=${CODECS:-$H/build/host}
SODIUM=${SODIUM:-$H/../pairing/build/sodium}
[ -f "$CODECS/libopus.a" ] && [ -f "$CODECS/libfaad.a" ] || { echo "SKIPPED: codecs not built (run audio/fetch-codecs.sh)"; exit 77; }
[ -f "$SODIUM/lib/libsodium.a" ] || { echo "SKIPPED: libsodium not fetched (run pairing/fetch-libsodium.sh)"; exit 77; }
command -v ffmpeg >/dev/null || { echo "SKIPPED: ffmpeg not found"; exit 77; }
ffmpeg -hide_banner -encoders 2>/dev/null | grep -q ' libopus ' && ffmpeg -hide_banner -encoders 2>/dev/null | grep -q ' aac ' \
    || { echo "SKIPPED: ffmpeg lacks the aac or libopus encoder"; exit 77; }

B="$H/build"
make -s -C "$H" CODECS="$CODECS" SODIUM="$SODIUM" "$B/audio_relay" "$B/test_audio" "$B/fakephone" "$B/test_nvaudio" "$B/test_alog" || exit 1
T=$(mktemp -d "${TMPDIR:-/tmp}/audio-test.XXXXXX")
DPID=
cleanup() { [ -n "$DPID" ] && kill "$DPID" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
FAILED=0
fail() { echo "FAIL: $*"; FAILED=$((FAILED + 1)); }
F() { ffmpeg -nostdin -hide_banner -loglevel error -y "$@"; }

# ---- 1. reference streams
F -f lavfi -i "aevalsrc=exprs='0.3*sin(2*PI*(100*t+700*t*t))+0.2*sin(2*PI*440*t)|0.25*sin(2*PI*1000*t)+0.15*sin(2*PI*3000*t)':s=48000:d=4" \
  -c:a aac -b:a 192k -f adts "$T/media.aac" &&
F -i "$T/media.aac" -c:a pcm_s16le "$T/media_ref.wav" &&
F -f lavfi -i "aevalsrc=exprs='0.3*sin(2*PI*(100*t+400*t*t))+0.2*sin(2*PI*440*t)':s=16000:d=4" \
  -c:a libopus -b:a 32k -application voip -frame_duration 20 -f ogg "$T/s16.ogg" &&
F -c:a libopus -i "$T/s16.ogg" -c:a pcm_s16le "$T/s16_ref.wav" &&
F -f lavfi -i "aevalsrc=exprs='0.3*sin(2*PI*(100*t+1500*t*t))+0.2*sin(2*PI*440*t)':s=48000:d=4" \
  -c:a libopus -b:a 64k -frame_duration 20 -f ogg "$T/s48.ogg" &&
F -c:a libopus -i "$T/s48.ogg" -c:a pcm_s16le "$T/s48_ref.wav" &&
F -f lavfi -i "aevalsrc=exprs='0.25*sin(2*PI*(150*t+300*t*t))+0.2*sin(2*PI*700*t)*(0.6+0.4*sin(2*PI*3*t))':s=16000:d=3" \
  -c:a pcm_s16le "$T/mic_in.wav" || { echo "FAIL: ffmpeg could not make the reference streams"; exit 1; }

# ---- 2. in-process tests
"$B/test_audio" all "$T" > "$T/unit.out" 2>&1 || fail "test_audio all"
grep -E "FAIL|checks|SNR" "$T/unit.out"

# ---- 2b. nvaudio threads
"$B/test_nvaudio" "$B/fake_nva.so" > "$T/nva.out" 2>&1 || fail "test_nvaudio"
grep -E "FAIL|checks" "$T/nva.out" | sed 's/^/nvaudio: /'

# ---- 2c. log time stamp
"$B/test_alog" "$T/alog.txt" || fail "test_alog"

# ---- 3. microphone: ffmpeg decodes what the relay sent (opened with the phone-side key)
F -i "$T/mic_out.ogg" -ar 16000 -c:a pcm_s16le "$T/mic_dec.wav" || fail "ffmpeg cannot decode the microphone stream"
"$B/test_audio" cmp "$T/mic_in.wav" "$T/mic_dec.wav" 10 320 2000 | sed 's/^/mic: /' | grep -q "cmp ok" || fail "microphone vs input"

# ---- 4. the daemon in real time
P1=$((40000 + RANDOM % 20000)); P2=$((P1 + 1)); P3=$((P1 + 2))
KM=0123456789abcdef0123456789abcdeffedcba9876543210fedcba9876543210
KW=a1a2a3a4a5a6a7a8b1b2b3b4b5b6b7b8c1c2c3c4c5c6c7c8d1d2d3d4d5d6d7d8
echo "$KM" > "$T/k_media.hex"; echo "$KW" > "$T/k_mic.hex"
cat > "$T/relay.conf" <<EOF
# daemon test
log_path = $T/relay.log
log_cap_kb = 16
pid_path = $T/relay.pid
stats_interval_s = 1
stream0.type = 102
stream0.listen = 127.0.0.1:$P1
stream0.key_file = $T/k_media.hex
stream0.codec = aac
stream0.rate = 48000
stream0.channels = 2
stream0.asc = 11 90
stream0.latency_ms = 300
stream0.wav = "$T/d_media.wav"
stream0.udp = 127.0.0.1:$P2
stream0.udp_pt = 100
mic.dest = 127.0.0.1:$P3
mic.key_file = $T/k_mic.hex
mic.source = $T/mic_in.wav
EOF
"$B/fakephone" recv-pcm $P2 12 "$T/d_routeA.wav" 48000 2 > "$T/recv-pcm.out" 2>&1 & RP=$!
"$B/fakephone" recv-mic $P3 "$T/k_mic.hex" 12 "$T/d_mic.ogg" > "$T/recv-mic.out" 2>&1 & RM=$!
for i in $(seq 1 100); do grep -q ready "$T/recv-pcm.out" && grep -q ready "$T/recv-mic.out" && break; sleep 0.1; done
"$B/audio_relay" -c "$T/relay.conf" & DPID=$!
# the first start of a freshly linked binary can take a while on macOS (code signature check): wait for the ready line
for i in $(seq 1 100); do grep -q "audio_relay running" "$T/relay.log" 2>/dev/null && break; sleep 0.1; done
[ -s "$T/relay.pid" ] && [ "$(cat "$T/relay.pid")" = "$DPID" ] || fail "pid file ($(cat "$T/relay.pid" 2>&1) vs $DPID)"
"$B/audio_relay" -c "$T/relay.conf"; r2=$?; [ $r2 = 3 ] || fail "second instance not refused ($r2)"
printf 'stream0.codec = mp3\n' > "$T/bad.conf"
"$B/audio_relay" -c "$T/bad.conf" 2>/dev/null; [ $? = 2 ] || fail "bad config not refused"
"$B/fakephone" send aac "$T/media.aac" "$T/k_media.hex" $P1 48000 1024 || fail "fake phone send"
sleep 1
kill -TERM $DPID; wait $DPID; rc=$?; DPID=
[ $rc = 0 ] || fail "daemon exit status $rc"
wait $RP || fail "route-A receiver: $(cat "$T/recv-pcm.out")"
wait $RM || fail "mic receiver: $(cat "$T/recv-mic.out")"
cat "$T/recv-pcm.out" "$T/recv-mic.out"
[ ! -e "$T/relay.pid" ] || fail "pid file left after SIGTERM"
grep -q "stopped (clean)" "$T/relay.log" || fail "no clean stop in the log"
[ "$(wc -c < "$T/relay.log")" -le 16384 ] || fail "log larger than its cap"
grep -qi -e "$KM" -e "$KW" -e "${KM:0:16}" -e "127.0.0.1" "$T/relay.log" && fail "key or clear address in the log"
grep -E "stream0: packets" "$T/relay.log" | tail -1
grep -E "stream0: packets=189 malformed=0 decrypt_fail=0 .* lost=0 .* concealed=0 " "$T/relay.log" | tail -1 | grep -q . || fail "daemon stream stats"
"$B/test_audio" cmp "$T/media_ref.wav" "$T/d_media.wav" 30 1024 2048 | grep -q "cmp ok" || fail "daemon WAV sink vs ffmpeg"
"$B/test_audio" cmp "$T/media_ref.wav" "$T/d_routeA.wav" 30 1500 2048 | grep -q "cmp ok" || fail "route-A PCM vs ffmpeg"
span=$(sed -n 's/.*span_ms \([0-9]*\).*/\1/p' "$T/recv-pcm.out")
frames=$(sed -n 's/.*frames \([0-9]*\).*/\1/p' "$T/recv-pcm.out")
want=$(( ${frames:-0} * 1000 / 48000 ))
[ -n "$span" ] && [ "$span" -ge $((want * 85 / 100)) ] && [ "$span" -le $((want * 115 / 100)) ] || fail "route-A pacing: $span ms for $want ms of audio"
F -i "$T/d_mic.ogg" -ar 16000 -c:a pcm_s16le "$T/d_mic.wav" || fail "ffmpeg cannot decode the daemon's microphone stream"
"$B/test_audio" cmp "$T/mic_in.wav" "$T/d_mic.wav" 10 320 2000 | grep -q "cmp ok" || fail "daemon microphone vs input"

# ---- 5. memory
if command -v leaks >/dev/null; then
    leaks --atExit -- "$B/test_audio" all "$T" > "$T/leaks.out" 2>&1
    grep -q " 0 leaks for 0 total leaked bytes" "$T/leaks.out" || fail "leaks: $(grep -E 'leaks for' "$T/leaks.out")"
    echo "leaks: $(grep -Eo '[0-9]+ leaks for [0-9]+ total leaked bytes' "$T/leaks.out")"
fi
# AddressSanitizer hangs at start-up on the author's Mac (as for wlcpd); UndefinedBehaviorSanitizer runs everywhere.
make -s -C "$H" CODECS="$CODECS" SODIUM="$SODIUM" OUT="$B/ubsan" SAN="-fsanitize=undefined -fno-sanitize-recover=undefined" "$B/ubsan/test_audio" \
    && "$B/ubsan/test_audio" all "$T" > "$T/ubsan.out" 2>&1 || fail "test_audio under -fsanitize=undefined: $(grep -m3 -E 'runtime error|FAIL' "$T/ubsan.out")"
make -s -C "$H" CODECS="$CODECS" SODIUM="$SODIUM" OUT="$B/ubsan" SAN="-fsanitize=undefined -fno-sanitize-recover=undefined" "$B/ubsan/test_nvaudio" \
    && "$B/ubsan/test_nvaudio" "$B/ubsan/fake_nva.so" > "$T/ubsan_nva.out" 2>&1 || fail "test_nvaudio under -fsanitize=undefined: $(grep -m3 -E 'runtime error|FAIL' "$T/ubsan_nva.out")"
if command -v leaks >/dev/null; then
    leaks --atExit -- "$B/test_nvaudio" "$B/fake_nva.so" > "$T/leaks_nva.out" 2>&1
    grep -q " 0 leaks for 0 total leaked bytes" "$T/leaks_nva.out" || fail "leaks test_nvaudio: $(grep -E 'leaks for' "$T/leaks_nva.out")"
fi
[ -n "${AUDIO_ASAN:-}" ] && { make -s -C "$H" CODECS="$CODECS" SODIUM="$SODIUM" OUT="$B/asan" SAN="-fsanitize=address,undefined" "$B/asan/test_audio" \
    && "$B/asan/test_audio" all "$T" > "$T/asan.out" 2>&1 || fail "test_audio under -fsanitize=address"
    make -s -C "$H" CODECS="$CODECS" SODIUM="$SODIUM" OUT="$B/asan" SAN="-fsanitize=address,undefined" "$B/asan/test_nvaudio" \
    && "$B/asan/test_nvaudio" "$B/asan/fake_nva.so" > "$T/asan_nva.out" 2>&1 || fail "test_nvaudio under -fsanitize=address"; }

checks=$(sed -n 's/^\([0-9]*\) checks.*/\1/p' "$T/unit.out")
if [ $FAILED = 0 ]; then echo "audio tests passed ($checks in-process checks + daemon, mic, memory)"; exit 0; fi
echo "audio tests: $FAILED failed"
exit 1
