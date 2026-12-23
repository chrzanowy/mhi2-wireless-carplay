# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: kill switches, SIGTERM, restart backoff, crash latch, reset request, log cap
# runs: every shell
# quick: no
use guard
# ENABLED gone (bt-remove deletes it first): the same
g_unit; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid)
rm -f "$P/ENABLED"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
! alive "$GP" && [ -z "$(cat "$WDREC/pids" | while read p; do kill -0 $p 2>/dev/null && echo $p; done)" ] && grep -q "guard stopping: no ENABLED marker" "$GLOG" \
    && ok "ENABLED deleted: the guard stops every daemon and ends" || bad "ENABLED: $(tail -3 "$GLOG")"
for k in BT_DISABLED ext-disabled.path; do
    g_unit; [ $k = BT_DISABLED ] || echo "$W/other-off" > "$P/$k"      # the other installer's switch is set later
    mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid)
    case $k in BT_DISABLED) touch "$P/BT_DISABLED" ;; *) touch "$W/other-off" ;; esac
    wait_grep "$GLOG" "guard ended" 10; ! alive "$GP" && ok "kill switch $k: the guard stops everything and ends" || bad "kill switch $k"
    rm -f "$W/other-off" "$P/ext-disabled.path"
done
# SIGTERM: the same; a daemon that ignores SIGTERM gets SIGKILL after STOPW rounds
g_unit; echo stubborn > "$WDREC/mode-airplayd"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd)
kill "$GP"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
! alive "$APP" && grep -q "airplayd pid $APP stopped (SIGTERM): SIGKILL after 8 s" "$GLOG" && grep -q "wlcp-bonjour pid [0-9]* stopped (SIGTERM): ended after SIGTERM" "$GLOG" \
    && [ ! -e "$RD/airplayd.pid" ] && ok "SIGTERM to the guard: daemons stopped; one that ignores SIGTERM gets SIGKILL, its stale pid file removed" || bad "stubborn: $(tail -5 "$GLOG")"
rm -f "$WDREC/mode-airplayd"
# backoff 1, 2, 4, 8 and the latch at the 5th end within the window; the other daemons stay
g_unit; echo fail > "$WDREC/mode-airplayd"; mkguard; g_run
wait_grep "$GLOG" "LATCHED: airplayd" 20; GP=$(gpid)
[ "$(grep -o 'airplayd pid [0-9]* ended .*: restart in [0-9]* s' "$GLOG" | sed 's/.*restart in //' | tr '\n' ' ')" = "1 s 2 s 4 s 8 s " ] && ok "backoff of a daemon that ends at once: 1, 2, 4, 8 s" || bad "backoff: $(grep airplayd "$GLOG")"
grep -q "LATCHED: airplayd ended 5 times within 600 s (the last one pid [0-9]*, exit status 3, after [0-9]* s): it is not started again until the button WL Reset Wireless CarPlay, the HMI reset request or the next boot" "$GLOG" \
    && ok "crash latch: 5 ends within 10 minutes -> airplayd stays stopped, one clear log line (exit status 3)" || bad "latch line: $(grep LATCH "$GLOG")"
sleep 1; [ "$(wc -l < "$WDREC/env-airplayd" | tr -d ' ')" = 5 ] && grep -q "^airplayd pid=none starts=5 latched=yes" "$RD/wlcp-guard.state" && alive "$(pidof_d wlcpd)" && alive "$(pidof_d wlcp-bonjour)" \
    && ok "  ... no 6th start; state latched=yes; wlcpd and wlcp-bonjour unaffected" || bad "after latch: $(wc -l < "$WDREC/env-airplayd") starts, $(cat "$RD/wlcp-guard.state")"
# reset through the request file (the HMI package's path): latch cleared, HMI session file deleted, all three new, answer file
rm -f "$WDREC/mode-airplayd"; mkdir -p "$RD/hmi"; echo "v=1" > "$RD/hmi/session"; WDP=$(pidof_d wlcpd); BJP=$(pidof_d wlcp-bonjour)
sleep 300 & SENT=$!     # stands in for btstack: never signalled
{ echo v=1; echo seq=4711; echo from=hmi; } > "$RD/reset.request.new"; mv "$RD/reset.request.new" "$RD/reset.request"
# the log line comes before the last daemon has written its pid file and before the state file of that round
wait_grep "$GLOG" "reset done (seq 4711)" 10; wait_file "$RD/airplayd.pid" 5; wait_file "$RD/wlcp-bonjour.pid" 5; wait_grep "$RD/wlcp-guard.state" "starts=6 latched=no" 5
[ "$(tr '\n' ' ' < "$RD/reset.result")" = "v=1 seq=4711 result=ok started=wlcpd,airplayd,wlcp-bonjour receiver=enabled " ] && [ ! -e "$RD/reset.request" ] && [ ! -e "$RD/hmi/session" ] \
    && ! alive "$WDP" && ! alive "$BJP" && alive "$(pidof_d wlcpd)" && alive "$(pidof_d airplayd)" && alive "$(pidof_d wlcp-bonjour)" && alive "$SENT" && alive "$GP" \
    && grep -q "^airplayd pid=[0-9]* starts=6 latched=no" "$RD/wlcp-guard.state" \
    && ok "reset request: the three daemons stopped and started again, latch cleared, HMI session deleted, answer file; nothing else signalled" || bad "reset: $(cat "$RD/reset.result" 2>/dev/null) $(tail -4 "$GLOG")"
grep -q "reset requested (from hmi, seq 4711)" "$GLOG" && ok "  ... logged with its origin" || bad "reset log"
kill $SENT 2>/dev/null
# a missing daemon: said once, the others run
g_reap; rm -f "$U/wlcp/bt/wlcp-bonjour" "$RD"/*.pid "$GLOG"; g_run; wait_grep "$GLOG" "airplayd started" 10; sleep 0.5
[ "$(nlines "$GLOG" 'wlcp-bonjour: not installed or not readable')" = 1 ] && grep -q "missing=yes" "$RD/wlcp-guard.state" && ok "a daemon file missing: logged once, the others run" || bad "missing daemon: $(cat "$GLOG")"
# backoff cap and its reset after a stable run (short constants)
g_reap; g_unit; echo fail > "$WDREC/mode-wlcp-bonjour"; mkguard -e "s#^BMAX=.*#BMAX=4#" -e "s#^LATCH_N=.*#LATCH_N=7#"; g_run
wait_grep "$GLOG" "LATCHED: wlcp-bonjour ended 7 times" 20
[ "$(grep -o 'wlcp-bonjour pid [0-9]* ended .*: restart in [0-9]* s' "$GLOG" | sed 's/.*restart in //' | tr '\n' ' ')" = "1 s 2 s 4 s 4 s 4 s 4 s " ] && ok "backoff capped at BMAX (60 s on the unit; 4 here)" || bad "backoff cap: $(grep bonjour "$GLOG")"
# log cap: the log becomes .1 at GCAP bytes, two files at most
g_reap; g_unit; echo fail > "$WDREC/mode-airplayd"; mkguard -e "s#^GCAP=.*#GCAP=600#" -e "s#^LATCH_N=.*#LATCH_N=40#" -e "s#^BMAX=.*#BMAX=1#"; g_run
wait_file "$GLOG.1" 20; sleep 1
[ -e "$GLOG.1" ] && [ "$(size_of "$GLOG")" -lt 1200 ] && [ "$(size_of "$GLOG.1")" -lt 1200 ] && [ "$(ls "$LG" | grep -c '^wlcp-guard.log')" = 2 ] && ok "guard log: rotated to wlcp-guard.log.1 at the cap, two files at most" || bad "log cap: $(ls -l "$LG")"
g_reap
part_end
