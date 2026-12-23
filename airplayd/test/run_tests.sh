#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host tests of airplayd (milestones 1 and 2). Exit 0 = passed, 77 = SKIPPED (libsodium or the codecs not fetched), else failed.
# Run by `make test`. Everything is built with -fsanitize=undefined (Makefile SAN).
#  1. test_bplist, test_rtsp, test_timing, test_units: C unit tests of milestone 1
#  2. plist_fixtures.py: reader and writer against Python's plistlib, fixtures generated now (python3 -I, standard library)
#  3. reference media made here with ffmpeg (x264 800x480 baseline and 400x240 and 638x358 high, AAC-LC, Opus 16 kHz, a microphone
#     WAV); without ffmpeg (libx264, aac, libopus) steps 4 and 6 are SKIPPED
#  4. test_media: h264 helpers, the main-screen path against a recording sink and video_file, video_nvss and sink_nvaudio against
#     stand-in libraries loaded with dlopen, HID reports against the descriptors, the command port to the event channel, modes,
#     the HMI files, PCM, configuration
#  5. phone_sim.py: milestone 1 session of the daemon against a simulated iPhone built from harbour-sailplay's phone-side modules
#  6. media_sim.py: milestone 2 media session of the daemon against the same simulated iPhone (video, cluster ring, audio,
#     microphone, input, HMI files)
#     5 and 6 need AIRPLAYD_SAILPLAY_DIR (or PAIR_SAILPLAY_DIR) = a checkout of harbour-sailplay you made yourself, else SKIPPED
#  7. app_e2e.py (../test): the settings app's daemon side end to end with the real wlcpd main loop (automatic forget)
#  8. airplayd -n on the example config, then the daemon alone: overlays, a stuck thread, reopen requests, the cable, a state file
#     or a reopen request that cannot be written
# AddressSanitizer: `make test SAN="-fsanitize=address,undefined"` where it works (it hangs at start-up on the author's Mac).
set -u
H=$(cd "$(dirname "$0")/.." && pwd)
B="$H/build"
SODIUM=${SODIUM:-$H/../pairing/build/sodium}
CODECS=${CODECS:-$H/../audio/build/host}
[ -f "$SODIUM/lib/libsodium.a" ] || { echo "SKIPPED: libsodium not fetched (run pairing/fetch-libsodium.sh)"; exit 77; }
[ -f "$CODECS/libopus.a" ] && [ -f "$CODECS/libfaad.a" ] || { echo "SKIPPED: codecs not built (run audio/fetch-codecs.sh)"; exit 77; }
make -s -C "$H" SODIUM="$SODIUM" CODECS="$CODECS" test-bins > /dev/null || { echo "build failed"; exit 1; }
T=$(mktemp -d "${TMPDIR:-/tmp}/airplayd-test.XXXXXX")
trap 'if [ -n "${AIRPLAYD_KEEP:-}" ]; then echo "kept: $T"; else rm -rf "$T"; fi' EXIT
FAILED=0 PASSED=0 SKIPPED=0
step() { # NAME COMMAND...
    local name=$1 rc; shift
    "$@" > "$T/out.txt" 2>&1; rc=$?
    if [ $rc = 0 ]; then PASSED=$((PASSED + 1)); printf 'PASS    %-28s %s\n' "$name" "$(tail -1 "$T/out.txt")"
    elif [ $rc = 77 ]; then SKIPPED=$((SKIPPED + 1)); printf 'SKIPPED %-28s %s\n' "$name" "$(tail -1 "$T/out.txt")"
    else FAILED=$((FAILED + 1)); printf 'FAIL    %-28s\n' "$name"; grep -E 'FAIL|ERROR|runtime error' "$T/out.txt" | head -40; tail -5 "$T/out.txt"; fi
}
step test_bplist "$B/test_bplist"
step test_rtsp "$B/test_rtsp"
step test_timing "$B/test_timing"
step test_units "$B/test_units"
mkdir -p "$T/fx"
step plist_fixtures python3 -I "$H/test/plist_fixtures.py" "$B/bplist_tool" "$T/fx"

# ---- reference media
R=$T/ref; mkdir -p "$R"
make_refs() {
    command -v ffmpeg > /dev/null || { echo "SKIPPED: ffmpeg not found"; return 77; }
    local enc; enc=$(ffmpeg -hide_banner -encoders 2>/dev/null)
    for e in libx264 aac libopus; do echo "$enc" | grep -q " $e " || { echo "SKIPPED: ffmpeg lacks $e"; return 77; }; done
    F() { ffmpeg -nostdin -hide_banner -loglevel error -y "$@"; }
    local X="-preset veryfast -g 30 -keyint_min 30 -sc_threshold 0 -pix_fmt yuv420p"
    F -f lavfi -i testsrc2=size=800x480:rate=30 -t 3 -c:v libx264 -profile:v baseline $X -bf 0 -x264-params aud=1 -f h264 "$R/main.h264" &&
    F -f lavfi -i testsrc2=size=400x240:rate=30 -t 3 -c:v libx264 -profile:v baseline $X -bf 0 -x264-params aud=1 -f h264 "$R/alt.h264" &&
    F -f lavfi -i testsrc2=size=638x358:rate=30 -t 1 -c:v libx264 -profile:v high $X -f h264 "$R/high.h264" &&
    F -f lavfi -i "aevalsrc=exprs='0.3*sin(2*PI*(100*t+700*t*t))+0.2*sin(2*PI*440*t)|0.25*sin(2*PI*1000*t)+0.15*sin(2*PI*3000*t)':s=48000:d=4" \
      -c:a aac -b:a 192k -f adts "$R/media.aac" &&
    F -i "$R/media.aac" -c:a pcm_s16le "$R/media_ref.wav" &&
    F -f lavfi -i "aevalsrc=exprs='0.3*sin(2*PI*(100*t+400*t*t))+0.2*sin(2*PI*440*t)':s=16000:d=4" \
      -c:a libopus -b:a 32k -application voip -frame_duration 20 -f ogg "$R/s16.ogg" &&
    F -i "$R/s16.ogg" -ar 16000 -c:a pcm_s16le "$R/s16_ref16.wav" &&
    F -f lavfi -i "aevalsrc=exprs='0.25*sin(2*PI*(150*t+300*t*t))+0.2*sin(2*PI*700*t)*(0.6+0.4*sin(2*PI*3*t))':s=16000:d=3" \
      -c:a pcm_s16le "$R/mic_in.wav" || { echo "ffmpeg could not make the reference media"; return 1; }
    echo "reference media made"
}
step "reference media (ffmpeg)" make_refs
REFS=$( [ -f "$R/mic_in.wav" ] && echo yes )
skip77() { echo "SKIPPED: no reference media"; return 77; }
mkdir -p "$T/media"
if [ -n "$REFS" ]; then step test_media "$B/test_media" "$T/media" "$R/main.h264" "$R/high.h264" "$B/stub"
else step test_media skip77; fi

SAIL=${AIRPLAYD_SAILPLAY_DIR:-${PAIR_SAILPLAY_DIR:-}}
mkdir -p "$T/e2e" "$T/e2m"
step "phone_sim (end to end)" python3 -I "$H/test/phone_sim.py" "$B/airplayd" "$SAIL" "$T/e2e"
if [ -n "$REFS" ]; then step "media_sim (end to end)" python3 -I "$H/test/media_sim.py" "$B/airplayd" "$SAIL" "$T/e2m" "$B" "$R"
else step "media_sim (end to end)" skip77; fi
# the settings app end to end (hmi/APP-DESIGN.md phase A): the real wlcpd main loop (wlcpd/app_host, fake signer) and this airplayd
app_e2e() { make -s -C "$H/../wlcpd" app_host > /dev/null || { echo "wlcpd app_host build failed"; return 1; }
            mkdir -p "$T/app"; python3 -I "$H/../test/app_e2e.py" "$H/../wlcpd/app_host" "$B/airplayd" "$T/app"; }
step "app_e2e (settings app)" app_e2e
step "config example" "$B/airplayd" -n -c "$H/airplayd.conf.example"
# the card's media switches: overlays (-o) are loaded after the config, in order; a bad overlay refuses the start
overlay_check() {
    printf 'idle_timeout_s = 45\n' > "$T/ov1.conf"; printf 'nosuchkey = 1\n' > "$T/ov2.conf"
    "$B/airplayd" -n -c "$H/airplayd.conf.example" -o "$T/ov1.conf" -o "$T/ov1.conf" > /dev/null || return 1
    if "$B/airplayd" -n -c "$H/airplayd.conf.example" -o "$T/ov1.conf" -o "$T/ov2.conf" 2> "$T/ov.err"; then return 1; fi
    grep -q "overlay configuration error" "$T/ov.err" || return 1
    if "$B/airplayd" -n -o a -o a -o a -o a -o a 2> /dev/null; then return 1; fi
    echo "airplayd: overlays ok"
}
step "config overlays (-o)" overlay_check
# a stuck media thread (media.h, stage 2): the video thread sleeps 8 s in its first tick (test_stall_*, test_hooks only); after
# thread_stuck_s + thread_stuck_exit_s airplayd stops by itself with exit status 4, inside the supervisor's 5 s window although the
# stuck thread never ends in time; the receiver state says idle before the threads are stopped and is removed at the end
stuck_exit() {
    local D="$T/stuck" rc t0 t1 port=$((20000 + RANDOM % 20000))
    mkdir -p "$D/pair" "$D/hmi" "$D/fs" "$D/pps"
    { echo "log_path = $D/airplayd.log"; echo "pid_path = $D/airplayd.pid"; echo "log_level = 3"; echo "log_floor_kb = 0"
      echo "listen_addr = 127.0.0.1"; echo "listen_port = $port"; echo "ctl_port = 0"; echo "hmi_nudge_port = 0"; echo "hmi_audio_port = 0"
      echo "pi_file = $D/pair/pi"; echo "pk_file = $D/pair/pk.hex"; echo "ltsk_file = $D/pair/ltsk"; echo "peers_file = $D/pair/peers"
      echo "bt_phone_path = "; echo "auth_signer = fake"; echo "test_hooks = yes"; echo "wired_ipod_dev = "
      echo "wired_fs_dir = $D/fs"; echo "wired_pps_dir = $D/pps"
      echo "receiver_state_path = $D/receiver-state"; echo "heartbeat_path = $D/hb"; echo "phone_gone_path = $D/gone"
      echo "peer_seen_path = $D/seen"; echo "policy_path = $D/policy"; echo "phones_path = $D/phones"
      echo "forget_pending_path = $D/pending"; echo "err_path = $D/err"; echo "bt_release_path = $D/btrel"; echo "bt_reopen_path = $D/btro"
      echo "tune_path = "; echo "stats_log_path = "; echo "hmi_session_path = $D/hmi/session"; echo "hmi_request_path = $D/hmi/request"
      echo "hmi_hint_path = "; echo "video_backend = file"; echo "video_file = $D/video.h264"; echo "audio_sink = none"
      echo "second_screen_path = $D/second.conf"
      echo "thread_stuck_s = 2"; echo "thread_stuck_exit_s = 1"; echo "test_stall_thread = video"; echo "test_stall_ms = 8000"
    } > "$D/airplayd.conf"
    { echo "alt_enable = yes"; echo "cluster_src_dir = $D/src"; echo "cluster_ring_path = $D/ring"; echo "cluster_idr_path = $D/idr"; echo "alt_scale_path = $D/scale"; } > "$D/second.conf"
    t0=$(date +%s)
    "$B/airplayd" -c "$D/airplayd.conf" > "$D/out.txt" 2>&1 & local pid=$!
    local i; for i in $(seq 1 150); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
    if kill -0 $pid 2>/dev/null; then kill -9 $pid; echo "airplayd did not end by itself within 15 s"; return 1; fi
    wait $pid; rc=$?; t1=$(date +%s)
    [ $rc = 4 ] || { echo "exit status $rc, not 4"; cat "$D/out.txt"; tail -20 "$D/airplayd.log"; return 1; }
    local L="$D/airplayd.log"
    grep -q "media: video thread stuck for " "$L" && grep -q "airplayd stops (exit status 4)" "$L" && grep -q "REPLY-blocked" "$L" &&
      grep -q "receiver .* -> idle (media thread stuck, restarting)" "$L" &&
      grep -q "media: video thread did not end within 2500 ms at exit" "$L" &&
      grep -q "airplayd exits with status 4" "$L" || { echo "log lines missing"; tail -30 "$L"; return 1; }
    grep -q "second screen on" "$L" || { echo "second screen not on"; head -20 "$L"; return 1; }
    [ ! -e "$D/receiver-state" ] && [ ! -e "$D/airplayd.pid" ] || { echo "state or pid file left"; return 1; }
    local stop_ms; stop_ms=$(awk '/airplayd stopping/ {a=$1} /airplayd exits with status 4/ {b=$1} END {gsub(/[][]/,"",a); gsub(/[][]/,"",b); print b-a}' "$L")
    [ "$stop_ms" -lt 3500 ] || { echo "the stop took $stop_ms ms"; return 1; }
    echo "airplayd: stuck video thread -> exit status 4 after $((t1 - t0)) s, stop in $stop_ms ms"
}
step "stuck thread exit (4)" stuck_exit
# V5-9: a Bluetooth reopen request (bt_reopen_path, v=1) once after the first listen of a run, bt_reopen_after_session_s later;
# 0 = never. A phone that connects meanwhile cancels it (covered by the session paths, not here: no phone in this test)
reopen_first_listen() {
    local D="$T/reopen" v pid port i
    for v in 1 0; do
        rm -rf "$D"; mkdir -p "$D/pair" "$D/hmi" "$D/fs" "$D/pps"
        port=$((20000 + RANDOM % 20000))
        { echo "log_path = $D/airplayd.log"; echo "pid_path = $D/airplayd.pid"; echo "log_level = 3"; echo "log_floor_kb = 0"
          echo "listen_addr = 127.0.0.1"; echo "listen_port = $port"; echo "ctl_port = 0"; echo "hmi_nudge_port = 0"; echo "hmi_audio_port = 0"
          echo "pi_file = $D/pair/pi"; echo "pk_file = $D/pair/pk.hex"; echo "ltsk_file = $D/pair/ltsk"; echo "peers_file = $D/pair/peers"
          echo "bt_phone_path = "; echo "auth_signer = fake"; echo "test_hooks = yes"; echo "wired_ipod_dev = "
          echo "wired_fs_dir = $D/fs"; echo "wired_pps_dir = $D/pps"
          echo "receiver_state_path = $D/receiver-state"; echo "heartbeat_path = $D/hb"; echo "phone_gone_path = $D/gone"
          echo "peer_seen_path = $D/seen"; echo "policy_path = $D/policy"; echo "phones_path = $D/phones"
          echo "forget_pending_path = $D/pending"; echo "err_path = $D/err"; echo "bt_release_path = $D/btrel"; echo "bt_reopen_path = $D/btro"
          echo "tune_path = "; echo "stats_log_path = "; echo "hmi_session_path = $D/hmi/session"; echo "hmi_request_path = $D/hmi/request"
          echo "hmi_hint_path = "; echo "video_backend = file"; echo "video_file = $D/video.h264"; echo "audio_sink = none"
          echo "bt_reopen_after_session_s = $v"
          echo "second_screen_path = $D/second.conf"
          [ $v = 0 ] && echo "mfi_cert_prefetch = no"
        } > "$D/airplayd.conf"
        [ $v = 0 ] || echo "alt_enable = yes" > "$D/second.conf" # damaged: no paths
        "$B/airplayd" -c "$D/airplayd.conf" > "$D/out.txt" 2>&1 & pid=$!
        for i in $(seq 1 30); do [ -e "$D/btro" ] && break; sleep 0.1; done
        sleep 0.5
        kill $pid 2>/dev/null; wait $pid 2>/dev/null
        if [ $v = 1 ]; then grep -q "second screen off: .*second.conf is damaged (alt_enable = yes needs " "$D/airplayd.log"
        else grep -q "second screen off (no file)" "$D/airplayd.log"; fi || { echo "second screen: wrong log line"; head -20 "$D/airplayd.log"; return 1; }
        if [ $v = 1 ]; then
            grep -q "^v=1$" "$D/btro" 2>/dev/null && grep -q "^ts_ms=[0-9]" "$D/btro" &&
              grep -q "first listen of this run: Bluetooth reopen request in 1 s" "$D/airplayd.log" &&
              grep -q "no wireless session: Bluetooth reopen request written" "$D/airplayd.log" ||
              { echo "no reopen request after the first listen"; tail -20 "$D/airplayd.log"; return 1; }
            # the signer's certificate is read ahead once while listening with no phone (mfi_cert_prefetch, default yes)
            [ "$(grep -c "auth signer: certificate read ahead (47 bytes" "$D/airplayd.log")" = 1 ] ||
              { echo "certificate not read ahead exactly once"; tail -20 "$D/airplayd.log"; return 1; }
        else
            [ ! -e "$D/btro" ] && ! grep -q "reopen request" "$D/airplayd.log" || { echo "reopen request with bt_reopen_after_session_s = 0"; return 1; }
            ! grep -q "certificate read ahead" "$D/airplayd.log" || { echo "certificate read ahead with mfi_cert_prefetch = no"; return 1; }
        fi
    done
    echo "airplayd: reopen request after the first listen (1 s), none when off; certificate read ahead once, not when off"
}
step "bt reopen after first listen" reopen_first_listen
# V5-7: after a yield the quiet counts from the first check that saw no wired iPhone: back about wired_quiet_s after unplug
quiet_from_unplug() {
    local D="$T/quiet" pid port t_rm t_back
    rm -rf "$D"; mkdir -p "$D/pair" "$D/hmi" "$D/fs" "$D/pps"
    port=$((20000 + RANDOM % 20000))
    { echo "log_path = $D/airplayd.log"; echo "pid_path = $D/airplayd.pid"; echo "log_level = 3"; echo "log_floor_kb = 0"
      echo "listen_addr = 127.0.0.1"; echo "listen_port = $port"; echo "ctl_port = 0"; echo "hmi_nudge_port = 0"; echo "hmi_audio_port = 0"
      echo "pi_file = $D/pair/pi"; echo "pk_file = $D/pair/pk.hex"; echo "ltsk_file = $D/pair/ltsk"; echo "peers_file = $D/pair/peers"
      echo "bt_phone_path = "; echo "auth_signer = fake"; echo "test_hooks = yes"; echo "wired_ipod_dev = "
      echo "wired_fs_dir = $D/fs"; echo "wired_pps_dir = $D/pps"
      echo "receiver_state_path = $D/receiver-state"; echo "heartbeat_path = $D/hb"; echo "phone_gone_path = $D/gone"
      echo "bt_reopen_path = $D/btro"; echo "bt_reopen_after_session_s = 0"
      echo "video_backend = file"; echo "video_file = $D/video.h264"; echo "audio_sink = none"
      echo "wired_quiet_s = 4"
    } > "$D/airplayd.conf"
    printf 'vendor_id::0x05ac\n' > "$D/pps/iphone"
    "$B/airplayd" -c "$D/airplayd.conf" > "$D/out.txt" 2>&1 & pid=$!
    sleep 2
    grep -q "receiver .* -> yielded" "$D/airplayd.log" || { kill $pid 2>/dev/null; echo "no yield"; tail "$D/airplayd.log"; return 1; }
    t_rm=$(python3 -I -c 'import time; print(int(time.monotonic()*1000))'); rm -f "$D/pps/iphone"
    local i; for i in $(seq 1 100); do grep -q "quiet period over" "$D/airplayd.log" && break; sleep 0.1; done
    t_back=$(python3 -I -c 'import time; print(int(time.monotonic()*1000))')
    kill $pid 2>/dev/null; wait $pid 2>/dev/null
    grep -q "quiet period over" "$D/airplayd.log" || { echo "never came back"; tail -20 "$D/airplayd.log"; return 1; }
    # iPhone gone at t_rm; back about 4 s later (+ the thread and loop check steps, 500 ms each)
    local dr=$((t_back - t_rm))
    [ $dr -ge 3500 ] && [ $dr -lt 6500 ] || { echo "back $dr ms after unplug"; tail -20 "$D/airplayd.log"; return 1; }
    echo "airplayd: back $dr ms after unplug"
}
step "quiet counted from unplug" quiet_from_unplug
# Receiver on the interface address (listen_addr empty, as in the car), several cable cycles: exactly one yield per cable,
# always back to listening after it
no_self_yield() {
    local D="$T/selfy" pid port lo i n
    rm -rf "$D"; mkdir -p "$D/pair" "$D/hmi" "$D/fs" "$D/pps"
    lo=$(ifconfig -l 2>/dev/null | tr ' ' '\n' | grep -m1 '^lo') || lo=lo
    [ -n "$lo" ] || lo=lo
    port=$((20000 + RANDOM % 20000))
    { echo "log_path = $D/airplayd.log"; echo "pid_path = $D/airplayd.pid"; echo "log_level = 3"; echo "log_floor_kb = 0"
      echo "listen_addr = "; echo "listen_if = $lo"; echo "listen_port = $port"; echo "ctl_port = 0"; echo "hmi_nudge_port = 0"
      echo "hmi_audio_port = 0"
      echo "pi_file = $D/pair/pi"; echo "pk_file = $D/pair/pk.hex"; echo "ltsk_file = $D/pair/ltsk"; echo "peers_file = $D/pair/peers"
      echo "bt_phone_path = "; echo "auth_signer = fake"; echo "test_hooks = yes"; echo "wired_ipod_dev = "
      echo "wired_fs_dir = $D/fs"; echo "wired_pps_dir = $D/pps"
      echo "receiver_state_path = $D/receiver-state"; echo "heartbeat_path = $D/hb"; echo "phone_gone_path = $D/gone"
      echo "bt_reopen_path = $D/btro"; echo "bt_reopen_after_session_s = 0"
      echo "video_backend = file"; echo "video_file = $D/video.h264"; echo "audio_sink = none"
      echo "wired_quiet_s = 1"
    } > "$D/airplayd.conf"
    "$B/airplayd" -c "$D/airplayd.conf" > "$D/out.txt" 2>&1 & pid=$!
    for n in 1 2 3 4 5 6; do
        printf 'vendor_id::0x05ac\n' > "$D/pps/iphone"
        for i in $(seq 1 40); do grep -q "^v=1" "$D/receiver-state" 2>/dev/null && grep -q "state=yielded" "$D/receiver-state" && break; sleep 0.1; done
        rm -f "$D/pps/iphone"
        for i in $(seq 1 60); do grep -q "state=listening" "$D/receiver-state" 2>/dev/null && break; sleep 0.1; done
        grep -q "state=listening" "$D/receiver-state" || { kill $pid 2>/dev/null; echo "cycle $n: never listened again"; tail -20 "$D/airplayd.log"; return 1; }
        sleep 3
    done
    kill $pid 2>/dev/null; wait $pid 2>/dev/null
    n=$(grep -c "receiver .* -> yielded" "$D/airplayd.log")
    [ "$n" = 6 ] || { echo "$n yields for 6 cables:"; grep "receiver\|listening" "$D/airplayd.log" | tail -12; return 1; }
    echo "airplayd: 6 cable cycles on the interface address, one yield each"
}
step "cable cycles on the interface" no_self_yield
# The receiver state file cannot be written (a directory where its temporary file goes): tried again until it says what is, also
# when the state does not change any more; one log line per streak
state_file_retry() {
    local D="$T/staterr" pid port i s
    rm -rf "$D"; mkdir -p "$D/pair" "$D/hmi" "$D/fs" "$D/pps" "$D/receiver-state.new"
    port=$((20000 + RANDOM % 20000))
    { echo "log_path = $D/airplayd.log"; echo "pid_path = $D/airplayd.pid"; echo "log_level = 3"; echo "log_floor_kb = 0"
      echo "listen_addr = 127.0.0.1"; echo "listen_port = $port"; echo "ctl_port = 0"; echo "hmi_nudge_port = 0"; echo "hmi_audio_port = 0"
      echo "pi_file = $D/pair/pi"; echo "pk_file = $D/pair/pk.hex"; echo "ltsk_file = $D/pair/ltsk"; echo "peers_file = $D/pair/peers"
      echo "bt_phone_path = "; echo "auth_signer = fake"; echo "test_hooks = yes"; echo "wired_ipod_dev = "
      echo "wired_fs_dir = $D/fs"; echo "wired_pps_dir = $D/pps"
      echo "receiver_state_path = $D/receiver-state"; echo "heartbeat_path = $D/hb"; echo "phone_gone_path = $D/gone"
      echo "bt_reopen_path = $D/btro"; echo "bt_reopen_after_session_s = 0"
      echo "video_backend = file"; echo "video_file = $D/video.h264"; echo "audio_sink = none"
    } > "$D/airplayd.conf"
    "$B/airplayd" -c "$D/airplayd.conf" > "$D/out.txt" 2>&1 & pid=$!
    for i in $(seq 1 50); do grep -q "airplayd started" "$D/airplayd.log" 2>/dev/null && break; sleep 0.1; done
    sleep 1.5
    s="first: $(cat "$D/receiver-state" 2>/dev/null || echo absent), $(grep -c "state file not written" "$D/airplayd.log") line(s)"
    rmdir "$D/receiver-state.new"
    for i in $(seq 1 30); do grep -q "state=listening" "$D/receiver-state" 2>/dev/null && break; sleep 0.1; done
    s="$s; then: $(grep state= "$D/receiver-state" 2>/dev/null)"
    # the cable while the file says listening: the change that must not get lost
    mkdir "$D/receiver-state.new"; printf 'vendor_id::0x05ac\n' > "$D/pps/iphone"
    for i in $(seq 1 50); do grep -q "receiver .* -> yielded" "$D/airplayd.log" && break; sleep 0.1; done
    rmdir "$D/receiver-state.new"
    for i in $(seq 1 30); do grep -q "state=yielded" "$D/receiver-state" 2>/dev/null && break; sleep 0.1; done
    s="$s; cable: $(grep state= "$D/receiver-state" 2>/dev/null)"
    kill $pid 2>/dev/null; wait $pid 2>/dev/null
    [ "$s" = "first: absent, 1 line(s); then: state=listening; cable: state=yielded" ] || { echo "$s"; tail -20 "$D/airplayd.log"; return 1; }
    echo "airplayd: $s"
}
step "receiver state file retried" state_file_retry
# back from the cable, but the reopen request or the receiver state cannot be written (a directory where the temporary file goes):
# the request follows once both work; none when a phone has connected or the cable is back meanwhile
reopen_retry() {
    local D="$T/reoperr" pid port i s
    rm -rf "$D"; mkdir -p "$D/pair" "$D/hmi" "$D/fs" "$D/pps"
    port=$((20000 + RANDOM % 20000))
    { echo "log_path = $D/airplayd.log"; echo "pid_path = $D/airplayd.pid"; echo "log_level = 3"; echo "log_floor_kb = 0"
      echo "listen_addr = 127.0.0.1"; echo "listen_port = $port"; echo "ctl_port = 0"; echo "hmi_nudge_port = 0"; echo "hmi_audio_port = 0"
      echo "pi_file = $D/pair/pi"; echo "pk_file = $D/pair/pk.hex"; echo "ltsk_file = $D/pair/ltsk"; echo "peers_file = $D/pair/peers"
      echo "bt_phone_path = "; echo "auth_signer = fake"; echo "test_hooks = yes"; echo "wired_ipod_dev = "
      echo "wired_fs_dir = $D/fs"; echo "wired_pps_dir = $D/pps"
      echo "receiver_state_path = $D/receiver-state"; echo "heartbeat_path = $D/hb"; echo "phone_gone_path = $D/gone"
      echo "bt_reopen_path = $D/btro"; echo "bt_reopen_after_session_s = 0"
      echo "video_backend = file"; echo "video_file = $D/video.h264"; echo "audio_sink = none"
      echo "wired_quiet_s = 1"
    } > "$D/airplayd.conf"
    "$B/airplayd" -c "$D/airplayd.conf" > "$D/out.txt" 2>&1 & pid=$!
    rx() { local i; for i in $(seq 1 80); do [ "$(grep "receiver .* -> " "$D/airplayd.log" 2>/dev/null | tail -1 | sed 's/.* -> \([a-z]*\).*/\1/')" = $1 ] && return; sleep 0.1; done; s="$s never-$1"; }
    plug() { printf 'vendor_id::0x05ac\n' > "$D/pps/iphone"; rx yielded; }
    unplug() { rm -f "$D/pps/iphone"; rx listening; }
    asked() { [ -e "$D/btro" ] && echo asked || echo none; }
    said() { grep -c "$1" "$D/airplayd.log"; }
    s=
    rx listening
    # the request cannot be written: one log line over several tries, then one request
    plug; mkdir "$D/btro.new"; unplug; sleep 4.5
    s="$s request:$(asked),$(said "reopen request not written")"
    rmdir "$D/btro.new"; for i in $(seq 1 30); do [ -e "$D/btro" ] && break; sleep 0.1; done
    s="$s,$(asked),$(said "back from the cable: Bluetooth reopen request written")"
    rm -f "$D/btro"; sleep 2.5; s="$s,$(asked)"
    # the receiver state cannot be written: no request before it says listening
    plug; mkdir "$D/receiver-state.new"; unplug; sleep 2.5
    s="$s state:$(asked),$(said "reopen request waits for the receiver state file")"
    rmdir "$D/receiver-state.new"; for i in $(seq 1 30); do [ -e "$D/btro" ] && break; sleep 0.1; done
    s="$s,$(asked),$(grep state= "$D/receiver-state")"; rm -f "$D/btro"
    # a phone connects while the request waits, and leaves before it is due
    plug; mkdir "$D/btro.new"; unplug; exec 9<> "/dev/tcp/127.0.0.1/$port"; sleep 0.7; exec 9>&-; rmdir "$D/btro.new"; sleep 3
    s="$s phone:$(asked)"
    # the cable is back while the request waits
    plug; mkdir "$D/btro.new"; unplug; plug; rmdir "$D/btro.new"; sleep 3
    s="$s cable:$(asked)"
    kill $pid 2>/dev/null; wait $pid 2>/dev/null
    [ "$s" = " request:none,1,asked,1,none state:none,1,asked,state=listening phone:none cable:none" ] || { echo "$s"; tail -30 "$D/airplayd.log"; return 1; }
    echo "airplayd:$s"
}
step "bt reopen request retried" reopen_retry
echo "airplayd tests: $PASSED passed, $FAILED failed, $SKIPPED skipped"
[ $FAILED = 0 ]
