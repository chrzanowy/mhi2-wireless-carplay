# SPDX-License-Identifier: GPL-3.0-or-later
# title: WL uninstall: factory btstack back, what stays, refusals
# runs: every shell
# quick: yes
use fake_unit
# ---- uninstall
wl_unit; old_install; run wl-install; rc_is 0; echo set > "$P/MDNSD_DISABLED"
run wl-uninstall; rc_is 0; expect_out "WLCP_UNINSTALL_OK (factory btstack verified" "uninstall"
cmp -s "$BTS" "$FAKEBT" && [ -x "$BTS" ] && [ ! -e "$BTD" ] && [ ! -e "$P/ENABLED" ] && [ -e "$P/MDNSD_DISABLED" ] && [ -e "$P/RECEIVER_DISABLED" ] && [ "$(cat "$P/pairing/pi")" = keep-pi ] && [ "$(cat "$U/wlcp/logs/bt-1.txt")" = "saved log" ] \
    && ok "  ... factory btstack back, bt/ gone, ENABLED gone; switches, pairing and the saved log stay" || bad "uninstall: $(ls -a "$U/wlcp" "$P")"
[ ! -e "$U/wlcp/bt/FLAGS" ] && ! find "$W/unit" -name FLAGS | grep -q . && ok "  ... the flag list is gone with bt/" || bad "FLAGS left after uninstall"
run verify; expect_out "WLCP_VERIFY_OK wl=off" "  ... verify: off"
run wl-uninstall; rc_is 0; expect_out "WLCP_UNINSTALL_OK (nothing of WL was installed" "uninstall again: nothing to do, OK"
rm -f "$P/BT_CLIENT_ON"; run wl-install; rc_is 0; expect_out "New install" "install after an uninstall: a new install"; [ -e "$P/BT_CLIENT_ON" ] && ok "  ... BT_CLIENT_ON on again (documented)" || bad "bt-client after reinstall"
wl_unit; old_install; run wl-uninstall; rc_is 0; cmp -s "$BTS" "$FAKEBT" && [ ! -e "$BTD" ] && no_old && ok "uninstall of a staged install from before visit 4: factory btstack back, its markers gone" || bad "uninstall old: $(ls "$P")"
wl_unit; run wl-install; flip "$BTD/real/btstack" 9; cp "$BTS" "$W/wr.keep"
run wl-uninstall; rc_is 1; expect_out "NO_VERIFIED_FACTORY_BTSTACK" "uninstall with a corrupt factory copy: refused"
[ ! -e "$P/ENABLED" ] && cmp -s "$BTS" "$W/wr.keep" && ok "  ... but ENABLED is deleted first (the wrapper does nothing), nothing overwritten" || bad "uninstall refusal"
part_end
