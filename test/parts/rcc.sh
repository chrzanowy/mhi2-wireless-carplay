# SPDX-License-Identifier: GPL-3.0-or-later
# title: the script on RCC: no local awk (gawk of MMX through on -f mmx, MMX-view paths), no awk at all, df with a header
# runs: every shell
# quick: no
use fake_unit
# fake `on`: only "on -f mmx /mnt/app/armle/usr/bin/gawk ARGS" (and other commands, mapped the same way); logs the arguments as
# handed over, maps the MMX-view paths back into the fake unit (the real `on` runs gawk on MMX, where they are real paths)
cat > "$W/fakebin/on" <<'FEOF'
#!/bin/sh
[ "$1" = -f ] && [ "$2" = mmx ] || { echo "fake on: unexpected call: $*" >&2; exit 99; }
shift 2
if [ "$1" = /mnt/app/armle/usr/bin/gawk ]; then shift; echo "$*" >> "$WLCP_FAKE_ON_LOG"; set -- awk "$@"
else echo "$*" >> "$WLCP_FAKE_ON_LOG.cmd"; fi
n=$#
while [ $n -gt 0 ]; do
    a=$1; shift
    case "$a" in /mnt/*|/ramdisk/*|/dev/*|/etc/*) a="$WLCP_TEST_ROOT$a" ;; esac
    set -- "$@" "$a"; n=$((n - 1))
done
exec "$@"
FEOF
chmod 755 "$W/fakebin/on"
export WLCP_FAKE_ON_LOG="$W/on.calls"
rcc_script() { awk '{ print } /^unset LD_PRELOAD$/ && !d { print "awk() { echo \"awk: cannot execute\" >&2; return 127; }"; d=1 }' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp.sh.t" && mv "$W/sd/wlcp/wlcp.sh.t" "$W/sd/wlcp/wlcp.sh"; }
runrcc() { grep -q '^awk() {' "$W/sd/wlcp/wlcp.sh" || rcc_script; WLCP_TEST_AWK_HOW=mmx WLCP_TEST_ON="$W/fakebin/on" run "$@"; }
wl_unit; rm -f "$W/on.calls"; runrcc verify; rc_is 0; expect_out "awk: mmx" "rcc: verify names the awk route"
runrcc wl-install; rc_is 0; expect_out "WL_INSTALL_OK" "rcc: WL install"; is_installed && ok "  ... installed" || bad "rcc install"
mkdir -p "$RD" "$LG"; echo "[10] INFO wlcpd starting, pid 1" > "$LG/wlcpd.log"; echo "[11] INFO listening on bridge port 57342" >> "$LG/wlcpd.log"; echo "[12] x" > "$LG/fw-watch.log"
runrcc wl-status; rc_is 0; expect_out "WLCP_STATUS_OK wl=on" "rcc: WL status"; expect_out "fw-watch.log, last line: \[12\] x" "  ... its awk lines work through on"
[ -s "$W/on.calls" ] && ! grep -q "$W/unit" "$W/on.calls" && grep -q ' /mnt/ota/wlcp/logs/' "$W/on.calls" && ok "rcc: every awk ran through on -f mmx with MMX-view paths ($(wc -l < "$W/on.calls" | tr -d ' ') calls)" || bad "rcc: on calls: $(head -3 "$W/on.calls" 2>/dev/null)"
printf 'prio_audio = 20\nduck_mode = off\n' > "$P/airplayd-tune.conf"; runrcc duck factory; rc_is 0
expect_out "RESULT=DUCK_factory effective=factory" "rcc: duck factory through on -f mmx"
[ "$(cat "$P/airplayd-tune.conf")" = "$(printf 'prio_audio = 20\nduck_mode = factory')" ] && [ ! -e "$P/airplayd-tune.conf.new" ] && grep -q ' /mnt/persist/wlcp/airplayd-tune.conf' "$W/on.calls" \
    && ok "  ... the overlay rewritten (other line kept), its awk read it in MMX view" || bad "rcc duck: $(cat "$P/airplayd-tune.conf")"
runrcc duck soft; rc_is 0; [ "$(cat "$P/airplayd-tune.conf")" = "prio_audio = 20" ] && ok "rcc: duck soft removes the line" || bad "rcc duck soft"
runrcc wl-uninstall; rc_is 0; cmp -s "$BTS" "$FAKEBT" && [ ! -e "$BTD" ] && ok "rcc: uninstall: factory file back, bt/ gone without rmdir" || bad "rcc uninstall"
cat > "$W/fakebin/on0" <<'FEOF'
#!/bin/sh
"$(dirname "$0")/on" "$@"
exit 0
FEOF
chmod 755 "$W/fakebin/on0"
wl_unit; rcc_script; base_s=$(snap_unit); WLCP_TEST_AWK_HOW=mmx WLCP_TEST_ON="$W/fakebin/on0" run wl-install; rc_is 1
expect_out "gawk probe failed (status 0)" "an on that loses the exit status: the probe fails"; expect_out "WLCP_FAIL=TOOL_MISSING_awk" "  ... refused"
[ "$(snap_unit)" = "$base_s" ] && ok "  ... the unit is unchanged" || bad "probe failure changed the unit"
grep -q 'WLCP_TEST_ROOT:-}" \] && \[ -n "${WLCP_TEST_AWK_HOW' "$W/sd/wlcp/wlcp.sh" && grep -q 'WLCP_TEST_ROOT:-}" \] && ONBIN=' "$W/sd/wlcp/wlcp.sh" \
    && ok "WLCP_TEST_AWK_HOW and WLCP_TEST_ON are honoured only under WLCP_TEST_ROOT" || bad "test knobs not gated"
wl_unit; base_s=$(snap_unit); WLCP_TEST_AWK_HOW=none run verify; rc_is 1; expect_out "WLCP_FAIL=TOOL_MISSING_awk" "no awk on any route: refused"
[ "$(snap_unit)" = "$base_s" ] && ok "  ... the unit is unchanged" || bad "no awk: the unit changed"
wl_unit; touch "$W/df/header"; run verify; expect_out "free on /mnt/persist: 100000 KB" "df with a header line: free space still read"
wl_unit; touch "$W/df/wrap"; run verify; expect_out "free on /mnt/persist: 100000 KB" "df row wrapped after a long device name: free space still read"
wl_unit; dfset persist 100; run wl-install; expect_out "LOW_SPACE_PERSIST_100_KB_FREE_NEED_512" "df without a header, 100 KB free: refused for space (the amount is known)"
part_end
