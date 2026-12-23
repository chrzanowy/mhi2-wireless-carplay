# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: start order, empty preload, mdnsd, pairing backup and restore, restart, RECEIVER_DISABLED, stop file
# runs: every shell
# quick: no
use guard
# start: wlcpd first, then airplayd and wlcp-bonjour; records, state, hint; nobody gets the preload
g_unit; mkguard; g_run
wait_grep "$GLOG" "wlcp-bonjour started" 10 && wait_file "$RD/wlcp-bonjour.pid" 5 && wait_grep "$RD/wlcp-guard.state" "wlcp-bonjour pid=" 5
GP=$(gpid); WDP=$(pidof_d wlcpd); APP=$(pidof_d airplayd); BJP=$(pidof_d wlcp-bonjour)
alive "$GP" && alive "$WDP" && alive "$APP" && alive "$BJP" && [ "$(cat "$RD/wlcpd.started")" = "$WDP" ] && [ "$(cat "$RD/airplayd.started")" = "$APP" ] && [ "$(cat "$RD/wlcp-bonjour.started")" = "$BJP" ] \
    && ok "guard: wlcpd, airplayd and wlcp-bonjour run; <name>.started = the daemon's own pid file" || bad "guard start: $(cat "$GLOG")"
[ "$(grep -o 'wlcpd started\|airplayd started\|wlcp-bonjour started' "$GLOG" | tr '\n' ' ')" = "wlcpd started airplayd started wlcp-bonjour started " ] && ok "  ... in the order wlcpd, airplayd, wlcp-bonjour" || bad "start order: $(cat "$GLOG")"
grep -q "^pid=$WDP preload=\[\] preload_set=\[\] hook=\[\] conf=$RD/run/wlcpd.conf\$" "$WDREC/env" && grep -q "^child preload=\[\] preload_set=\[\]\$" "$WDREC/env" \
    && grep -q "^name=airplayd pid=$APP preload=\[\] preload_set=\[\] hook=\[\] conf=$RD/run/airplayd.conf\$" "$WDREC/env-airplayd" \
    && grep -q "^name=wlcp-bonjour pid=$BJP preload=\[\] preload_set=\[\] hook=\[\] conf=$RD/run/wlcp-bonjour.conf\$" "$WDREC/env-wlcp-bonjour" \
    && ok "guard started with LD_PRELOAD and WLCP_BTHOOK set: no daemon (nor a child of wlcpd) sees either" || bad "children environment: $(cat "$WDREC"/env*)"
wait_file "$W/mdnsd.env" 5; sleep 1.2
[ "$(cat "$W/mdnsd.env" 2>/dev/null)" = "iface=uap0 probe=0 preload=[]" ] && grep -q "mdnsd started for the hotspot (uap0; none was running, no dio_manager, receiver listening for" "$GLOG" && [ -d "$W/mdnsd-run" ] \
    && [ "$(grep -c 'mdnsd started' "$GLOG")" = 1 ] && ok "guard: mdnsd started once for the hotspot as the factory does (uap0, probe count 0, no preload); a live pid file means no second one" \
    || bad "mdnsd: $(cat "$W/mdnsd.env" 2>/dev/null) / $(grep mdnsd "$GLOG")"
[ "$(cat "$W/sysctl.w" 2>/dev/null)" = "kern.sbmax=1048576" ] && grep -q "kern.sbmax: 262144 raised to 1048576" "$GLOG" \
    && ok "guard: kern.sbmax below 1 MB is raised once at the start (airplayd's audio receive buffers)" || bad "sbmax: $(cat "$W/sysctl.w" 2>/dev/null) / $(grep sbmax "$GLOG")"
# mdnsd rules (car 2026-11-22): never next to dio_manager or another mdnsd; after a yield 3 rounds after dio_manager and every mdnsd are gone (or 3 rounds after listening when dio_manager was never seen), then wlcp-bonjour again
procs "4242 eso/bin/apps/dio_manager"; sleep 0.3; md_kill
wait_grep "$GLOG" "but dio_manager does (wired session or its end): not started now" 5; sleep 0.5
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 1 ] && [ "$(wc -l < "$W/mdnsd.env")" -eq 1 ] \
    && ok "guard: no mdnsd while dio_manager runs (one log line)" || bad "mdnsd next to dio_manager: $(grep mdnsd "$GLOG")"
procs "4242 eso/bin/apps/dio_manager
4243 usr/sbin/mdnsd"; sleep 0.2; procs "4243 usr/sbin/mdnsd"; sleep 0.6
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 1 ] && ok "guard: no second mdnsd while another process named mdnsd runs (no pid file)" || bad "mdnsd next to another: $(grep mdnsd "$GLOG")"
BJ0=$(pidof_d wlcp-bonjour); rm -f "$W/procs"
wait_grep "$GLOG" "wlcp-bonjour pid $BJ0 stopped (mdnsd started: register again in the new daemon)" 5 && wait_grep "$GLOG" "wlcp-bonjour started" 5
i=0; while { [ -z "$(pidof_d wlcp-bonjour)" ] || [ "$(pidof_d wlcp-bonjour)" = "$BJ0" ]; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
BJP=$(pidof_d wlcp-bonjour)
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 2 ] && ! alive "$BJ0" && alive "$BJP" && [ "$BJP" != "$BJ0" ] \
    && ok "  ... alone again: mdnsd started and wlcp-bonjour restarted to register in it" || bad "mdnsd + bonjour restart: $(grep -e mdnsd -e bonjour "$GLOG")"
echo yielded > "$WDREC/state-airplayd"; wait_grep "$GLOG" "receiver state yielded" 5; md_kill; sleep 0.4
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 2 ] && ok "guard: no mdnsd while airplayd has yielded to the cable" || bad "mdnsd while yielded: $(grep mdnsd "$GLOG")"
echo listening > "$WDREC/state-airplayd"; wait_grep "$GLOG" "listens (receiver state listening)" 5
i=0; while [ "$(grep -c 'mdnsd started for' "$GLOG")" != 3 ] && [ $i -lt 60 ]; do sleep 0.1; i=$((i + 1)); done
grep -q "mdnsd started for the hotspot (uap0; none was running, no dio_manager, receiver listening for [3-9] s)" "$GLOG" \
    && ok "  ... dio_manager never seen in the episode: MDNSD_QUIET (3) rounds after listening again (not at once)" || bad "mdnsd after the quiet time: $(grep mdnsd "$GLOG")"
BJ1=$(pidof_d wlcp-bonjour); wait_grep "$GLOG" "wlcp-bonjour pid $BJ1 stopped (mdnsd started" 5
i=0; while { [ -z "$(pidof_d wlcp-bonjour)" ] || [ "$(pidof_d wlcp-bonjour)" = "$BJ1" ]; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
# yield with dio_manager running: nothing while it runs (listening again meanwhile), nothing while the list is unknown, then 3 rounds after it is gone
procs "4242 eso/bin/apps/dio_manager"; md_kill; echo yielded > "$WDREC/state-airplayd"; sleep 0.6
echo listening > "$WDREC/state-airplayd"; sleep 1.2
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 3 ] && ok "mdnsd: after a yield, listening again but dio_manager still runs: no start (not after a fixed time)" || bad "mdnsd with dio_manager after the yield: $(grep mdnsd "$GLOG")"
echo fail > "$W/pidin-mode"; procs "4243 usr/sbin/mdnsd"; sleep 0.8
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 3 ] && ! grep -q "every mdnsd are gone after the cable" "$GLOG" && ok "  ... dio_manager gone but the process list unknown (pidin fails): no start" || bad "mdnsd with unknown list: $(grep mdnsd "$GLOG")"
rm -f "$W/pidin-mode"; sleep 0.8
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 3 ] && ! grep -q "every mdnsd are gone after the cable" "$GLOG" && ok "  ... dio_manager gone, but its mdnsd still runs (no pid file): no start" || bad "mdnsd next to the factory one after the cable: $(grep mdnsd "$GLOG")"
rm -f "$W/procs"; i=0; while [ "$(grep -c 'mdnsd started for' "$GLOG")" != 4 ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
TG=$(sed -n 's/^\[t=\([0-9]*\)\] mdnsd: dio_manager and every mdnsd are gone after the cable.*/\1/p' "$GLOG" | tail -1); TS=$(sed -n 's/^\[t=\([0-9]*\)\] mdnsd started for the hotspot.*/\1/p' "$GLOG" | tail -1)
[ -n "$TG" ] && [ -n "$TS" ] && [ $((TS - TG)) -ge 3 ] && [ $((TS - TG)) -le 8 ] && ok "  ... the list shows no dio_manager and no mdnsd: mdnsd starts MDNSD_QUIET (3) rounds after that round (gone at t=$TG, started at t=$TS)" || bad "mdnsd after dio_manager went: gone t=$TG start t=$TS: $(grep mdnsd "$GLOG" | tail -3)"
BJ2=$(pidof_d wlcp-bonjour); wait_grep "$GLOG" "wlcp-bonjour pid $BJ2 stopped (mdnsd started" 5
i=0; while { [ -z "$(pidof_d wlcp-bonjour)" ] || [ "$(pidof_d wlcp-bonjour)" = "$BJ2" ]; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
rm -f "$WDREC/state-airplayd"; BJP=$(pidof_d wlcp-bonjour)
# pairing backup: a present identity gets its .bak copies while the receiver runs; a lost one comes back at the next guard start
mkdir -p "$P/pairing"; echo "11111111-2222-4333-8444-555555555555" > "$P/pairing/pi"; echo "seed-test" > "$P/pairing/ltsk"
wait_file "$P/pairing/ltsk.bak" 10; wait_file "$P/pairing/pi.bak" 5
[ "$(cat "$P/pairing/ltsk.bak" 2>/dev/null)" = "seed-test" ] && [ "$(cat "$P/pairing/pi.bak" 2>/dev/null)" = "11111111-2222-4333-8444-555555555555" ] \
    && [ ! -e "$P/pairing/ltsk.bak.new" ] && ls -l "$P/pairing/ltsk.bak" | grep -q '^-rw-------' && ls -l "$P/pairing/pi.bak" | grep -q '^-rw-r--r--' \
    && ok "guard: pairing identity copied to ltsk.bak (0600) and pi.bak (0644)" || bad "pairing backup: $(ls -l "$P/pairing" 2>&1)"
echo "peer-test" > "$P/pairing/peers"; wait_file "$P/pairing/peers.bak" 10
echo "seed-test-2" > "$P/pairing/ltsk"; i=0; while [ "$(cat "$P/pairing/ltsk.bak" 2>/dev/null)" != "seed-test-2" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
[ "$(cat "$P/pairing/ltsk.bak")" = "seed-test-2" ] && [ "$(cat "$P/pairing/pi.bak")" = "11111111-2222-4333-8444-555555555555" ] && [ "$(cat "$P/pairing/peers.bak" 2>/dev/null)" = "peer-test" ] \
    && ok "  ... the copies follow a changed identity (ltsk.bak and pi.bak together), peers.bak written" || bad "pairing backup refresh: $(ls -l "$P/pairing" 2>&1)"
[ "$(cat "$RD/hmi-hint" 2>/dev/null)" = "hotspot=want" ] && [ ! -e "$RD/hmi/session" ] && grep -q "^guard=running pid=$GP" "$RD/wlcp-guard.state" && grep -q "^airplayd pid=$APP starts=1 latched=no missing=no\$" "$RD/wlcp-guard.state" \
    && ok "guard: hint file hotspot=want for airplayd (the guard never writes the HMI session file); state file" || bad "hint/state: $(cat "$RD/wlcp-guard.state")"
# a second guard is refused
$SH "$GR" </dev/null >/dev/null 2>&1; [ "$(gpid)" = "$GP" ] && grep -q "another guard runs (pid $GP)" "$GLOG" && ok "one instance: a second guard ends at once" || bad "second guard"
# restart: wlcpd killed -> started again after 1 round
kill -9 "$WDP"; wait_grep "$GLOG" "wlcpd pid $WDP ended" 5 && wait_grep "$RD/wlcp-guard.state" "wlcpd pid=" 5; sleep 0.3; WDP2=$(cat "$RD/wlcpd.started")
[ -n "$WDP2" ] && [ "$WDP2" != "$WDP" ] && alive "$WDP2" && grep -q "wlcpd pid $WDP ended (exit status [0-9]*, after [0-9]* s; 1 ends within 600 s): restart in 1 s" "$GLOG" && alive "$APP" && alive "$BJP" \
    && ok "a daemon that ends is started again (restart in 1 s), the others untouched" || bad "restart: $(tail -3 "$GLOG")"
# kill switch RECEIVER_DISABLED: airplayd and wlcp-bonjour stop, wlcpd stays; removed: they start again
touch "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "airplayd pid $APP stopped (RECEIVER_DISABLED)" 10; sleep 0.3
! alive "$APP" && ! alive "$BJP" && alive "$WDP2" && [ ! -e "$RD/hmi-hint" ] && [ ! -e "$RD/airplayd.pid" ] && grep -q "^receiver=disabled" "$RD/wlcp-guard.state" \
    && ok "RECEIVER_DISABLED: airplayd and wlcp-bonjour stopped, wlcpd runs, hint gone" || bad "receiver kill switch: $(tail -4 "$GLOG")"
sleep 0.5; [ -z "$(pidof_d airplayd)" ] && ok "  ... and they are not started again while it exists" || bad "restarted despite RECEIVER_DISABLED"
rm -f "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "RECEIVER_DISABLED is gone" 5 && wait_file "$RD/wlcp-bonjour.pid" 5; APP=$(pidof_d airplayd); BJP=$(pidof_d wlcp-bonjour)
alive "$APP" && alive "$BJP" && [ "$(cat "$RD/hmi-hint")" = "hotspot=want" ] && ok "  ... removed: both run again, hint back" || bad "after RECEIVER_DISABLED"
# stop file: everything stops, the guard ends and cleans up
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
! alive "$GP" && ! alive "$WDP2" && ! alive "$APP" && ! alive "$BJP" && [ ! -e "$RD/wlcp-guard.pid" ] && [ ! -e "$RD/wlcp-guard.stop" ] && [ ! -e "$RD/hmi-hint" ] \
    && grep -q "^guard=stopped" "$RD/wlcp-guard.state" && [ ! -e "$RD/wlcpd.started" ] && [ ! -e "$RD/airplayd.pid" ] \
    && ok "stop file: the three daemons stopped (SIGTERM), the guard ended, pid file, stop file and hint gone" || bad "stop file: $(tail -5 "$GLOG")"
# a lost identity (ltsk gone, pi damaged to empty) comes back from the .bak copies at the next guard start, before airplayd runs
rm -f "$P/pairing/ltsk" "$P/pairing/peers"; : > "$P/pairing/pi"; echo 2097152 > "$W/sbmax"; rm -f "$W/sysctl.w"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10
[ "$(cat "$P/pairing/ltsk" 2>/dev/null)" = "seed-test-2" ] && [ "$(cat "$P/pairing/pi" 2>/dev/null)" = "11111111-2222-4333-8444-555555555555" ] \
    && [ "$(cat "$P/pairing/peers" 2>/dev/null)" = "peer-test" ] && grep -q "pairing: ltsk or pi was missing, both restored from ltsk.bak and pi.bak" "$GLOG" \
    && [ "$(grep -n 'both restored from' "$GLOG" | tail -1 | cut -d: -f1)" -lt "$(grep -n 'airplayd started' "$GLOG" | tail -1 | cut -d: -f1)" ] \
    && ok "guard: lost ltsk, empty pi and lost peers restored as one set before airplayd starts" || bad "pairing restore: $(grep pairing "$GLOG")"
[ ! -e "$W/sysctl.w" ] && ok "  ... kern.sbmax already 2 MB: left as it is" || bad "sbmax written although high enough"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
part_end
