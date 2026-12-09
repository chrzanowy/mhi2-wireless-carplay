#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host tests of the cluster producer. Exit 0 = passed, 77 = SKIPPED (libsodium not fetched or ffmpeg without libx264), else failed.
#  1. the vendored contract files still match the sha256 sums in vendor/pmcp-contract/PROVENANCE
#  2. a real H.264 stream from ffmpeg (x264 baseline 400x240, 30 fps, GOP 30, AUDs), turned into AVCC frames + avcC by the test
#  3. test_cluster: rx state machine and producer in-process against a ring file in a temp dir (made with the contract's create
#     helper; the producer only opens it), real clock for the preemption deadline, virtual clock for the keyframe rate limit
#  4. the daemon wlcp-cluster in real time between a fake phone (TCP, sealed records) and the contract's fake_consumer: frames,
#     timestamps and keyframe hints as sent, IDR request files, preemption by `wired` and retake, bad tag, a new connection
#     replacing a hung one (owner kept, fresh nonce counter), idle timeout, pid file, second instance, bad config (also
#     retake_ms below 200), SIGTERM, log cap, no key in the log; then a second daemon with the EMFILE test hook (accept pause)
#  5. test_cluster built with -fsanitize=undefined; with CLUSTER_ASAN=1 also with -fsanitize=address (it hangs at start-up on
#     the author's Mac, as for the other modules, so it is optional)
set -u
H=$(cd "$(dirname "$0")/.." && pwd)
SODIUM=${SODIUM:-$H/../pairing/build/sodium}
[ -f "$SODIUM/lib/libsodium.a" ] || { echo "SKIPPED: libsodium not fetched (run pairing/fetch-libsodium.sh)"; exit 77; }
command -v ffmpeg >/dev/null || { echo "SKIPPED: ffmpeg not found"; exit 77; }
ffmpeg -hide_banner -encoders 2>/dev/null | grep -q ' libx264 ' || { echo "SKIPPED: ffmpeg lacks libx264"; exit 77; }

B="$H/build"
T=$(mktemp -d "${TMPDIR:-/tmp}/cluster-test.XXXXXX")
DPID= FPID=
cleanup() { [ -n "$DPID" ] && kill "$DPID" 2>/dev/null; [ -n "$FPID" ] && kill "$FPID" 2>/dev/null; if [ -n "${CLUSTER_KEEP:-}" ]; then echo "kept: $T"; else rm -rf "$T"; fi; }
trap cleanup EXIT
FAILED=0 PASSED=0
fail() { echo "FAIL: $*"; FAILED=$((FAILED + 1)); }
ok() { PASSED=$((PASSED + 1)); }
chk() { local name=$1; shift; if "$@"; then ok; else fail "$name"; fi; }
waitgrep() { # FILE PATTERN TENTHS
    local i=0
    while [ $i -lt "$3" ]; do grep -q -- "$2" "$1" 2>/dev/null && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
sha() { if command -v shasum >/dev/null; then shasum -a 256 "$1"; else sha256sum "$1"; fi | awk '{print $1}'; }

# ---- 1. vendored files
nv=0
while read -r sum f; do
    case "$sum" in [0-9a-f]*) ;; *) continue ;; esac
    [ ${#sum} = 64 ] || continue
    nv=$((nv + 1))
    [ "$(sha "$H/$f")" = "$sum" ] && ok || fail "vendored file changed: $f (copy a new revision and update PROVENANCE)"
done < "$H/vendor/pmcp-contract/PROVENANCE"
[ $nv = 4 ] && ok || fail "PROVENANCE lists $nv files, want 4"

# ---- 2. reference stream
ffmpeg -nostdin -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=400x240:rate=30 -t 3 -c:v libx264 -profile:v baseline \
    -preset veryfast -g 30 -keyint_min 30 -sc_threshold 0 -bf 0 -pix_fmt yuv420p -x264-params aud=1 -f h264 "$T/ref.h264" \
    || { echo "FAIL: ffmpeg could not make the reference stream"; exit 1; }

# ---- 3. in-process tests
make -s -C "$H" SODIUM="$SODIUM" "$B/wlcp-cluster" "$B/test_cluster" "$B/fakephone" "$B/fake_consumer" || exit 1
mkdir "$T/unit"
"$B/test_cluster" "$T/unit" "$T/ref.h264" > "$T/unit.out" 2>&1 || fail "test_cluster"
grep -E "FAIL|checks" "$T/unit.out"
UNIT=$(sed -n 's/^\([0-9]*\) checks.*/\1/p' "$T/unit.out")

# ---- 4. daemon in real time
D=$T/run; mkdir -p "$D"
SRC=$D/most-src RING=$D/ring.bin IDR=$D/idr.request
KEY=5f1e2d3c4b5a69788796a5b4c3d2e1f00f1e2d3c4b5a69788796a5b4c3d2e1f0
P=$((40000 + RANDOM % 20000))
"$B/fake_consumer" --dir "$SRC" --ring "$RING" --idr "$IDR" --idr-every 1 --duration 90 > "$T/fc.out" 2>&1 & FPID=$!
waitgrep "$T/fc.out" "event=start" 100 || fail "fake_consumer did not start"
cat > "$T/c.conf" <<EOF
# daemon test
listen = 127.0.0.1:$P
stream_key = $KEY
log_path = $T/cluster.log
log_cap_kb = 16
log_level = 2
pid_path = $T/cluster.pid
most_src_dir = $SRC
ring_path = $RING
idr_path = $IDR
idle_timeout_ms = 1000
retake_ms = 300
stats_interval_s = 1
EOF
"$B/wlcp-cluster" -c "$T/c.conf" & DPID=$!
waitgrep "$T/cluster.log" "wlcp-cluster running" 100 || fail "daemon did not start: $(tail -3 "$T/cluster.log" 2>&1)"
chk "pid file" [ "$(cat "$T/cluster.pid" 2>/dev/null)" = "$DPID" ]
"$B/wlcp-cluster" -c "$T/c.conf" 2>/dev/null; chk "second instance refused" [ $? = 3 ]
sed "s/^stream_key = .*/stream_key = ${KEY:0:62}/" "$T/c.conf" > "$T/bad.conf"
"$B/wlcp-cluster" -c "$T/bad.conf" 2> "$T/bad.err"; chk "bad config refused" [ $? = 2 ]
chk "bad config message names no key" bash -c "! grep -q '${KEY:0:16}' '$T/bad.err'"
for v in "retake_ms = 0" "retake_ms = 199" "owner_idle_ms = 100"; do
    { grep -v "^${v%% *} " "$T/c.conf"; echo "$v"; } > "$T/bad2.conf"
    "$B/wlcp-cluster" -c "$T/bad2.conf" 2> "$T/bad2.err"; chk "config '$v' refused" [ $? = 2 ]
    chk "config '$v': message names the key" grep -q "'${v%% *}'" "$T/bad2.err"
done

# 4a. one stream: every frame as sent
"$B/fakephone" $P $KEY "$T/ref.h264" --fps 30 --expect "$T/exp_a.txt" > "$T/ph_a.out" 2>&1 || fail "fake phone A: $(cat "$T/ph_a.out")"
waitgrep "$T/fc.out" "event=session src=wireless state=stop .* reason=done" 50 || fail "no session stop reason=done"
sed -n 's/^frame seq=[0-9]* \(size=[0-9]* key=[0-9]\) fno=[0-9]* \(ts=[0-9.]*\) .*/\1 \2/p' "$T/fc.out" > "$T/got_a.txt"
chk "4a: 90 frames sent" [ "$(wc -l < "$T/exp_a.txt" | tr -d ' ')" = 90 ]
chk "4a: frames, sizes, keyframe hints and timestamps as sent" cmp -s "$T/exp_a.txt" "$T/got_a.txt"
chk "4a: 3 keyframes" [ "$(grep -c 'key=1' "$T/got_a.txt")" = 3 ]
first=$(grep -E '^(config|frame) ' "$T/fc.out" | head -1)
chk "4a: avcC before the first frame" [ "${first%% *}" = config ]
chk "4a: session start" grep -q "event=session src=wireless state=start" "$T/fc.out"
chk "4a: no drops at the consumer" bash -c "! grep -qE 'event=(drop|bad-frame|bad-config|overrun)' '$T/fc.out'"
chk "4a: consumer IDR requests seen" grep -q "keyframe request (consumer)" "$T/cluster.log"
chk "4a: owner released" [ ! -e "$SRC/owner" ]

# 4b. preemption by the cable, retake after it is gone
n0=$(wc -l < "$T/fc.out")
"$B/fakephone" $P $KEY "$T/ref.h264" --fps 30 --repeat 2 > "$T/ph_b.out" 2>&1 & PH=$!
waitgrep "$T/cluster.log" "connection accepted: streaming" 30 || fail "4b: not streaming"
sleep 1.2
gen=$(sed -n 's/.* gen=\([0-9]*\) .*/\1/p' "$SRC/owner")
# a live wired owner with its session (no since_ms: the shell has no monotonic clock; a since_ms older than 10 s without a
# wired.session of that gen would make the owner stale, and the contract lets us take it back)
echo "v=1 state=start gen=$((gen + 1)) pid=$$ ts_ms=1 reason=start" > "$SRC/wired.session"
echo "v=1 src=wired pid=$$ gen=$((gen + 1)) kind=in" > "$SRC/owner.tmp.x" && mv "$SRC/owner.tmp.x" "$SRC/owner"
waitgrep "$T/cluster.log" "preempted: owner now src=wired" 10 || fail "4b: preemption not seen within 1 s"
waitgrep "$T/fc.out" "state=stop gen=$gen reason=preempted" 10 || fail "4b: no session stop reason=preempted"
sleep 0.5
chk "4b: wired owner untouched" grep -q "src=wired pid=$$" "$SRC/owner"
chk "4b: still waiting while wired lives" bash -c "! grep -q 'retake: streaming' '$T/cluster.log'"
rm -f "$SRC/owner"; echo "v=1 state=stop gen=$((gen + 1)) pid=$$ ts_ms=2 reason=done" > "$SRC/wired.session"
waitgrep "$T/cluster.log" "retake: streaming" 20 || fail "4b: no retake after the owner was freed"
wait $PH || fail "4b: fake phone: $(cat "$T/ph_b.out")"
ndone() { tail -n +$((n0 + 1)) "$T/fc.out" | grep -c "src=wireless state=stop .*reason=done"; }
i=0; while [ $i -lt 50 ] && [ "$(ndone)" -lt 1 ]; do sleep 0.1; i=$((i + 1)); done
chk "4b: session stop reason=done after the retake" [ "$(ndone)" = 1 ]
tail -n +$((n0 + 1)) "$T/fc.out" > "$T/fc_b.out"
chk "4b: config re-sent after the retake" [ "$(grep -c '^config ' "$T/fc_b.out")" -ge 2 ]
chk "4b: frames after the retake" [ "$(awk '/src=wireless state=start/{n=0} /^frame /{n++} END{print n+0}' "$T/fc_b.out")" -gt 0 ]
# the request at the retake may fall inside the 1 s rate limit of an earlier one; a keyframe that comes in the meantime answers
# it, so it is never sent. Either way the first frame written after the retake must be a keyframe.
first_b=$(awk '/src=wireless state=start/{s=1; next} s && /^frame /{print; exit}' "$T/fc_b.out")
chk "4b: keyframe requested at retake, or the first frame after it is a keyframe" \
    bash -c "grep -q 'keyframe request (start)' '$T/cluster.log' || [[ '$first_b' == *' key=1 '* ]]"

# 4c. bad tag ends the stream
"$B/fakephone" $P $KEY "$T/ref.h264" --fps 0 --corrupt-frame 10 > "$T/ph_c.out" 2>&1 || fail "4c: fake phone: $(cat "$T/ph_c.out")"
waitgrep "$T/cluster.log" "connection closed (error)" 30 || fail "4c: no close on a bad tag"
chk "4c: bad tag logged" grep -q "stream: bad tag" "$T/cluster.log"
waitgrep "$T/fc.out" "reason=error" 20 || fail "4c: no session stop reason=error"

# 4d. a new connection replaces a hung one (Wi-Fi drop without FIN): the owner and its session stay, the new connection opens
#     with a fresh nonce counter; then the idle timeout ends a silent connection
nl0=$(wc -l < "$T/cluster.log"); n0=$(wc -l < "$T/fc.out")
"$B/fakephone" $P $KEY "$T/ref.h264" --fps 0 --hold-ms 2500 > "$T/ph_d1.out" 2>&1 & PH=$!
waitgrep "$T/cluster.log" "connection accepted" 30
sleep 0.3
"$B/fakephone" $P $KEY "$T/ref.h264" --fps 30 --expect "$T/exp_d.txt" > "$T/ph_d2.out" 2>&1 || fail "4d: fake phone 2: $(cat "$T/ph_d2.out")"
wait $PH
waitgrep "$T/cluster.log" "connection closed (done)" 30 || fail "4d: second connection did not end with done"
i=0; while [ $i -lt 30 ] && ! tail -n +$((n0 + 1)) "$T/fc.out" | grep -q "src=wireless state=stop"; do sleep 0.1; i=$((i + 1)); done
sleep 0.3
tail -n +$((nl0 + 1)) "$T/cluster.log" > "$T/log_d.txt"
tail -n +$((n0 + 1)) "$T/fc.out" > "$T/fc_d.out"
chk "4d: new connection replaced the hung one" grep -q "new connection replaces the old one" "$T/log_d.txt"
chk "4d: owner kept over the replacement" grep -q "connection accepted: ring owner kept" "$T/log_d.txt"
chk "4d: no bad tag (fresh nonce counter)" bash -c "! grep -q 'bad tag' '$T/log_d.txt'"
chk "4d: one session start, one stop (no gap in ownership)" \
    [ "$(grep -c 'src=wireless state=start' "$T/fc_d.out")" = 1 -a "$(grep -c 'src=wireless state=stop' "$T/fc_d.out")" = 1 ]
sed -n 's/^frame seq=[0-9]* \(size=[0-9]* key=[0-9]\) fno=[0-9]* \(ts=[0-9.]*\) .*/\1 \2/p' "$T/fc_d.out" | tail -90 > "$T/got_d.txt"
chk "4d: the new connection's 90 frames reached the ring as sent" cmp -s "$T/exp_d.txt" "$T/got_d.txt"
"$B/fakephone" $P $KEY "$T/ref.h264" --fps 0 --hold-ms 2500 > "$T/ph_d3.out" 2>&1 & PH=$!
waitgrep "$T/cluster.log" "connection closed (phone-gone)" 40 || fail "4d: no idle timeout"
wait $PH
chk "4d: idle timeout logged" grep -q "no data for 1000 ms" "$T/cluster.log"

# 4e. SIGTERM
kill -TERM $DPID; wait $DPID; rc=$?; DPID=
chk "SIGTERM exit status" [ $rc = 0 ]
chk "pid file removed" [ ! -e "$T/cluster.pid" ]
chk "clean stop logged" grep -q "stopped (clean)" "$T/cluster.log"
chk "log within its cap" [ "$(wc -c < "$T/cluster.log")" -le 16384 ]
chk "no key in the log" bash -c "! grep -qi -e '$KEY' -e '${KEY:0:16}' -e '${KEY:48:16}' '$T/cluster.log'"
kill $FPID 2>/dev/null; wait $FPID 2>/dev/null; FPID=
chk "consumer saw no bad frames" bash -c "! grep -qE 'event=(bad-frame|bad-config)' '$T/fc.out'"
grep -E "connection end" "$T/cluster.log" | head -1 | cut -c1-200

# 4f. accept() failing with EMFILE (test hook: the first 3 accepts fail): paused 1 s each time, one log line, then accepted
P2=$((P + 1))
sed -e "s/^listen = .*/listen = 127.0.0.1:$P2/" -e "s|^log_path = .*|log_path = $T/cluster2.log|" -e "s|^pid_path = .*|pid_path = $T/cluster2.pid|" \
    -e "s|^most_src_dir = .*|most_src_dir = $D/src2|" -e "s|^ring_path = .*|ring_path = $D/ring2.bin|" "$T/c.conf" > "$T/c2.conf"
echo "test_accept_emfile = 3" >> "$T/c2.conf"
echo "create_ring = yes" >> "$T/c2.conf"
"$B/wlcp-cluster" -c "$T/c2.conf" & DPID=$!
waitgrep "$T/cluster2.log" "wlcp-cluster running" 100 || fail "4f: daemon did not start"
t0=$(date +%s)
"$B/fakephone" $P2 $KEY "$T/ref.h264" --fps 0 > "$T/ph_f.out" 2>&1 || fail "4f: fake phone: $(cat "$T/ph_f.out")"
waitgrep "$T/cluster2.log" "connection accepted" 50 || fail "4f: never accepted"
t1=$(date +%s)
chk "4f: accept paused, logged once per burst" [ "$(grep -c 'accept: out of file descriptors (EMFILE)' "$T/cluster2.log")" = 1 ]
chk "4f: three failures took at least 2 s (no busy loop)" [ $((t1 - t0)) -ge 2 ]
kill -TERM $DPID; wait $DPID; DPID=
chk "4f: the stream after the pause ran to its end" grep -q "connection closed (done)" "$T/cluster2.log"

# ---- 5. sanitizers
make -s -C "$H" SODIUM="$SODIUM" OUT="$B/ubsan" SAN="-fsanitize=undefined -fno-sanitize-recover=undefined" "$B/ubsan/test_cluster" \
    && mkdir "$T/ubsan" && "$B/ubsan/test_cluster" "$T/ubsan" "$T/ref.h264" > "$T/ubsan.out" 2>&1 \
    && ok || fail "test_cluster under -fsanitize=undefined: $(grep -m3 -E 'runtime error|FAIL' "$T/ubsan.out")"
if [ -n "${CLUSTER_ASAN:-}" ]; then
    make -s -C "$H" SODIUM="$SODIUM" OUT="$B/asan" SAN="-fsanitize=address,undefined" "$B/asan/test_cluster" \
        && mkdir "$T/asan" && "$B/asan/test_cluster" "$T/asan" "$T/ref.h264" > "$T/asan.out" 2>&1 \
        && ok || fail "test_cluster under -fsanitize=address: $(grep -m3 -E 'ERROR|FAIL' "$T/asan.out")"
else
    echo "asan: SKIPPED (set CLUSTER_ASAN=1)"
fi

echo "cluster: test_cluster ${UNIT:-?} checks; script checks: $PASSED passed, $FAILED failed"
[ $FAILED = 0 ] && echo "cluster tests passed" || echo "cluster tests FAILED"
exit $((FAILED > 0))
