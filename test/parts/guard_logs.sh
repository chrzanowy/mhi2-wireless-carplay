# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: its log, log-space-ok and the free space on /mnt/ota
# runs: every shell
# quick: no
use guard
# the guard's logs (2026-11-28): wlcp-guard.log in /mnt/ota/wlcp/logs, 32 KB then .1; only while log-space-ok exists, which the guard keeps
# by df at its start and every LSPACE_T rounds (1024 KB free; an unreadable df = no room)
grep -q '^LOGD=/mnt/ota/wlcp/logs$' "$R/unit/wlcp-guard.sh" && grep -q '^GL=$LOGD/wlcp-guard.log$' "$R/unit/wlcp-guard.sh" && grep -q '^GCAP=32768$' "$R/unit/wlcp-guard.sh" \
    && grep -q '^LOGOK=$R/log-space-ok$' "$R/unit/wlcp-guard.sh" && grep -q '^LFLOOR=1024$' "$R/unit/wlcp-guard.sh" && grep -q '^DFB=df$' "$R/unit/wlcp-guard.sh" \
    && ok "guard: its log in /mnt/ota/wlcp/logs (32 KB, then .1), the marker /ramdisk/wlcp/log-space-ok, floor 1024 KB, df" || bad "guard log settings"
g_unit; rm -rf "$LG"; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
[ -d "$LG" ] && [ -e "$RD/log-space-ok" ] && [ -s "$GLOG" ] && ok "guard with room: makes /mnt/ota/wlcp/logs, writes log-space-ok, logs" || bad "guard log-space-ok: $(ls "$RD")"
g_reap; g_unit; mkdir -p "$LG"; head -c 32768 /dev/zero > "$GLOG"; echo old > "$GLOG.1"; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
[ "$(size_of "$GLOG.1")" = 32768 ] && [ "$(size_of "$GLOG")" -lt 32768 ] && grep -q "wlcpd started" "$GLOG" && ok "guard log at 32 KB: becomes wlcp-guard.log.1 (the older copy replaced), new lines in a new wlcp-guard.log" || bad "guard 32 KB rotation: $(ls -l "$LG")"
g_reap; g_unit; dfset ota 1023; rm -rf "$LG"; touch "$RD/log-space-ok"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.5
alive "$(gpid)" && alive "$(pidof_d airplayd)" && [ ! -e "$RD/log-space-ok" ] && [ ! -e "$GLOG" ] \
    && ok "guard with 1023 KB free on /mnt/ota: log-space-ok removed, no guard log line; the daemons run" || bad "guard low room: $(ls "$RD" "$LG")"
g_reap; g_unit; dfset ota garbage; touch "$RD/log-space-ok"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.5
[ ! -e "$RD/log-space-ok" ] && [ ! -e "$GLOG" ] && ok "guard with an unreadable df: no room (log-space-ok removed, no line)" || bad "guard df garbage: $(ls "$RD")"
# the check every LSPACE_T rounds (5 here): room gone -> marker gone, lines stop; room back -> marker back
g_reap; g_unit; mkguard -e "s#^LSPACE_T=.*#LSPACE_T=5#"; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10 && wait_file "$RD/log-space-ok" 5
dfset ota 500; wait_gone "$RD/log-space-ok" 10 && w1=ok || w1=no; n1=$(size_of "$GLOG"); kill -9 "$(pidof_d airplayd)" 2>/dev/null; sleep 1.5; n2=$(size_of "$GLOG")
dfset ota 100000; wait_file "$RD/log-space-ok" 10 && w2=ok || w2=no
[ $w1 = ok ] && [ "$n1" = "$n2" ] && [ $w2 = ok ] && ok "guard: the free space looked at again every LSPACE_T rounds: log-space-ok goes and comes back, no line while it is gone" || bad "guard LSPACE_T: $w1 $n1 $n2 $w2"
g_reap
part_end
