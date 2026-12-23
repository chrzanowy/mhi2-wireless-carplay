# SPDX-License-Identifier: GPL-3.0-or-later
# title: the automatic firewall under wlcp-guard: open, re-apply, close, refusals, kill switches, no hang
# runs: every shell
# quick: no
use firewall
# ---- under wlcp-guard: opened at the guard's start, re-applied after a reload, closed when the guard ends
g_reap; fw_fakes; fw_bases; g_files; fwauto; mkguard; g_run
wait_grep "$FWL" "guard start (wlcp-guard, auto firewall): our $NRULES rules applied above the uap0 block line of /etc/pf.conf" 15 && pf_is_open_on "$W/unit/etc/pf.conf" \
    && ok "auto firewall: at the guard's start our $NRULES rules go live on the base pf.conf (one apply, checked)" || bad "auto open: $(tail -3 "$FWL" 2>/dev/null)"
grep -q "auto firewall: wlcp-fw.sh pid" "$GLOG" && grep -q "^firewall=wlcp-fw.sh pid" "$RD/wlcp-guard.state" && [ -s "$RD/fw-watch.pid" ] && [ "$(cat "$RD/fw-watch.count")" = 1 ] \
    && grep -q "^-nvf $RD/fw-watch.tmp.new\$" "$PF/calls" && [ "$(pf_loads)" = 1 ] && ok "  ... the new file checked with -nvf before the one load; fw-watch.pid, count 1 of 20, guard log and state" || bad "auto open details: $(tr '\n' ' ' < "$PF/calls")"
( eval "$(sed -n '/^FW_TCP=/,/^pass in quick on uap0 inet6 proto udp from any to ff02::fb port = 5353 allow-opts"$/p' "$R/unit/wlcp-fw-defs.inc.sh")"; echo "$FW_RULES" ) > "$W/fw.rules.want"
[ "$(wc -l < "$W/fw.rules.want")" -eq 6 ] && cmp -s "$W/fw.rules.want" "$RD/fw-watch.rules" && ok "  ... fw-watch.rules = FW_RULES of unit/wlcp-fw-defs.inc.sh (6 lines)" || bad "fw-watch.rules"
run wl-status; expect_out "firewall watcher: pid file $(cat "$RD/fw-watch.pid"), applies in this boot: 1 of 20" "WL status: the watcher and its count"; expect_out "fw-watch.log, last line:" "  ... its last log line"
pf_reload "$W/unit/etc/pf.mlan0.conf"; wait_grep "$FWL" "re-apply 2 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.mlan0.conf" && ok "  ... a reload by the firmware: re-applied on the new base" || bad "auto re-apply"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 20
grep -q "close: /etc/pf.mlan0.conf loaded again and checked (CarPlay ports on the hotspot closed; NAT, anchor wlan_data and blacklist unchanged)" "$FWL" && [ "$(pf_live)" = "$(pf_base_rules "$W/unit/etc/pf.mlan0.conf")" ] \
    && [ ! -e "$RD/fw-watch.pid" ] && grep -q "hotspot firewall closed by wlcp-fw.sh close (exit status 0" "$GLOG" \
    && ok "auto firewall: the guard ends -> watcher stopped, the base loaded again and checked, no pid file" || bad "auto close: $(tail -3 "$FWL")"
g_reap; fw_fakes; g_files; fwauto; echo "10.173.189.66" > "$PF/blacklist"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10
wait_grep "$FWL" "the blacklist has 1 entries (a reload would empty it): not re-applied" 10 && [ "$(pf_loads)" = 0 ] && [ "$(pf_live)" = "$(pf_stock)" ] && alive "$(pidof_d airplayd)" \
    && ok "auto firewall refused (blacklist): logged once, nothing loaded, the receiver runs" || bad "auto refusal: $(cat "$FWL")"
rm -f "$PF/blacklist"; wait_grep "$FWL" "our $NRULES rules applied" 10 && ok "  ... once the refusal is gone the next round opens" || bad "auto after the refusal"
GP=$(gpid); kill -9 "$GP"; wait_grep "$FWL" "loaded again and checked" 15; sleep 0.5
[ "$(pf_live)" = "$(pf_stock)" ] && [ ! -e "$RD/fw-watch.pid" ] && ok "auto firewall: guard killed -> the firewall closed and checked, watcher gone" || bad "auto close after SIGKILL: $(tail -4 "$FWL")"
for k in AUTO_FW_DISABLED FW_WATCH_DISABLED none; do
    g_reap; fw_fakes; g_files; fwauto; case $k in none) rm -f "$W/fw-auto.sh" ;; *) echo off > "$P/$k" ;; esac
    mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.5
    case $k in none) w="not on this card" ;; *) w=$k ;; esac
    grep -q "auto firewall: $w" "$GLOG" && ! grep -q '^-f ' "$PF/calls" 2>/dev/null && [ ! -e "$RD/fw-watch.pid" ] && ok "auto firewall with $k: not started, nothing loaded" || bad "auto fw $k: loads $(pf_loads)"
done
g_reap; fww_reap
# ---- hang review 2026-11-22: the guard never waits on a live watcher
# wlcp-fw.sh gone before the guard ends (uninstall, install, rescue card): close cannot run (127); the watcher closes by itself
g_reap; fw_fakes; fw_bases; g_files; fwauto; mkguard; g_run
wait_grep "$FWL" "our $NRULES rules applied above the uap0 block line" 15; WP=$(fww_pid); GP=$(gpid)
mv "$W/fw-auto.sh" "$W/fw-auto.sh.away"; echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 20; sleep 0.3
! alive "$GP" && ! alive "$WP" && grep -q "wlcp-fw.sh close could not run (exit status 127" "$GLOG" && grep -q "its own script $W/fw-auto.sh is gone" "$FWL" \
    && [ "$(pf_live)" = "$(pf_stock)" ] && [ ! -e "$RD/fw-watch.pid" ] \
    && ok "fw: script gone at the guard's end: close exits 127, the guard does not hang, the watcher closes the firewall and ends" || bad "fw script gone: $(tail -3 "$GLOG"; tail -3 "$FWL")"
mv "$W/fw-auto.sh.away" "$W/fw-auto.sh"
# a close that does not stop the watcher: the guard polls FWW_MAX rounds, then SIGTERM; it never waits on a live watcher
g_reap; fw_fakes; fw_bases; g_files; fwauto; mkguard; g_run
wait_grep "$FWL" "our $NRULES rules applied above the uap0 block line" 15; WP=$(fww_pid); GP=$(gpid)
mv "$W/fw-auto.sh" "$W/fw-auto.sh.real"; echo 'exit 0' > "$W/fw-auto.sh"; echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 20; sleep 0.3
! alive "$GP" && ! alive "$WP" && grep -q "wlcp-fw.sh pid $WP did not end within 15 s: ended by a signal" "$GLOG" \
    && ok "fw: a watcher that close did not stop: SIGTERM after 15 rounds, the guard ends" || bad "fw watcher kill: $(tail -3 "$GLOG")"
mv "$W/fw-auto.sh.real" "$W/fw-auto.sh"
# ENABLED gone: the watcher closes by itself at its next round
g_reap; fw_fakes; fw_bases; fwauto; mkdir -p "$RD" "$P" "$LG"; touch "$P/ENABLED" "$RD/log-space-ok"
( cd "$W" && exec $SH "$W/fw-auto.sh" watch $$ auto ) > /dev/null 2>&1 & echo "$!" >> "$W/fww.pids"
wait_grep "$FWL" "our $NRULES rules applied" 15; rm -f "$P/ENABLED"
wait_grep "$FWL" "ENABLED is gone (WL switched off): the watcher closes the firewall and ends" 10 && wait_gone "$RD/fw-watch.pid" 5 && [ "$(pf_live)" = "$(pf_stock)" ] \
    && ok "fw: a watcher under a guard whose ENABLED is gone closes the firewall and ends" || bad "fw ENABLED gone: $(tail -3 "$FWL")"
fww_reap
part_end
