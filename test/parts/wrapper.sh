# SPDX-License-Identifier: GPL-3.0-or-later
# title: the btstack wrapper at run time: default off, kill switches, crash guard (90 s, at most 3 hooked starts per boot, tools), guard start, logs
# runs: every shell
# quick: yes
use wrapper
wl_unit; run wl-install; rc_is 0
mkdir -p "$LG"   # the log folder of an earlier start (the guard makes it)
grep -q '^LOGD=/mnt/ota/wlcp/logs$' "$BTS" && grep -q '^L=$LOGD/bt-wrapper.log$' "$BTS" && grep -q '^WD_LOG=$LOGD/wlcpd.log$' "$BTS" && grep -q '^LOGOK=$R/log-space-ok$' "$BTS" && grep -q '^LFLOOR=1024$' "$BTS" \
    && ok "wrapper logs: bt-wrapper.log and the wlcpd.log it reads in /mnt/ota/wlcp/logs, the marker /ramdisk/wlcp/log-space-ok, floor 1024 KB" || bad "wrapper log paths"
grep -q '^EXT_PATH=$P/ext-disabled.path$' "$BTS" && grep -q '^P=/mnt/persist/wlcp$' "$BTS" && grep -q '^R=/ramdisk/wlcp$' "$BTS" && grep -q '^BT=/mnt/app/wlcp/bt$' "$BTS" \
    && grep -q '^LIB=$BT/libwlcp_bthook_bridge.so$' "$BTS" && ok "wrapper paths: /mnt/app/wlcp/bt (bridge library), /mnt/persist/wlcp, /ramdisk/wlcp, ext-disabled.path" || bad "wrapper paths"
# DEFAULT OFF: no ENABLED, wiped persist, another installer's switch, BT_DISABLED, unusable /ramdisk/wlcp: the factory btstack, nothing written, no guard
chk_off() {   # LABEL: a start must be the factory one and write nothing at all
    new_start; mkdir -p "$RD"; mkdir -p "$LG"; echo keep > "$LG/bt-wrapper.log"; rm -f "$W/guard.env"; s1=$(snap_all)
    o=$(bt_run); s2=$(snap_all)
    [ "$o" = "$FACT" ] && [ "$(cat "$W/bt-rc")" = 0 ] && [ "$s1" = "$s2" ] && [ ! -e "$RD/log-space-ok" ] && [ ! -e "$W/guard.env" ] && ok "$1: factory start, untouched environment, nothing written (no log line, no df, no log-space-ok), no guard" || bad "$1: $o (written: $(diff <(echo "$s1") <(echo "$s2") | head -3))"
}
mv "$P/ENABLED" "$W/enabled.keep"; chk_off "without ENABLED"; mv "$W/enabled.keep" "$P/ENABLED"
X="$P/ext-disabled.path"; ( : > "$X" ); chk_off "with an empty ext-disabled.path"; echo other-off > "$X"; chk_off "with a relative path in it"
printf '%s\r\n' "$W/other-off" > "$X"; chk_off "with a carriage return behind the path"; echo "/mnt/persist/a*" > "$X"; chk_off "with a character no path has"
echo "$W/other-off" > "$X"; touch "$W/other-off"; chk_off "with another installer's switch set"; rm -f "$W/other-off" "$X"
mv "$P" "$W/persist.keep"; chk_off "with /mnt/persist/wlcp wiped"; mv "$W/persist.keep" "$P"
touch "$P/BT_DISABLED"; chk_off "with BT_DISABLED"; rm -f "$P/BT_DISABLED"
new_start; echo block > "$W/unit/ramdisk/wlcp"; o=$(bt_run); [ "$o" = "$FACT" ] && [ -f "$W/unit/ramdisk/wlcp" ] && [ "$(ls "$W/unit/ramdisk")" = wlcp ] \
    && ok "/ramdisk/wlcp cannot be made: factory start, nothing written" || bad "no ramdisk dir: $o"
# a folder that is there but takes no file (also: a full /ramdisk): nothing the wrapper cannot write may keep btstack from starting
new_start; mkdir -p "$RD"; chmod 555 "$RD"; o=$(bt_run); l=$(ls "$RD"); chmod 755 "$RD"; [ "$o" = "$FACT" ] && [ "$(cat "$W/bt-rc")" = 0 ] && [ -z "$l" ] \
    && ok "/ramdisk/wlcp takes no file, no log-space-ok yet: factory start" || bad "unwritable ramdisk dir: rc $(cat "$W/bt-rc") '$o' $l"
o=$(BT_REAL=$W/nonexistent bt_run); [ "$(cat "$W/bt-rc")" = 127 ] && ok "no factory copy: exit 127" || bad "missing copy: rc $(cat "$W/bt-rc")"
# the hooked start: the guard first (no preload), wlcpd listens, then btstack with the bridge library in front of the launcher's preload
# (another installer's switch is known and not set)
echo "$W/other-off" > "$X"
new_start; rm -f "$W/guard.env"; o=$(BT_FAKE_WAIT=1 WPRE=/lib/launcher-test.so bt_run)
[ "$o" = "args=btstack 1 preload=$LIBU:/lib/launcher-test.so hook=bridge wd=listening" ] && ok "hooked start: wlcpd (from the guard) listens BEFORE btstack starts; btstack gets the bridge library, WLCP_BTHOOK=bridge" || bad "hooked start: $o"
rm -f "$X"
GP=$(cat "$RD/wlcp-guard.pid" 2>/dev/null); WDP=$(cat "$RD/wlcpd.started" 2>/dev/null)
grep -q "^guard pid=$GP preload=\[\] preload_set=\[\] hook=\[\]\$" "$W/guard.env" && ok "  ... the guard sees NO LD_PRELOAD (not even the launcher's) and no WLCP_BTHOOK" || bad "guard environment: $(cat "$W/guard.env")"
grep -q "wlcp-bt: wlcp-guard started; wlcpd pid $WDP listens" "$LG/bt-wrapper.log" && grep -q "use=yes start=1 " "$LG/bt-wrapper.log" && [ "$(cat "$RD/bt-last")" = "use=yes start=1" ] && [ "$(cat "$RD/bt-count")" = 1 ] \
    && ok "  ... wrapper log: guard started, wlcpd listens, use=yes start=1; bt-last, bt-count" || bad "wrapper log: $(cat "$LG/bt-wrapper.log")"
[ ! -e "$RD/bt-pending" ] && ok "  ... it survived the (shortened) 90 s window: the crash guard's marker is gone" || bad "pending stays"
run wl-status; expect_out "last start of btstack: use=yes start=1" "WL status: the last start"; expect_out "wlcpd: running (pid file $WDP" "  ... wlcpd running"
# rule 1: after HOOK_MAX (3) hooked starts in one boot the next is the factory one, bt-off, the guard is asked to stop and ends its wlcpd
echo 3 > "$RD/bt-count"
o=$(bt_run); [ "$o" = "args=btstack 1 preload= hook= wd=listening" ] || [ "$o" = "$FACT" ] && grep -q "hooked start limit of this boot reached (3 of 3)" "$LG/bt-wrapper.log" && [ -e "$RD/bt-off" ] \
    && ok "crash guard: the fourth start in the same boot runs the factory btstack, bt-off written" || bad "fourth start: $o $(tail -2 "$LG/bt-wrapper.log")"
i=0; while { alive "$GP" || alive "$WDP"; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
grep -q "the running wlcp-guard was asked to stop" "$LG/bt-wrapper.log" && ! alive "$GP" && ! alive "$WDP" && ok "  ... the guard got its stop file and ended with its wlcpd" || bad "guard after the factory start"
run wl-status; expect_out "crash guard: bt-off, the factory btstack runs for the rest of this boot" "WL status names bt-off"
o=$(bt_run); [ "$o" = "$FACT" ] && ok "  ... every later start of this boot: factory" || bad "later start: $o"
# the wrapper runs it on the first hooked start only, before btstack (an installed fake that records the order)
wl_unit; run wl-install; rc_is 0; mkdir -p "$LG"
{ echo '#!/bin/sh'; echo "[ -e \"$P/WLDRV_TRIAL\" ] || exit 0"; echo "rm -f \"$P/WLDRV_TRIAL\""; echo "[ -e \"$W/bt-real.out\" ] && echo after >> \"$W/wldrv.order\" || echo before >> \"$W/wldrv.order\""
  echo "echo \"preload=[\${LD_PRELOAD:-}]\" >> \"$W/wldrv.order\""; echo "echo 'reloaded (fake)' > \"$RD/wldrv-state\""; } > "$BTD/wlcp-wldrv.sh"
new_start; rm -f "$W/wldrv.order" "$W/guard.env"; echo set > "$P/WLDRV_TRIAL"; o=$(BT_FAKE_WAIT=1 WPRE=/lib/launcher-test.so bt_run)
[ "$(head -1 "$W/wldrv.order" 2>/dev/null)" = before ] && grep -q "^preload=\[\]$" "$W/wldrv.order" && [ "$o" = "args=btstack 1 preload=$LIBU:/lib/launcher-test.so hook=bridge wd=listening" ] \
    && grep -q "Wi-Fi driver trial start before btstack: reloaded (fake)" "$LG/bt-wrapper.log" && ok "wrapper: with WLDRV_TRIAL the driver script runs before btstack, without any preload; then the normal hooked start" || bad "wrapper trial: $o / $(cat "$W/wldrv.order" 2>/dev/null)"
reap; new_start; rm -f "$W/wldrv.order"; o=$(BT_FAKE_WAIT=1 bt_run); [ ! -e "$W/wldrv.order" ] && ok "  ... without the switch the script is not run" || bad "ran without switch"
reap
# rule 2: a btstack that dies within the window: its marker stays, the next start of the boot is the factory one
new_start; o=$(bt_run); sleep 0.6; [ -e "$RD/bt-pending" ] && ok "a hooked btstack that ended at once leaves the crash guard's marker" || bad "no pending marker"
o=$(bt_run); case "$o" in "args=btstack 1 preload= hook= wd="*) o=$FACT ;; esac; [ "$o" = "$FACT" ] && grep -q "did not survive 90 s" "$LG/bt-wrapper.log" && [ -e "$RD/bt-off" ] && ok "  ... the next start: factory btstack, bt-off" || bad "crash within the window: $o"
reap
# the next boot tries the library again
new_start; o=$(BT_FAKE_WAIT=1 bt_run); case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) ok "the next boot: hooked again" ;; *) bad "next boot: $o" ;; esac
reap
# rule 1: a start after one or two hooked starts that lived past 90 s (no bt-pending) is hooked again, counted on
new_start; mkdir -p "$RD"; echo 2 > "$RD/bt-count"; o=$(BT_FAKE_WAIT=1 bt_run)
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) [ "$(cat "$RD/bt-count")" = 3 ] && [ ! -e "$RD/bt-off" ] && grep -q "use=yes start=3 " "$LG/bt-wrapper.log" \
    && ok "crash guard: the third hooked start of a boot (the earlier two lived past 90 s) is hooked, bt-count 3" || bad "third start: count $(cat "$RD/bt-count")" ;; *) bad "third start: $o" ;; esac
# a hooked start that finds the guard of an earlier hooked start alive: that guard is kept (no second one, wlcpd.started stays)
# and gets a reset request from=bt
reap; new_start; mkdir -p "$RD"; sleep 30 & KP=$!; disown $KP 2>/dev/null; echo $KP > "$RD/wlcp-guard.pid"; echo 4242 > "$RD/wlcpd.started"
echo old > "$RD/reset.request"; ln "$RD/reset.request" "$W/reset.link"  # a write in place would show through the second name
echo 1 > "$RD/bt-count"; rm -f "$W/guard.env"; o=$(BT_FAKE_WAIT=1 bt_run)
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) w=ok ;; *) w="$o" ;; esac
[ "$w" = ok ] && [ ! -e "$W/guard.env" ] && [ "$(cat "$RD/wlcpd.started")" = 4242 ] && grep -q "^from=bt$" "$RD/reset.request" && grep -q "^seq=9001$" "$RD/reset.request" \
    && grep -q "hooked start 2: wlcp-guard pid $KP of an earlier start still runs: kept, asked to start its daemons again" "$LG/bt-wrapper.log" && [ "$(cat "$RD/bt-count")" = 2 ] \
    && ok "crash guard: a hooked restart keeps the live guard (no second guard, wlcpd.started kept), reset.request from=bt, bt-count 2" || bad "live guard restart: $w $(tail -1 "$LG/bt-wrapper.log")"
[ "$(cat "$W/reset.link")" = old ] && [ ! -e "$RD/reset.request.bt" ] && ok "  ... that request is renamed into place, never seen half-written" || bad "reset.request written in place: $(ls "$RD")"
kill $KP 2>/dev/null; echo 3 > "$RD/bt-count"
# logs-clear in the middle of a boot does not reopen the guard (bt-count, bt-pending, bt-off are state)
run logs-clear; rc_is 0; o=$(bt_run); [ "$o" = "args=btstack 1 preload= hook= wd=listening" ] || [ "$o" = "$FACT" ] && ok "logs-clear keeps the crash guard's state: a later start of the boot is still factory" || bad "after logs-clear: $o"
reap
# rule 3: a tool of the guard missing: factory, nothing marked
new_start; rm -f "$W/guard.env"; o=$(BT_NO_TOOLS="sleep" bt_run); [ "$o" = "$FACT" ] && grep -q "sleep, kill or rm not found on this PATH" "$LG/bt-wrapper.log" && [ ! -e "$RD/bt-count" ] && [ ! -e "$RD/bt-pending" ] && [ ! -e "$W/guard.env" ] \
    && ok "no sleep on the launcher's PATH: factory btstack, nothing marked, no guard" || bad "no tools: $o"
# the library missing: factory, logged; the guard missing: btstack with the library alone, logged
new_start; mv "$BTD/libwlcp_bthook_bridge.so" "$W/lib.keep"; o=$(bt_run); mv "$W/lib.keep" "$BTD/libwlcp_bthook_bridge.so"
[ "$o" = "$FACT" ] && grep -q "the bridge library is not installed or not readable" "$LG/bt-wrapper.log" && [ ! -e "$RD/bt-count" ] && ok "bridge library missing: factory btstack, logged" || bad "no library: $o"
new_start; rm -f "$W/guard.env"; o=$(BT_GUARD=$W/no-guard BT_FAKE_WAIT=1 bt_run)
[ "$o" = "args=btstack 1 preload=$LIBU hook=bridge wd=none" ] && grep -q "wlcp-guard not installed or not readable" "$LG/bt-wrapper.log" && ok "guard missing: btstack with the library alone, logged" || bad "no guard: $o"
# a wlcpd that never listens: the wrapper waits about 3 s, then btstack starts with the library anyway
reap; new_start; echo mute > "$WDREC/mode"; t0=$SECONDS; o=$(BT_FAKE_WAIT=1 bt_run); rm -f "$WDREC/mode"
[ "$o" = "args=btstack 1 preload=$LIBU hook=bridge wd=none" ] && grep -q "wlcpd does not listen after 3 s" "$LG/bt-wrapper.log" && [ $((SECONDS - t0)) -le 8 ] \
    && ok "wlcpd does not listen: after about 3 s btstack starts with the library anyway, logged" || bad "mute wlcpd: $o $(tail -1 "$LG/bt-wrapper.log")"
reap
# a guard that is gone (pid file of a dead process) and a factory start: the daemons it left get SIGTERM by their two pid files
new_start; mkdir -p "$RD"; sleep 30 & OP=$!; disown $OP 2>/dev/null; sleep 30 & XP=$!; disown $XP 2>/dev/null
echo 999999 > "$RD/wlcp-guard.pid"; echo $OP > "$RD/airplayd.pid"; echo $OP > "$RD/airplayd.started"; echo $XP > "$RD/wlcpd.pid"; echo 1 > "$RD/wlcpd.started"; touch "$RD/bt-off"
o=$(bt_run); sleep 0.2
[ "$o" = "$FACT" ] && ! alive $OP && alive $XP && grep -q "the wlcp-guard is gone: airplayd pid $OP (both pid files) sent SIGTERM" "$LG/bt-wrapper.log" \
    && ok "guard gone: a factory start ends the daemon both pid files name, and only that one" || bad "orphans: $(tail -2 "$LG/bt-wrapper.log")"
kill $OP $XP 2>/dev/null
# the wrapper log: at 4 KB it becomes bt-wrapper.log.1 (the older copy replaced), so 8 KB at most
reap; new_start; mkdir -p "$RD"; rm -f "$LG"/bt-wrapper.log*; head -c 4096 /dev/zero > "$LG/bt-wrapper.log"; echo old > "$LG/bt-wrapper.log.1"; o=$(BT_FAKE_WAIT=1 bt_run)
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) w=ok ;; *) w="$o" ;; esac
[ "$w" = ok ] && [ "$(size_of "$LG/bt-wrapper.log.1")" = 4096 ] && [ "$(size_of "$LG/bt-wrapper.log")" -lt 4096 ] && grep -q "use=yes start=1 " "$LG/bt-wrapper.log" \
    && ok "wrapper log at 4 KB: becomes bt-wrapper.log.1 (the older copy replaced), new lines in a new bt-wrapper.log; btstack still starts" || bad "wrapper log rotation: $w $(ls -l "$LG")"
reap
# room for logs: the wrapper's own df check (before any guard) writes /ramdisk/wlcp/log-space-ok; without the log folder or with less than
# 1024 KB free on /mnt/ota: no log-space-ok, no line, btstack starts as ever
new_start; rm -f "$LG"/bt-wrapper.log*; o=$(BT_FAKE_WAIT=1 bt_run)
[ -e "$RD/log-space-ok" ] && [ -s "$LG/bt-wrapper.log" ] && ok "wrapper with room (fake df: 100000 KB free): log-space-ok written, its lines logged" || bad "wrapper log-space-ok: $(ls "$RD")"
reap; new_start; rm -f "$LG"/bt-wrapper.log*; dfset ota 1023; o=$(BT_FAKE_WAIT=1 bt_run); dfset ota 100000
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) w=ok ;; *) w="$o" ;; esac
[ "$w" = ok ] && [ ! -e "$RD/log-space-ok" ] && [ ! -e "$LG/bt-wrapper.log" ] && [ "$(cat "$RD/bt-last" 2>/dev/null)" = "use=yes start=1" ] \
    && ok "wrapper with 1023 KB free on /mnt/ota: no log-space-ok, not one log line; the hooked start as ever" || bad "wrapper low room: $w $(ls "$RD" "$LG")"
reap; new_start; rm -f "$LG"/bt-wrapper.log*; dfset ota garbage; o=$(BT_FAKE_WAIT=1 bt_run); dfset ota 100000
[ ! -e "$RD/log-space-ok" ] && [ ! -e "$LG/bt-wrapper.log" ] && ok "wrapper with an unreadable df: no log-space-ok, no log line (fail closed)" || bad "wrapper df garbage: $(ls "$RD" "$LG")"
reap; mv "$LG" "$W/lg.keep"; new_start; o=$(BT_FAKE_WAIT=1 bt_run)
[ ! -e "$RD/log-space-ok" ] && [ ! -e "$LG/bt-wrapper.log" ] && ok "wrapper without the log folder: no log-space-ok (the guard makes the folder), no line" || bad "wrapper no log folder: $(ls "$RD")"
reap; rm -rf "$LG"; mv "$W/lg.keep" "$LG"
[ "$(ls "$W/unit/ramdisk")" = "wlcp" ] && ok "nothing loose in /ramdisk: everything under /ramdisk/wlcp" || bad "ramdisk: $(ls "$W/unit/ramdisk")"
part_end
