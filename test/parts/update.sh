# SPDX-License-Identifier: GPL-3.0-or-later
# title: WL install over a staged install from before visit 4, refusals, a failed staging, a power cut at every step
# runs: every shell
# quick: yes
use fake_unit
# ---- over a staged install from before visit 4
wl_unit; old_install
run wl-status; rc_is 0; expect_out "WL: an earlier, other or half-finished WL install" "WL status on a staged install from before visit 4"
expect_out "markers of a staged install before visit 4 (WL install deletes them): .*stage-ok.bridge" "  ... names its markers"; expect_out "install record: none" "  ... no install record"
run wl-install; rc_is 0; expect_out "Earlier WL install found (no install record" "WL install over a staged install from before visit 4: no refusal, no remove first"
expect_out "10 marker file(s) of the staged installs before visit 4 deleted" "  ... its markers deleted (one line)"
is_installed && no_old && ok "  ... installed; stage-ok, bt-ok, bt-trial, BT_ACCEPT_NO_DAEMON, BT_BOOT and the old libraries gone" || bad "over the old install: $(ls "$P" "$BTD")"
[ -e "$P/RECEIVER_DISABLED" ] && [ ! -e "$P/METADATA_TRIAL" ] && [ -e "$P/BT_CLIENT_ON" ] && [ -e "$P/BT_RELEASE_ON" ] && [ "$(cat "$P/pairing/pi")" = keep-pi ] && [ "$(cat "$P/pairing/ltsk")" = keep-ltsk ] && [ "$(cat "$U/wlcp/logs/bt-1.txt")" = "saved log" ] \
    && ok "  ... switches, pairing and the saved log kept; an update: BT_CLIENT_ON and BT_RELEASE_ON on; METADATA_TRIAL of the removed switch deleted" || bad "old install state: $(ls "$P")"
# an earlier install whose live btstack is already the factory file (bt/ still there): also an update
wl_unit; old_install; cp "$FAKEBT" "$BTS"; run wl-install; rc_is 0; expect_out "Earlier WL install found" "factory btstack live but bt/ there: an update"; is_installed && no_old && ok "  ... installed" || bad "factory + old bt/"
# the rescue card's BT_DISABLED: deleted by the install (one line), the other installer's path file never touched
wl_unit; mkdir -p "$P"; touch "$P/BT_DISABLED" "$W/unit/mnt/persist/other-off"; echo /mnt/persist/other-off > "$P/ext-disabled.path"
run wl-install; rc_is 0; expect_out "WL STAYS OFF: switched off by another installer" "install while another installer keeps WL off: said so"; expect_out "BT_DISABLED (the rescue card's switch) deleted: this install switches WL on again" "BT_DISABLED: deleted by the install, said so"
[ ! -e "$P/BT_DISABLED" ] && [ "$(cat "$P/ext-disabled.path")" = /mnt/persist/other-off ] && ok "  ... and ext-disabled.path stays" || bad "BT_DISABLED / ext-disabled.path"
run wl-status; expect_out "WL STAYS OFF: switched off by another installer (/mnt/persist/other-off exists)" "WL status: switched off by another installer"
rm -f "$W/unit/mnt/persist/other-off"; run wl-status; expect_out "another installer can switch WL off with /mnt/persist/other-off (not there now)" "  ... and when its switch is not set"
( : > "$P/ext-disabled.path" ); run wl-status; expect_out "ext-disabled.path holds no valid path" "  ... and an empty path file"; rm -f "$P/ext-disabled.path"
# the switch file of airplayd's removed wired probe: deleted by the install, without a line
wl_unit; mkdir -p "$P"; touch "$P/WIRED_PROBE_OFF"
run wl-install; rc_is 0
[ ! -e "$P/WIRED_PROBE_OFF" ] && ! grep -q WIRED_PROBE "$W/out" && ok "leftover WIRED_PROBE_OFF: deleted by the install, not logged" || bad "WIRED_PROBE_OFF left or logged"
# ---- refusals before anything is written
wl_unit; flip "$BTS"; s1=$(snap_unit)
run wl-install; rc_is 1; expect_out "WLCP_FAIL=NO_VERIFIED_FACTORY_BTSTACK" "btstack is not the factory file, no copy: refused"
[ "$s1" = "$(snap_unit)" ] && [ ! -e "$U/wlcp" ] && ok "  ... nothing written, no folder made" || bad "refusal wrote"
wl_unit; run wl-install; rc_is 0; flip "$BTD/real/btstack" 7; s1=$(snap_unit)
run wl-install; rc_is 1; expect_out "WLCP_FAIL=NO_VERIFIED_FACTORY_BTSTACK" "installed, but the factory copy does not verify: refused"
[ "$s1" = "$(snap_unit)" ] && [ -e "$P/ENABLED" ] && ok "  ... nothing changed, the running install stays on" || bad "refusal changed the install"
run verify; expect_out "WLCP_VERIFY_OK wl=unknown" "verify: unknown"
wl_unit; run wl-install; rc_is 0; cp "$W/sd/wlcp/payload/bt/airplayd" "$W/ap.keep"; echo x >> "$W/sd/wlcp/payload/bt/airplayd"; s1=$(snap_unit)
run wl-install; rc_is 1; expect_out "HASH_MISMATCH_AIRPLAYD" "a corrupt file on the card: refused"; [ "$s1" = "$(snap_unit)" ] && ok "  ... nothing changed" || bad "corrupt card changed the unit"
cp "$W/ap.keep" "$W/sd/wlcp/payload/bt/airplayd"
dfset persist 300; run wl-install; rc_is 1; expect_out "WLCP_FAIL=LOW_SPACE_PERSIST_300_KB_FREE_NEED_512" "persist below 512 KB free: refused"
dfset persist 100000; dfset app 1000; run wl-install; rc_is 1; expect_out "WLCP_FAIL=LOW_SPACE_APP_1000_KB_FREE_NEED_4096" "/mnt/app below 4096 KB free: refused"
dfset app garbage; run wl-install; rc_is 1; expect_out "WLCP_FAIL=FREE_SPACE_UNKNOWN_APP" "df unreadable: refused (fail closed)"
dfset app 100000; [ "$s1" = "$(snap_unit)" ] && ok "  ... refusals for space wrote nothing" || bad "a space refusal wrote"
# a failure while staging: the staging goes, the running install is untouched (ENABLED stays)
inject 'cp() { case "$*" in *payload/bt/airplayd\ *) return 1 ;; esac; command cp "$@"; }' wlcp-cpfail.sh; runx wlcp-cpfail.sh wl-install
rc_is 1; expect_out "WLCP_FAIL=COPY_AIRPLAYD" "a copy fails while staging: failed"
[ "$s1" = "$(snap_unit)" ] && [ ! -e "$U/wlcp/.bt-new" ] && [ ! -e "$BTS.wlcp-new" ] && [ -e "$P/ENABLED" ] && ok "  ... staging removed, the running install and ENABLED untouched" || bad "staging failure: $(ls -a "$U/wlcp")"
# ---- a power cut after each step of the switch-over (the script ends right after that mv): WL is off, WL install finishes
for cut in '*btstack.wlcp-restore*' '*.bt-old' '*.bt-new\ *' '*btstack.wlcp-new\ *'; do
    wl_unit; old_install; cutrun "$cut" wl-install; rc_is 99
    st=ok; [ -e "$P/ENABLED" ] && st="ENABLED still there"
    cmp -s "$BTS" "$FAKEBT" || grep -q 'exec "\$REAL" "\$@"\|exec /mnt/app/wlcp/bt/real/btstack' "$BTS" || st="btstack is neither factory nor a wrapper"
    { [ -x "$BTD/real/btstack" ] || cmp -s "$BTS" "$FAKEBT"; } || st="no factory btstack reachable"
    [ "$st" = ok ] && ok "cut after mv $cut: no ENABLED (every start is the factory one), a factory btstack reachable" || bad "cut $cut: $st"
    run wl-install; rc_is 0; is_installed && no_old && [ -e "$P/RECEIVER_DISABLED" ] && [ "$(cat "$P/pairing/pi")" = keep-pi ] && ok "  ... WL install again: installed, old markers gone, switches and pairing kept" || bad "after cut $cut: $(ls -a "$U/wlcp" "$BTD")"
done
wl_unit; run wl-install; cutrun '*btstack.wlcp-new\ *' wl-install; rc_is 99; run wl-uninstall; rc_is 0; cmp -s "$BTS" "$FAKEBT" && [ ! -e "$BTD" ] && ok "a cut install: the uninstall finishes it too" || bad "uninstall after a cut"
part_end
