# SPDX-License-Identifier: GPL-3.0-or-later
# unit/wlcp-guard.sh against the fake unit, in short rounds, with fake daemons, sysctl, mdnsd and pidin.
use fake_unit
GR="$W/guard-run.sh"
mkguard() {   # [sed args]: unit/wlcp-guard.sh with the fake unit's paths and short rounds -> $GR
    sed -e "s#^BT=.*#BT=$U/wlcp/bt#" -e "s#^P=.*#P=$P#" -e "s#^R=.*#R=$RD#" -e "s#^AID_OFF=.*#AID_OFF=$W/unit/mnt/persist/pmcp/DISABLED#" \
        -e "s#^TICK=.*#TICK=0.05#" -e "s#^STOPW=.*#STOPW=8#" -e "s#^FWS=.*#FWS=$W/fw-auto.sh#" -e "s#^FW_SH=.*#FW_SH=$SH#" \
        -e "s#^SYSCTL=.*#SYSCTL=$W/fake-sysctl#" -e "s#^MDNSD_BIN=.*#MDNSD_BIN=$W/fake-mdnsd#" -e "s#^MDNSD_DIR=.*#MDNSD_DIR=$W/mdnsd-run#" \
        -e "s#^PIDIN=.*#PIDIN=$W/fake-pidin#" -e "s#^WPA_CLI=.*#WPA_CLI=$W/fake-wpa_cli#" -e "s#^LOGD=.*#LOGD=$LG#" -e "s#^DFB=.*#DFB=$W/fakebin/df#" -e "s#^IFCONFIG=.*#IFCONFIG=$W/fake-ifconfig#" \
        -e "s#^DNSMASQ_BIN=.*#DNSMASQ_BIN=$W/no-dnsmasq#" -e "s#^SDISF=.*#SDISF=$W/no-dnsmasq.sdis.conf#" "$@" "$R/unit/wlcp-guard.sh" > "$GR"
}
gpid() { cat "$RD/wlcp-guard.pid" 2>/dev/null; }
g_reap() {   # end a guard of the test (SIGTERM: it stops its daemons), then every fake daemon that is left
    local p i=0; p=$(gpid)
    if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then kill "$p" 2>/dev/null; while kill -0 "$p" 2>/dev/null && [ $i -lt 60 ]; do sleep 0.1; i=$((i + 1)); done; kill -9 "$p" 2>/dev/null; fi
    for p in $(cat "$WDREC/pids" 2>/dev/null); do kill -9 $p 2>/dev/null; done
    p=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); [ -n "$p" ] && kill $p 2>/dev/null
    sleep 0.1
}
g_unit() {   # a fresh unit with the three fake daemons installed by hand, ENABLED, an empty ramdisk, the test identity
    g_reap; fresh_unit; rm -rf "$WDREC"; mkdir -p "$WDREC" "$U/wlcp/bt" "$P" "$RD"; touch "$P/ENABLED"; id_put
    cp "$BUILD/fake-wlcpd" "$U/wlcp/bt/wlcpd"; cp "$BUILD/fake-rxd" "$U/wlcp/bt/airplayd"; cp "$BUILD/fake-rxd" "$U/wlcp/bt/wlcp-bonjour"
    chmod 755 "$U/wlcp/bt/wlcpd" "$U/wlcp/bt/airplayd" "$U/wlcp/bt/wlcp-bonjour"
    for f in wlcpd airplayd wlcp-bonjour; do echo "# test" > "$U/wlcp/bt/$f.conf"; done
}
g_run() {   # start the guard as the wrapper does: detached, with a preload in the environment that must not reach anything
    ( cd "$W" && ( LD_PRELOAD=/lib/launcher-test.so WLCP_BTHOOK=bridge exec $SH "$GR" ) </dev/null >/dev/null 2>&1 & )
}
GLOG="$LG/wlcp-guard.log"
nlines() { grep -c -- "$2" "$1" 2>/dev/null || true; }

# fake sysctl: kern.sbmax from $W/sbmax (missing: unreadable), every -w recorded in $W/sysctl.w
cat > "$W/fake-sysctl" <<'FSEOF'
#!/bin/sh
case "$1" in
-n) cat "$(dirname "$0")/sbmax" 2>/dev/null || exit 1 ;;
-w) echo "$2" >> "$(dirname "$0")/sysctl.w" ;;
*) exit 1 ;;
esac
FSEOF
chmod 755 "$W/fake-sysctl"; echo 262144 > "$W/sbmax"; rm -f "$W/sysctl.w"
# fake mdnsd: records its environment, writes its own pid file as the real one does, lives 300 s or until killed (g_reap, md_kill)
cat > "$W/fake-mdnsd" <<'FMEOF'
#!/bin/sh
d=$(dirname "$0")
echo "iface=${MDNS_DIRECTLINK_IFACE:-} probe=${mDNSPlatformDefaultProbeCountForTypeUnique:-} preload=[${LD_PRELOAD:-}]" >> "$d/mdnsd.env"
echo $$ > "$d/mdnsd-run/mdnsd.pid"
i=0; while [ $i -lt 3000 ]; do sleep 0.1; i=$((i + 1)); done
FMEOF
chmod 755 "$W/fake-mdnsd"; rm -rf "$W/mdnsd-run" "$W/mdnsd.env"
# fake pidin -f an: a header, the line of its parent (the guard, as on the unit every process is listed) and the lines of $W/procs
# ("pid path"), as the unit prints them, and the fake mdnsd of $W/mdnsd-run/mdnsd.pid while it lives; $W/pidin-mode: fail = exit 1,
# hang = never answers, noself = a list without the guard, nomd = the fake mdnsd is not listed
cat > "$W/fake-pidin" <<'FPEOF'
#!/bin/sh
d=$(dirname "$0"); m=$(cat "$d/pidin-mode" 2>/dev/null)
case "$m" in fail) exit 1 ;; hang) exec sleep 300 ;; esac
echo "     pid name"
[ "$m" = noself ] || echo "$PPID bin/ksh"
cat "$d/procs" 2>/dev/null
mp=$(cat "$d/mdnsd-run/mdnsd.pid" 2>/dev/null)
[ "$m" = nomd ] || { [ -n "$mp" ] && kill -0 "$mp" 2>/dev/null && echo "$mp usr/sbin/mdnsd"; }
exit 0
FPEOF
chmod 755 "$W/fake-pidin"; rm -f "$W/procs" "$W/pidin-mode"
# gr_nokill9: the guard of $GR with a kill whose SIGKILL does nothing while $W/nokill9 exists (a process that survives SIGKILL, as
# one blocked in a hung resource manager on QNX; macOS has no such process)
gr_nokill9() {
    awk -v f="$W/nokill9" '{ print } /^unset LD_PRELOAD WLCP_BTHOOK$/ && !d { print "kill() { if test \"$1\" = -9 && test -e " f "; then return 0; fi; command kill \"$@\"; }"; d = 1 }' "$GR" > "$GR.t" && mv "$GR.t" "$GR"
    grep -q '^kill() {' "$GR" || { echo "gr_nokill9 not applied"; exit 99; }
}
md_kill() { local p; p=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); [ -n "$p" ] && kill "$p" 2>/dev/null; rm -f "$W/mdnsd-run/mdnsd.pid"; }
procs() { echo "$1" > "$W/procs.new" && mv -f "$W/procs.new" "$W/procs"; }
setf() { echo "$1" > "$P/settings.new" && mv -f "$P/settings.new" "$P/settings"; }
