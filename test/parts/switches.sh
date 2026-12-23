# SPDX-License-Identifier: GPL-3.0-or-later
# title: the switch buttons: toggle, on, off, refusals
# runs: every shell
# quick: yes
use fake_unit
# ---- the switch buttons (every one; bt-release has none since 2026-12-17: always on)
wl_unit; run switch bt-release; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN" "switch bt-release: no longer a switch"
run switch mdnsd; rc_is 0; expect_out "RESULT=SWITCH_mdnsd_OFF" "switch mdnsd (a kill switch): OFF"; [ -e "$P/MDNSD_DISABLED" ] && ok "  ... MDNSD_DISABLED written (read by wlcp-guard)" || bad "mdnsd file"
expect_out "switch mdnsd: OFF (MDNSD_DISABLED exists)" "  ... shown"; run switch mdnsd; [ ! -e "$P/MDNSD_DISABLED" ] && ok "  ... and back on" || bad "mdnsd back"
e=0
for n in receiver:RECEIVER_DISABLED:OFF auto-fw:AUTO_FW_DISABLED:OFF fw-watch:FW_WATCH_DISABLED:OFF hmi:HMI_DISABLED:OFF bt-delete:BT_DELETE_WATCH_OFF:OFF bt-prio:BT_PRIO_OFF:OFF client-wifi:CLIENT_PAUSE_DISABLED:OFF bt-client:BT_CLIENT_ON:ON bt-page:BT_PAGE_ON:ON dnsmasq-auth:DNSMASQ_AUTH_OFF:OFF; do
    IFS=: read sn sf sv <<EOF
$n
EOF
    run switch $sn; grep -q "RESULT=SWITCH_${sn}_$sv" "$W/out" && [ -e "$P/$sf" ] || { e=1; echo "     $sn"; }
    run switch $sn; [ ! -e "$P/$sf" ] || { e=1; echo "     $sn back"; }
done
[ $e = 0 ] && ok "every other switch toggles its file both ways (receiver, auto-fw, fw-watch, hmi, bt-delete, bt-prio, client-wifi, bt-client, bt-page, dnsmasq-auth)" || bad "switches"
run switch dnsmasq-auth; expect_out "RESULT=SWITCH_dnsmasq-auth_OFF (the factory hotspot dnsmasq answers at once (dhcp-authoritative)" "switch dnsmasq-auth (kill switch DNSMASQ_AUTH_OFF, default on): OFF, said when it acts (next restart)"
mkdir -p "$RD"; printf 'v=1\nstate=ok\npid=4242\nredo=1\n' > "$RD/dnsmasq-auth"; : > "$RD/dnsmasq-auth.restarting"
run wl-status; expect_out "switch dnsmasq-auth: OFF (DNSMASQ_AUTH_OFF exists)" "  ... WL status shows it OFF"
expect_out "dnsmasq authoritative in this unit start (/ramdisk/wlcp/dnsmasq-auth): state=ok pid=4242 redo=1" "  ... and the guard's marker of this unit start"
expect_out "dnsmasq: wlcp-guard is restarting it now (dnsmasq-auth.restarting)" "  ... and a restart in progress"
rm -f "$RD/dnsmasq-auth" "$RD/dnsmasq-auth.restarting"; run switch dnsmasq-auth; expect_out "RESULT=SWITCH_dnsmasq-auth_ON" "  ... and back ON"; [ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... DNSMASQ_AUTH_OFF deleted" || bad "dnsmasq-auth back"
run switch bogus; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN (one of: receiver auto-fw fw-watch mdnsd hmi bt-delete bt-prio client-wifi bt-client bt-page dnsmasq-auth)" "unknown switch name: refused, the names listed"
# "switch NAME on|off": sets the state without toggling (idempotent; the RC rescue button: switch dnsmasq-auth off)
rm -f "$P/DNSMASQ_AUTH_OFF" "$W/gem.log"; run switch dnsmasq-auth off; rc_is 0; expect_out "RESULT=SWITCH_dnsmasq-auth_OFF (" "switch dnsmasq-auth off: OFF"
[ -e "$P/DNSMASQ_AUTH_OFF" ] && grep -q "^=== .* switch dnsmasq-auth off " "$W/gem.log" && ok "  ... DNSMASQ_AUTH_OFF written, the GEM log names the argument" || bad "switch off: $(ls "$P"; cat "$W/gem.log")"
echo set > "$P/DNSMASQ_AUTH_OFF"; run switch dnsmasq-auth off; rc_is 0; expect_out "RESULT=SWITCH_dnsmasq-auth_OFF (" "  ... again: still OFF (no toggle)"
expect_out "DNSMASQ_AUTH_OFF already exists: stays" "  ... said so"; [ "$(cat "$P/DNSMASQ_AUTH_OFF")" = hand ] && ok "  ... the file stays, an install's one is the owner's now" || bad "switch off twice toggled"
run switch dnsmasq-auth on; rc_is 0; expect_out "RESULT=SWITCH_dnsmasq-auth_ON (" "switch dnsmasq-auth on: ON"; [ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... DNSMASQ_AUTH_OFF deleted" || bad "switch on"
run switch dnsmasq-auth on; rc_is 0; expect_out "DNSMASQ_AUTH_OFF is already absent: nothing changed" "  ... again: still ON, said so"; [ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... no file" || bad "switch on twice toggled"
run switch bt-client off; rc_is 0; expect_out "RESULT=SWITCH_bt-client_OFF" "an inverted switch (bt-client: the file means ON): off deletes BT_CLIENT_ON"; [ ! -e "$P/BT_CLIENT_ON" ] && ok "  ... gone" || bad "bt-client off"
run switch bt-client on; rc_is 0; expect_out "RESULT=SWITCH_bt-client_ON" "  ... on writes it"; [ -e "$P/BT_CLIENT_ON" ] && ok "  ... there" || bad "bt-client on"
run switch dnsmasq-auth Off; rc_is 1; expect_out "WLCP_FAIL=SWITCH_ARGUMENT_UNKNOWN_Off (on, off or none: none toggles)" "switch with an unknown argument: refused (fail closed)"
[ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... nothing written" || bad "unknown argument wrote"
run switch bogus off; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN" "  ... an unknown name with off: refused"
dfset persist 100; run switch receiver; rc_is 1; expect_out "LOW_SPACE_PERSIST" "switch on a full persist: refused"; dfset persist 100000
part_end
