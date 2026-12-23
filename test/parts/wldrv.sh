# SPDX-License-Identifier: GPL-3.0-or-later
# title: the Wi-Fi driver trial: its GEM buttons and unit/wlcp-wldrv.sh
# runs: every shell
# quick: yes
use fake_unit
# ---- Wi-Fi driver trial (visit 5): the GEM buttons and unit/wlcp-wldrv.sh
wl_unit; run wl-install; rc_is 0
[ -s "$BTD/wlcp-wldrv.sh" ] && ok "wl-install puts bt/wlcp-wldrv.sh in place" || bad "wlcp-wldrv.sh not installed"
PV="$W/sd/wlcp-private/wldrv"; rm -rf "$W/sd/wlcp-private"
run wldrv-trial; rc_is 1; expect_out "NO_DRIVER_FILE_ON_THIS_CARD" "driver trial without the private file on the card: refused"; [ ! -e "$P/WLDRV_TRIAL" ] && ok "  ... no switch" || bad "switch without file"
mkdir -p "$PV"; head -c 5000 /dev/urandom > "$PV/devnp-mrvl_wlan-sdiorm.rx3.so"; (cd "$PV" && shasum devnp-mrvl_wlan-sdiorm.rx3.so > devnp-mrvl_wlan-sdiorm.rx3.so.sha1)
cp "$PV/devnp-mrvl_wlan-sdiorm.rx3.so.sha1" "$W/sha1.keep"; echo "0000000000000000000000000000000000000000  x" > "$PV/devnp-mrvl_wlan-sdiorm.rx3.so.sha1"
run wldrv-trial; rc_is 1; expect_out "DRIVER_ON_CARD_SHA1_MISMATCH" "driver on the card that does not match its .sha1: refused"; [ ! -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so" ] && ok "  ... nothing written" || bad "written on mismatch"
cp "$W/sha1.keep" "$PV/devnp-mrvl_wlan-sdiorm.rx3.so.sha1"
run wldrv-trial; rc_is 0; expect_out "RESULT=WLDRV_TRIAL_ARMED" "driver trial: armed"
cmp -s "$PV/devnp-mrvl_wlan-sdiorm.rx3.so" "$W/unit/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so" && [ -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so.new" ] \
    && ok "  ... the driver copied to /mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so, the one-shot switch WLDRV_TRIAL written" || bad "trial files"
run wl-status; expect_out "Wi-Fi driver trial: armed" "WL status shows the armed trial"
run wldrv-stock; rc_is 0; expect_out "RESULT=WLDRV_STOCK" "driver stock"; [ ! -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv" ] && ok "  ... switch and driver folder deleted" || bad "stock left files"
run wldrv-trial; rc_is 0; run wl-uninstall; rc_is 0; [ ! -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv" ] && ok "wl-uninstall also deletes the driver trial (switch and file)" || bad "uninstall left the trial"
rm -rf "$W/sd/wlcp-private"
# unit/wlcp-wldrv.sh itself, against a fake reset_bt.sh that records the DEVNP it would mount
DW="$W/wldrv-t"; rm -rf "$DW"; mkdir -p "$DW/p" "$DW/r" "$DW/logs" "$DW/drv"; : > "$DW/r/log-space-ok"; echo drv > "$DW/drv/devnp-mrvl_wlan-rx3.so"
{ echo '#!/bin/sh'; echo 'info "Resetting BT/Wifi chip." 2>/dev/null'; echo 'DEVNP=/lib/dll/devnp-mrvl_wlan-sdiorm.so'; echo 'if [ 1 = 0 ]; then'; echo '    DEVNP=/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so'; echo 'fi'; echo "echo \"mount \$DEVNP\" >> $DW/mounts"; } > "$DW/reset_bt.sh"
wldrv() { env WLCP_WLDRV_PERSIST="$DW/p" WLCP_WLDRV_RAM="$DW/r" WLCP_WLDRV_STOCK="${1:-$DW/reset_bt.sh}" WLCP_WLDRV_FILE="$DW/drv/devnp-mrvl_wlan-rx3.so" WLCP_WLDRV_LOGD="$DW/logs" $SH "$R/unit/wlcp-wldrv.sh"; }
rm -f "$DW/mounts"; wldrv; [ ! -e "$DW/mounts" ] && [ ! -e "$DW/r/wldrv-state" ] && ok "wlcp-wldrv.sh without the switch: nothing at all" || bad "wldrv ran without switch"
echo set > "$DW/p/WLDRV_TRIAL"; wldrv
[ "$(cat "$DW/mounts" 2>/dev/null)" = "mount $DW/drv/devnp-mrvl_wlan-rx3.so" ] && [ ! -e "$DW/p/WLDRV_TRIAL" ] && grep -q "^reloaded with $DW/drv/devnp-mrvl_wlan-rx3.so before btstack" "$DW/r/wldrv-state" \
    && ok "wlcp-wldrv.sh: switch deleted first, the stock script run with only DEVNP changed (the QC line untouched), outcome in wldrv-state" || bad "wldrv run: $(cat "$DW/mounts" 2>/dev/null) / $(cat "$DW/r/wldrv-state" 2>/dev/null)"
grep -q "    DEVNP=/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$DW/r/wldrv/reload.sh" && grep -q "wldrv: trial start" "$DW/logs/wldrv.log" && ok "  ... QC line kept, wldrv.log written" || bad "reload.sh / log"
rm -f "$DW/mounts"; wldrv; [ ! -e "$DW/mounts" ] && ok "  ... once only: the next run (next restart) does nothing" || bad "ran twice"
sed 's#^DEVNP=/lib/dll/.*#DEVNP=/other#' "$DW/reset_bt.sh" > "$DW/reset_other.sh"; echo set > "$DW/p/WLDRV_TRIAL"; rm -f "$DW/mounts"; wldrv "$DW/reset_other.sh"
[ ! -e "$DW/mounts" ] && [ ! -e "$DW/p/WLDRV_TRIAL" ] && grep -q "^skipped: the line DEVNP=/lib/dll/devnp-mrvl_wlan-sdiorm.so is in .* 0 times" "$DW/r/wldrv-state" && ok "  ... a stock script without the exact DEVNP line: nothing run, switch gone" || bad "unexpected stock: $(cat "$DW/r/wldrv-state")"
echo set > "$DW/p/WLDRV_TRIAL"; mv "$DW/drv/devnp-mrvl_wlan-rx3.so" "$DW/drv/x"; rm -f "$DW/mounts"; wldrv; mv "$DW/drv/x" "$DW/drv/devnp-mrvl_wlan-rx3.so"
[ ! -e "$DW/mounts" ] && grep -q "^skipped: no driver file" "$DW/r/wldrv-state" && ok "  ... no driver file: nothing run" || bad "no driver file"
part_end
