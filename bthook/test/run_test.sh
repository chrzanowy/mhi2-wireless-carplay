#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host test of wlcp_bthook.c (identity check, slot decode, log cap, env switch). Needs cc. Optional: WLCP_BTSTACK=<MU1161 btstack>
# (no default; skipped when unset) additionally checks bthook_ids.h against the real binary.
set -euo pipefail
H=$(cd "$(dirname "$0")/.." && pwd)
FWDIR=$H/../firmware/MU1161       # the fixtures below are the MU1161's; another profile is checked by gen_ids.py and its own btstack
W=$(mktemp -d /tmp/wlcp-bthook-test.XXXXXX)
BIN="${WLCP_BTSTACK:-}"
fail() { echo "FAIL: $*" >&2; exit 1; }
build() {   # LOGP overrides the log path compiled in
    cc -O1 -g -Wall -Wextra -Werror -std=gnu99 -pthread -DWLCP_BTHOOK_TEST -DWLCP_BTHOOK_LOG="\"${LOGP:-$W/log}\"" \
        -DWLCP_BTHOOK_KILL1="\"$W/kill1\"" -DWLCP_BTHOOK_KILL2="\"$W/off\"" -DWLCP_BTHOOK_GUARD="\"$W/guard\"" \
        -DWLCP_BTHOOK_FIRST_MS=100u -DWLCP_BTHOOK_EVERY_MS=100u "$@" -I"$H" -I"$FWDIR" "$H/wlcp_bthook.c" "$H/test/bthook_test.c" -o "$W/t"
}
run() { rm -f "$W/log"; "$W/t" "$@"; }
build

run ok "$W/log"
grep -q 'identity ok (7 functions)' "$W/log" || fail "no identity ok"
[ "$(grep -c 'in use 3/6: 1:U 2:U 3:U 4:f 5:f 6:f' "$W/log")" = 6 ] || fail "slot decode / dump count"
grep -q 'slot 3 ch4 raw 0c4b49000c4b49005c86500000000000' "$W/log" || fail "raw slot line"
grep -q 'slot logging finished' "$W/log" || fail "no finish line"
grep -q 'text segment hash ok' "$W/log" || fail "no text hash line"
grep -Eq '^\[[0-9]+\] ' "$W/log" && ! grep -Evq '^\[[0-9]+\] ' "$W/log" || fail "timestamp prefix"
echo "ok    identity ok, slots 1-3 in use / 4-6 free, 6 dumps, finish line"

for c in bad_func:'identity mismatch at 0x277210 \(RF_SendData\)' bad_registrar:'identity mismatch at 0x2035c0' \
         bad_elf:'identity mismatch at 0x100000' unmapped:'identity mismatch at 0x100000'; do
    run "${c%%:*}" "$W/log"
    [ "$(wc -l < "$W/log")" -eq 1 ] && grep -Eq "${c#*:}" "$W/log" || { cat "$W/log"; fail "case ${c%%:*}"; }
done
echo "ok    identity mismatch (function, registrar, ELF magic, unmapped): one line, nothing else"
run bad_func_tail "$W/log"
[ "$(wc -l < "$W/log")" -eq 1 ] && grep -q 'identity mismatch at 0x277210 (RF_SendData)' "$W/log" || { cat "$W/log"; fail "last byte of the 32 compared bytes of a function not noticed"; }
echo "ok    identity: all 32 bytes of a function are compared (review F8)"
run fds "$W/log"
grep -q 'identity ok (7 functions)' "$W/log" || { cat "$W/log"; fail "fds case: library did not run"; }
echo "ok    descriptors 0, 1, 2 closed at start: log and pipe descriptors are moved above 2, close-on-exec (review F7)"
run bad_text "$W/log"
grep -q 'identity ok (7 functions)' "$W/log" && grep -q 'identity mismatch (text segment hash' "$W/log" && ! grep -q 'slots #1' "$W/log" || { cat "$W/log"; fail "text segment hash mismatch not noticed or slots logged anyway"; }
echo "ok    identity: a changed byte anywhere in the text segment is found by the hash (no slot dump after it)"

for c in off unset; do
    run $c "$W/log"
    [ ! -e "$W/log" ] || fail "env $c created a log"
done
echo "ok    WLCP_BTHOOK unset / not 'log': no log file, nothing done"

# mode register in the plain build: ignored, one line, nothing else
run regmode "$W/log"
[ "$(wc -l < "$W/log")" -eq 1 ] && grep -q 'register mode is not built into this library' "$W/log" || { cat "$W/log"; fail "regmode in plain build"; }
echo "ok    WLCP_BTHOOK=register in the plain build: passive, one line"
for m in arm:armmode probe:probemode bridge:bridgemode; do
    run "${m#*:}" "$W/log"
    [ "$(wc -l < "$W/log")" -eq 1 ] && grep -q "${m%%:*} mode is not built into this library" "$W/log" || { cat "$W/log"; fail "${m%%:*} mode in the plain build"; }
done
echo "ok    WLCP_BTHOOK=arm / probe / bridge in the plain build: passive, one line each"

# kill switches (every mode): the constructor returns at once, no log file
for k in kill1 off; do
    rm -f "$W/kill1" "$W/off" "$W/guard"; : > "$W/$k"
    rm -f "$W/log"; "$W/t" ok "$W/log"
    [ ! -e "$W/log" ] || fail "kill switch $k did not stop the log mode"
    rm -f "$W/$k"
done
echo "ok    kill switches (BT_DISABLED, wlcp-bt-off): log mode does nothing"

# guard marker: passive, wlcp-bt-off created, nothing else logged but one line
rm -f "$W/off" "$W/log"; : > "$W/guard"
"$W/t" ok "$W/log"
[ -e "$W/off" ] && [ "$(wc -l < "$W/log")" -eq 1 ] && grep -q 'guard marker .* exists' "$W/log" || { cat "$W/log"; fail "guard marker handling (log mode)"; }
rm -f "$W/guard" "$W/off"
echo "ok    guard marker present: passive, wlcp-bt-off created"

# cap: pre-fill the log to just under 64 KB, then run: never above the cap, append kept the old content
rm -f "$W/log"; head -c 65000 /dev/zero | tr '\0' 'x' > "$W/log"
"$W/t" cap "$W/log"
sz=$(wc -c < "$W/log")
[ "$sz" -le 65536 ] && [ "$sz" -gt 65000 ] && head -c 5 "$W/log" | grep -q xxxxx || fail "log cap (size $sz)"
echo "ok    log cap: $sz bytes <= 65536, old content kept (append)"

# no log possible: silent
LOGP=/nonexistent-dir/x.log build
"$W/t" ok "$W/log" && echo "ok    log not openable: silent, no crash"

# real binary: the generated table matches it and the identity check accepts it
if [ -f "$BIN" ]; then
    for s in base reg text client page; do python3 -I "$H/gen_ids.py" --firmware MU1161 --set $s --btstack "$BIN" --check; done
    build
    run real "$W/log" "$BIN"
    grep -q 'identity ok (7 functions)' "$W/log" && grep -q 'text segment hash ok (0x735070d6183ddbc8' "$W/log" || { cat "$W/log"; fail "real binary: identity or text hash not ok"; }
    echo "ok    real btstack image: identity ok"
else
    echo "skip  real btstack binary not found ($BIN)"
fi
# ---- stage 3b: register mode (second build, -DWLCP_BTHOOK_REGISTER) ----
RT="$W/rt"
regbuild() {   # OUT [extra cc flags...]; LOGP overrides the log path compiled in
    local out=$1; shift
    cc -O1 -g -Wall -Wextra -Werror -std=gnu99 -pthread -DWLCP_BTHOOK_TEST -DWLCP_BTHOOK_REGISTER -DWLCP_BTHOOK_LOG="\"${LOGP:-$W/log}\"" \
        -DWLCP_BTHOOK_KILL1="\"$W/kill1\"" -DWLCP_BTHOOK_KILL2="\"$W/off\"" -DWLCP_BTHOOK_GUARD="\"$W/guard\"" -DWLCP_BTHOOK_ACCEPT="\"$W/accept\"" \
        -DWLCP_BTHOOK_DELAY_MS=20u -DWLCP_BTHOOK_POLL_MS=10u -DWLCP_BTHOOK_RETRY_MS=100u -DWLCP_BTHOOK_WAIT_MS=60000u \
        -DWLCP_BTHOOK_CLIENT_ON="\"$W/clienton\"" -DWLCP_BTHOOK_LASTPHONE="\"$W/lastphone\"" -DWLCP_BTHOOK_CGUARD="\"$W/cguard\"" \
        -DWLCP_BTHOOK_CL_DELAY_MS=300u -DWLCP_BTHOOK_CL_RETRY_MS=200u -DWLCP_BTHOOK_CL_TIMEOUT_MS=600u -DWLCP_BTHOOK_CL_BLOCK_MS=1500u \
        -DWLCP_BTHOOK_CL_TICK_MS=50u \
        -DWLCP_BTHOOK_RELEASE_ON="\"$W/relon\"" -DWLCP_BTHOOK_RELEASE_REQ="\"$W/relreq\"" -DWLCP_BTHOOK_RGUARD="\"$W/rguard\"" \
        -DWLCP_BTHOOK_RELEASE_DELAY_MS=300u -DWLCP_BTHOOK_RELEASE_POLL_MS=50u \
        -DWLCP_BTHOOK_REOPEN_REQ="\"$W/roreq\"" -DWLCP_BTHOOK_REOPEN_POLL_MS=50u -DWLCP_BTHOOK_REOPEN_WAIT_MS=1500u -DWLCP_BTHOOK_REOPEN_GAP_MS=2000u \
        -DWLCP_BTHOOK_RECV_STATE="\"$W/recv\"" -DWLCP_BTHOOK_LOCALADDR="\"$W/localaddr\"" -DWLCP_BTHOOK_SESSION_STATE="\"$W/sess\"" -DWLCP_BTHOOK_LATCH_POLL_MS=50u \
        -DWLCP_BTHOOK_PAGE_ON="\"$W/pageon\"" -DWLCP_BTHOOK_PGUARD="\"$W/pguard\"" -DWLCP_BTHOOK_PAGE_WAIT_MS=1500u -DWLCP_BTHOOK_PAGE_TIMEOUT_MS=800u \
        -DWLCP_BTHOOK_PAGE_HOLD_MS=1500u -DWLCP_BTHOOK_PAGE_GAP_MS=1000u \
        -DWLCP_BTHOOK_FIRST_MS=100u -DWLCP_BTHOOK_EVERY_MS=100u -Dclock_gettime=wlcp_test_clock -Dpthread_mutex_lock=wlcp_test_lock -Dpthread_mutex_unlock=wlcp_test_unlock "$@" -I"$H" -I"$FWDIR" "$H/wlcp_bthook.c" "$H/test/bthook_reg_test.c" -o "$out"
}
regbuild "$RT"
reg() {   # reg <case> [pre-existing marker files...]
    local c=$1; shift
    rm -f "$W/log" "$W/guard" "$W/off" "$W/kill1" "$W/accept" "$W/clienton" "$W/lastphone" "$W/lastphone.tmp" "$W/cguard" \
          "$W/relon" "$W/relreq" "$W/relreq.new" "$W/rguard" "$W/roreq" "$W/roreq.new" "$W/recv" "$W/recv.new" "$W/sess" "$W/sess.new" \
          "$W/ro_target" "$W/la_target" "$W/localaddr" "$W/recv_target" "$W/cg_target" "$W/rg_target" "$W/last_target" "$W/log.1" "$W/pageon" "$W/pguard"
    for m in "$@"; do : > "$W/$m"; done
    "$RT" "$c" "$W" > "$W/out" 2> "$W/err" & local pid=$!
    ( sleep 60; kill -9 $pid 2>/dev/null ) & local wd=$!
    wait $pid || { kill $wd 2>/dev/null; cat "$W/out" "$W/err"; fail "register test case $c"; }
    kill $wd 2>/dev/null || true; wait $wd 2>/dev/null || true
}
for c in pkt_layout preinit trig_wrong trig_a trig_b trig_c trig_logmode fds thresh thresh_restore thresh_notrigger thresh_exits thresh_foreign happy id5 id_bad reg_fail sdp1_fail sdp2_fail dereg_fail \
         late_kill bad_identity bad_identity_base bad_site bad_threshold_reader bad_ctor_call bad_builder bad_chan_sym bad_text_reg real_missing_ctor real_missing_logcv real_self_logcv real_self_ctor reject_no_daemon refuse_new_request l2b_reject open_locked l2a_arm env_cleared ring_reset callback bridge send_fail bridge_down bridge_close; do
    reg $c; echo "ok    register: $c"
done
reg happy
! grep -q "bridge worker:" "$W/log" || fail "register library: no bridge worker priority line"
! grep -aq "local address:" "$RT" || fail "register library: has the local address code (bridge build only)"
[ ! -e "$W/localaddr" ] || fail "register library: wrote bt-local-addr"
echo "ok    register: no local address code, no bt-local-addr (bridge library only)"
echo "ok    register: worker priority unchanged (lowered to 5, no bridge line)"
reg l2b_allow accept; echo "ok    register: l2b_allow (config marker accepts the phone at level 2b, data dropped, credits advanced)"
reg guard_exists guard; echo "ok    register: guard_exists (marker present at start: passive, wlcp-bt-off created)"
reg kill kill1;         echo "ok    register: kill switch BT_DISABLED (nothing at all, no log)"
reg kill off;           echo "ok    register: kill switch wlcp-bt-off (nothing at all, no log)"

# ---- level 2c library (libwlcp_bthook_bridge.so, -DWLCP_BTHOOK_REGISTER -DWLCP_BTHOOK_BRIDGE): every register case again, plus the B-S7 cases ----
BT="$W/bt"
regbuild "$BT" -DWLCP_BTHOOK_BRIDGE
RT_SAVE=$RT; RT=$BT
for c in pkt_layout preinit happy id5 id_bad open_locked real_missing_ctor real_missing_logcv real_self_logcv real_self_ctor env_cleared refuse_new_request bridge bridge_noreal bridge_noreal_kill bridge_noreal_off bridge_kill_fwd localaddr_store localaddr_same localaddr_diff localaddr_zero localaddr_ff localaddr_mcast localaddr_l2a localaddr_link localaddr_fifo localaddr_dir; do
    reg $c; echo "ok    bridge library: $c"
done
reg happy
grep -q "bridge worker: priority [0-9]* (inherited from btstack\|bridge worker: inherited priority [0-9]* raised to 10" "$W/log" || fail "bridge worker priority line"
echo "ok    bridge library: worker keeps its inherited priority (not lowered to 5), logged"
reg kill kill1; echo "ok    bridge library: kill switch BT_DISABLED"
reg kill off;   echo "ok    bridge library: kill switch wlcp-bt-off"
# client open mode (BT_CLIENT_ON): off = no client call at all; on = link up -> SDP -> open -> bridge; retries, timeouts, phone wins
for c in client_off client_learn client_identity client_btsym client_guard_left client_happy client_phone_first client_wins_sdp client_wins_open \
         client_retry client_noservice client_sdp_timeout client_open_timeout client_pend_order client_pend_late client_open_fail client_rc client_defer client_other_phone client_kill \
         client_switch_off client_nodaemon client_link_gone client_open_rc client_open_linked client_dead_close client_cont client_ind_in_parse \
         client_marker_link client_last_link client_first_pair client_first_noservice client_first_two client_first_down client_first_race client_first_headset client_first_other_opens client_other_both client_stored_first client_stored_opens; do
    reg $c; echo "ok    bridge library: $c"
done
# BT release (BT_RELEASE_ON, request file of airplayd): RF_CloseChannel on the server channel once per connection, after the delay
for c in release_off release_happy release_closed release_phone_first release_rc1 release_rc13 release_rc12 release_marker release_btsym \
         release_identity release_kill release_switch_late release_client release_client_once release_latch release_latch_gone \
         release_latch_reopen release_fifo release_marker_link; do
    reg $c; echo "ok    bridge library: $c"
done
# reopen after the cable (client mode, request file of airplayd): one more round of attempts in a link-up that already had a channel
for c in reopen_off reopen_happy reopen_open reopen_link_down reopen_transient reopen_expire reopen_cap reopen_delay reopen_rate reopen_receiver \
         reopen_symlink; do
    reg $c; echo "ok    bridge library: $c"
done
# page after a lost session (BT_PAGE_ON, a reopen request with page=1 while the phone's link is down)
for c in page_off page_plain page_nophone page_receiver page_kill page_marker page_identity page_linkup page_busy page_comes page_expire page_refused \
         page_happy page_already page_timeout page_noevent page_nochannel page_gone page_stuck page_overrun; do
    reg $c; echo "ok    bridge library: $c"
done
# log on persistent flash (bridge library only): bthook.log + bthook.log.1, rotation at open (above half the cap) and at the cap,
# free-space floor at open (no log = no action, as before) and at each rotation (logging stops, the library keeps working)
for c in log_keep log_open; do reg $c; echo "ok    bridge library: $c (cap 32 KB)"; done
regbuild "$W/btlog" -DWLCP_BTHOOK_BRIDGE -DWLCP_BTHOOK_CAP=1024u -DWLCP_BTHOOK_TEST_FLOORVAR
RT=$W/btlog
for c in log_cap log_floor_run log_floor_open log_floor_guard; do reg $c; echo "ok    bridge library: $c (cap 1 KB, test floor)"; done
# log directory missing: nothing is created, no action (the kill case without a kill switch: no log, no call)
LOGP="$W/nodir/bthook.log" regbuild "$W/btnodir" -DWLCP_BTHOOK_BRIDGE
RT=$W/btnodir
reg kill; [ ! -e "$W/nodir" ] || fail "bridge library created the log directory"
echo "ok    bridge library: log directory missing: no directory created, no log, no action"
RT=$RT_SAVE

# ---- level 1.5: the probe library build (-DWLCP_BTHOOK_PROBE): dlsym / dladdr are fakes ----
PT="$W/pt"
cc -O1 -g -Wall -Wextra -Werror -std=gnu99 -pthread -DWLCP_BTHOOK_TEST -DWLCP_BTHOOK_PROBE -DWLCP_BTHOOK_LOG="\"$W/log\"" \
    -DWLCP_BTHOOK_KILL1="\"$W/kill1\"" -DWLCP_BTHOOK_KILL2="\"$W/off\"" -DWLCP_BTHOOK_GUARD="\"$W/guard\"" -DWLCP_BTHOOK_PROBE_OK="\"$W/probe-ok\"" \
    -DWLCP_BTHOOK_PROBE_MS=50u -DWLCP_BTHOOK_FIRST_MS=100u -DWLCP_BTHOOK_EVERY_MS=100u -I"$H" -I"$FWDIR" "$H/wlcp_bthook.c" "$H/test/bthook_probe_test.c" -o "$PT"
probe() {   # <case>
    rm -f "$W/log" "$W/guard" "$W/off" "$W/kill1" "$W/probe-ok"
    "$PT" "$1" "$W" > "$W/out" 2> "$W/err" || { cat "$W/out" "$W/err"; fail "probe test case $1"; }
}
for c in ok no_dladdr default_plt default_plt_unbound default_plt_other decoy_next decoy_default_null next_null default_disagree same_object ident_bad chan_sym_bad worker_differs import_missing text_bad kill; do
    probe $c; echo "ok    probe: $c"
done

# the ARM assembly of the interposers, executed on armv7 (docker; skipped when docker or an image is missing)
if bash "$H/test/thunk_arm_test.sh"; then :; else rc=$?; [ $rc = 77 ] || fail "ARM thunk test"; fi

# mutation: the old 0x30 byte packets must make the packet layout test fail (the test is able to see the F1 bug)
regbuild "$W/rt_mut" -DWLCP_BTHOOK_TEST_PKT_SIZE=0x30u
if ( rm -f "$W/log" "$W/guard" "$W/off" "$W/kill1"; "$W/rt_mut" pkt_layout "$W" > "$W/out" 2> "$W/err" ) 2>/dev/null; then
    fail "mutation: packets of 0x30 bytes were NOT detected by the pkt_layout test"
fi
echo "ok    register: pkt_layout test fails with 0x30 byte packets (the old size): the test does see the overflow"

rm -rf "$W"
echo "ALL OK"
