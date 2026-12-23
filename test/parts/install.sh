# SPDX-License-Identifier: GPL-3.0-or-later
# title: WL install from zero and over the current install; the read-only buttons; defaults of the switches
# runs: every shell
# quick: yes
use fake_unit bplist_tool
wl_unit; base0=$(snap_unit)
run verify; rc_is 0; expect_out "WLCP_VERIFY_OK wl=off" "verify on a factory unit: off"; expect_out "WL: off (factory btstack" "  ... says so"
run wl-status; rc_is 0; expect_out "WLCP_STATUS_OK wl=off" "WL status on a factory unit"
[ "$base0" = "$(snap_unit)" ] && ok "read-only buttons changed nothing" || bad "a read-only button changed the unit"
run bogus; rc_is 1; expect_out "WLCP_FAIL=UNKNOWN_ACTION_bogus" "unknown action refused"
sed -n '/^case "$ACTION" in$/,/^esac$/p' "$W/sd/wlcp/wlcp.sh" | grep -o '^    [a-z-]*)' | tr -d ' )' | tr '\n' ' ' > "$W/actions"
[ "$(cat "$W/actions")" = "verify wl-install wl-status wl-reset wl-mac-test wl-logs-save logs-clear telnet-wifi-on telnet-wifi-off wl-uninstall switch duck wldrv-trial wldrv-stock " ] \
    && ok "wlcp.sh answers exactly the actions of the buttons (bt-on, bt-confirm, bt-retry, wifi-test, wl-diag, fw-*, wifi-shape, probes are gone)" || bad "actions: $(cat "$W/actions")"
# ---- the OEM icon travels inside airplayd's /info answer (16384 bytes in all, ctrl_conn.c BODY_CAP): with the card's icon, its
# config (picture, sound and mic on) and a long identity, /info must be built and leave 2 KB (car visit 2026-12-11: an 18.8 KB icon made it fail)
build_bplist_tool
if [ -x "$BPT" ]; then
    B="$W/sd/wlcp/payload/bt"
    { cat "$B/airplayd.conf"
      echo "name = A Rather Long Car Name 1234567890"; echo "model = MHI2-WCP"; echo "manufacturer = mhi2-wireless-carplay"
      echo "device_id = 02:11:22:33:44:55"; echo "bt_id = 00:11:22:33:44:55"; echo "oem_icon_file = $B/oem-icon.png"; } > "$W/info.conf"
    rm -f "$W/info.bin"; "$BPT" info "$W/info.conf" "$W/info.bin" > "$W/out" 2>&1
    isz=$(size_of "$W/info.bin" 2>/dev/null || echo 99999)
    [ -s "$W/info.bin" ] && [ "$isz" -le 14336 ] && ok "/info with the card's OEM icon: $isz bytes (at most 14336 of 16384)" \
        || { bad "/info with the card's OEM icon: ${isz} bytes, at most 14336 wanted"; tail -3 "$W/out"; }
else bad "bplist_tool not built: /info size not checked"; fi
# ---- another project's wireless CarPlay on the unit: refused before any write, whichever trace it left
CJ="$W/unit/mnt/system/etc/eso/production"; mkdir -p "$CJ"; CJ="$CJ/connectivity.json"; FO="$U/carplay-mu1367-openwl-s2"
cj_stock() { echo '{"exec":"/eso/bin/apps/btstack"}' > "$CJ"; }
cj_theirs() { printf '{\n"exec":"/mnt/ota/btstack_wrap.sh"}' > "$CJ"; }      # no newline at the end
refused() {     # refused ACTION TEXT: the refusal, and nothing changed
    b=$(snap_unit); run "$1"; rc_is 1; expect_out "WLCP_FAIL=OTHER_WIRELESS_CARPLAY_INSTALLED" "$2: refused"
    [ "$b" = "$(snap_unit)" ] && ok "  ... nothing changed" || bad "the refused $1 changed the unit"
}
cj_theirs; refused wl-install "install over another project's wireless CarPlay (its start file)"
mkdir -p "$P" "$BTD"; echo 1 > "$P/ENABLED"; echo theirs > "$BTD/wlcp-guard.sh"
refused wl-uninstall "uninstall of another project's files"
rm -rf "$BTD" "$P/ENABLED"
mkdir "$FO"; echo removed > "$FO/STATE"; refused wl-install "its folder says removed, the start file is still named"
cj_stock; echo installed > "$FO/STATE"; refused wl-install "its folder says installed"
rm -f "$FO/STATE"; refused wl-install "its folder without a state"
if [ "$(id -u)" != 0 ]; then
    echo removed > "$FO/STATE"; chmod 000 "$CJ"; run wl-install; rc_is 1; chmod 644 "$CJ"
    expect_out "WLCP_FAIL=OTHER_WIRELESS_CARPLAY_INSTALLED" "launcher configuration not readable: refused"
fi
wl_unit; mkdir -p "${CJ%/*}" "$FO"; cj_stock; echo removed > "$FO/STATE"
run wl-install; rc_is 0; expect_out "WL_INSTALL_OK" "the other package removed by its own card (folder left, state removed): install goes ahead"
cj_theirs; run wl-uninstall; rc_is 0; expect_out "WLCP_UNINSTALL_OK" "a mix of both with our install record: our uninstall works"
wl_unit
# ---- from zero
touch "$W/t.mark"; sleep 1
run wl-install; rc_is 0; expect_out "WL_INSTALL_OK version=$VER" "WL install from zero"
expect_out "New install (no earlier WL install on this unit)" "  ... a new install"
is_installed && ok "  ... btstack = the wrapper, the factory copy, every file of the card, wlcpd.conf + uaputl line, programs executable, no staging, ENABLED" || bad "install from zero: $(ls -a "$U/wlcp" "$BTD")"
for f in BT_CLIENT_ON BT_RELEASE_ON; do grep -q "switch file $f created: ON (default of a new install)" "$W/out" && [ -e "$P/$f" ] || bad "default $f"; done
grep -q "switch file DNSMASQ_AUTH_OFF created: dnsmasq-auth OFF (default of a new install)" "$W/out" && ! grep -q "DNSMASQ_AUTH_OFF created: ON" "$W/out" && [ -e "$P/DNSMASQ_AUTH_OFF" ] \
    && grep -q '^DA_OFF=\$P/DNSMASQ_AUTH_OFF$' "$R/unit/wlcp-guard.sh" && ok "  ... a new install creates DNSMASQ_AUTH_OFF (the guard's kill-switch file): dnsmasq-auth OFF, said so, not as ON" || bad "default DNSMASQ_AUTH_OFF"
[ -z "$(ls "$P" | grep -x 'VIDEO_ON\|AUDIO_ON\|MIC_ON\|DISPLAY_ON\|METADATA_TRIAL\|MEDIA_DEFAULTS_2')" ] && ! grep -q "removed switch" "$W/out" \
    && ok "  ... defaults of a new install: BT_CLIENT_ON, BT_RELEASE_ON on (one line each); no media switch files, nothing to delete" || bad "defaults: $(ls "$P")"
# ---- integration after a new install: every switch is shown, and picture, sound and mic reach airplayd through its installed config
# alone (2026-12-16: no media switches; issue #10: a release user has no switch buttons, so it must work as installed)
run wl-status; rc_is 0; e=0
for n in receiver auto-fw fw-watch mdnsd hmi bt-delete bt-prio client-wifi bt-client dnsmasq-auth; do grep -q "^  switch $n: " "$W/out" || { e=1; echo "     $n not shown"; }; done
for sn in bt-client; do grep -q "^  switch $sn: ON (" "$W/out" || { e=1; echo "     $sn not ON"; }; done
for sn in receiver auto-fw fw-watch mdnsd hmi bt-delete bt-prio client-wifi; do grep -q "^  switch $sn: on - " "$W/out" || { e=1; echo "     $sn not on"; }; done
grep -q "^  switch dnsmasq-auth: OFF (DNSMASQ_AUTH_OFF exists)" "$W/out" || { e=1; echo "     dnsmasq-auth not OFF"; }
[ "$(grep -c "^  switch " "$W/out")" = 10 ] && [ -e "$P/BT_RELEASE_ON" ] || { e=1; echo "     not 10 switches or no BT_RELEASE_ON"; }
grep -q "^  dnsmasq authoritative in this unit start: not set by wlcp-guard (no marker" "$W/out" || { e=1; echo "     no dnsmasq-auth line"; }
[ $e = 0 ] && ok "  ... WL status after a new install: the 10 switches shown (dnsmasq-auth OFF by default); bt-client ON; the other kill switches on; BT_RELEASE_ON there (no button); the dnsmasq-auth marker line" || bad "switches after install"
grep -qx "video_backend = nvss" "$BTD/airplayd.conf" && grep -qx "audio_sink = nvaudio" "$BTD/airplayd.conf" && grep -qx "mic_source = nvaudio" "$BTD/airplayd.conf" \
    && ! grep -q "video_dmdt" "$BTD/airplayd.conf" && [ -z "$(ls "$BTD" | grep '^airplayd-.*\.conf$')" ] \
    && ok "  ... the installed airplayd config has picture, sound and mic on (no display context); no overlay files" || bad "installed airplayd config: $(grep 'video_backend\|audio_sink\|mic_source\|dmdt' "$BTD/airplayd.conf"; ls "$BTD")"
! grep -q -- "-o \$BT/airplayd-\|METADATA_TRIAL\|-m\"" "$BTD/wlcp-guard.sh" && ok "  ... the installed guard gives airplayd no overlays and wlcpd no -m" || bad "guard still reads removed switches"
run switch video; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN" "  ... switch video: no longer a switch"
[ "$(head -1 "$BTD/INSTALLED")" = "version $VER" ] && [ "$(grep -c '^file ' "$BTD/INSTALLED")" = $(( $(MMAN | sed '1d;$d' | wc -l) + 1 )) ] \
    && grep -q "^file $S1 $SZ /mnt/app/wlcp/bt/real/btstack\$" "$BTD/INSTALLED" && ok "  ... the install record: version, one line per installed file (sha1 as the unit computes it)" || bad "INSTALLED: $(cat "$BTD/INSTALLED")"
cmp -s "$BTD/FLAGS" "$W/sd/wlcp/payload/bt/FLAGS" && case "$(ls -ln "$BTD/FLAGS")" in -rw-r--r--*) true ;; *) false ;; esac && grep -q " /mnt/app/wlcp/bt/FLAGS\$" "$BTD/INSTALLED" \
    && [ "$(head -1 "$BTD/FLAGS")" = "FLAGS 1" ] && grep -qx "pkg|wl|$VER" "$BTD/FLAGS" \
    && ok "  ... the flag list installed as /mnt/app/wlcp/bt/FLAGS: the card's bytes, 0644, in the install record" || bad "installed FLAGS: $(ls -ln "$BTD/FLAGS" 2>&1)"
find "$W/unit" -type f -newer "$W/t.mark" | grep -v '/ramdisk/' | sed "s#$W/unit##" | grep -v '^/mnt/app/wlcp/\|^/mnt/persist/wlcp/\|^/mnt/app/eso/bin/apps/btstack$' | grep -q . \
    && bad "WL install wrote outside /mnt/app/wlcp, /mnt/persist/wlcp and btstack" || ok "  ... it touched only /mnt/app/wlcp, /mnt/persist/wlcp and btstack"
[ "$(ls -A "$W/unit/mnt/persist")" = "etc
wlcp" ] && ok "  ... /mnt/persist: only the factory etc and our wlcp" || bad "persist top level: $(ls "$W/unit/mnt/persist")"
run verify; rc_is 0; expect_out "WLCP_VERIFY_OK wl=on" "verify: on"; expect_out "install record: version $VER, $(grep -c '^file ' "$BTD/INSTALLED") files, 0 differ" "  ... the install record checked"
run wl-status; rc_is 0; expect_out "WL: installed, this card's version $VER" "WL status: installed"; expect_out "flag list: FLAGS 1, $(grep -c '^flag|' "$BTD/FLAGS") flags" "  ... the flag list line"; ! grep -q "switch bt-release" "$W/out" && ok "  ... bt-release not shown (no switch, always on)" || bad "bt-release shown"
expect_out "switch mdnsd: on - mdnsd for the hotspot" "  ... and the mdnsd switch"
expect_out "switch bt-delete: on - Bluetooth delete watch of wl" "  ... and the bt-delete switch (the delete watch, bt-trusted and its reads)"
echo set > "$P/BT_DELETE_WATCH_OFF"; run wl-status; rc_is 0
expect_out "switch bt-delete: OFF (BT_DELETE_WATCH_OFF exists) - Bluetooth delete watch of wl and wlcpd" "  ... bt-delete OFF shown in WL status"
expect_out "When OFF it is an emergency stop: .*wlcpd takes no new deletion and does not remove the phones and the forget all it took before .*airplayd keeps a forget.pending with all=1 .*Not stopped: the slow forget" "  ... its text: an emergency stop in wl, wlcpd and airplayd; the slow path not stopped"
rm -f "$P/BT_DELETE_WATCH_OFF"
# ---- over the current install: switches as they are, except BT_CLIENT_ON and BT_RELEASE_ON (on when absent); the files of removed
# switches deleted (one line each); pairing and logs stay
rm -f "$P/BT_RELEASE_ON" "$P/DNSMASQ_AUTH_OFF"; for f in VIDEO_ON AUDIO_ON MIC_ON DISPLAY_ON METADATA_TRIAL MEDIA_DEFAULTS_2; do echo set > "$P/$f"; done; echo set > "$P/MDNSD_DISABLED"; mkdir -p "$P/pairing" "$U/wlcp/logs"; echo keep > "$P/pairing/pi"; echo log > "$U/wlcp/logs/bt-1.txt"
echo "changed" >> "$BTD/airplayd"
run verify; expect_out "WLCP_VERIFY_OK wl=other" "a changed installed file: verify says other"; expect_out "differs from the install record: /mnt/app/wlcp/bt/airplayd" "  ... and names the file"
run wl-install; rc_is 0; expect_out "Earlier WL install found ($VER)" "WL install over the current install: updated in place"
is_installed && ok "  ... every file right again" || bad "over the current install"
[ -e "$P/MDNSD_DISABLED" ] && [ -e "$P/BT_RELEASE_ON" ] && [ -e "$P/BT_CLIENT_ON" ] && grep -q "switch file BT_RELEASE_ON created: ON (default of every install over an earlier one)" "$W/out" \
    && [ -e "$P/DNSMASQ_AUTH_OFF" ] && grep -q "switch file DNSMASQ_AUTH_OFF created: dnsmasq-auth OFF (default of every install over an earlier one)" "$W/out" \
    && ! grep -q "switch file BT_CLIENT_ON created" "$W/out" && ok "  ... switches kept (mdnsd off); BT_RELEASE_ON on again (one line), BT_CLIENT_ON was there" || bad "update defaults: $(ls "$P")"
e=0; for f in VIDEO_ON AUDIO_ON MIC_ON DISPLAY_ON METADATA_TRIAL MEDIA_DEFAULTS_2; do
    [ ! -e "$P/$f" ] && [ "$(grep -c "file $f of a removed switch deleted" "$W/out")" = 1 ] || { e=1; echo "     $f"; }
done
[ $e = 0 ] && ok "  ... the files of the removed switches (video, audio, mic, display, metadata, the media marker) deleted, one line each" || bad "removed switches: $(ls "$P")"
run wl-install; rc_is 0; ! grep -q "removed switch" "$W/out" && ok "  ... the next install: nothing left to delete, no line" || bad "removed switches again"
[ -e "$P/DNSMASQ_AUTH_OFF" ] && ! grep -q "DNSMASQ_AUTH_OFF created" "$W/out" && ok "  ... DNSMASQ_AUTH_OFF present: stays, no line" || bad "DNSMASQ_AUTH_OFF present"
rm -f "$P/DNSMASQ_AUTH_OFF"; run switch dnsmasq-auth on; run wl-install; rc_is 0; [ -e "$P/DNSMASQ_AUTH_OFF" ] && grep -q "DNSMASQ_AUTH_OFF created: dnsmasq-auth OFF" "$W/out" \
    && ok "  ... switched on by hand: the next install sets it OFF again" || bad "DNSMASQ_AUTH_OFF after on"
[ "$(cat "$P/pairing/pi")" = keep ] && [ "$(cat "$U/wlcp/logs/bt-1.txt")" = log ] && ok "  ... pairing and saved logs kept" || bad "pairing or logs lost"
part_end
