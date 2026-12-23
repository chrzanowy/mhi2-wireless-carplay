# SPDX-License-Identifier: GPL-3.0-or-later
# title: the receiver end to end: install, unit start, WL status, reset, logs, factory start, uninstall, orphans, rescue card
# runs: every shell
# quick: no
use receiver
# ---- the receiver end to end: WL install, a unit start through the installed wrapper and the real guard, status, reset button, logs,
# a factory start, WL install over a running install, uninstall, orphans, the rescue card
SVC2="$W/wlcp-service2.sh"; python3 -I "$R/test/service_script.py" "$SVC2" "$S1" "$SZ"
svc2() {   # MODE: the service card script against this fake unit, card in $W/med
    rm -rf "$W/svc2" "$W/med"; mkdir -p "$W/svc2/net/rcc/dev/shmem" "$W/med"; ln -s "$W/unit" "$W/svc2/net/mmx"
    WLCP_SERVICE_TEST_ROOT="$W/svc2" WLCP_SERVICE_TEST_SLEEP=0 WLCP_SERVICE_TEST_DF="$WLCP_TEST_DF" WLCP_SERVICE_TEST_SHA1="$WLCP_TEST_SHA1" $SH "$SVC2" $1 HW "$W/med" > "$W/svc.out" 2>&1
    if [ "$1" = rescue ]; then WLCP_SERVICE_TEST_ROOT="$W/svc2" WLCP_SERVICE_TEST_SHA1="$WLCP_TEST_SHA1" $SH "$SVC2" save-log "$W/med" >> "$W/svc.out" 2>&1; fi
}
rx_unit; run wl-install; rc_is 0
run wl-reset; rc_is 1; expect_out "RESET_GUARD_NOT_RUNNING" "reset button without a running guard: refused"
new_start; o=$(BT_FAKE_WAIT=1 WPRE=/lib/launcher-test.so rwrun)
[ "$o" = "args=btstack 1 preload=$LIBU:/lib/launcher-test.so hook=bridge wd=listening" ] && ok "unit start: the guard's wlcpd listens BEFORE btstack starts; btstack gets the bridge library" || bad "unit start: $o"
wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); WDP=$(pidof_d wlcpd); APP=$(pidof_d airplayd); BJP=$(pidof_d wlcp-bonjour)
grep -q "wlcp-bt: wlcp-guard started; wlcpd pid $WDP listens" "$LG/bt-wrapper.log" && alive "$GP" && alive "$APP" && alive "$BJP" && ok "  ... wrapper log: guard started, wlcpd pid $WDP listens; airplayd and wlcp-bonjour run" || bad "rx start: $(cat "$LG/bt-wrapper.log")"
grep -q "preload_set=\[set\]" "$WDREC"/env* && bad "a daemon saw LD_PRELOAD: $(grep 'set\]' "$WDREC"/env*)" || ok "  ... no daemon saw LD_PRELOAD (the launcher's preload neither)"
run wl-status; expect_out "wlcp-guard state (/ramdisk/wlcp/wlcp-guard.state):" "WL status: guard state"; expect_out "airplayd pid=$APP starts=1 latched=no" "  ... airplayd line"
expect_out "wlcpd: running (pid file $WDP" "  ... wlcpd running"
expect_out "  settings: no file (the defaults" "WL status: no settings file named as the defaults"
{ echo v=1; echo seq=3; echo wireless=on; } > "$P/settings"; { echo v=1; echo writer=wlcpd; echo hb=5; echo state=connected; echo "name=Secret%20Phone"; echo err=-; } > "$RD/status"
{ echo v=1; echo n=2; echo lhmi=1; echo lseq=1; echo p0.bt=AA:AA:AA:AA:AA:01; echo p0.peer=abcd; echo p1.bt=AA:AA:AA:AA:AA:02; echo p1.peer=-; } > "$P/phones"
run wl-status; expect_out "settings (/mnt/persist/wlcp/settings): v=1 seq=3 wireless=on" "WL status: the settings file listed"
expect_out "status (/ramdisk/wlcp/status): v=1 writer=wlcpd hb=5 state=connected err=-" "WL status: the status file listed"
expect_out "phones (/mnt/persist/wlcp/phones): 2 phone(s), 1 with a CarPlay pairing (addresses not shown)" "WL status: the phones map counted"
! grep -q "Secret\|AA:AA" "$W/out" && ok "  ... neither the phone's name nor an address on the screen" || bad "wl-status shows a name or address"
expect_out "    Phone ..:02: CP no  BT ?" "WL status phones view: no name, no pairing, no bt-trusted (BT ?)"
expect_out "    Phone ..:01: CP no  BT ?" "  ... a pairing airplayd does not store: CP no"
grep -q "No phones known yet" "$W/out" && bad "phones view: empty line with phones" || ok "  ... no empty-view line with phones"
mkdir -p "$P/pairing"
{ echo "abcd 0011"; echo "ef01 2233"; echo "9999 4455"; } > "$P/pairing/peers"
{ echo v=1; echo n=4; echo lhmi=1; echo lseq=1; echo p0.bt=AA:AA:AA:AA:AA:01; echo p0.peer=abcd; echo p0.miss=2; echo "p0.name=Jan%E2%80%99s%20iPhone";
  echo p1.bt=AA:AA:AA:AA:AA:02; echo p1.peer=-; echo p2.bt=AA:AA:AA:AA:AA:03; echo p2.peer=ef01; echo p2.del=1; echo "p2.name=Ewa%27s";
  echo p3.bt=AA:AA:AA:AA:AA:04; echo p3.peer=ef01; echo p3.miss=5; } > "$P/phones"
{ echo v=1; echo hmi=5; echo seq=2; echo complete=1; echo default=04-aa-aa-aa-aa-aa; echo n=2; echo t0=aa:aa:aa:aa:aa:01; echo t1=AA:AA:AA:AA:AA:04; } > "$RD/bt-trusted"
run wl-status
expect_out "^    Phone ..:04: CP yes  BT yes  default  forget 3/3\$" "WL status phones view: newest first; reversed default; misses capped at 3/3"
expect_out "^    Ewa.s: CP yes  BT no  forget now (deleted in the car)\$" "  ... a deleted phone, the name decoded"
expect_out "^    Phone ..:02: CP no  BT no\$" "  ... no name, no pairing, not in the list"
expect_out "^    Jan?s iPhone: CP yes  BT yes  forget 2/3\$" "  ... non-ASCII shown as one ?"
expect_out "^    Other CarPlay pairings: 1\$" "  ... pairings no phone names"
expect_out "^    CarPlay 3, Bluetooth 2\$" "  ... the summary"
o1=$(grep -n "Phone ..:04" "$W/out" | cut -d: -f1); o2=$(grep -n "Jan?s iPhone" "$W/out" | cut -d: -f1)
[ -n "$o1" ] && [ -n "$o2" ] && [ "$o1" -lt "$o2" ] && ok "  ... newest entry first" || bad "phones view order"
! grep -q "AA:AA\|abcd\|ef01\|9999" "$W/out" && ok "  ... no address and no pairing identifier on the screen" || bad "phones view shows an address or identifier"
{ echo v=1; echo hmi=5; echo seq=3; echo complete=0; echo n=1; echo t0=AA:AA:AA:AA:AA:01; } > "$RD/bt-trusted"
run wl-status; expect_out "^    Jan?s iPhone: CP yes  BT ?  forget 2/3\$" "  ... a partial list: BT ?"
expect_out "^    CarPlay 3, Bluetooth ?\$" "  ... the summary without a list"
rm -f "$P/phones"; run wl-status; expect_out "^    No phones known yet\$" "  ... no phones file: no phones"; expect_out "^    Other CarPlay pairings: 3\$" "  ... every pairing is other"
rm -rf "$P/pairing" "$RD/bt-trusted"
rm -f "$P/settings" "$RD/status" "$P/phones"
run wl-reset; rc_is 0; expect_out "WLCP_RESET_OK" "reset button: WLCP_RESET_OK"; expect_out "result=ok started=wlcpd,airplayd,wlcp-bonjour" "  ... the guard's answer"
sleep 0.3; ! alive "$APP" && alive "$(pidof_d airplayd)" && alive "$GP" && grep -q "reset requested (from gem" "$GLOG" && ok "  ... receiver, wlcpd and Bonjour restarted by the guard (from gem); the guard stays" || bad "reset effect"
kill -9 $(pidof_d airplayd); echo fail > "$WDREC/mode-airplayd"; wait_grep "$GLOG" "LATCHED: airplayd" 20; rm -f "$WDREC/mode-airplayd"; sleep 0.2
run wl-status; expect_out "LATCHED (5 ends within 10 minutes, not started again): airplayd" "WL status: the latched daemon named"
run wl-reset; rc_is 0; sleep 0.3; alive "$(pidof_d airplayd)" && ok "reset button clears the latch: airplayd runs again" || bad "latch not cleared"
echo "[5] INFO airplayd line" >> "$LG/airplayd.log"; echo "[6] old" > "$LG/airplayd.log.old"; echo "[7] INFO bonjour line" >> "$LG/wlcp-bonjour.log"
run wl-logs-save; rc_is 0; LGF=$(ls "$U/wlcp/logs"/bt-*.txt | tail -1)
grep -q "^=== airplayd.log" "$LGF" && grep -q "^=== wlcp-bonjour.log" "$LGF" && grep -q "^=== wlcp-guard.log" "$LGF" && grep -q "^=== wlcp-guard.state" "$LGF" && grep -q "^--- wlcp-guard.pid: $GP\$" "$LGF" \
    && ok "WL save logs: airplayd, wlcp-bonjour and guard logs, the guard state and pid" || bad "saved log"
svc2 logs; [ -s "$W/med/WLCP_LOGS/logs-airplayd.log.txt" ] && [ -s "$W/med/WLCP_LOGS/logs-airplayd.log.old.txt" ] && [ -s "$W/med/WLCP_LOGS/logs-wlcp-guard.log.txt" ] \
    && [ -s "$W/med/WLCP_LOGS/ram-wlcp-guard.state.txt" ] && ! ls "$W/med/WLCP_LOGS" | grep -q 'conf' && ok "service card, mode logs: receiver and guard logs collected, no config" || bad "logs card: $(ls "$W/med/WLCP_LOGS")"
run logs-clear; rc_is 0
[ ! -e "$LG/airplayd.log" ] && [ ! -e "$LG/airplayd.log.old" ] && [ ! -e "$GLOG" ] && [ -e "$RD/wlcp-guard.pid" ] && [ -e "$RD/log-space-ok" ] && [ -e "$RD/wlcp-guard.state" ] && [ -e "$RD/airplayd.started" ] && alive "$GP" \
    && ok "logs-clear: receiver and guard logs gone; pid, state, .started files, log-space-ok and the running guard stay" || bad "logs-clear: $(ls "$RD" "$LG" | tr '\n' ' ')"
# a later start of this boot after the hooked-start limit (factory): the stop file ends the guard and all three daemons, btstack is not held up
echo 3 > "$RD/bt-count"
APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd); o=$(rwrun); case "$o" in "args=btstack 1 preload= hook= wd="*) ok "start after the limit of the boot: factory btstack at once" ;; *) bad "start after the limit: $o" ;; esac
i=0; while alive "$GP" && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
! alive "$GP" && ! alive "$APP" && ! alive "$WDP" && ok "  ... the guard stopped airplayd, wlcp-bonjour and wlcpd and ended" || bad "guard after the factory start"
# WL install over a RUNNING install: ENABLED first, the guard ends with its daemons before any file changes
new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd)
run wl-install; rc_is 0; expect_out "wlcp-guard pid $GP ended" "WL install while WL runs: the guard ends first"; sleep 0.2
! alive "$GP" && ! alive "$APP" && ! alive "$WDP" && grep -q "guard ended" "$GLOG" && is_installed && [ ! -e "$RD/airplayd.started" ] \
    && ok "  ... guard and daemons gone before the files were replaced; installed again, ENABLED back" || bad "install over running: $(tail -3 "$GLOG")"
# uninstall with a running guard
new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd)
run wl-uninstall; rc_is 0; sleep 0.2
! alive "$GP" && ! alive "$APP" && [ ! -e "$BTD" ] && cmp -s "$BTS" "$FAKEBT" && [ ! -e "$RD/airplayd.started" ] && [ ! -e "$RD/hmi-hint" ] \
    && ok "uninstall with a running guard: ENABLED first, guard and daemons gone, bt/ gone, factory btstack back" || bad "uninstall with the receiver"
# a guard that disappeared (SIGKILL): its orphan watch ends the daemons by their two pid files; the uninstall then finds nothing left
rx_unit; run wl-install; new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd)
kill -9 "$GP"; wait_grep "$RD/wlcp-guard.state" "guard=gone pid=$GP" 10; sleep 0.2
! alive "$APP" && ! alive "$WDP" && grep -q "wlcp-guard pid $GP is gone without its own stop" "$GLOG" && [ ! -e "$RD/wlcp-guard.pid" ] && [ ! -e "$RD/hmi-hint" ] \
    && ok "guard killed (SIGKILL): the orphan watch ends airplayd, wlcp-bonjour and wlcpd by their pid files" || bad "orphan watch: $(tail -5 "$GLOG")"
run wl-uninstall; rc_is 0; [ ! -e "$BTD" ] && ok "  ... the uninstall afterwards: nothing left" || bad "uninstall after orphans"
# the rescue card: guard stop file, daemons signalled by their pid files, all receiver files deleted
rx_unit; run wl-install; new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd)
svc2 rescue; i=0; while alive "$GP" && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
! alive "$GP" && ! alive "$APP" && [ ! -e "$BTD/airplayd" ] && [ ! -e "$BTD/wlcp-guard.sh" ] && [ ! -e "$BTD/wlcpd" ] && cmp -s "$BTS" "$FAKEBT" && grep -q "^RESULT=OK" "$W/med/WLCP_RESCUE_RESULT.txt" \
    && ok "rescue: guard and daemons ended, receiver files deleted, factory btstack back, RESULT=OK" || bad "rescue with the receiver: $(tail -5 "$W/med/WLCP_RESCUE_RESULT.txt")"
[ -z "$(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med")" ] && ok "identity values in no output, log or saved file (receiver run)" || bad "identity value leaked: $(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med")"
g_reap
part_end
