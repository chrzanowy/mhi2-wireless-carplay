# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: open descriptors and the daemons' arguments with old switch files left on the unit
# runs: every shell
# quick: no
use guard
# ---- descriptors: the launcher's fd 7 (open in the shell that starts the guard) reaches no daemon
g_unit; mkguard; ( cd "$W" && ( LD_PRELOAD=/lib/launcher-test.so exec $SH "$GR" ) </dev/null >/dev/null 2>&1 7>"$W/leak7" & ); wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.2
[ "$(cat "$WDREC/fds-airplayd" 2>/dev/null)" = fd7=closed ] && [ "$(cat "$WDREC/fds-wlcp-bonjour" 2>/dev/null)" = fd7=closed ] \
    && ok "descriptors: a descriptor 7 open in the guard's launcher is closed in airplayd and wlcp-bonjour" || bad "fd hygiene: $(cat "$WDREC"/fds-* 2>/dev/null)"
grep -q '3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&- &' "$R/unit/btstack.wrapper.sh" && grep -q '^exec 3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&-$' "$R/unit/wlcp-guard.sh" \
    && ok "  ... the wrapper starts the guard with 3..9 closed, the guard closes them again" || bad "fd closing lines"
g_reap
# ---- removed switches (2026-12-16): files of the old metadata and media switches left on the unit change nothing: wlcpd without -m,
# airplayd without overlays (picture, sound and mic come from its config)
g_unit; touch "$P/METADATA_TRIAL" "$P/VIDEO_ON" "$P/AUDIO_ON" "$P/MIC_ON" "$P/DISPLAY_ON"
for m in video audio mic display; do echo "# test" > "$U/wlcp/bt/airplayd-$m.conf"; done
mkguard; g_run; wait_file "$RD/wlcpd.pid" 10; wait_file "$RD/airplayd.pid" 10; wait_grep "$GLOG" "wlcp-bonjour started" 10; wait_file "$RD/wlcp-bonjour.pid" 5   # its arguments are recorded before its pid file
WDP=$(pidof_d wlcpd); APP=$(pidof_d airplayd)
grep -q "^pid=$WDP args=-c $RD/run/wlcpd.conf\$" "$WDREC/args" && grep -q "^pid=$APP args=-c $RD/run/airplayd.conf\$" "$WDREC/args-airplayd" \
    && ! grep -q -- " -o \| -m" "$WDREC/args" "$WDREC/args-airplayd" "$WDREC/args-wlcp-bonjour" && ! grep -q "media switch" "$GLOG" \
    && ok "old switch files left on the unit: wlcpd without -m, airplayd and wlcp-bonjour without overlays" || bad "old switches still read: $(cat "$WDREC/args" "$WDREC/args-airplayd")"
g_reap
part_end
