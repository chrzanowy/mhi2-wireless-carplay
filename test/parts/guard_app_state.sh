# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: app-state, the policy file, both reasons for a receiver that is off
# runs: every shell
# quick: no
use guard
# ---- review 2026-11-22 (2): app-state (RAM copy for wlcpd), the policy file, both receiver-off reasons, mdnsd adoption needs the process list
g_unit; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; wait_file "$RD/app-state" 5; GP=$(gpid); sleep 0.2
[ "$(cat "$RD/app-state")" = "v=1
pid=$GP
wireless=on
receiver=on
settings=absent
sig=-" ] && [ ! -e "$RD/app-state.new" ] && ok "app-state: written at the first round, no settings file: wireless=on receiver=on settings=absent sig=-" || bad "app-state absent: $(cat "$RD/app-state" 2>&1)"
AI=$(ls -i "$RD/app-state"); AM=$(ls -l "$RD/app-state"); sleep 1.2
[ "$(ls -i "$RD/app-state")" = "$AI" ] && [ "$(ls -l "$RD/app-state")" = "$AM" ] && ok "  ... not rewritten while nothing changes (same inode and time over 20+ rounds)" || bad "app-state rewritten: $AI -> $(ls -i "$RD/app-state")"
setf "v=1
seq=4
wireless=off
auto_connect=on"
SZ=$(wc -c < "$P/settings" | awk '{ print $1 }'); wait_grep "$RD/app-state" "settings=ok" 5; sleep 0.2
[ "$(cat "$RD/app-state")" = "v=1
pid=$GP
wireless=off
receiver=on
settings=ok
sig=4/off/on/on/all/$SZ" ] && ok "  ... a settings file: wireless=off settings=ok sig=<seq>/<wireless>/<auto_connect>/<hotspot_start>/<phones>/<bytes>" || bad "app-state settings: $(cat "$RD/app-state" 2>&1) (size $SZ)"
setf "v=1
seq=5
wireless=off
auto_connect=on"
wait_grep "$RD/app-state" "sig=5/off/on/on/all/$SZ" 5 && ok "  ... only seq changed: sig changes (wlcpd re-reads), wireless the same" || bad "app-state seq: $(cat "$RD/app-state")"
touch "$P/RECEIVER_DISABLED"; wait_grep "$RD/app-state" "receiver=off" 5 && ok "  ... RECEIVER_DISABLED: receiver=off" || bad "app-state receiver off: $(cat "$RD/app-state")"
echo "x" > "$P/settings.new"; mv -f "$P/settings.new" "$P/settings"; wait_grep "$RD/app-state" "settings=bad" 5; sleep 0.2
grep -q "^wireless=on$" "$RD/app-state" && grep -q "^sig=-/on/-/on/all/" "$RD/app-state" && ok "  ... a damaged file: settings=bad, wireless=on (the defaults)" || bad "app-state bad: $(cat "$RD/app-state")"
rm -f "$P/settings" "$P/RECEIVER_DISABLED"; wait_grep "$RD/app-state" "settings=absent" 5; sleep 0.2
# M5: the policy file of wlcpd goes while wlcpd does not run (not while it runs)
echo "v=1" > "$RD/policy"; sleep 0.4; [ -e "$RD/policy" ] && ok "policy: stays while wlcpd runs" || bad "policy removed while wlcpd runs"
kill -9 "$(pidof_d wlcpd)"; wait_gone "$RD/policy" 5 && ok "policy: wlcpd ended -> $RD/policy removed (it must not outlive wlcpd)" || bad "policy stays after wlcpd ended"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
[ ! -e "$RD/app-state" ] && [ ! -e "$RD/app-state.new" ] && ok "app-state: removed when the guard ends" || bad "app-state after the end"
g_unit; mkguard; g_run; wait_file "$RD/app-state" 5; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); kill -9 "$GP"
wait_grep "$GLOG" "wlcp-guard pid $GP is gone without its own stop" 10; wait_gone "$RD/app-state" 5 && ok "  ... and when the orphan watch ends the daemons" || bad "app-state after the orphan watch"
g_reap
# M10: RECEIVER_DISABLED and settings wireless=off at once, either one going, then both
g_unit; touch "$P/RECEIVER_DISABLED"; setf "v=1
wireless=off"; mkguard; g_run; wait_grep "$GLOG" "kill switch RECEIVER_DISABLED and settings wireless=off: airplayd and wlcp-bonjour do not run" 10; sleep 0.3
grep -q "^receiver=disabled (RECEIVER_DISABLED and settings wireless=off)$" "$RD/wlcp-guard.state" && [ -z "$(pidof_d airplayd)" ] && grep -q "^receiver=off$" "$RD/app-state" && grep -q "^wireless=off$" "$RD/app-state" \
    && ok "both at once at the start: one reason line and the state file name both; app-state wireless=off receiver=off" || bad "both reasons: $(grep -e receiver -e kill "$RD/wlcp-guard.state" "$GLOG")"
rm -f "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "receiver stays off: the reason is now settings wireless=off (was: RECEIVER_DISABLED and settings wireless=off)" 5; sleep 0.3
grep -q "^receiver=disabled (settings wireless=off)$" "$RD/wlcp-guard.state" && [ -z "$(pidof_d airplayd)" ] && [ "$(nlines "$GLOG" 'airplayd started')" = 0 ] \
    && ok "  ... the marker goes while wireless=off stays: still off, one log line with the new reason, the state file follows" || bad "marker gone: $(tail -3 "$GLOG")"
touch "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "receiver stays off: the reason is now RECEIVER_DISABLED and settings wireless=off (was: settings wireless=off)" 5; sleep 0.3
grep -q "^receiver=disabled (RECEIVER_DISABLED and settings wireless=off)$" "$RD/wlcp-guard.state" && ok "  ... wireless=off while the marker comes back: the reason says both" || bad "marker back: $(tail -3 "$GLOG")"
rm -f "$P/RECEIVER_DISABLED"; i=0; while [ "$(nlines "$GLOG" 'the reason is now settings wireless=off')" != 2 ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done; sleep 0.2
setf "v=1
wireless=on"; wait_grep "$GLOG" "settings: Wireless CarPlay on again" 5 && wait_file "$RD/wlcp-bonjour.pid" 5
alive "$(pidof_d airplayd)" && grep -q "^receiver=enabled$" "$RD/wlcp-guard.state" && [ "$(nlines "$GLOG" 'receiver stays off')" = 3 ] && ok "  ... then wireless=on: the receiver starts again (the log names the settings)" || bad "on again: $(tail -4 "$GLOG")"
touch "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "kill switch RECEIVER_DISABLED: airplayd and wlcp-bonjour do not run" 5; sleep 0.2
setf "v=1
wireless=off"; wait_grep "$GLOG" "the reason is now RECEIVER_DISABLED and settings wireless=off (was: RECEIVER_DISABLED)" 5 && ok "  ... wireless=off added while the marker exists: one line, the reason says both" || bad "wireless=off added: $(tail -3 "$GLOG")"
rm -f "$P/settings"; wait_grep "$GLOG" "the reason is now RECEIVER_DISABLED (was: RECEIVER_DISABLED and settings wireless=off)" 5; rm -f "$P/RECEIVER_DISABLED"
wait_grep "$GLOG" "RECEIVER_DISABLED is gone: airplayd and wlcp-bonjour start again" 5 && ok "  ... the settings file gone: the marker alone; then the marker gone: 'RECEIVER_DISABLED is gone'" || bad "marker alone: $(tail -4 "$GLOG")"
g_reap
part_end
