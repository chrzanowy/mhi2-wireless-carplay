# SPDX-License-Identifier: GPL-3.0-or-later
# title: rescue and logs modes of the service card script
# runs: every shell
# quick: yes
use wrapper
SVC="$W/wlcp-service.sh"; python3 -I "$R/test/service_script.py" "$SVC" "$S1" "$SZ"
SR="$W/svc"
svc() {   # MODE ; the unit is $W/unit, the card is $W/med
    rm -rf "$SR"; mkdir -p "$SR/net/rcc/dev/shmem" "$W/med"; ln -s "$W/unit" "$SR/net/mmx"
    WLCP_SERVICE_TEST_ROOT="$SR" WLCP_SERVICE_TEST_SLEEP=0 WLCP_SERVICE_TEST_DF="$WLCP_TEST_DF" WLCP_SERVICE_TEST_SHA1="${SVC_SHA1:-$WLCP_TEST_SHA1}" $SH "$SVC" $1 HW "$W/med" > "$W/svc.out" 2>&1
    if [ "$1" = rescue ]; then WLCP_SERVICE_TEST_ROOT="$SR" WLCP_SERVICE_TEST_SHA1="$WLCP_TEST_SHA1" $SH "$SVC" save-log "$W/med" >> "$W/svc.out" 2>&1; fi
}
lastres() { grep '^RESULT=' "$W/med/$1" | tail -1; }
# WL installed, a guard and wlcpd of this boot -> the factory btstack back, the daemons ended, their files deleted, BT_DISABLED
wl_unit; run wl-install; rc_is 0; new_start; o=$(BT_FAKE_WAIT=1 bt_run); GP=$(cat "$RD/wlcp-guard.pid"); WDP=$(pidof_d wlcpd)
echo "$WDP" > "$RD/wlcpd.started"; touch "$P/BT_ACCEPT_NO_DAEMON"; cp "$BTD/real/btstack" "$W/real.keep"; rm -rf "$W/med"; svc rescue; sleep 0.3
cmp -s "$BTS" "$FAKEBT" && [ -x "$BTS" ] && ok "rescue: the factory btstack is back, bit-identical, executable" || bad "rescue did not restore: $(cat "$W/svc.out")"
[ ! -e "$P/ENABLED" ] && [ -e "$P/BT_DISABLED" ] && [ ! -e "$P/BT_ACCEPT_NO_DAEMON" ] && ok "rescue: ENABLED deleted, BT_DISABLED written, the old 2b test knob deleted" || bad "rescue markers"
! alive "$WDP" && [ ! -e "$BTD/wlcpd" ] && [ ! -e "$BTD/airplayd" ] && [ ! -e "$BTD/wlcp-guard.sh" ] && grep -q "wlcpd pid $WDP (from its pid file): SIGTERM sent" "$W/med/WLCP_RESCUE_RESULT.txt" \
    && ok "rescue: wlcpd of this boot ended (both pid files), daemon and receiver files deleted" || bad "rescue daemons: $(tail -5 "$W/med/WLCP_RESCUE_RESULT.txt")"
cmp -s "$BTD/real/btstack" "$W/real.keep" && [ ! -e "$BTS.wlcp-rescue" ] && ok "rescue: the kept copy is still there, no temp file left" || bad "kept copy / temp file"
lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK (wrapper switched off; the factory btstack was put back' && ok "rescue: result file on the card, RESULT=OK" || bad "rescue result: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
[ "$(ls "$W/med")" = "WLCP_RESCUE_RESULT.txt" ] && ok "the only file written to the card is WLCP_RESCUE_RESULT.txt" || bad "card: $(ls "$W/med")"
rm -f "$W/med/WLCP_RESCUE_RESULT.txt"; svc rescue; lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK (wrapper switched off.*btstack is the factory file, verified' && ok "rescue twice: idempotent" || bad "second rescue: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
reap
run wl-install; rc_is 0; expect_out "BT_DISABLED (the rescue card's switch) deleted" "WL install after the rescue: BT_DISABLED deleted"; is_installed && ok "  ... installed again over what the rescue left" || bad "install after rescue"
# a factory unit -> untouched; the dry run proves the hash tool
fresh_unit; snapB=$(snapshot "$W/unit"); rm -rf "$W/med"; svc rescue
[ "$snapB" = "$(snapshot "$W/unit")" ] && [ ! -e "$W/unit/mnt/persist/wlcp" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK_NOTHING_OF_WLCP_ON_THIS_UNIT' && grep -q "EQUALS the factory pin" "$W/med/WLCP_RESCUE_RESULT.txt" \
    && ok "rescue on a factory unit: untouched (no folder made), the live btstack hashed (read only), result says so" || bad "factory unit: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
fresh_unit; snapB=$(snapshot "$W/unit"); rm -rf "$W/med"; SVC_SHA1=false svc rescue
[ "$snapB" = "$(snapshot "$W/unit")" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_HASH_TOOL_NOT_USABLE_IN_THIS_MODE' && ok "F10: no working sha1 tool on a clean unit: UNSURE, nothing changed" || bad "no sha1 tool: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
fresh_unit; flip "$BTS"; snapB=$(snapshot "$W/unit"); rm -rf "$W/med"; svc rescue
[ "$snapB" = "$(snapshot "$W/unit")" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_BTSTACK_IS_NOT_THE_FACTORY_FILE' && ok "F10: clean unit whose btstack differs from the pin: UNSURE, nothing changed" || bad "differing btstack: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
# a corrupt kept copy, no kept copy, low space: nothing overwritten, the wrapper still switched off
wl_unit; run wl-install; flip "$BTD/real/btstack" 7; cp "$BTS" "$W/wrap.keep"; rm -rf "$W/med"; svc rescue
cmp -s "$BTS" "$W/wrap.keep" && [ ! -e "$P/ENABLED" ] && [ -e "$P/BT_DISABLED" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_KEPT_COPY_NOT_FACTORY' && ok "rescue with a corrupt kept copy: nothing overwritten, switched off, UNSURE" || bad "corrupt copy: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
rm -f "$BTD/real/btstack"; rm -rf "$W/med"; svc rescue; cmp -s "$BTS" "$W/wrap.keep" && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_NO_KEPT_COPY' && ok "rescue without a kept copy: nothing overwritten, UNSURE" || bad "no copy: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
wl_unit; run wl-install; dfset app 500; rm -rf "$W/med"; svc rescue; dfset app 100000
[ "$(h "$BTS")" = "$(mval BT_WRAPPER)" ] && [ ! -e "$P/ENABLED" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_low-space' && ok "rescue with /mnt/app below 2048 KB free: not copied, switched off, UNSURE" || bad "low space rescue: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
fresh_unit; mkdir -p "$P" "$U/wlcp"; touch "$P/ENABLED"; chmod 555 "$P"; rm -rf "$W/med"; svc rescue; chmod 755 "$P"
[ -e "$P/ENABLED" ] && [ ! -e "$P/BT_DISABLED" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_SWITCH_OFF_FAILED' && ok "rescue when the switch files cannot be written: UNSURE_SWITCH_OFF_FAILED, nothing else changed" || bad "switch-failed: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
# a power cut right after the wrapper rename (no ENABLED yet): the rescue card puts the factory btstack back
wl_unit; cutrun '*btstack.wlcp-new\ *' wl-install; rc_is 99; rm -rf "$W/med"; svc rescue
cmp -s "$BTS" "$FAKEBT" && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK' && ok "a cut install: the rescue card puts the factory btstack back, OK" || bad "cut rescue: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
# logs mode: the saved logs, the persist logs, the volatile logs, the marker list with the install record; read-only on the unit
wl_unit; run wl-install; mkdir -p "$RD" "$LG"; echo "[1] hook" > "$LG/bthook.log"; echo wl > "$LG/bt-wrapper.log"; echo w1 > "$LG/bt-wrapper.log.1"; echo g > "$LG/wlcp-guard.log"; echo o > "$LG/airplayd.log.old"
echo "old card" > "$RD/wlcpd.log"; run wl-logs-save; rc_is 0
echo glog > "$P/gem.log"
snapC=$(snapshot "$W/unit"); rm -rf "$W/med"; mkdir -p "$W/med"; echo precious > "$W/med/keep.txt"; svc logs
O="$W/med/WLCP_LOGS"
[ "$snapC" = "$(snapshot "$W/unit")" ] && ok "logs mode: read-only on the unit" || bad "logs mode changed the unit"
cmp -s "$U/wlcp/logs/bt-1.txt" "$O/app-bt-1.txt" && cmp -s "$P/gem.log" "$O/persist-gem.log.txt" && cmp -s "$LG/bthook.log" "$O/logs-bthook.log.txt" && cmp -s "$LG/airplayd.log.old" "$O/logs-airplayd.log.old.txt" \
    && cmp -s "$LG/bt-wrapper.log.1" "$O/logs-bt-wrapper.log.1.txt" && cmp -s "$LG/wlcp-guard.log" "$O/logs-wlcp-guard.log.txt" \
    && ok "logs mode: saved WL log, GEM log and every log of /mnt/ota/wlcp/logs (logs-<name>.txt, rotated copies too) copied, identical" || bad "copies: $(ls "$O")"
cmp -s "$RD/wlcpd.log" "$O/ram-wlcpd.log.txt" && ok "  ... a log an older card left in /ramdisk/wlcp: ram-<name>.txt" || bad "ramdisk leftover: $(ls "$O")"
grep -q "bthook.log" "$O/wlcp-markers.txt" && ok "  ... the marker list lists /mnt/ota/wlcp/logs" || bad "marker list without the logs folder"
grep -q "^version $VER" "$O/wlcp-markers.txt" && grep -q "ENABLED" "$O/wlcp-markers.txt" && ! ls "$O" | grep -q conf && ok "marker list with the install record (names only), no config copied" || bad "marker list"
grep -q '^RESULT=OK copied=[1-9]' "$O/WLCP_LOGS_RESULT.txt" && tail -1 "$O/WLCP_LOGS_RESULT.txt" | grep -q '=== WLCP LOGS end' && ok "result line before the end line" || bad "result: $(tail -3 "$O/WLCP_LOGS_RESULT.txt")"
svc logs; [ -f "$O/app-bt-1-2.txt" ] && [ "$(cat "$W/med/keep.txt")" = precious ] && ok "second run: existing files on the card are never overwritten (-2 names)" || bad "overwrite protection: $(ls "$O")"
fresh_unit; rm -rf "$W/med"; svc logs; grep -q '^RESULT=NO_LOGS' "$W/med/WLCP_LOGS/WLCP_LOGS_RESULT.txt" && ok "logs mode on a unit without logs: RESULT=NO_LOGS" || bad "no logs: $(tail -3 "$W/med/WLCP_LOGS/WLCP_LOGS_RESULT.txt")"
[ -z "$(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med" "$W/svc.out")" ] && ok "identity values in no output, log or saved file" || bad "identity value leaked: $(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med" "$W/svc.out")"
reap
part_end
