# SPDX-License-Identifier: GPL-3.0-or-later
# title: the Mac test: the mode in the guard, the button and the Mac card
# runs: every shell
# quick: no
use receiver
# ---- the Mac test mode in the guard: mac-test + the overlay -> receiver off, wlcpd with -o, receiver-ready without airplayd
g_unit; echo "start_ip = 10.173.189.20" > "$U/wlcp/bt/wlcpd-mac.conf"; mkguard; g_run; wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd)
echo "v=1 target=10.173.189.20:7100" > "$RD/mac-test"; wait_grep "$RD/wlcp-guard.state" "mode=mac" 10; wait_grep "$WDREC/env" "overlay=$U/wlcp/bt/wlcpd-mac.conf" 10; sleep 0.3
WDP2=$(pidof_d wlcpd)
! alive "$APP" && ! alive "$WDP" && alive "$WDP2" && [ -z "$(pidof_d airplayd)" ] && grep -q "^pid=$WDP2 .* conf=$RD/run/wlcpd.conf overlay=$U/wlcp/bt/wlcpd-mac.conf\$" "$WDREC/env" \
    && grep -q "^v=1 mode=mac\$" "$RD/receiver-ready" && [ ! -e "$RD/hmi-hint" ] && grep -q "Mac test mode (mac-test, until the next restart)" "$GLOG" \
    && ok "Mac test: airplayd and wlcp-bonjour stopped, wlcpd started again with -o wlcpd-mac.conf, receiver-ready (mode=mac) without airplayd" || bad "mac mode: $(tail -4 "$GLOG")"
kill -9 "$WDP2"; wait_grep "$GLOG" "wlcpd pid $WDP2 ended" 5; sleep 1.5; grep -q "^pid=$(pidof_d wlcpd) .*overlay=" "$WDREC/env" && [ -z "$(pidof_d airplayd)" ] && ok "  ... a restarted wlcpd keeps the overlay, the receiver stays off" || bad "mac restart"
g_reap
# ---- the Mac test card end to end: button refusals, the mode through the guard
standins() {   # the unit has no printf, tr, cut, rmdir: stand-ins that fail like the unit, in the card's wlcp.sh
    awk '{print} /^unset LD_PRELOAD$/ && !d {
        print "printf() { echo \"printf: cannot execute\" >&2; return 1; }"; print "tr() { echo \"tr: cannot execute\" >&2; return 1; }"
        print "cut() { echo \"cut: cannot execute\" >&2; return 1; }"; print "rmdir() { echo \"rmdir: cannot execute\" >&2; return 1; }"; d=1}' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp.sh.t" && mv "$W/sd/wlcp/wlcp.sh.t" "$W/sd/wlcp/wlcp.sh"
}
rx_unit; run wl-mac-test; rc_is 1; expect_out "MAC_TEST_NOT_ON_THIS_CARD" "Mac test button on a card without --start-target: refused"
mac_unit() { g_reap; wl_unit; id_put; rm -rf "$W/sd/wlcp"; cp -R "$BUILD/wlcp-mac" "$W/sd/wlcp"; standins; }
mac_unit; run wl-mac-test; rc_is 1; expect_out "MAC_TEST_OVERLAY_NOT_INSTALLED" "Mac test button before WL install: refused"
run wl-install; rc_is 0; cmp -s "$BTD/wlcpd-mac.conf" "$W/sd/wlcp/payload/bt/wlcpd-mac.conf" && [ ! -e "$BTD/wlcp-fw.sh" ] && ok "Mac card: the overlay installed, no firewall script (--no-auto-fw)" || bad "mac install"
run wl-mac-test; rc_is 1; expect_out "MAC_TEST_GUARD_NOT_RUNNING" "Mac test button without a running guard: refused"
new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd)
run wl-mac-test; rc_is 0; expect_out "WLCP_MAC_TEST_OK target=10.173.189.20:7100" "Mac test button: OK, the target named"; sleep 0.3
! alive "$APP" && grep -q "overlay=$BTD/wlcpd-mac.conf" "$WDREC/env" && grep -q "^v=1 mode=mac" "$RD/receiver-ready" && ok "  ... the guard switched: airplayd off, wlcpd with the overlay, receiver-ready" || bad "mac via button: $(tail -3 "$GLOG")"
run wl-status; expect_out "Mac test mode ON" "WL status shows the Mac test mode"; expect_out "automatic firewall: not on this card" "  ... and no automatic firewall"
run wl-uninstall; rc_is 0; [ ! -e "$RD/mac-test" ] && [ ! -e "$RD/receiver-ready" ] && ok "uninstall: mac-test and receiver-ready gone" || bad "mac leftovers"
g_reap
part_end
