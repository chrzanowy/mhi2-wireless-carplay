# SPDX-License-Identifier: GPL-3.0-or-later
# title: WL save logs and logs-clear
# runs: every shell
# quick: yes
use fake_unit
# ---- logs: saved (every log in /mnt/ota/wlcp/logs, and what an older card left in /ramdisk/wlcp), at most 5 files; logs-clear
# takes every log and nothing else
wl_unit; run wl-install; rc_is 0; mkdir -p "$RD" "$LG"
run wl-logs-save; rc_is 1; expect_out "WLCP_FAIL=LOG_EMPTY_NO_WL_LOG_IN_THIS_START" "save logs without any log: refused"
LOGS_ALL="bt-wrapper.log bt-wrapper.log.1 bthook.log wlcpd.log wlcpd.log.1 wlcp-guard.log wlcp-guard.log.1 airplayd.log airplayd.log.old airplayd-stats.log wlcp-bonjour.log wlcp-bonjour.log.old fw-watch.log fw-watch.log.1 hmi.log cluster.log audio_relay.log"
LOGS_OLD="bt-wrapper.log wlcpd.log fw-watch.log.1 airplayd.log.old wt-run.log probe-run.log"   # in /ramdisk/wlcp by an older card
for f in $LOGS_ALL; do echo "line of $f" > "$LG/$f"; done
for f in $LOGS_OLD; do echo "old line of $f" > "$RD/$f"; done
STATE_RD="bt-count bt-last bt-pending bt-off wlcpd.pid wlcpd.started airplayd.pid airplayd.started wlcp-guard.pid wlcp-guard.state fw-watch.count fw-watch.pid hmi-hint receiver-ready log-space-ok"
for f in $STATE_RD; do echo 1 > "$RD/$f"; done
for f in gem.log gem.log.1 wifi-test.log wifi-test.log.1 wifi-test.count probe.log probe.log.1; do echo x > "$P/$f"; done
mkdir -p "$P/pairing"; echo keep > "$P/pairing/pi"; echo set > "$P/MDNSD_DISABLED"; echo x > "$P/x.tmp"
run wl-logs-save; rc_is 0; expect_out "WLCP_LOGS_SAVED /mnt/app/wlcp/logs/bt-1.txt" "save logs"
e=0; for f in $LOGS_ALL; do grep -q "^=== $f\$" "$U/wlcp/logs/bt-1.txt" && grep -q "^line of $f\$" "$U/wlcp/logs/bt-1.txt" || { e=1; echo "     not saved: $f"; }; done
for f in $LOGS_OLD; do grep -q "^old line of $f\$" "$U/wlcp/logs/bt-1.txt" || { e=1; echo "     not saved (ramdisk): $f"; }; done
grep -q "^=== INSTALLED" "$U/wlcp/logs/bt-1.txt" && [ $e = 0 ] && ok "  ... every log of /mnt/ota/wlcp/logs, the leftovers of /ramdisk/wlcp and the install record in one file" || bad "saved log"
head -1 "$U/wlcp/logs/bt-1.txt" | grep -q "^wlcp $VER (build [^)]*) wl-logs-save" && grep -q "^--- logs: .*bt-wrapper.log" "$U/wlcp/logs/bt-1.txt" \
    && ok "  ... its header names version and build; a listing line of /mnt/ota/wlcp/logs" || bad "saved log header: $(head -5 "$U/wlcp/logs/bt-1.txt")"
for i in 2 3 4 5 6; do run wl-logs-save; done; [ "$(ls "$U/wlcp/logs")" = "bt-2.txt
bt-3.txt
bt-4.txt
bt-5.txt
bt-6.txt" ] && ok "  ... at most 5 files: the oldest goes" || bad "rotation: $(ls "$U/wlcp/logs")"
mkdir -p "$U/wlcp/.bt-new/real"; echo x > "$U/wlcp/.bt-new/airplayd"; echo x > "$U/wlcp/.bt-new/real/btstack"
run logs-clear; rc_is 0; expect_out "WLCP_LOGS_CLEAR_OK" "logs-clear"
expect_out "WL logs (/mnt/ota/wlcp/logs and /ramdisk/wlcp: \*.log, \*.log.1, \*.log.old): $(( $(echo $LOGS_ALL $LOGS_OLD | wc -w) ))" "  ... counts the logs of both folders"
e=0; for f in $LOGS_ALL; do [ -e "$LG/$f" ] && { e=1; echo "     left: logs/$f"; }; done
for f in $LOGS_OLD; do [ -e "$RD/$f" ] && { e=1; echo "     left: ramdisk/$f"; }; done
for f in $STATE_RD; do [ -e "$RD/$f" ] || { e=1; echo "     state gone: $f"; }; done
[ $e = 0 ] && [ -d "$LG" ] && [ -z "$(ls -A "$LG")" ] && ok "  ... every log gone from /mnt/ota/wlcp/logs (wrapper, library, wlcpd, guard, receiver, Bonjour, firewall, HMI, cluster) and from /ramdisk/wlcp (older cards); every state file and log-space-ok stay" || bad "logs-clear of the logs: $(ls -A "$LG")"
[ ! -e "$U/wlcp/logs" ] && [ ! -e "$U/wlcp/.bt-new" ] && [ -z "$(ls "$P" | grep 'log\|count\|tmp')" ] && [ "$(cat "$P/pairing/pi")" = keep ] && [ -e "$P/MDNSD_DISABLED" ] && [ -e "$P/ENABLED" ] && is_installed \
    && ok "  ... saved logs, persist logs, temp files and an interrupted staging gone; pairing, switches, ENABLED and the install stay" || bad "logs-clear: $(ls "$P")"
mkdir -p "$U/wlcp/.bt-new"; echo x > "$U/wlcp/.bt-new/wlcpd"; echo $$ > "$RD/bt-op.pid"; run logs-clear
[ -e "$U/wlcp/.bt-new/wlcpd" ] && expect_out "the staging of a running WL install was left alone" "logs-clear leaves the staging of a running install alone" || bad "running staging removed"
rm -rf "$U/wlcp/.bt-new" "$RD/bt-op.pid"
part_end
