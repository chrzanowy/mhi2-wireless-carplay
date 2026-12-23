# SPDX-License-Identifier: GPL-3.0-or-later
# The installed btstack wrapper run against the fake unit, with a fake factory btstack and a fake guard.
use fake_unit
# the fake factory btstack: what it saw, and whether wlcpd was already listening when it started; BT_FAKE_WAIT: it lives until the
# crash guard's marker is gone (it survived the window), else it ends at once
WFAKE="$W/fake-btstack"
{ echo '#!/bin/sh'; echo "wd=none; [ -s \"$RD/wlcpd.pid\" ] && grep -q 'listening on bridge port' \"$LG/wlcpd.log\" 2>/dev/null && wd=listening"
  echo "echo \"args=\$* preload=\${LD_PRELOAD:-} hook=\${WLCP_BTHOOK:-} wd=\$wd\" > \"$W/bt-real.out\""
  echo "if [ -n \"\${BT_FAKE_WAIT:-}\" ]; then i=0; while [ -e $RD/bt-pending ] && [ \$i -lt 600 ]; do sleep 0.1; i=\$((i + 1)); done; fi"; echo 'exit ${BT_FAKE_RC:-0}'; } > "$WFAKE"; chmod 755 "$WFAKE"
# a fake guard: records its environment, writes its pid file, starts the installed (fake) wlcpd like the real guard (its .started
# record), ends at its stop file, ENABLED gone or after 60 s
FGUARD="$W/fake-guard.sh"
cat > "$FGUARD" <<FEOF
#!/bin/sh
echo "guard pid=\$\$ preload=[\${LD_PRELOAD:-}] preload_set=[\${LD_PRELOAD+set}] hook=[\${WLCP_BTHOOK:-}]" >> "$W/guard.env"
echo \$\$ >> "$W/fg.pids"
echo \$\$ > "$RD/wlcp-guard.pid"
"$BTD/wlcpd" -c "$BTD/wlcpd.conf" < /dev/null > /dev/null 2>&1 &
echo \$! > "$RD/wlcpd.started"
i=0; while [ ! -e "$RD/wlcp-guard.stop" ] && [ -e "$P/ENABLED" ] && [ \$i -lt 600 ]; do sleep 0.1; i=\$((i + 1)); done
kill \`cat "$RD/wlcpd.started"\` 2>/dev/null; rm -f "$RD/wlcp-guard.pid"; echo "guard ended" >> "$W/guard.env"
FEOF
mkbtw() {   # the installed wrapper, run against the fake unit: fake factory btstack, fake guard, 90 s shortened (only in this copy)
    # BT_NO_TOOLS="sleep kill": the helper tool_ok answers "not found" for those names
    sed -e "s#^BT=.*#BT=$BTD#" -e "s#^REAL=.*#REAL=${BT_REAL:-$WFAKE}#" -e "s#^P=.*#P=$P#" -e "s#^R=.*#R=$RD#" -e "s#^AID_OFF=.*#AID_OFF=$W/unit/mnt/persist/pmcp/DISABLED#" \
        -e "s#^LOGD=.*#LOGD=$LG#" -e "s#^DFB=.*#DFB=$W/fakebin/df#" \
        -e "s#sleep 90#sleep \${BTG:-90}#" -e "s#^GD=.*#GD=${BT_GUARD:-$FGUARD}#" -e "s#^GD_SH=.*#GD_SH=$SH#" \
        -e 's#^tool_ok() .*#tool_ok() { case " $BT_NO_TOOLS " in *" $1 "*) return 1 ;; esac; type "$1" >/dev/null 2>\&1; }#' "$BTS" > "$W/bt-wrapper.sh"
}
bt_run() {  # one unit start of btstack through the wrapper (the launcher's preload WPRE): prints what the fake factory btstack saw
    mkbtw; rm -f "$W/bt-real.out"
    if [ -n "${WPRE:-}" ]; then ( cd "$W" && env -u WLCP_BTHOOK LD_PRELOAD="$WPRE" BT_NO_TOOLS="${BT_NO_TOOLS:-}" $SH "$W/bt-wrapper.sh" btstack 1 > /dev/null 2>&1; echo $? > "$W/bt-rc" )
    else ( cd "$W" && env -u WLCP_BTHOOK -u LD_PRELOAD BT_NO_TOOLS="${BT_NO_TOOLS:-}" $SH "$W/bt-wrapper.sh" btstack 1 > /dev/null 2>&1; echo $? > "$W/bt-rc" ); fi
    sed "s#$W/unit##g" "$W/bt-real.out" 2>/dev/null
}
snap_all() { snapshot "$W/unit"; }
FACT="args=btstack 1 preload= hook= wd=none"
LIBU=/mnt/app/wlcp/bt/libwlcp_bthook_bridge.so
