# SPDX-License-Identifier: GPL-3.0-or-later
# title: bt/wlcp-fw.sh watch alone: reloads, NAT, limits, kill switch, close, log, load anchors
# runs: every shell
# quick: no
use firewall
# ---- the watcher alone (what the guard starts), every rule of it
fw_fakes; fw_bases; fw_start
wait_grep "$FWL" "re-apply 1 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && ok "watcher: the stock rules -> our block above the uap0 block line of pf.conf" || bad "watch open: $(tail -3 "$FWL")"
NAT0=$(pf_nat); : > "$PF/calls"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "re-apply 2 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && [ "$(pf_nat)" = "$NAT0" ] && grep -q "^-nvf $RD/fw-watch.tmp.new$" "$PF/calls" && [ "$(pf_loads)" = 1 ] \
    && ok "a reload of pf.conf: checked with -nvf, loaded once, NAT unchanged" || bad "re-apply: $(tail -3 "$FWL")"
pf_reload "$W/unit/etc/pf.ppp0.conf"
wait_grep "$FWL" "re-apply 3 of 20" 15 && grep -q "/etc/pf.ppp0.conf was reloaded" "$FWL" && pf_is_open_on "$W/unit/etc/pf.ppp0.conf" && [ "$(pf_nat)" = "$(pf_base_nat "$W/unit/etc/pf.ppp0.conf")" ] \
    && ok "a reload of pf.ppp0.conf (same filter as pf.conf): the NAT rules pick it, its NAT stays" || bad "ppp0 re-apply: $(tail -3 "$FWL")"
: > "$PF/calls"; sed 's/port = 23 /port = 2323 /' "$W/unit/etc/pf.conf" > "$PF/other.conf"; pf_reload "$PF/other.conf"
wait_grep "$FWL" "(unknown): left alone" 10; sleep 0.6
[ "$(pf_loads)" = 0 ] && [ "$(grep -c '(unknown): left alone' "$FWL")" = 1 ] && fww_alive && ok "unknown live rules: left alone, one log line, the watcher keeps running" || bad "unknown: $(pf_loads) loads"
: > "$PF/calls"; touch "$PF/nat-new"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "the rebuilt file would change the NAT rules: not loaded" 10 && ! grep -q "^-f " "$PF/calls" && ok "a rebuilt file with other NAT rules: never loaded" || bad "nat-new"
rm -f "$PF/nat-new"; wait_grep "$FWL" "re-apply 4 of 20" 15 && ok "  ... re-applied once the file is right again" || bad "after nat-new"
: > "$PF/calls"; touch "$PF/nat-changed"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "pf.conf loaded again and checked" 15 && ok "the load changes NAT: the watcher loads the base again (checked)" || bad "nat-changed: $(tail -3 "$FWL")"
rm -f "$PF/nat-changed"; touch "$RD/fw-watch.stop"
wait_gone "$RD/fw-watch.pid" 10 && grep -q "stop file found: the watcher ends" "$FWL" && [ -z "$(ls "$RD" | grep '^fw-watch[.]tmp')" ] && ok "the stop file ends the watcher (pid file and temporary files gone)" || bad "stop file"
fww_reap; fw_fakes; fw_bases; cp "$W/unit/etc/pf.conf" "$W/unit/etc/pf.ecm0.conf"; fw_start
wait_grep "$FWL" "and the NAT rules match 2 of them (unknown): left alone" 10 && ! grep -q "^-f " "$PF/calls" && ok "two bases equal the live rules (filter and NAT): nothing loaded" || bad "ambiguous: $(tail -2 "$FWL")"
fww_reap; fw_fakes; mkdir -p "$RD"; echo 18 > "$RD/fw-watch.count"; touch "$PF/ignore-load"; fw_start
wait_grep "$FWL" "the limit of 20 re-applies in this boot is reached: the watcher ends" 20 && wait_gone "$RD/fw-watch.pid" 5 && [ "$(cat "$RD/fw-watch.count")" = 20 ] \
    && ok "the limit of 20 applies per boot: two more after 18, then the watcher ends" || bad "limit: $(cat "$RD/fw-watch.count"), $(tail -2 "$FWL")"
fww_reap; fw_fakes; fw_start; wait_grep "$FWL" "re-apply 1 of 20" 15; mkdir -p "$P"; touch "$P/FW_WATCH_DISABLED"
wait_gone "$RD/fw-watch.pid" 10 && grep -q "kill switch FW_WATCH_DISABLED found: the watcher ends" "$FWL" && ok "the kill switch FW_WATCH_DISABLED ends a running watcher" || bad "kill switch"
rm -f "$P/FW_WATCH_DISABLED"; fww_reap; fw_fakes; fw_start; WP=$(fww_pid); ( cd "$W" && $SH "$W/fw-auto.sh" watch ) > /dev/null 2>&1
[ "$(cat "$RD/fw-watch.pid")" = "$WP" ] && fww_alive && ok "one instance: a second watcher ends at once" || bad "second instance"
wait_grep "$FWL" "re-apply 1 of 20" 15; : > "$PF/calls"; fw_close
! kill -0 "$WP" 2>/dev/null && [ ! -e "$RD/fw-watch.pid" ] && [ "$(pf_live)" = "$(pf_stock)" ] && grep -q "loaded again and checked" "$FWL" && ok "close: the watcher stopped first, then the base loaded again and checked" || bad "close: $(tail -3 "$FWL")"
fw_close; [ "$(pf_loads)" = 1 ] && ok "  ... close again: nothing loaded" || bad "second close loaded"
# the log (in /mnt/ota/wlcp/logs, only while log-space-ok exists): capped at 4 KB (then .1); logs-clear takes them, leaves a running watcher's files
grep -q "^CAP='4096'$" "$WD/payload/bt/wlcp-fw.sh" && grep -q '^LOG=$WR/mnt/ota/wlcp/logs/fw-watch.log$' "$WD/payload/bt/wlcp-fw.sh" && grep -q '^LOGOK=$D/log-space-ok$' "$WD/payload/bt/wlcp-fw.sh" \
    && ok "wlcp-fw.sh: its log /mnt/ota/wlcp/logs/fw-watch.log, CAP 4096, the marker /ramdisk/wlcp/log-space-ok" || bad "fw log settings"
fww_reap; fw_fakes; rm -rf "$LG"; FW_NOLOGOK=1 fw_start; wait_file "$RD/fw-watch.count" 15; sleep 0.5
[ "$(cat "$RD/fw-watch.count" 2>/dev/null)" = 1 ] && pf_is_open_on "$W/unit/etc/pf.conf" && fww_alive && [ ! -e "$FWL" ] && [ ! -e "$RD/log-space-ok" ] && ok "watcher without log-space-ok (no room): it applies our rules and runs, not one log line" || bad "fw no room: $(ls "$RD" "$LG")"
fww_reap; fw_fakes; mkdir -p "$RD" "$LG"; awk 'BEGIN { for (i = 0; i < 200; i++) print "[x] filler line of the size cap test, about fifty bytes" }' > "$FWL"; fw_start; wait_grep "$FWL" "watcher started" 5
[ -s "$FWL.1" ] && [ "$(size_of "$FWL")" -lt 4096 ] && ok "fw-watch.log above 4 KB becomes fw-watch.log.1" || bad "log cap: $(ls -l "$LG")"
run logs-clear; rc_is 0; [ ! -e "$FWL.1" ] && [ -s "$RD/fw-watch.rules" ] && [ -s "$RD/fw-watch.pid" ] && fww_alive && expect_out "the firewall watcher runs (pid file): its files in /ramdisk/wlcp were left alone" "logs-clear with the watcher running: logs gone, its files stay" || bad "logs-clear running watcher"
fw_close; run logs-clear; [ -z "$(ls "$RD" | grep '^fw-watch' | grep -v '^fw-watch[.]count$')" ] && ok "logs-clear after close: every fw-watch file gone except fw-watch.count" || bad "logs-clear stopped: $(ls "$RD")"
fww_reap
# ---- the car case (MU1161, 2026-11-22): the stock pf.conf loads three anchors from /etc/pf.data.default; pfctl -nvf prints their rules after
# the main ruleset ("Loading anchor" on stderr), the running unit keeps them inside the anchors (-sr does not show them)
fw_fakes
sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$W/unit/etc/pf.conf" 2>/dev/null | grep -v '^$' | tail -3 > "$W/nvf.tail"; pf_live > "$W/live.txt"
[ "$(grep -c -x 'block return-icmp(host-unr, port-unr) quick all' "$W/nvf.tail")" = 3 ] && ! grep -q 'return-icmp' "$W/live.txt" && ok "car case fake: -nvf of pf.conf ends with the 3 anchor rules, -sr does not show them" || bad "car fake"
fw_start; wait_grep "$FWL" "re-apply 1 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && grep -q "^-nvf $W/unit/etc/pf.data.default$" "$PF/calls" && ! grep -q "(unknown)" "$FWL" \
    && ok "car case: pf.conf with load anchor lines: the anchor file read with -nvf, our block applied" || bad "car open: $(tail -3 "$FWL")"
: > "$PF/calls"; pf_reload "$W/unit/etc/pf.conf"; wait_grep "$FWL" "re-apply 2 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && ok "car case: a reload of pf.conf -> re-applied" || bad "car re-apply"
touch "$PF/anchor-extra-new"; : > "$PF/calls"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "the rules of the rebuilt file's load anchor lines are not those of its anchor files: not loaded" 10 && ! grep -q "^-f " "$PF/calls" && ok "a rebuilt file with unexpected anchor rules: not loaded" || bad "anchor-extra-new"
fww_reap; fw_fakes; touch "$PF/anchor-extra"; fw_start
wait_grep "$FWL" "base /etc/pf.conf: the rules of its load anchor lines are not those of its anchor files, not watched" 10
grep -q "base /etc/pf.conf: the rules of its load anchor lines are not those of its anchor files, not watched" "$FWL" && [ "$(pf_loads)" = 0 ] && ok "-nvf prints anchor rules that are not those of the anchor file: that base is not watched, nothing loaded" || bad "anchor-extra: $(tail -2 "$FWL")"
fww_reap
# static: the generated script in every shell, and the unit's rules (no printf/tr/cut/rmdir/head/tail/pidin, no nested quotes in backticks)
e=0; for sh in "bash --posix" ksh mksh; do command -v ${sh%% *} > /dev/null 2>&1 || continue; $sh -n "$W/fw-auto.sh" > /dev/null 2>&1 || { e=1; echo "     syntax: $sh"; }; done
[ $e = 0 ] && ok "wlcp-fw.sh: bash --posix -n, ksh -n, mksh -n" || bad "wlcp-fw.sh syntax"
grep -v '^[[:space:]]*#' "$WD/payload/bt/wlcp-fw.sh" | grep -Eq '(^|[ ;|&(`{])(printf|tr|cut|rmdir|head|tail|pidin)([ ;|&)`]|$)' && bad "wlcp-fw.sh calls printf, tr, cut, rmdir, head, tail or pidin" || ok "wlcp-fw.sh calls no printf, tr, cut, rmdir, head, tail, pidin"
! grep -q "/payload\|wlcp/wlcp.sh\|fs/sda0" "$WD/payload/bt/wlcp-fw.sh" && ok "wlcp-fw.sh names no path of the SD card" || bad "card path in wlcp-fw.sh"
part_end
