# SPDX-License-Identifier: GPL-3.0-or-later
# title: the per-car identity across WL install and uninstall: migrated, kept, never shown
# runs: every shell
# quick: yes
use fake_unit
# ---- the per-car identity: never on the card; WL install keeps it or migrates it from the configs of an earlier install, byte for byte;
# the uninstall never touches it
wl_unit; run wl-install; rc_is 0; expect_out "identity: none yet: wlcp-guard makes it from the unit's Bluetooth address" "fresh install: no identity (wlcp-guard makes it on the unit), said so"
[ ! -e "$P/identity" ] && [ ! -e "$P/identity.new" ] && ok "  ... no identity/ written by the install" || bad "fresh install wrote an identity: $(ls "$P")"
e=0; for f in wlcpd airplayd wlcp-bonjour; do grep -Eq "^[[:space:]]*($IDKEYS_W|$IDKEYS_A)[[:space:]]*=" "$BTD/$f.conf" && e=1; done
[ $e = 0 ] && ok "  ... the installed configs (templates) hold no identity key" || bad "identity key in an installed config"
run wl-status; expect_out "identity: not made yet (waiting for the Bluetooth address" "  ... WL status: waiting for the Bluetooth address"
echo "$TADDR" > "$P/bt-local-addr"; run wl-status; expect_out "identity: not made yet (the Bluetooth address is known" "  ... WL status: the address is known"; rm -f "$P/bt-local-addr"
# over an install whose configs still carry the identity (cards before the templates)
wl_unit; run wl-install; rc_is 0; cp "$BUILD/wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$BUILD/airplayd-old.conf" "$BTD/airplayd.conf"; cp "$BUILD/bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
run wl-install; rc_is 0; expect_out "identity: kept from the earlier install's configs" "update over full configs: the identity migrated"
cmp -s <(id_lines "$BUILD/wlcpd-old.conf" "$IDKEYS_W") "$P/identity/wlcpd.conf" && cmp -s <(id_lines "$BUILD/airplayd-old.conf" "$IDKEYS_A") "$P/identity/airplayd.conf" \
    && cmp -s <(id_lines "$BUILD/bonjour-old.conf" "$IDKEYS_B") "$P/identity/wlcp-bonjour.conf" && [ "$(wc -l < "$P/identity/wlcpd.conf" | tr -d ' ')" = 8 ] \
    && ok "  ... only the identity lines, byte for byte (spacing, quotes), all eight of wlcpd" || bad "migrated identity: $(cat "$P/identity"/*.conf | wc -l)"
[ "$(perms "$P/identity/wlcpd.conf")$(perms "$P/identity/airplayd.conf")$(perms "$P/identity/wlcp-bonjour.conf")" = "600600600" ] && [ ! -e "$P/identity.new" ] \
    && ok "  ... mode 0600, no identity.new left" || bad "identity modes: $(ls -l "$P/identity")"
is_installed && ok "  ... and the templates installed (every file of the card)" || bad "templates not installed after the migration"
[ -z "$(id_leak "$W/out" "$W/gem.log")" ] && ok "  ... no identity value on the screen or in the GEM log" || bad "migration printed a value"
# an existing identity is kept as it is, even when old full configs are installed again
id_put; cp "$BUILD/wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$BUILD/airplayd-old.conf" "$BTD/airplayd.conf"; cp "$BUILD/bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
run wl-install; rc_is 0; expect_out "identity: kept as it is" "reinstall with an identity: kept"
diff -r "$BUILD/idref" "$P/identity" >/dev/null && ok "  ... identity/ unchanged" || bad "identity changed on reinstall"
run wl-install; rc_is 0; diff -r "$BUILD/idref" "$P/identity" >/dev/null && ok "  ... and again over this card's own install" || bad "identity changed"
# the uninstall keeps it
run wl-uninstall; rc_is 0; diff -r "$BUILD/idref" "$P/identity" >/dev/null && [ ! -e "$BTD" ] && ok "uninstall keeps identity/ (and the rest of /mnt/persist/wlcp)" || bad "uninstall touched the identity"
run wl-install; rc_is 0; diff -r "$BUILD/idref" "$P/identity" >/dev/null && expect_out "identity: kept as it is" "install after an uninstall: the same identity"
# configs of an earlier install without a complete identity: nothing migrated (the guard makes a new one)
wl_unit; run wl-install; rc_is 0; grep -v '^device_id' "$BUILD/airplayd-old.conf" > "$BTD/airplayd.conf"; cp "$BUILD/wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$BUILD/bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
run wl-install; rc_is 0; expect_out "identity: none yet: the installed configs hold no complete identity (bad .*airplayd.conf:device_id" "old configs without a complete identity: not migrated, the missing key named"
[ ! -e "$P/identity" ] && [ ! -e "$P/identity.new" ] && [ -z "$(id_leak "$W/out")" ] && ok "  ... no identity/ written, no value shown" || bad "incomplete identity migrated"
# the copy cannot be written: refused before anything is replaced (the old configs are the only copy)
wl_unit; run wl-install; rc_is 0; cp "$BUILD/wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$BUILD/airplayd-old.conf" "$BTD/airplayd.conf"; cp "$BUILD/bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
s1=$(snap_unit); chmod 555 "$P"; run wl-install; chmod 755 "$P"; rc_is 1; expect_out "WLCP_FAIL=IDENTITY_NOT_WRITTEN" "identity cannot be written: refused"
[ "$s1" = "$(snap_unit)" ] && [ -e "$P/ENABLED" ] && [ ! -e "$U/wlcp/.bt-new" ] && ok "  ... nothing changed (old configs, ENABLED, no staging)" || bad "identity failure changed the unit"
part_end
