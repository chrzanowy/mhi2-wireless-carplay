# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: receiver-ready, the gate of CarPlayStartSession; the hang watchdog of airplayd
# runs: every shell
# quick: no
use guard
# ---- the gate of CarPlayStartSession: receiver-ready while airplayd listens (its log line after the start), gone when it ends
g_unit; mkguard; g_run; wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd)
grep -q "^v=1 mode=receiver airplayd=$APP\$" "$RD/receiver-ready" && grep -q "airplayd pid $APP listens (receiver state listening): receiver-ready created" "$GLOG" && grep -q "^receiver-ready=yes" "$RD/wlcp-guard.state" \
    && ok "gate: receiver-ready created once airplayd (pid $APP) says state=listening; state receiver-ready=yes" || bad "gate: $(tail -3 "$GLOG")"
# review A-R3: the gate follows the receiver state for the whole run: yielded (cable) closes it, listening opens it again
echo yielded > "$WDREC/state-airplayd"; wait_gone "$RD/receiver-ready" 5 && grep -q "airplayd pid $APP receiver state yielded: receiver-ready removed" "$GLOG" \
    && ok "  ... airplayd yields to the cable (state=yielded): receiver-ready removed" || bad "gate on yield: $(tail -3 "$GLOG")"
echo listening > "$WDREC/state-airplayd"; wait_file "$RD/receiver-ready" 5 && ok "  ... listening again: receiver-ready again" || bad "gate after the yield"
rm -f "$WDREC/state-airplayd"
echo 1 > "$WDREC/pid-airplayd"; wait_gone "$RD/receiver-ready" 5 \
    && ok "  ... a state file naming another pid: receiver-ready removed" || bad "gate with a foreign pid"
rm -f "$WDREC/pid-airplayd"; wait_file "$RD/receiver-ready" 5 || bad "gate back after the foreign pid"
kill -9 "$APP"; wait_gone "$RD/receiver-ready" 5 && ok "  ... airplayd ends: receiver-ready removed at once" || bad "gate after the end of airplayd"
wait_file "$RD/receiver-ready" 10 && [ "$(pidof_d airplayd)" != "$APP" ] && ok "  ... the restarted airplayd listens: receiver-ready again" || bad "gate after the restart"
touch "$P/RECEIVER_DISABLED"; wait_gone "$RD/receiver-ready" 5 && ok "  ... RECEIVER_DISABLED: receiver-ready removed" || bad "gate with RECEIVER_DISABLED"
rm -f "$P/RECEIVER_DISABLED"; wait_file "$RD/receiver-ready" 10 || bad "gate back"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; [ ! -e "$RD/receiver-ready" ] && ok "  ... the guard ends: receiver-ready removed" || bad "gate left after the guard"
g_unit; echo mute > "$WDREC/mode-airplayd"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10; sleep 1
[ ! -e "$RD/receiver-ready" ] && grep -q "^receiver-ready=no" "$RD/wlcp-guard.state" && ok "gate: an airplayd that never says it listens gets no receiver-ready" || bad "gate for a mute airplayd"
g_reap; rm -f "$WDREC/mode-airplayd"
# review A-R3: a hotspot that comes up long after the start (the old gate looked only in the first 60 rounds = 3 s here)
g_unit; echo late > "$WDREC/mode-airplayd"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10; sleep 4
[ ! -e "$RD/receiver-ready" ] && ok "gate: airplayd not listening yet after 4 s: no receiver-ready" || bad "late gate too early"
wait_file "$RD/receiver-ready" 15 && grep -q "receiver state listening): receiver-ready created" "$GLOG" \
    && ok "  ... it listens after 8 s (beyond the old 60 rounds): receiver-ready created then" || bad "late gate: $(tail -3 "$GLOG")"
g_reap; rm -f "$WDREC/mode-airplayd"
# review A-K2: hang watchdog. No heartbeat: SIGTERM after HB_FIRST rounds, counted as an end, restarted; latched like crashes
g_unit; echo hang > "$WDREC/mode-airplayd"; mkguard -e "s#^LATCH_N=.*#LATCH_N=2#" -e "s#^BMAX=.*#BMAX=1#"; g_run; wait_file "$RD/airplayd.pid" 10; APP=$(pidof_d airplayd)
wait_grep "$GLOG" "airplayd pid $APP: no heartbeat for" 15 && wait_grep "$GLOG" "airplayd pid $APP ended" 5 && ! alive "$APP" \
    && ok "hang watchdog: airplayd without a heartbeat gets SIGTERM and counts as an end" || bad "hang watchdog: $(tail -4 "$GLOG")"
wait_grep "$GLOG" "LATCHED: airplayd ended 2 times" 20 && grep -q "^airplayd pid=none starts=2 latched=yes" "$RD/wlcp-guard.state" && alive "$(pidof_d wlcpd)" \
    && ok "  ... the second hang latches airplayd like a crash; wlcpd untouched" || bad "hang latch: $(tail -4 "$GLOG"; cat "$RD/wlcp-guard.state")"
g_reap; echo hangstub > "$WDREC/mode-airplayd"; rm -f "$GLOG"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10; APP=$(pidof_d airplayd)
wait_grep "$GLOG" "airplayd pid $APP: SIGKILL (it did not end after SIGTERM)" 20 && ! alive "$APP" && wait_grep "$GLOG" "airplayd pid $APP ended" 5 \
    && ok "  ... a hung airplayd that ignores SIGTERM gets SIGKILL after STOPW rounds" || bad "hangstub: $(tail -4 "$GLOG")"
g_reap; rm -f "$WDREC/mode-airplayd"; rm -f "$GLOG"
g_unit; mkguard; g_run; wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd); sleep 3
alive "$APP" && ! grep -q "no heartbeat" "$GLOG" && ok "hang watchdog: an airplayd with a moving heartbeat is left alone" || bad "watchdog false alarm: $(tail -3 "$GLOG")"
g_reap
part_end
