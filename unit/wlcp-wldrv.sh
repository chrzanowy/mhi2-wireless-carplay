#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# wlcp Wi-Fi driver trial start (visit 5, 2026-11-29). Run by btstack.wrapper.sh synchronously, BEFORE btstack starts, only on the
# first hooked start of a boot and only while the one-shot switch /mnt/persist/wlcp/WLDRV_TRIAL exists.
#
# Why here: a reload of the Wi-Fi driver while btstack runs (visit 5) resets the shared SD8787 chip under btstack; the launcher then
# judges btstack unhealthy, runs the stock /eso/bin/reset_bt.sh (stock driver from /lib/dll) and restarts btstack. Before btstack's
# first start nothing runs on the chip yet: the order is the launcher's own recovery order (reset_bt.sh, then btstack).
#
# One-shot: the switch is deleted FIRST; when it cannot be deleted nothing is done (never a reload at every start). The next restart
# of the unit is the stock driver again (startup.sh mounts /lib/dll from the IFS).
#
# The reload script is made at run time from the unit's own /eso/bin/reset_bt.sh (no factory code in this repository): a copy in
# /ramdisk/wlcp/wldrv/reload.sh where only the line "DEVNP=/lib/dll/devnp-mrvl_wlan-sdiorm.so" names our file. Anything unexpected
# (no driver file, no stock script, the line not found exactly once) -> nothing is reloaded. Everything is logged to
# /mnt/ota/wlcp/logs/wldrv.log (only while /ramdisk/wlcp/log-space-ok exists) and the outcome to /ramdisk/wlcp/wldrv-state.
# The driver file (/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so) is private: copied from the user's own card by the GEM button
# "WL Wi-Fi driver rx3: one trial start" after its sha1 was checked; it is never in this repository.
P=${WLCP_WLDRV_PERSIST:-/mnt/persist/wlcp}
R=${WLCP_WLDRV_RAM:-/ramdisk/wlcp}
STOCK=${WLCP_WLDRV_STOCK:-/eso/bin/reset_bt.sh}
DRV=${WLCP_WLDRV_FILE:-/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so}
LOGD=${WLCP_WLDRV_LOGD:-/mnt/ota/wlcp/logs}
SW=$P/WLDRV_TRIAL
W=$R/wldrv
L=$LOGD/wldrv.log
ST=$R/wldrv-state
LINE=DEVNP=/lib/dll/devnp-mrvl_wlan-sdiorm.so

wlog() {
    test -e $R/log-space-ok || return 0
    ( if test -e $L; then set -- `ls -ln $L 2>/dev/null`; case "$5" in ""|*[!0-9]*) exit 1 ;; esac
          if test "$5" -ge 8192; then mv -f $L $L.1 2>/dev/null || exit 1; fi; fi ) && echo "$1" >> $L 2>/dev/null
}
state() { echo "$1" > $ST 2>/dev/null; wlog "wldrv: $1"; }

test -e $SW || exit 0
rm -f $SW 2>/dev/null
if test -e $SW; then
    state "skipped: the one-shot switch $SW cannot be deleted (nothing reloaded, stock driver)"
    exit 0
fi
wlog "wldrv: trial start `date 2>/dev/null` (switch deleted: the next restart is the stock driver)"
if test ! -s $DRV; then state "skipped: no driver file $DRV (stock driver)"; exit 0; fi
if test ! -r $STOCK; then state "skipped: no $STOCK (stock driver)"; exit 0; fi
mkdir -p $W 2>/dev/null
rm -f $W/reload.sh $W/reload.log 2>/dev/null
N=0
while read -r X; do
    test "$X" = "$LINE" && N=$((N + 1))
done < $STOCK
if test $N -ne 1; then state "skipped: the line $LINE is in $STOCK $N times, not once (stock driver)"; exit 0; fi
sed -e "s:^$LINE\$:DEVNP=$DRV:" $STOCK > $W/reload.sh 2>/dev/null
M=0
K=0
while read -r X; do
    test "$X" = "DEVNP=$DRV" && M=$((M + 1))
    test "$X" = "$LINE" && K=$((K + 1))
done < $W/reload.sh
if test $M -ne 1 || test $K -ne 0; then state "skipped: reload.sh not made as expected ($M/$K) (stock driver)"; exit 0; fi
wlog "wldrv: reload.sh made from $STOCK (one line changed); running it before btstack"
/bin/sh $W/reload.sh > $W/reload.log 2>&1
RC=$?
state "reloaded with $DRV before btstack (reload.sh exit $RC; output in $W/reload.log); check: pidin -p io-pkt-v6-hc mem shows p-mrvl_wlan-rx3.so"
exit 0
