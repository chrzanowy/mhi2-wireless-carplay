# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: heartbeats of wlcpd and wlcp-bonjour, stuck processes, pidin, whose mdnsd it is, a stuck reset file
# runs: every shell
# quick: no
use guard receiver
# ---- hang review 2026-11-22: heartbeat of wlcpd and wlcp-bonjour (judged only once seen), stuck processes, pidin, reset file, mdnsd
# wlcp-bonjour without a heartbeat file (an older binary): never killed for it; wlcpd whose heartbeat stops: SIGTERM, counted, restarted
g_unit; echo hang > "$WDREC/mode-wlcp-bonjour"; echo late > "$WDREC/hb-wlcpd"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10
BJP=$(pidof_d wlcp-bonjour); WDP=$(pidof_d wlcpd)
wait_grep "$GLOG" "wlcpd pid $WDP: no heartbeat for" 15 && wait_grep "$GLOG" "wlcpd pid $WDP ended" 5 && ! alive "$WDP" \
    && ok "heartbeat: wlcpd whose wlcpd.hb stops moving gets SIGTERM and counts as an end (same rule as airplayd)" || bad "wlcpd heartbeat: $(tail -4 "$GLOG")"
sleep 1; alive "$BJP" && ! grep -q "wlcp-bonjour pid [0-9]*: no heartbeat" "$GLOG" \
    && ok "  ... wlcp-bonjour that never wrote wlcp-bonjour.hb (an older binary) is left alone after HB_FIRST" || bad "bonjour without hb killed: $(grep bonjour "$GLOG")"
g_reap; rm -f "$WDREC/hb-wlcpd"
g_unit; echo hanglate > "$WDREC/mode-wlcp-bonjour"; echo none > "$WDREC/hb-wlcpd"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10
BJP=$(pidof_d wlcp-bonjour); WDP=$(pidof_d wlcpd)
wait_grep "$GLOG" "wlcp-bonjour pid $BJP: no heartbeat for" 15 && wait_grep "$GLOG" "wlcp-bonjour pid $BJP ended" 5 && ! alive "$BJP" \
    && ok "heartbeat: wlcp-bonjour whose wlcp-bonjour.hb was seen and then stops: SIGTERM, counted as an end" || bad "bonjour heartbeat: $(tail -4 "$GLOG")"
alive "$WDP" && ! grep -q "wlcpd pid [0-9]*: no heartbeat" "$GLOG" && ok "  ... wlcpd without wlcpd.hb (an older binary) is left alone" || bad "wlcpd without hb killed"
g_reap; rm -f "$WDREC/hb-wlcpd" "$WDREC/mode-wlcp-bonjour"
# stuck: a daemon that survives SIGKILL (simulated: SIGKILL does nothing while $W/nokill9 exists) never blocks the guard
g_unit; echo hangstub > "$WDREC/mode-airplayd"; touch "$W/nokill9"; mkguard; gr_nokill9; g_run; wait_file "$RD/airplayd.pid" 10; APP=$(pidof_d airplayd); GP=$(gpid)
wait_grep "$GLOG" "airplayd pid $APP does not end, not even after SIGKILL" 20 && wait_grep "$RD/wlcp-guard.state" "stuck=$APP" 5 \
    && ok "stuck: a hung airplayd that survives SIGKILL is not waited for; state stuck=$APP" || bad "stuck airplayd: $(tail -4 "$GLOG")"
WDP=$(pidof_d wlcpd); kill -9 "$WDP"; wait_grep "$GLOG" "wlcpd pid $WDP ended" 5; sleep 0.5
alive "$(pidof_d wlcpd)" && [ "$(pidof_d wlcpd)" != "$WDP" ] && [ "$(grep -c 'airplayd started' "$GLOG")" = 1 ] && alive "$APP" \
    && ok "  ... the guard goes on (wlcpd restarted) and starts no second airplayd while the old pid lives" || bad "guard blocked or airplayd restarted: $(tail -4 "$GLOG")"
rm -f "$W/nokill9"; kill -9 "$APP"
wait_grep "$GLOG" "airplayd pid $APP (it did not end after SIGKILL) is gone now: airplayd may start again" 5 && wait_grep "$GLOG" "airplayd started" 5 \
    && i=0 && while [ "$(grep -c 'airplayd started' "$GLOG")" -lt 2 ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ "$(grep -c 'airplayd started' "$GLOG")" = 2 ] && ! grep -q "stuck=" "$RD/wlcp-guard.state" && ok "  ... once that pid is gone: reaped, airplayd starts again" || bad "after stuck: $(tail -4 "$GLOG")"
g_reap; rm -f "$WDREC/mode-airplayd"
g_unit; echo stubborn > "$WDREC/mode-wlcp-bonjour"; touch "$W/nokill9"; mkguard; gr_nokill9; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; BJP=$(pidof_d wlcp-bonjour); GP=$(gpid)
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15; sleep 0.2
! alive "$GP" && grep -q "wlcp-bonjour pid $BJP stopped (stop file): SIGKILL after 8 s, it does NOT end (not waited for" "$GLOG" && alive "$BJP" \
    && ok "stuck: a daemon that survives SIGKILL does not block the guard's end (logged, not waited for)" || bad "stuck at the end: $(tail -5 "$GLOG")"
rm -f "$W/nokill9"; kill -9 "$BJP" 2>/dev/null; g_reap; rm -f "$WDREC/mode-wlcp-bonjour"
# pidin: failure, no answer, a list without the guard, missing -> the process list is unknown: no mdnsd, one line each; then it answers
g_unit; echo fail > "$W/pidin-mode"; mkguard; g_run; wait_grep "$GLOG" "pidin failed (exit status 1): the process list is unknown, mdnsd is not started" 10; sleep 0.6
[ "$(nlines "$GLOG" 'pidin failed')" = 1 ] && ! grep -q "mdnsd started for" "$GLOG" && ok "pidin fails: no mdnsd (unknown is not none), one log line" || bad "pidin fail: $(grep -e pidin -e mdnsd "$GLOG")"
echo noself > "$W/pidin-mode"; wait_grep "$GLOG" "pidin's list does not show this guard" 5; sleep 0.4
! grep -q "mdnsd started for" "$GLOG" && ok "  ... a list without the guard's own pid: unknown, no mdnsd" || bad "pidin noself: $(grep mdnsd "$GLOG")"
echo hang > "$W/pidin-mode"; wait_grep "$GLOG" "gave no answer within 10 s: the process list is unknown" 10; sleep 0.3
! grep -q "mdnsd started for" "$GLOG" && ok "  ... a pidin that does not answer: SIGTERM after PIDIN_MAX rounds, unknown, no mdnsd" || bad "pidin hang: $(grep -e pidin -e mdnsd "$GLOG")"
rm -f "$W/pidin-mode"; wait_grep "$GLOG" "pidin answers again" 10 && wait_grep "$GLOG" "mdnsd started for the hotspot" 10 \
    && ok "  ... it answers again: logged, mdnsd started" || bad "pidin back: $(grep -e pidin -e mdnsd "$GLOG" | tail -3)"
g_reap
g_unit; mkguard -e "s#^PIDIN=.*#PIDIN=$W/no-pidin-here#"; g_run; wait_grep "$GLOG" "pidin not found" 10; sleep 0.5
[ "$(nlines "$GLOG" 'pidin not found')" = 1 ] && ! grep -q "mdnsd started for" "$GLOG" && ok "pidin missing: no mdnsd, one log line" || bad "pidin missing: $(grep -e pidin -e mdnsd "$GLOG")"
g_reap
# the mdnsd the guard started: recorded from its pid file; stopped at the guard's end only when no dio_manager runs
g_unit; mkguard; g_run; wait_grep "$GLOG" "is the one the guard started (its pid file)" 10; MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); GP=$(gpid)
grep -q "mdnsd pid $MDP is the one the guard started" "$GLOG" && ok "mdnsd: the guard records the pid of its own mdnsd ($MDP)" || bad "mdnsd record: $(grep mdnsd "$GLOG")"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15; sleep 0.2
grep -q "mdnsd pid $MDP (started by the guard) stopped (SIGTERM; no dio_manager runs)" "$GLOG" && ! alive "$MDP" && ! alive "$GP" \
    && ok "  ... the guard ends, no dio_manager: its mdnsd is stopped" || bad "mdnsd stop: $(grep mdnsd "$GLOG")"
g_unit; mkguard; g_run; wait_grep "$GLOG" "is the one the guard started (its pid file)" 10; MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null)
procs "4242 eso/bin/apps/dio_manager"; echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15
grep -q "mdnsd pid $MDP (started by the guard): dio_manager runs: left running" "$GLOG" && alive "$MDP" \
    && ok "  ... dio_manager runs at the guard's end: its mdnsd is left running" || bad "mdnsd with dio_manager: $(grep mdnsd "$GLOG")"
rm -f "$W/procs"; md_kill
g_unit; mkguard; g_run; wait_grep "$GLOG" "is the one the guard started (its pid file)" 10
# the foreign process first, then the guard's mdnsd goes and the pid file names the foreign one at once (the guard may start a new mdnsd
# only after a pidin round, which takes several rounds)
( sh -c 'echo $$ > "$1"; exec sleep 300' x "$W/other.pid" & ); sleep 0.3; OTHER=$(cat "$W/other.pid"); procs "$OTHER usr/sbin/mdnsd"
MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); kill "$MDP" 2>/dev/null; echo "$OTHER" > "$W/mdnsd-run/mdnsd.pid"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15
alive "$OTHER" && ! grep -q "(started by the guard) stopped" "$GLOG" && ok "  ... an mdnsd the guard did not start (another pid in the pid file) is never stopped" || bad "foreign mdnsd: $(grep mdnsd "$GLOG")"
kill "$OTHER" 2>/dev/null; rm -f "$W/procs" "$W/mdnsd-run/mdnsd.pid"
# mdnsd adoption: a pid file alone is not enough, the process list must show that pid as mdnsd
g_unit; echo nomd > "$W/pidin-mode"; mkguard; g_run; wait_grep "$GLOG" "mdnsd started for the hotspot" 10; sleep 1.5
MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); GP=$(gpid)
! grep -q "is the one the guard started" "$GLOG" && alive "$MDP" && ok "mdnsd: a pid in the pid file that pidin does not show as mdnsd is not adopted" || bad "mdnsd adopted without pidin: $(grep mdnsd "$GLOG")"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15; sleep 0.2
! grep -q "(started by the guard)" "$GLOG" && alive "$MDP" && ok "  ... so it is not stopped at the guard's end either" || bad "mdnsd stopped: $(grep mdnsd "$GLOG")"
md_kill; rm -f "$W/pidin-mode"; g_reap
# a reset request that cannot be removed (here a directory): handled once, no restart every round
g_unit; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; mkdir "$RD/reset.request"
wait_grep "$GLOG" "reset.request (seq 0) cannot be removed: handled this once" 10; sleep 1
[ "$(nlines "$GLOG" 'reset requested')" = 1 ] && [ "$(nlines "$GLOG" 'cannot be removed')" = 1 ] && [ "$(grep -c 'airplayd started' "$GLOG")" = 2 ] \
    && ok "reset.request that cannot be removed: one reset, one log line, no restart storm" || bad "reset storm: $(nlines "$GLOG" 'reset requested') resets"
find "$RD/reset.request" -depth -type d -empty -delete
sleep 0.3   # some rounds without a request: a round that began with the directory would delete the new file unread
{ echo v=1; echo seq=77; echo from=hmi; } > "$RD/reset.request.new"; mv "$RD/reset.request.new" "$RD/reset.request"
wait_grep "$GLOG" "reset done (seq 77)" 10 && [ ! -e "$RD/reset.request" ] && ok "  ... gone again: the next request works" || bad "reset after the stuck file"
g_reap
# a second request that arrives while the guard handles the first, after it was read and before the guard deletes it (a rm in the guard
# writes it at that moment, once): not deleted unread, handled next
rq() { { echo v=1; echo "seq=$1"; echo from=hmi; } > "$RD/reset.request.new"; mv "$RD/reset.request.new" "$RD/reset.request"; }
g_unit; mkguard; rm -f "$W/gap"
awk -v g="$W/gap" -v q="$RD/reset.request" '{ print } /^unset LD_PRELOAD WLCP_BTHOOK$/ && !d { d = 1
    print "rm() { case \"$*\" in *reset.request*) if test ! -e " g "; then : > " g "; { echo v=1; echo seq=82; echo from=gem; } > " q ".new; command mv -f " q ".new " q "; fi ;; esac; command rm \"$@\"; }" }' "$GR" > "$GR.t" && mv "$GR.t" "$GR"
g_run; wait_file "$RD/wlcp-bonjour.pid" 10; rq 81; wait_grep "$GLOG" "reset done (seq 81)" 10; wait_grep "$GLOG" "reset done (seq 82)" 5; sleep 0.5
[ -e "$W/gap" ] && [ "$(nlines "$GLOG" 'reset requested (from hmi, seq 81)')" = 1 ] && [ "$(nlines "$GLOG" 'reset requested (from gem, seq 82)')" = 1 ] && [ "$(nlines "$GLOG" 'reset requested')" = 2 ] \
    && grep -qx "seq=82" "$RD/reset.result" && [ -z "$(ls "$RD" | grep '^reset[.]request')" ] && ! grep -q "cannot be removed" "$GLOG" \
    && ok "reset.request: a second request between the reading and the deleting of the first is handled too, each once" || bad "second request in the gap: $(grep reset "$GLOG")"
g_reap
# what a guard killed between the rename and the deleting leaves (reset.request.cur): no reset by itself, the next request works
g_unit; { echo v=1; echo seq=90; echo from=gem; } > "$RD/reset.request.cur"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.5
n1=$(nlines "$GLOG" 'reset requested'); rq 91; wait_grep "$GLOG" "reset done (seq 91)" 10; sleep 0.5
[ "$n1" = 0 ] && [ "$(nlines "$GLOG" 'reset requested')" = 1 ] && grep -qx "seq=91" "$RD/reset.result" && [ -z "$(ls "$RD" | grep '^reset[.]request')" ] \
    && ok "  ... a reset.request.cur left by a killed guard: no reset by itself; the next request is handled once and nothing is left" || bad "leftover .cur: $n1 $(grep reset "$GLOG")"
# a directory in the place of reset.request.cur: the request is handled from where it is
mkdir "$RD/reset.request.cur"; rq 92; wait_grep "$GLOG" "reset done (seq 92)" 10; rq 93; wait_grep "$GLOG" "reset done (seq 93)" 10; sleep 0.5
[ "$(nlines "$GLOG" 'reset requested')" = 3 ] && [ ! -e "$RD/reset.request" ] && [ -z "$(ls "$RD/reset.request.cur")" ] && ok "  ... a directory named reset.request.cur does not block requests" || bad "directory .cur: $(grep reset "$GLOG")"
g_reap
# card: the wait for the guard is announced with its limit; a guard that does not end keeps its stop file (it may still read it)
rx_unit; run wl-install; mkdir -p "$RD"; sleep 300 & FG=$!; echo $FG > "$RD/wlcp-guard.pid"
run wl-uninstall; rc_is 0; expect_out "waiting for wlcp-guard pid $FG to end: up to 20 s" "card: the wait for the guard is announced with its limit"
expect_out "wlcp-guard pid $FG did not end within 20 s (its stop file stays" "  ... a guard that does not end: said"
[ -e "$RD/wlcp-guard.stop" ] && ok "  ... its stop file stays for it" || bad "stop file removed under a live guard"
kill $FG 2>/dev/null
part_end
