#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# wlcp-guard: supervisor of the wireless CarPlay daemons. Installed as /mnt/app/wlcp/bt/wlcp-guard.sh by the GEM button WL install;
# started ONLY by the btstack wrapper, on every start of btstack with the bridge library (all kill switches, ENABLED and the crash
# guard of the wrapper said yes), detached (its parent is not btstack, whose exec never waits for it)
# and with LD_PRELOAD and WLCP_BTHOOK removed (a library meant for btstack crashes other processes).
#
# It starts and watches, in this order:
#   wlcpd         /mnt/app/wlcp/bt/wlcpd -c run/wlcpd.conf                (the wrapper waits at most about 3 s for it to listen)
#   airplayd      /mnt/app/wlcp/bt/airplayd -c run/airplayd.conf          (the receiver)
#   wlcp-bonjour  /mnt/app/wlcp/bt/wlcp-bonjour -c run/wlcp-bonjour.conf  (the _airplay._tcp advertisement)
# (run/ = /ramdisk/wlcp/run, see "identity" below)
# every one with an empty environment preload, stdin/stdout/stderr on /dev/null. Identity of a process = the pid this script got
# from "$!" (recorded in /ramdisk/wlcp/<name>.started); never a pidin name (pidin cuts names to 18 characters). The daemons write
# their own pid files (<name>.pid) and logs.
#
#   restart   a daemon that ends is started again after 1, 2, 4 ... 60 s (doubling; back to 1 s after a run of 60 s)
#   latch     5 ends within 10 minutes: that daemon stays stopped until the reset (button "WL Reset Wireless CarPlay" or the HMI
#             package's request file) or the next boot; one log line says so
#   stop      the stop file /ramdisk/wlcp/wlcp-guard.stop, SIGTERM, no /mnt/persist/wlcp/ENABLED, /mnt/persist/wlcp/BT_DISABLED or
#             the switch file named in /mnt/persist/wlcp/ext-disabled.path (another installer's): every daemon gets SIGTERM, after 5 s SIGKILL, then the guard ends
#   kill switch /mnt/persist/wlcp/RECEIVER_DISABLED (made by hand): airplayd and wlcp-bonjour do not run; wlcpd keeps running
#   settings  /mnt/persist/wlcp/settings (the settings app, hmi/APP-DESIGN.md 2.1; read every round; missing = defaults = the behaviour
#             without the app; damaged = defaults, one log line). The parser is the twin of the C one in wlcpd (the shared fixtures in
#             test/fixtures/settings): the FIRST physical line is exactly v=1 (no blank line or CR before it); any line with a control
#             byte other than the LF (0x01-0x1f, 0x7f) = damaged; empty lines after the first are skipped; a line without = or with an
#             empty key, or a second v= = damaged; known keys with a bad value = damaged (wireless, auto_connect, hotspot_start on|off,
#             phones all|default, seq 1-9 digits); unknown keys are ignored (a key with a leading space is just an unknown key); a last
#             line without LF is read; an empty file = damaged; more than 1024 bytes (counted while reading, no ls) = damaged:
#             wireless=off   the receiver is off as with RECEIVER_DISABLED (G1); both together are named together in the log and the
#                            state file ("RECEIVER_DISABLED and settings wireless=off"); when the receiver stays off but the reason
#                            changes, one log line says the new one
#             hotspot_start=off  no hmi-hint hotspot=want (G3); on (default) as before
#             auto_connect=on|off  the guard keeps /mnt/persist/wlcp/BT_CLIENT_ON in step with it (G4); without the key the marker
#                            stays GEM-managed as before
#   app-state /ramdisk/wlcp/app-state (a RAM copy for wlcpd, which then does not read /mnt/persist every second): lines v=1, pid=<this
#             guard>, wireless=on|off (the settings as parsed; on without a file or with a damaged one), receiver=on|off (off while
#             RECEIVER_DISABLED exists), settings=absent|ok|bad, sig=<seq>/<wireless>/<auto_connect or ->/<hotspot_start>/<phones>/<bytes
#             counted> (seq 0 without the key; for bad: seq - and the defaults; sig=- while the file is absent). Written .new + mv
#             only when its content differs from the last one written (and at the first round); removed when the guard ends. wlcpd
#             reads the settings file again only when sig changes (or every 30 s while settings is not absent).
#   status    /ramdisk/wlcp/status (G2): wlcpd writes it; while wlcpd does not run (not started, restart backoff, latched, stuck)
#             the guard writes it (writer=guard, state=off, err=E_LATCHED|E_STUCK|-, hb = its round); removed when the guard ends.
#             While wlcpd does not run the guard also removes /ramdisk/wlcp/policy (wlcpd's policy file for airplayd must not outlive
#             wlcpd; one test, no fork per round).
#             /ramdisk/wlcp/wlcp-guard.err (v=1, code=E_LATCHED|E_STUCK, detail=<daemon>) while airplayd or wlcp-bonjour is
#             latched or stuck, for wlcpd's status file; removed when that is over
#   reset     /ramdisk/wlcp/reset.request (lines v=1, seq=<n>, from=gem|hmi (.new + rename) or bt (.bt + rename; the wrapper at a
#             hooked restart that finds this guard alive)): stop the three daemons
#             (SIGTERM, wait, SIGKILL), clear every latch and backoff, delete the HMI session file (airplayd is not running then),
#             start them again; the answer is /ramdisk/wlcp/reset.result (v=1, seq, result=ok, started=...). Bluetooth and btstack
#             are never touched: the bridge library reconnects to wlcpd at the next RFCOMM open of the phone.
#   hint      while the receiver may run: /ramdisk/wlcp/hmi-hint holds "hotspot=want"; airplayd (the only writer of the HMI
#             session file /ramdisk/wlcp/hmi/session) carries it into that file. Removed when the receiver is off or the guard ends.
#   gate      /ramdisk/wlcp/receiver-ready (wlcpd sends CarPlayStartSession 0x4301 only while it exists): present exactly while
#             airplayd's receiver state file /ramdisk/wlcp/receiver-state says state=listening with pid= the airplayd this guard
#             started and that pid is alive, checked every round for the whole run (a hotspot that comes up late opens it then;
#             state=yielded, when airplayd gives way to the cable, or idle closes it); in the Mac test mode at once (no airplayd).
#             Removed when airplayd ends or stops, the receiver is switched off, the mode changes or the guard ends.
#   heartbeat every daemon rewrites /ramdisk/wlcp/<name>.hb (a counter) every 2 s from its main loop (airplayd.hb, wlcpd.hb,
#             wlcp-bonjour.hb). When the counter has not moved for HB_MAX rounds (HB_FIRST after a start), its main loop hangs:
#             SIGTERM, SIGKILL after STOPW rounds, and the end counts towards the latch like a crash. airplayd is watched from its
#             start; wlcpd and wlcp-bonjour only once their heartbeat file was seen after that start (an older binary writes none).
#   stuck     a process that does not end even after SIGKILL (on QNX: blocked in a hung resource manager) is never waited for: one
#             log line, its name is held (not started again) until that pid is gone, then it is reaped; the guard goes on.
#   firewall  bt/wlcp-fw.sh (only on a card built with the automatic firewall, card option auto_fw): started at the guard's start as
#             "wlcp-fw.sh watch <guard pid> auto" (the checked open on the live base, then the watcher; every refusal is one
#             line in fw-watch.log, the guard goes on without it); when the guard ends: "wlcp-fw.sh close" (the watcher stopped,
#             the base loaded again and checked). The guard never waits on a live watcher: it polls it for FWW_MAX rounds, then
#             SIGTERM, SIGKILL; a close that cannot run (exit status 126/127: the script or the shell gone) -> the guard writes
#             fw-watch.stop itself. Kill switches: /mnt/persist/wlcp/AUTO_FW_DISABLED, FW_WATCH_DISABLED.
#   Mac test  /ramdisk/wlcp/mac-test (button "WL Mac test", until the next restart) and bt/wlcpd-mac.conf (card option start_target):
#             airplayd and wlcp-bonjour stop, wlcpd is started again as "wlcpd -c wlcpd.conf -o wlcpd-mac.conf" (CarPlayStartSession
#             names the Mac on the hotspot), receiver-ready is created without airplayd; the state file says mode=mac.
#   orphans   a small background watch of this guard's pid: if the guard disappears without its own stop (SIGKILL, no memory), it
#             ends the three daemons by their two pid files (<name>.pid and <name>.started agree), removes hint and gate and closes
#             the firewall it opened. The wrapper does the same for the daemons at the next start of btstack.
#   identity  the per-car identity is never on a card: /mnt/persist/wlcp/identity/{wlcpd,airplayd,wlcp-bonjour}.conf hold only its
#             lines (mode 0600; card/wlcp_card.py IDENTITY_KEYS). Before every start of a daemon the guard writes
#             /ramdisk/wlcp/run/<name>.conf (0600) = the installed template bt/<name>.conf + that daemon's identity lines and starts it
#             with -c on that file (the overlays -o as before). No identity/ yet (a fresh unit): the guard waits for
#             /mnt/persist/wlcp/bt-local-addr (one line "XX:XX:XX:XX:XX:XX", written by the bridge library inside btstack), checked
#             every round, and then writes identity/ itself (identity.new, then one rename): name "MHI2 CarPlay", model MHI2-WCP,
#             manufacturer mhi2-wireless-carplay, serial "WL" + the 12 hex digits, firmware 1.0, hardware MHI2, bt_addr = bt_id = the
#             address, device_id = start_device_id = a locally administered unicast MAC made from it (first octet AND 0xFC OR 0x02,
#             the other five XOR 0x5A). Until then, with a malformed address file or a malformed identity, wlcpd, airplayd and
#             wlcp-bonjour do not start (the factory side of btstack runs as always); one log line per state, never a value.
#             identity/ is never changed or deleted here once it exists (a changed bt_addr makes the phone pair CarPlay again:
#             car visit 2026-12-11) (WL install keeps it, WL uninstall leaves it), with one exception: bt_addr and bt_id are
#             the unit's own address; another value is set to it once, only when bt-local-addr and the Wi-Fi chip (mlan0 - 1)
#             agree (g_idreal; user decision 2026-12-11 23:55).
#             The car check of the bridge library's address: once per guard start, as soon as identity/ exists and bt-local-addr is
#             well-formed, one log line "bt-local-addr vs identity bt_addr: same|reversed|different" (case and colons ignored;
#             reversed = the six bytes in the opposite order; never a value). Then a second line "Wi-Fi chip address (mlan0 - 1) vs
#             bt-local-addr: same|different|not read (mlan0)": the unit's Marvell combo chip numbers its addresses Bluetooth, mlan0,
#             uap0 one after the other (car visit 2026-12-11: bt-local-addr = mlan0 - 1 = uap0 - 2), so this checks the bridge
#             library's read independently. Fallback: when no usable bt-local-addr exists CHIP_WAIT rounds after the guard start
#             (the bridge library not loaded, e.g. level 2a or the factory btstack after the crash guard), identity/ is made from
#             mlan0 - 1 instead (ifconfig mlan0, read only), with its own log line.
#             Recovery from a wrong identity: delete /mnt/persist/wlcp/identity/ (the whole folder) and restart the unit: the guard
#             makes it again from bt-local-addr (the phones then pair again).
#   dnsmasq   (the guard: absent switch file = on, the default since 2026-12-23) once per unit start (RAM marker dnsmasq-auth), only in the first DA_LATE rounds of the first guard of
#             the unit start and while the receiver may run: the factory hotspot dnsmasq (exactly one server, started without arguments) is
#             made authoritative: one line dhcp-authoritative appended in place to its include /tmp/dnsmasq.sdis.conf, then that
#             dnsmasq restarted (SIGTERM, start without arguments; no deauthentication, the leases kept), checked, never left down;
#             again (at most DA_REDO times) when the connection manager's SDIS restart drops the line. Kill switch
#             /mnt/persist/wlcp/DNSMASQ_AUTH_OFF (card: switch dnsmasq-auth; acts from the next unit start). Details above g_dnsauth.
#   descriptors 3..9 inherited from the launcher are closed at the start (the daemons close their own above 2).
#   pidin     the process list (mdnsd rules below) comes from pidin -f an, run in the background with its output in
#             wlcp-guard.pidin and ended after PIDIN_MAX rounds; a list that cannot be read (no pidin, a failure, no answer, or a
#             list without this guard's own pid) is UNKNOWN: nothing is started on it, one log line.
# Files (all in /ramdisk/wlcp): wlcp-guard.pid (one instance), wlcp-guard.state (one line per daemon: pid, starts, latched),
# wlcp-guard.stop, <name>.started, reset.request (+ .cur while it is read),
# reset.result, hmi-hint, wlcp-guard.pidin, app-state, dnsmasq-auth (+ .pidin, .orig, .restarting); outside it only the one line
# in /tmp/dnsmasq.sdis.conf. Unit shell: no printf, tr, cut, rmdir; time is counted in rounds of one "sleep 1" (a
# round is at least one second, so the 10-minute window of the latch is at least 10 minutes; a sleep that fails is retried and the
# guard then waits longer, so a failing fork cannot make it spin).
BT=/mnt/app/wlcp/bt
P=/mnt/persist/wlcp
EXT_PATH=$P/ext-disabled.path
R=/ramdisk/wlcp
TICK=1
STOPW=5
BMAX=60
LATCH_N=5
LATCH_T=600
STABLE_T=60
# Logs (user decision 2026-11-28: no logs in /ramdisk): /mnt/ota/wlcp/logs, every WL log together at most 512 KB, nothing
# written while /mnt/ota (the eMMC file system the factory logs to as well) has less than LFLOOR KB free. The guard checks that at its start and every LSPACE_T rounds and keeps
# the marker LOGOK (in /ramdisk) exactly while there is room: the shell scripts and the HMI package (no free-space call in its
# Java) log only while it exists. wlcp-guard.log: 32 KB, then it becomes wlcp-guard.log.1 (64 KB in all).
LOGD=/mnt/ota/wlcp/logs
LOGOK=$R/log-space-ok
LFLOOR=1024
LSPACE_T=30
DFB=df
GCAP=32768
GL=$LOGD/wlcp-guard.log
GPID=$R/wlcp-guard.pid
GSTATE=$R/wlcp-guard.state
GSTOP=$R/wlcp-guard.stop
RESETF=$R/reset.request
RESULTF=$R/reset.result
HINT=$R/hmi-hint
SESS=$R/hmi/session
RX_OFF=$P/RECEIVER_DISABLED
GATE=$R/receiver-ready
MACF=$R/mac-test
MAC_CONF=$BT/wlcpd-mac.conf
FWS=$BT/wlcp-fw.sh
FW_SH=/bin/ksh
AUTOFW_OFF=$P/AUTO_FW_DISABLED
FWW_OFF=$P/FW_WATCH_DISABLED
RSTATE=$R/receiver-state
HB_MAX=15
PAIRD=$P/pairing
SBMAX=1048576
SYSCTL=sysctl
MDNSD_BIN=/mnt/app/armle/usr/sbin/mdnsd
MDNSD_DIR=/var/run/mdnsd
MDNSD_OFF=$P/MDNSD_DISABLED
MDNSD_QUIET=3
PIDIN=pidin
PIDIN_MAX=10
PIF=$R/wlcp-guard.pidin
FWW_MAX=15
FWSTOP=$R/fw-watch.stop
HB_FIRST=30
SETF=$P/settings
WPA_CLI=/mnt/app/armle/usr/sbin/wpa_cli
WPA_CTL=/var/run/wpa_supplicant
CP_OFF=$P/CLIENT_PAUSE_DISABLED
CPM=$R/client-paused
SETMAX=1024
BTC=$P/BT_CLIENT_ON
STATUSF=$R/status
GERR=$R/wlcp-guard.err
APPF=$R/app-state
POLICYF=$R/policy
IDD=$P/identity
BTLA=$P/bt-local-addr
RUND=$R/run
IDMAX=2048
IFCONFIG=ifconfig
CHIP_IF=mlan0
CHIP_WAIT=120
LD_PRELOAD=
unset LD_PRELOAD WLCP_BTHOOK
LC_ALL=C   # ${#var} in the settings parser counts bytes (the unit is C locale anyway)
test -d $R || exit 0
exec 3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&-
T=0
GP=$$
FW_PID=
OW_PID=
MD_T=
MD_SEEN=
MD_DIO=
MD_MINE=
MD_OLD=
PI_BIN=
PI_PID=
PI_T=0
PI_KILL=
PI_RES=
PI_RT=0
PI_NEXT=0
PI_WARN=
PI_MD=
PI_DIO=
PI_MDP=,
PI_SEQ=0
MD_CAND=
MD_CSEQ=0
MD_GIVE=
MD_EP=
MD_DSEEN=
MD_GONE=
MD_ESEQ=0
RS_BAD=
SL_F=
S_WL=on
S_AC=
S_HS=on
S_BAD=
S_SEQ=0
S_PH=all
S_ST=absent
S_SIG=-
S_BYTES=0
CTL=
AS_WAS=
S_WAS=
HS_WAS=on
GE_WAS=
GS_ON=
ID_OK=
ID_SAID=
ID_T=-1
ID_NEXT=0
ID_CMP=

# one line into the guard log; at GCAP bytes the log becomes wlcp-guard.log.1 (an unreadable size: no line, the cap must hold)
glog() {
    test -e $LOGOK || return 0
    ( if test -e $GL; then set -- `ls -ln $GL 2>/dev/null`; case "$5" in ""|*[!0-9]*) exit 1 ;; esac
          if test "$5" -ge $GCAP; then mv -f $GL $GL.1 2>/dev/null || exit 1; fi; fi ) && echo "[t=$T] $1" >> $GL 2>/dev/null
}

wd_NAME=wlcpd
wd_BIN=$BT/wlcpd
wd_CONF=$BT/wlcpd.conf
wd_RUN=$RUND/wlcpd.conf
ap_NAME=airplayd
ap_BIN=$BT/airplayd
ap_CONF=$BT/airplayd.conf
ap_RUN=$RUND/airplayd.conf
bj_NAME=wlcp-bonjour
bj_BIN=$BT/wlcp-bonjour
bj_CONF=$BT/wlcp-bonjour.conf
bj_RUN=$RUND/wlcp-bonjour.conf
for c in wd ap bj; do
    eval "${c}_PID= ${c}_T0=0 ${c}_NEXT=0 ${c}_B=1 ${c}_CR= ${c}_ST=0 ${c}_LATCH=no ${c}_MISS=no ${c}_XARGS= ${c}_STUCK="
    eval "${c}_HBV= ${c}_HBT=0 ${c}_HBOK=no"
done
ap_GS=
ap_LT=0
ap_MDW=0
ap_YS=no
DIRTY=1

rx_on() { test ! -e $RX_OFF && test "$S_WL" != off; }
# g_rxwhy: RX_TXT = why the receiver is off now (both causes at once are named together), empty while it may run
g_rxwhy() {
    RX_TXT=
    if test -e $RX_OFF; then
        if test "$S_WL" = off; then RX_TXT="RECEIVER_DISABLED and settings wireless=off"; else RX_TXT="RECEIVER_DISABLED"; fi
    elif test "$S_WL" = off; then RX_TXT="settings wireless=off"; fi
}
mac_on() { test -e $MACF && test -r $MAC_CONF; }
hb_clear() { rm -f $R/$1.hb $R/$1.hb.new 2>/dev/null; }
gate_off() { rm -f $GATE $GATE.new 2>/dev/null; }
hint_on() { test "$S_HS" = off && return 0; { echo "hotspot=want" > $HINT.new; } 2>/dev/null && mv -f $HINT.new $HINT 2>/dev/null; }
hint_off() { rm -f $HINT $HINT.new 2>/dev/null; }

# g_ctl: CTL = every control byte except LF (0x01-0x09, 0x0b-0x1f) and 0x7f, once at the guard's start (one awk); used as *[$CTL]* in
# the settings parser. If that fails: print's escapes, and as a last resort at least a TAB (a literal one below)
g_ctl() {
    CTL=$(awk 'BEGIN { ORS = ""; for (i = 1; i < 32; i++) if (i != 10) print sprintf("%c", i); print sprintf("%c", 127) }' 2>/dev/null)
    test ${#CTL} = 31 && return 0
    CTL=$(print '\t\r' 2>/dev/null)
    test -n "$CTL" || CTL="	"
}

# g_settings: the settings app's file (see the head of this file; the rules are those of the C parser in wlcpd, the same fixtures in
# test/fixtures/settings test both). S_WL, S_HS = on|off, S_AC = on|off|"" (no key), S_SEQ (0 without the key), S_PH = all|default,
# S_BAD = 1 when the file is damaged or larger than SETMAX (then the defaults), S_ST = absent|ok|bad, S_BYTES = the bytes counted
# while reading (each line + its LF; no ls: no fork), S_SIG = the change signature for app-state. No file: no fork at all.
g_settings() {
    _n_wl=on; _n_ac=; _n_hs=on; _n_bad=; _n_seq=0; _n_ph=all; _n_c=0; _n_st=absent
    if test -e $SETF; then
        _n_st=ok
        _n_i=0
        _n_l=
        while :; do
            if IFS= read -r _n_l; then _n_c=$((_n_c + ${#_n_l} + 1))
            else test -n "$_n_l" || break; _n_c=$((_n_c + ${#_n_l})); fi
            if test $_n_c -gt $SETMAX; then _n_bad=1; break; fi
            case "$_n_l" in *[$CTL]*) _n_bad=1; break ;; esac
            _n_i=$((_n_i + 1))
            if test $_n_i = 1; then test "$_n_l" = "v=1" || { _n_bad=1; break; }; _n_l=; continue; fi
            case "$_n_l" in
                "") ;;
                v=*|=*) _n_bad=1 ;;
                wireless=on|wireless=off) _n_wl=${_n_l#wireless=} ;;
                auto_connect=on|auto_connect=off) _n_ac=${_n_l#auto_connect=} ;;
                hotspot_start=on|hotspot_start=off) _n_hs=${_n_l#hotspot_start=} ;;
                phones=all|phones=default) _n_ph=${_n_l#phones=} ;;
                seq=*) _n_v=${_n_l#seq=}; case "$_n_v" in ""|*[!0-9]*) _n_bad=1 ;; *) if test ${#_n_v} -gt 9; then _n_bad=1; else _n_seq=$_n_v; fi ;; esac ;;
                wireless=*|auto_connect=*|hotspot_start=*|phones=*) _n_bad=1 ;;
                *=*) ;;
                *) _n_bad=1 ;;
            esac
            _n_l=
            test -n "$_n_bad" && break
        done < $SETF
        test $_n_i = 0 && _n_bad=1
        if test -n "$_n_bad"; then _n_wl=on; _n_ac=; _n_hs=on; _n_seq=0; _n_ph=all; _n_st=bad; fi
    fi
    S_WL=$_n_wl; S_AC=$_n_ac; S_HS=$_n_hs; S_BAD=$_n_bad; S_SEQ=$_n_seq; S_PH=$_n_ph; S_ST=$_n_st; S_BYTES=$_n_c
    case $_n_st in
        absent) S_SIG=- ;;
        ok) S_SIG="$S_SEQ/$S_WL/${S_AC:--}/$S_HS/$S_PH/$S_BYTES" ;;
        *) S_SIG="-/$S_WL/-/$S_HS/$S_PH/$S_BYTES" ;;
    esac
    _n_now="$S_WL/$S_AC/$S_HS/$S_BAD"
    if test "$_n_now" != "$S_WAS"; then
        if test -n "$S_BAD"; then glog "settings: $SETF is damaged or larger than $SETMAX bytes: defaults used"
        elif test -n "$S_WAS" || test -e $SETF; then glog "settings: wireless=$S_WL auto_connect=${S_AC:-not set} hotspot_start=$S_HS"; fi
        S_WAS=$_n_now
    fi
}

# g_appstate: the RAM copy for wlcpd (so it does not read /mnt/persist every second), written .new + mv only when its content differs
# from the last one written (no fork otherwise); removed when the guard ends (g_finish, g_orphan)
g_appstate() {
    if test -e $RX_OFF; then _a_rx=off; else _a_rx=on; fi
    _a_now="$S_WL|$_a_rx|$S_ST|$S_SIG"
    test "$_a_now" = "$AS_WAS" && return 0
    { echo "v=1"; echo "pid=$GP"; echo "wireless=$S_WL"; echo "receiver=$_a_rx"; echo "settings=$S_ST"; echo "sig=$S_SIG"; } > $APPF.new 2>/dev/null \
        && mv -f $APPF.new $APPF 2>/dev/null && AS_WAS=$_a_now
}

# g_btclient: G4, BT_CLIENT_ON follows auto_connect while the settings file has the key (one write per change, never otherwise)
g_btclient() {
    case "$S_AC" in
        on) test -e $BTC && return 0
            ( : > $BTC ) 2>/dev/null && glog "settings: auto_connect=on: BT_CLIENT_ON written (the bridge library reads it at the next start of btstack)" ;;
        off) test -e $BTC || return 0
            rm -f $BTC 2>/dev/null && glog "settings: auto_connect=off: BT_CLIENT_ON removed (read at the next start of btstack)" ;;
    esac
}

# g_status: G2, the status file while wlcpd does not run (writer=guard), and wlcp-guard.err for wlcpd while airplayd or wlcp-bonjour is
# latched or stuck
g_status() {
    _x_e=
    _x_d=
    for _x_c in ap bj; do
        eval "_x_l=\$${_x_c}_LATCH _x_k=\$${_x_c}_STUCK _x_n=\$${_x_c}_NAME"
        if test "$_x_l" = yes; then _x_e=E_LATCHED; _x_d=$_x_n; break; fi
        if test -n "$_x_k"; then _x_e=E_STUCK; _x_d=$_x_n; break; fi
    done
    if test "$_x_e/$_x_d" != "$GE_WAS"; then
        if test -n "$_x_e"; then
            { echo "v=1"; echo "code=$_x_e"; echo "ts_ms=0"; echo "detail=$_x_d"; } > $GERR.new 2>/dev/null && mv -f $GERR.new $GERR 2>/dev/null
        else
            rm -f $GERR $GERR.new 2>/dev/null
        fi
        GE_WAS="$_x_e/$_x_d"
    fi
    if test -n "$wd_PID"; then GS_ON=; return 0; fi
    test -e $POLICYF && rm -f $POLICYF 2>/dev/null   # wlcpd's policy file for airplayd must not outlive wlcpd
    _x_e=-
    if test "$wd_LATCH" = yes; then _x_e=E_LATCHED; elif test -n "$wd_STUCK"; then _x_e=E_STUCK; fi
    { echo "v=1"; echo "writer=guard"; echo "hb=$T"; echo "ver=wlcp-guard"; echo "state=off"; echo "name=-"; echo "applied=0"
      echo "err=$_x_e"; echo "err_ts_ms=0"; } > $STATUSF.new 2>/dev/null && mv -f $STATUSF.new $STATUSF 2>/dev/null
    test -n "$GS_ON" || glog "status: wlcpd does not run: the guard writes the status file (err=$_x_e)"
    GS_ON=1
}

# ---- the per-car identity (see the head of this file). Log lines name files and keys, never a value.
g_idsay() { test "$ID_SAID" = "$1" && return 0; ID_SAID=$1; glog "identity: $1"; }
g_nib() { case $1 in 10) NB=A ;; 11) NB=B ;; 12) NB=C ;; 13) NB=D ;; 14) NB=E ;; 15) NB=F ;; *) NB=$1 ;; esac; }
g_hex2() { g_nib $(($1 / 16)); _h_a=$NB; g_nib $(($1 % 16)); H2=$_h_a$NB; }
# g_btla: BTLA_V = the address of bt-local-addr when the file is well-formed (exactly one line XX:XX:XX:XX:XX:XX, upper-case hex, not
# all 00 or FF), else empty. Builtins only (no fork).
g_btla() {
    BTLA_V=; _b_x=
    test -r $BTLA || return 0
    { IFS= read -r BTLA_V; IFS= read -r _b_x; } < $BTLA 2>/dev/null
    test -n "$_b_x" && BTLA_V=
    case "$BTLA_V" in
        00:00:00:00:00:00|FF:FF:FF:FF:FF:FF) BTLA_V= ;;
        [0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]) ;;
        *) BTLA_V= ;;
    esac
    _b_x=
}
# the program of g_chip: the first "address:" of ifconfig CHIP_IF minus one, as XX:XX:XX:XX:XX:XX (nothing when it is not a MAC or 0)
CHIP_AWK='$1 == "address:" && !d { d = 1; s = toupper($2); gsub(/:/, "", s); if (length(s) != 12 || s ~ /[^0-9A-F]/) exit
    v = 0; for (i = 1; i <= 12; i++) v = v * 16 + index("0123456789ABCDEF", substr(s, i, 1)) - 1
    if (v < 1) exit; v = v - 1; o = ""
    for (i = 0; i < 6; i++) { b = v % 256; v = (v - b) / 256; o = sprintf("%02X", b) (i ? ":" o : "") }
    print o }'
# g_chip: CHIP_V = the Bluetooth address the Wi-Fi chip implies (CHIP_IF's MAC - 1), checked like bt-local-addr, else empty
g_chip() {
    CHIP_V=`$IFCONFIG $CHIP_IF 2>/dev/null | awk "$CHIP_AWK" 2>/dev/null`
    case "$CHIP_V" in
        00:00:00:00:00:00|FF:FF:FF:FF:FF:FF) CHIP_V= ;;
        [0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]:[0-9A-F][0-9A-F]) ;;
        *) CHIP_V= ;;
    esac
}
# the program of g_idcmp: bt-local-addr (first file) against the last bt_addr of identity/wlcpd.conf
CMP_AWK='function hx(s) { s = toupper(s); gsub(/[:-]/, "", s); return s }
    FNR == 1 { n++ }
    n == 1 { a = hx($0); next }
    { l = $0; sub(/^[ \t]+/, "", l); e = index(l, "="); if (e < 2) next; k = substr(l, 1, e - 1); sub(/[ \t]+$/, "", k)
      if (k != "bt_addr") next; v = substr(l, e + 1); sub(/^[ \t]+/, "", v); sub(/[ \t\r]+$/, "", v)
      if (length(v) >= 2 && substr(v, 1, 1) == "\"" && substr(v, length(v), 1) == "\"") v = substr(v, 2, length(v) - 2); b = hx(v) }
    END { r = ""; for (i = 11; i >= 1; i -= 2) r = r substr(a, i, 2)
          if (b == a) print "same"; else if (b == r) print "reversed"; else print "different" }'
# g_idcmp: the car check of the bridge library's address (see the head of this file), once per guard start; the values stay in awk
g_idcmp() {
    test -d $IDD || return 0
    g_btla
    test -n "$BTLA_V" || return 0
    BTLA_V=
    ID_CMP=done
    _i_c=`awk "$CMP_AWK" $BTLA $IDD/wlcpd.conf 2>/dev/null`
    glog "identity: bt-local-addr vs identity bt_addr: ${_i_c:-not compared (awk)}"
    g_chip
    if test -z "$CHIP_V"; then _i_c="not read ($CHIP_IF)"
    else g_btla; if test "$CHIP_V" = "$BTLA_V"; then _i_c=same; else _i_c=different; fi; fi
    CHIP_V=; BTLA_V=
    glog "identity: Wi-Fi chip address ($CHIP_IF - 1) vs bt-local-addr: $_i_c"
    _i_c=
}
# the programs of g_idreal: set bt_addr and bt_id to a (files .new), check the new wlcpd.conf, read the last value of key k
FIX_AWK='$1 == "bt_addr" { $0 = "bt_addr = " a } $1 == "bt_id" { $0 = "bt_id = " a } { print > (FILENAME ".new") }'
FIXCHK_AWK='$1 == "bt_addr" && $3 == a { n++ } END { exit n != 1 }'
GETKEY_AWK='$1 == k && $2 == "=" { v = toupper($3) } END { print v }'
# g_idreal: bt_addr and bt_id are the unit's own Bluetooth address (user decision 2026-12-11 23:55: the factory "new device"
# popup after every restart came from the factory consent list, not from the address). Another value (the made-up addresses of
# earlier cards) is set to it once, only when bt-local-addr and the Wi-Fi chip (mlan0 - 1) agree (device_id, name and serial
# kept; the phones pair CarPlay once more). Quiet when nothing is to be done or the address is not confirmed
g_idreal() {
    g_btla; g_chip
    _r_v=
    test -n "$BTLA_V" && test "$BTLA_V" = "$CHIP_V" && _r_v=$BTLA_V
    BTLA_V=; CHIP_V=
    test -n "$_r_v" || return 0
    _r_b=`awk -v k=bt_addr "$GETKEY_AWK" $IDD/wlcpd.conf 2>/dev/null`
    _r_i=`awk -v k=bt_id "$GETKEY_AWK" $IDD/airplayd.conf 2>/dev/null`
    if test "$_r_b" = "$_r_v" && { test -z "$_r_i" || test "$_r_i" = "$_r_v"; }; then _r_b=; _r_i=; _r_v=; return 0; fi
    _r_b=; _r_i=
    rm -f $IDD/wlcpd.conf.new $IDD/airplayd.conf.new 2>/dev/null
    if ( umask 077
         awk -v a="$_r_v" "$FIX_AWK" $IDD/wlcpd.conf $IDD/airplayd.conf || exit 1
         awk -v a="$_r_v" "$FIXCHK_AWK" $IDD/wlcpd.conf.new || exit 1
         mv -f $IDD/airplayd.conf.new $IDD/airplayd.conf && mv -f $IDD/wlcpd.conf.new $IDD/wlcpd.conf ) 2>/dev/null; then
        _r_v=
        glog "identity: bt_addr and bt_id set to the unit's Bluetooth address (confirmed by the Wi-Fi chip; device_id, name and serial kept; the phones pair CarPlay once more)"
    else
        rm -f $IDD/wlcpd.conf.new $IDD/airplayd.conf.new 2>/dev/null
        _r_v=
        glog "identity: setting bt_addr to the unit's Bluetooth address failed: identity kept as it was"
    fi
}
# g_idgen: identity/ from bt-local-addr (true when written)
g_idgen() {
    _i_a=; _i_w="the unit's Bluetooth address"
    if test -e $BTLA; then g_btla; _i_a=$BTLA_V; BTLA_V=; fi
    if test -z "$_i_a" && test $T -ge $CHIP_WAIT; then
        g_chip; _i_a=$CHIP_V; CHIP_V=
        _i_w="the Wi-Fi chip address ($CHIP_IF - 1; no usable $BTLA after $CHIP_WAIT rounds)"
    fi
    if test -z "$_i_a" && test ! -e $BTLA; then
        g_idsay "none yet ($IDD): waiting for the unit's Bluetooth address ($BTLA, written by the bridge library in btstack; after $CHIP_WAIT rounds $CHIP_IF - 1); wlcpd, airplayd and wlcp-bonjour start only then"
        return 1
    fi
    if test -z "$_i_a"; then
        g_idsay "the Bluetooth address file $BTLA is malformed (one line XX:XX:XX:XX:XX:XX expected): no identity made yet; wlcpd, airplayd and wlcp-bonjour do not start"
        return 1
    fi
    _i_o=$IFS; IFS=:; set -- $_i_a; IFS=$_i_o
    _i_s=$1$2$3$4$5$6
    g_hex2 $(( (16#$1 & 252) | 2 )); _i_d=$H2
    for _i_x in $2 $3 $4 $5 $6; do g_hex2 $(( 16#$_i_x ^ 90 )); _i_d=$_i_d:$H2; done
    rm -rf $IDD.new 2>/dev/null
    if ( umask 077
         mkdir $IDD.new || exit 1
         { echo "name = MHI2 CarPlay"; echo "model = MHI2-WCP"; echo "manufacturer = mhi2-wireless-carplay"; echo "serial = WL$_i_s"
           echo "firmware = 1.0"; echo "hardware = MHI2"; echo "bt_addr = $_i_a"; echo "start_device_id = $_i_d"; } > $IDD.new/wlcpd.conf || exit 1
         { echo "name = MHI2 CarPlay"; echo "model = MHI2-WCP"; echo "manufacturer = mhi2-wireless-carplay"; echo "device_id = $_i_d"
           echo "bt_id = $_i_a"; } > $IDD.new/airplayd.conf || exit 1
         { echo "name = MHI2 CarPlay"; echo "device_id = $_i_d"; } > $IDD.new/wlcp-bonjour.conf || exit 1
         chmod 600 $IDD.new/wlcpd.conf $IDD.new/airplayd.conf $IDD.new/wlcp-bonjour.conf ) 2>/dev/null \
       && test ! -e $IDD && mv $IDD.new $IDD 2>/dev/null; then
        _i_a=; _i_d=; _i_s=
        glog "identity: made from $_i_w ($IDD/wlcpd.conf, airplayd.conf, wlcp-bonjour.conf; values not logged)"
        return 0
    fi
    _i_a=; _i_d=; _i_s=
    rm -rf $IDD.new 2>/dev/null
    g_idsay "$IDD could not be written: wlcpd, airplayd and wlcp-bonjour do not start"
    return 1
}
# The check of identity/ (one awk, no value printed): only identity keys, each file at most IDMAX bytes; wlcpd needs name, model,
# manufacturer, serial, firmware, hardware and a bt_addr; airplayd and wlcp-bonjour a name and a device_id, the same in both (the phone
# matches them). Prints one line: "ok", "ok note <what>" or "bad <what>". A bt_id that is not bt_addr, a start_device_id that is not device_id or a wlcpd name that
# is not airplayd's (an identity kept from an earlier install may hold such) is only a note: the daemons start.
ID_AWK='function nv(s) { sub(/^[ \t]+/, "", s); sub(/[ \t\r]+$/, "", s); if (length(s) >= 2 && substr(s, 1, 1) == "\"" && substr(s, length(s), 1) == "\"") s = substr(s, 2, length(s) - 2); return s }
function mac(s,  t) { t = toupper(s); gsub(/[:-]/, "", t); if (length(t) != 12 || t ~ /[^0-9A-F]/) return ""; return t }
BEGIN { K["wlcpd.conf"] = " name model manufacturer serial firmware hardware bt_addr start_device_id "
        K["airplayd.conf"] = " name model manufacturer device_id bt_id "; K["wlcp-bonjour.conf"] = " name device_id host_name " }
FNR == 1 { f = FILENAME; sub(/.*\//, "", f) }
{ B[f] += length($0) + 1; l = $0; sub(/^[ \t]+/, "", l); sub(/[ \t\r]+$/, "", l) }
l == "" || substr(l, 1, 1) == "#" { next }
{ e = index(l, "="); if (e < 2) { bad = bad " " f ":line" FNR; next }
  k = nv(substr(l, 1, e - 1)); if (index(K[f], " " k " ") == 0) { bad = bad " " f ":line" FNR; next }
  V[f, k] = nv(substr(l, e + 1)); H[f, k] = 1 }
END {
    for (f in K) if (B[f] > IDMAX) bad = bad " " f ":size"
    split("name model manufacturer serial firmware hardware", q, " ")
    for (i = 1; i <= 6; i++) if (V["wlcpd.conf", q[i]] == "") bad = bad " wlcpd.conf:" q[i]
    if (mac(V["wlcpd.conf", "bt_addr"]) == "") bad = bad " wlcpd.conf:bt_addr"
    for (i = 0; i < 2; i++) { f = i ? "wlcp-bonjour.conf" : "airplayd.conf"
        if (V[f, "name"] == "") bad = bad " " f ":name"
        if (mac(V[f, "device_id"]) == "") bad = bad " " f ":device_id" }
    if (V["airplayd.conf", "name"] != V["wlcp-bonjour.conf", "name"]) bad = bad " name(airplayd/wlcp-bonjour)"
    if (mac(V["airplayd.conf", "device_id"]) != mac(V["wlcp-bonjour.conf", "device_id"])) bad = bad " device_id(airplayd/wlcp-bonjour)"
    if (bad != "") { print "bad" bad; exit 0 }
    n = ""
    if (H["airplayd.conf", "bt_id"] && mac(V["airplayd.conf", "bt_id"]) != mac(V["wlcpd.conf", "bt_addr"])) n = n " bt_id!=bt_addr"
    if (H["wlcpd.conf", "start_device_id"] && mac(V["wlcpd.conf", "start_device_id"]) != mac(V["airplayd.conf", "device_id"])) n = n " start_device_id!=device_id"
    if (V["wlcpd.conf", "name"] != V["airplayd.conf", "name"]) n = n " name(wlcpd/airplayd)"
    print "ok" (n == "" ? "" : " note" n)
}'
# g_ident: true when identity/ exists and checks (once per guard run); else false, at most one try per round (an awk check that
# failed: again after 30 rounds)
g_ident() {
    test "$ID_OK" = yes && return 0
    test "$ID_T" = "$T" && return 1
    ID_T=$T
    test $T -lt $ID_NEXT && return 1
    if test ! -d $IDD; then
        g_idgen || return 1
    elif test -r $IDD/wlcpd.conf && test -r $IDD/airplayd.conf; then
        g_idreal
    fi
    for _i_f in wlcpd airplayd wlcp-bonjour; do
        if test ! -r $IDD/$_i_f.conf; then
            g_idsay "$IDD/$_i_f.conf is missing or not readable: wlcpd, airplayd and wlcp-bonjour do not start"
            ID_NEXT=$((T + 30))
            return 1
        fi
    done
    _i_r=`awk -v IDMAX=$IDMAX "$ID_AWK" $IDD/wlcpd.conf $IDD/airplayd.conf $IDD/wlcp-bonjour.conf 2>/dev/null`
    case "$_i_r" in
        ok|"ok note "*) ;;
        bad*) g_idsay "$IDD is malformed ($_i_r): wlcpd, airplayd and wlcp-bonjour do not start"; ID_NEXT=$((T + 30)); return 1 ;;
        *) g_idsay "$IDD could not be checked (awk): wlcpd, airplayd and wlcp-bonjour do not start"; ID_NEXT=$((T + 30)); return 1 ;;
    esac
    case "$_i_r" in "ok note "*) glog "identity: note:${_i_r#ok note} (kept as it is)" ;; esac
    glog "identity: $IDD checked (values not logged)"
    ID_OK=yes
    ID_SAID=
    return 0
}
# g_compose C: run/<name>.conf = the installed template + the identity lines (0600), written .new + mv
g_compose() {
    eval "_c_n=\$${1}_NAME _c_t=\$${1}_CONF _c_r=\$${1}_RUN"
    test -d $RUND || mkdir -p $RUND 2>/dev/null
    if ( umask 077; cat $_c_t $IDD/$_c_n.conf > $_c_r.new ) 2>/dev/null && chmod 600 $_c_r.new 2>/dev/null && mv -f $_c_r.new $_c_r 2>/dev/null; then
        return 0
    fi
    rm -f $_c_r.new 2>/dev/null
    g_idsay "$_c_r could not be written: $_c_n not started"
    return 1
}

# a pid file NAME.pid of a daemon that no longer runs is removed when it names that very pid (the daemon could not do it itself)
stale_pid() {
    _q_f=
    test -r "$R/$1.pid" && read _q_f < "$R/$1.pid"
    test "$_q_f" = "$2" && rm -f "$R/$1.pid" 2>/dev/null
    rm -f "$R/$1.started" 2>/dev/null
}

# g_start C: start daemon C (wd, ap, bj); false when its files are not there (said once) or while an earlier one of it does not
# end (stuck, see g_stuck)
g_start() {
    eval "_s_n=\$${1}_NAME _s_b=\$${1}_BIN _s_c=\$${1}_CONF _s_m=\$${1}_MISS _s_k=\$${1}_STUCK"
    test -n "$_s_k" && return 1
    if test ! -x "$_s_b" || test ! -r "$_s_c"; then
        test "$_s_m" = yes || glog "$_s_n: not installed or not readable ($_s_b, $_s_c): not started"
        eval "${1}_MISS=yes"
        DIRTY=1
        return 1
    fi
    g_ident || return 1
    g_compose $1 || return 1
    eval "_s_c=\$${1}_RUN"
    hb_clear $_s_n
    eval "${1}_HBV= ${1}_HBT=$T ${1}_HBOK=no"
    test "$1" = ap && ap_GS=
    eval "_s_x=\$${1}_XARGS"
    if test "$1" = ap; then
        g_pair_restore
        test -n "$SB_DONE" || { g_sbmax; SB_DONE=1; }
    fi
    # IPL_CONFIG_DIR as the factory launcher sets it (the display tool dmdt ran with it in the car probe; airplayd's video_dmdt, off)
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; IPL_CONFIG_DIR=${IPL_CONFIG_DIR:-/etc/eso/production}; export IPL_CONFIG_DIR; exec "$_s_b" -c "$_s_c" $_s_x ) </dev/null >/dev/null 2>&1 &
    _s_p=$!
    eval "${1}_PID=$_s_p ${1}_T0=$T ${1}_MISS=no ${1}_ST=\$((${1}_ST + 1))"
    { echo $_s_p > "$R/$_s_n.started"; } 2>/dev/null
    glog "$_s_n started: pid $_s_p${_s_x:+ (with $_s_x)}"
    DIRTY=1
    return 0
}

# pairing identity backup (seen on another receiver: a lost identity makes every phone pass pair-verify but never send SETUP until
# each phone forgets the car). One set: ltsk + pi (+ peers). g_pair_restore before every start of airplayd: when ltsk or pi is missing
# or empty and both copies exist, ltsk and pi come back together from ltsk.bak / pi.bak (peers from peers.bak when missing); a present
# complete set is never overwritten. g_pair_backup in the loop: the copies follow the files (ltsk.bak and pi.bak rewritten together
# when either first line differs, peers.bak when peers is newer). Resetting the identity on purpose = deleting pairing/ with its .bak
# files. Writes: .new, then mv on /mnt/persist; ltsk.bak and peers.bak 0600. An EMPTY peers file is kept as it is and copied like any other
# (the settings app's automatic forget leaves it empty when the last pairing goes); only a MISSING peers file is restored from peers.bak.
g_pair_cp() {   # SRC DST MODE: copy through DST.new
    if cp $1 $2.new 2>/dev/null && chmod $3 $2.new 2>/dev/null && mv -f $2.new $2 2>/dev/null; then return 0; fi
    rm -f $2.new 2>/dev/null
    return 1
}
g_pair_restore() {
    test -s $PAIRD/ltsk && test -s $PAIRD/pi && return 0
    if ! test -s $PAIRD/ltsk.bak || ! test -s $PAIRD/pi.bak; then return 0; fi
    if g_pair_cp $PAIRD/ltsk.bak $PAIRD/ltsk 600 && g_pair_cp $PAIRD/pi.bak $PAIRD/pi 644; then
        glog "pairing: ltsk or pi was missing, both restored from ltsk.bak and pi.bak"
    else
        glog "pairing: ltsk or pi was missing and the restore from the .bak copies failed"
    fi
    if ! test -e $PAIRD/peers && test -s $PAIRD/peers.bak; then
        g_pair_cp $PAIRD/peers.bak $PAIRD/peers 600 && glog "pairing: peers restored from peers.bak"
    fi
}
g_pair_backup() {
    if test -s $PAIRD/ltsk && test -s $PAIRD/pi; then
        _p_a= ; _p_b= ; _p_c= ; _p_d=
        read _p_a < $PAIRD/ltsk 2>/dev/null; read _p_b < $PAIRD/pi 2>/dev/null
        test -r $PAIRD/ltsk.bak && read _p_c < $PAIRD/ltsk.bak 2>/dev/null
        test -r $PAIRD/pi.bak && read _p_d < $PAIRD/pi.bak 2>/dev/null
        if test "$_p_a" != "$_p_c" || test "$_p_b" != "$_p_d"; then
            if g_pair_cp $PAIRD/ltsk $PAIRD/ltsk.bak 600 && g_pair_cp $PAIRD/pi $PAIRD/pi.bak 644; then
                glog "pairing: backup ltsk.bak and pi.bak written"
            fi
        fi
        _p_a= ; _p_c=
    fi
    if test -e $PAIRD/peers; then
        if test ! -e $PAIRD/peers.bak || test $PAIRD/peers -nt $PAIRD/peers.bak; then
            g_pair_cp $PAIRD/peers $PAIRD/peers.bak 600 && glog "pairing: backup peers.bak written"
        fi
    fi
}

# mdnsd for the hotspot (seen in the car 2026-11-22: without a wired iPhone the factory never starts mdnsd, wlcp-bonjour then fails
# with -65563 and the phone never finds the receiver). Started like the factory restartMdnsd (dio_manager.json: same binary, env
# MDNS_DIRECTLINK_IFACE + probe count 0, no arguments; mdnsd puts itself in the background and writes $MDNSD_DIR/mdnsd.pid), only
# with uap0 instead of carplay0. Called from the loop, and it starts one only when all of these hold (car 2026-11-22: the old guard
# started mdnsd while a wired session or dio_manager's teardown after the unplug was still running; dio_manager then hung and the
# screen stayed black for 14 s):
#   - airplayd says state=listening (not yielded to the cable, not idle); after a yield to the cable (an "episode", from the yield
#     until the guard starts mdnsd again) MDNSD_QUIET (3) rounds after the process list first showed NO dio_manager and no mdnsd
#     of any kind again (g_md_episode keeps a pidin going every round meanwhile), or, when dio_manager was never seen in that
#     episode, 3 rounds after listening again; nothing while dio_manager runs; an unknown process list never starts anything;
#   - no mdnsd runs at all: neither the one of the pid file nor any other process named mdnsd (dio_manager starts its own);
#   - dio_manager does not run (the factory wired receiver runs only around a wired session and ends after it);
#   - no kill switch MDNSD_DISABLED.
# After it started one that replaces an earlier mdnsd (one was seen alive before), a wlcp-bonjour that has run for 3 s or more is
# restarted at once (stop here, the loop starts it in the next
# round), so the advertisement lives in the new daemon instead of a connection to the old one (car 2026-11-22: registered in a gone
# daemon after the cable); a younger one is still in its own first retries (1 s, 2 s) and finds the new daemon by itself.
#
# The process list (review 2026-11-22: a pidin that failed or was missing counted as "no mdnsd, no dio_manager", and pidin had no
# time limit): g_pi_start runs "pidin -f an" in the background into $PIF, g_pi_poll (every round) collects it: PI_RES=ok with
# PI_MD / PI_DIO (how many processes have the program name mdnsd / dio_manager) only when pidin ended with status 0 and its list
# shows this guard's own pid; else PI_RES=unknown (one log line per kind, until it answers again). A pidin that runs PIDIN_MAX
# rounds gets SIGTERM, SIGKILL 2 rounds later, and none is started for 30 rounds after that. pidin is found like the card's
# wt_find_path: on PATH, else in /proc/boot, /bin, /usr/bin, /sbin, /usr/sbin.
g_pi_warn() {   # KEY TEXT: TEXT into the log when KEY is not the last warning
    test "$PI_WARN" = "$1" && return 0
    PI_WARN=$1
    glog "$2"
}
g_pi_find() {
    case "$PIDIN" in
        /*) test -x "$PIDIN" && PI_BIN=$PIDIN ;;
        *) if type $PIDIN >/dev/null 2>&1; then PI_BIN=$PIDIN
           else for _i_d in /proc/boot /bin /usr/bin /sbin /usr/sbin; do test -x $_i_d/$PIDIN && { PI_BIN=$_i_d/$PIDIN; break; }; done; fi ;;
    esac
    test -n "$PI_BIN"
}
g_pi_start() {
    test -n "$PI_PID" && return 0
    test $T -ge $PI_NEXT || return 0
    if test -z "$PI_BIN" && ! g_pi_find; then
        g_pi_warn nobin "pidin not found (PATH, /proc/boot, /bin, /usr/bin, /sbin, /usr/sbin): the process list is unknown, mdnsd is not started"
        PI_RES=unknown
        PI_RT=$T
        PI_NEXT=$((T + 60))
        return 0
    fi
    rm -f $PIF 2>/dev/null
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $PI_BIN -f an ) </dev/null >$PIF 2>/dev/null &
    PI_PID=$!
    PI_T=$T
    PI_KILL=
}
g_pi_poll() {
    test -n "$PI_PID" || return 0
    if kill -0 $PI_PID 2>/dev/null; then
        test $((T - PI_T)) -lt $PIDIN_MAX && return 0
        if test -z "$PI_KILL"; then
            kill $PI_PID 2>/dev/null
            PI_KILL=$T
            PI_RES=unknown
            PI_RT=$T
            PI_NEXT=$((T + 30))
            g_pi_warn slow "pidin pid $PI_PID gave no answer within $PIDIN_MAX s: the process list is unknown, mdnsd is not started (SIGTERM to that pidin)"
            return 0
        fi
        test $((T - PI_KILL)) -lt 2 && return 0
        kill -9 $PI_PID 2>/dev/null
        if test $((T - PI_KILL)) -ge $((2 + STOPW)); then
            glog "pidin pid $PI_PID does not end (not even after SIGKILL): left as it is"
            PI_PID=
            PI_KILL=
            rm -f $PIF 2>/dev/null
        fi
        return 0
    fi
    wait $PI_PID 2>/dev/null
    _p_s=$?
    PI_PID=
    if test -n "$PI_KILL"; then PI_KILL=; rm -f $PIF 2>/dev/null; return 0; fi
    PI_RES=unknown
    PI_RT=$T
    if test $_p_s != 0; then
        rm -f $PIF 2>/dev/null
        g_pi_warn fail "pidin failed (exit status $_p_s): the process list is unknown, mdnsd is not started"
        return 0
    fi
    _p_r=
    awk -v g=$GP '$1 == g { s = 1 } { k = split($2, a, "/"); if (a[k] == "mdnsd") { m++; l = l $1 "," } if (a[k] == "dio_manager") d++ }
        END { print (s ? "ok" : "noself"), m + 0, d + 0, "," l }' $PIF > $PIF.r 2>/dev/null && read _p_r < $PIF.r
    rm -f $PIF $PIF.r 2>/dev/null
    set -- $_p_r
    if test "$1" != ok; then
        g_pi_warn noself "pidin's list does not show this guard (pid $GP): the process list is unknown, mdnsd is not started"
        return 0
    fi
    PI_RES=ok
    PI_MD=$2
    PI_DIO=$3
    PI_MDP=${4:-,}
    PI_SEQ=$((PI_SEQ + 1))
    test -n "$PI_WARN" && glog "pidin answers again (its list shows this guard)"
    PI_WARN=
}
# g_pi_sync: a fresh process list now (at the guard's end), at most PIDIN_MAX + STOPW + 3 rounds; PI_RES empty or unknown: not known
g_pi_sync() {
    PI_RES=
    PI_NEXT=0
    g_pi_start
    _y_i=0
    while test -n "$PI_PID" && test $_y_i -lt $((PIDIN_MAX + STOPW + 3)); do
        sleep $TICK 2>/dev/null || sleep $TICK 2>/dev/null
        T=$((T + 1))
        _y_i=$((_y_i + 1))
        g_pi_poll
    done
}
# g_md_mine: the mdnsd the guard started (mdnsd puts itself in the background, so $! is not its pid) is the pid its own pid file names
# AND that the process list of a round shows with the program name mdnsd, both within 10 + PIDIN_MAX rounds after that start (a new
# pidin is started when needed). Not adopted for this start once the pid file vanished or names another pid after the candidate
# appeared, or the candidate is gone. Only the adopted pid is ever stopped by the guard (g_md_stop).
g_md_mine() {
    test -n "$MD_T" && test -z "$MD_MINE" && test -z "$MD_GIVE" || return 0
    test $((T - MD_T)) -le $((10 + PIDIN_MAX)) || return 0
    _d_p=
    test -r $MDNSD_DIR/mdnsd.pid && read _d_p < $MDNSD_DIR/mdnsd.pid 2>/dev/null
    case "$_d_p" in *[!0-9]*) _d_p= ;; esac
    if test -z "$MD_CAND"; then
        test -n "$_d_p" && test "$_d_p" != "$MD_OLD" && kill -0 $_d_p 2>/dev/null || return 0
        MD_CAND=$_d_p
        MD_CSEQ=$PI_SEQ
    elif test "$_d_p" != "$MD_CAND" || ! kill -0 $MD_CAND 2>/dev/null; then
        MD_GIVE=1
        glog "mdnsd pid $MD_CAND (pid file) was not confirmed by the process list before its pid file changed or it ended: not adopted, never stopped by the guard"
        return 0
    fi
    if test "$PI_SEQ" != "$MD_CSEQ"; then
        MD_CSEQ=$PI_SEQ
        case "$PI_MDP" in
            *,$MD_CAND,*)
                MD_MINE=$MD_CAND
                glog "mdnsd pid $MD_MINE is the one the guard started (its pid file, and the process list shows it as mdnsd): stopped when the guard ends, unless dio_manager runs then"
                return 0 ;;
        esac
    fi
    g_pi_start
}
# g_md_stop: at the guard's end, the mdnsd it started, only when its pid file still names it, it runs, and the process list is known
# and shows no dio_manager (a wired session or its end may use it)
g_md_stop() {
    test -n "$MD_MINE" || return 0
    _d_p=
    test -r $MDNSD_DIR/mdnsd.pid && read _d_p < $MDNSD_DIR/mdnsd.pid 2>/dev/null
    if test "$_d_p" != "$MD_MINE" || ! kill -0 $MD_MINE 2>/dev/null; then
        glog "mdnsd pid $MD_MINE (started by the guard) no longer runs or its pid file names another: left alone"
        return 0
    fi
    g_pi_sync
    if test "$PI_RES" != ok; then glog "mdnsd pid $MD_MINE (started by the guard): the process list is unknown: left running"; return 0; fi
    if test "$PI_DIO" != 0; then glog "mdnsd pid $MD_MINE (started by the guard): dio_manager runs: left running"; return 0; fi
    kill $MD_MINE 2>/dev/null
    _d_i=0
    while kill -0 $MD_MINE 2>/dev/null && test $_d_i -lt $STOPW; do sleep $TICK 2>/dev/null; _d_i=$((_d_i + 1)); done
    if kill -0 $MD_MINE 2>/dev/null; then glog "mdnsd pid $MD_MINE (started by the guard): SIGTERM sent, it still runs: left"
    else glog "mdnsd pid $MD_MINE (started by the guard) stopped (SIGTERM; no dio_manager runs)"; fi
}
g_mdnsd() {
    test -e $MDNSD_OFF && return 0
    test -x $MDNSD_BIN || { test -n "$MD_WARNED" || glog "mdnsd: $MDNSD_BIN not found"; MD_WARNED=1; return 0; }
    _m_p=
    test -r $MDNSD_DIR/mdnsd.pid && read _m_p < $MDNSD_DIR/mdnsd.pid 2>/dev/null
    case "$_m_p" in ""|*[!0-9]*) ;; *) kill -0 $_m_p 2>/dev/null && { MD_SEEN=1; return 0; } ;; esac
    # one start, then 10 rounds for it to put itself in the background and write its pid file
    test -n "$MD_T" && test $((T - MD_T)) -lt 10 && return 0
    # the process list of this round or the last one (else a new pidin, its answer is read in a later round); unknown: nothing
    if test -z "$PI_RES" || test $((T - PI_RT)) -gt 1; then
        PI_RES=
        g_pi_start
        return 0
    fi
    _m_r=$PI_RES
    PI_RES=
    test "$_m_r" = ok || return 0
    test "$PI_MD" = 0 || { MD_SEEN=1; return 0; }
    if test "$PI_DIO" != 0; then
        test -n "$MD_DIO" || glog "mdnsd: none runs, but dio_manager does (wired session or its end): not started now"
        MD_DIO=1
        return 0
    fi
    MD_DIO=
    mkdir -p $MDNSD_DIR 2>/dev/null; chmod a+w $MDNSD_DIR 2>/dev/null
    MD_OLD=$_m_p
    MD_MINE=
    MD_CAND=
    MD_GIVE=
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; MDNS_DIRECTLINK_IFACE=uap0 mDNSPlatformDefaultProbeCountForTypeUnique=0; \
      export MDNS_DIRECTLINK_IFACE mDNSPlatformDefaultProbeCountForTypeUnique; exec $MDNSD_BIN ) </dev/null >/dev/null 2>&1 &
    MD_T=$T
    MD_EP=
    glog "mdnsd started for the hotspot (uap0; none was running, no dio_manager, receiver listening for $((T - ap_LT)) s)"
    if test -n "$MD_SEEN" && test -n "$bj_PID" && kill -0 $bj_PID 2>/dev/null && test $((T - bj_T0)) -ge 3; then
        g_stop "mdnsd started: register again in the new daemon" bj
        bj_NEXT=$T
    fi
    MD_SEEN=1
}
# g_md_episode: while an episode is open (from a yield to the cable until the guard starts mdnsd again) a process list is taken every
# round (one pidin at a time; none while the mdnsd of the pid file runs: nothing to start then, and no fork) to see when dio_manager
# is gone: MD_DSEEN = dio_manager was seen in this episode, MD_GONE = the round in which a list first showed no dio_manager and no
# mdnsd of any kind again (a later list with either one clears it again)
g_md_episode() {
    test -n "$MD_EP" || return 0
    if test "$PI_SEQ" != "$MD_ESEQ"; then
        MD_ESEQ=$PI_SEQ
        if test "$PI_DIO" != 0; then MD_DSEEN=1; MD_GONE=
        elif test "$PI_MD" != 0; then MD_GONE=
        elif test -n "$MD_DSEEN" && test -z "$MD_GONE"; then
            MD_GONE=$T
            glog "mdnsd: dio_manager and every mdnsd are gone after the cable (process list): mdnsd may start in $MDNSD_QUIET rounds"
        fi
    fi
    _e_p=
    test -r $MDNSD_DIR/mdnsd.pid && read _e_p < $MDNSD_DIR/mdnsd.pid 2>/dev/null
    case "$_e_p" in ""|*[!0-9]*) ;; *) kill -0 $_e_p 2>/dev/null && return 0 ;; esac
    g_pi_start
}
# g_mdnsd_due: true when g_mdnsd may look at starting one (see above)
g_mdnsd_due() {
    test "$ap_GS" = listening || return 1
    if test -n "$MD_EP" && test -n "$MD_DSEEN"; then
        test -n "$MD_GONE" && test $((T - MD_GONE)) -ge $MDNSD_QUIET
    else
        test $((T - ap_LT)) -ge $ap_MDW
    fi
}

# kern.sbmax caps every socket buffer; airplayd asks for 768 KB on its audio sockets (udp_rcvbuf): raised to 1 MB when lower,
# until the next restart (seen on another receiver: default buffers lost music packets). No sysctl or an unreadable value: one line.
g_sbmax() {
    if ! type $SYSCTL >/dev/null 2>&1; then glog "kern.sbmax: no sysctl on this unit, left as it is"; return 0; fi
    _b_v=`$SYSCTL -n kern.sbmax 2>/dev/null`
    case "$_b_v" in
        ""|*[!0-9]*) glog "kern.sbmax: cannot read it, left as it is"; return 0 ;;
    esac
    test $_b_v -ge $SBMAX && return 0
    if $SYSCTL -w kern.sbmax=$SBMAX >/dev/null 2>&1; then glog "kern.sbmax: $_b_v raised to $SBMAX"
    else glog "kern.sbmax: $_b_v, raising to $SBMAX failed"; fi
}

# g_ended C: daemon C is gone: reap it, count the end, latch or schedule the restart
# (never a wait on a live pid: one that is still there after SIGKILL is held as stuck, see g_stuck)
g_ended() {
    eval "_e_n=\$${1}_NAME _e_p=\$${1}_PID _e_t0=\$${1}_T0 _e_b=\$${1}_B _e_cr=\$${1}_CR"
    _e_up=$((T - _e_t0))
    _e_w=
    if kill -0 $_e_p 2>/dev/null; then
        _e_s="none, it does not end"
        eval "${1}_STUCK=$_e_p"
        _e_w=" (not before pid $_e_p is gone)"
        glog "$_e_n pid $_e_p does not end, not even after SIGKILL (a hung resource manager?): not waited for; $_e_n is not started again while that pid lives"
    else
        wait $_e_p 2>/dev/null
        _e_s=$?
        stale_pid $_e_n $_e_p
    fi
    _e_new=
    _e_k=0
    for _e_x in $_e_cr $T; do
        if test $((T - _e_x)) -lt $LATCH_T; then _e_new="$_e_new $_e_x"; _e_k=$((_e_k + 1)); fi
    done
    eval "${1}_PID= ${1}_CR=\"\$_e_new\""
    if test $_e_k -ge $LATCH_N; then
        eval "${1}_LATCH=yes"
        glog "LATCHED: $_e_n ended $_e_k times within $LATCH_T s (the last one pid $_e_p, exit status $_e_s, after $_e_up s): it is not started again until the button WL Reset Wireless CarPlay, the HMI reset request or the next boot"
    else
        eval "${1}_NEXT=$((T + _e_b))"
        glog "$_e_n pid $_e_p ended (exit status $_e_s, after $_e_up s; $_e_k ends within $LATCH_T s): restart in $_e_b s$_e_w"
        _e_b=$((_e_b * 2))
        test $_e_b -gt $BMAX && _e_b=$BMAX
        eval "${1}_B=$_e_b"
    fi
    DIRTY=1
}

# g_hb C: the hang watchdog of daemon C (see the head of this file); called while its pid is alive. wlcpd and wlcp-bonjour are
# judged only once their heartbeat was seen after this start (an older binary without a heartbeat is never killed for it).
g_hb() {
    eval "_h_n=\$${1}_NAME _h_p=\$${1}_PID _h_o=\$${1}_HBV _h_t=\$${1}_HBT _h_ok=\$${1}_HBOK"
    _h_v=
    test -r $R/$_h_n.hb && read _h_v < $R/$_h_n.hb
    if test -n "$_h_v" && test "$_h_v" != "$_h_o"; then
        eval "${1}_HBV=\$_h_v ${1}_HBT=$T ${1}_HBOK=yes"
        return 0
    fi
    _h_lim=$HB_MAX
    if test "$_h_ok" != yes; then
        test "$1" = ap || return 0
        _h_lim=$HB_FIRST
    fi
    test $((T - _h_t)) -lt $_h_lim && return 0
    glog "$_h_n pid $_h_p: no heartbeat for $((T - _h_t)) s (its main loop hangs): SIGTERM, SIGKILL after $STOPW s; counted as an end"
    kill $_h_p 2>/dev/null
    _h_i=0
    while kill -0 $_h_p 2>/dev/null && test $_h_i -lt $STOPW; do
        sleep $TICK
        _h_i=$((_h_i + 1))
    done
    if kill -0 $_h_p 2>/dev/null; then
        kill -9 $_h_p 2>/dev/null
        glog "$_h_n pid $_h_p: SIGKILL (it did not end after SIGTERM)"
        sleep $TICK
    fi
    test "$1" = ap && gate_off
    g_ended $1
}

# g_stuck: every round, a stuck pid (see g_ended, g_stop) that is gone now is reaped; its daemon may start again
g_stuck() {
    for _u_c in wd ap bj; do
        eval "_u_p=\$${_u_c}_STUCK _u_n=\$${_u_c}_NAME"
        test -n "$_u_p" || continue
        kill -0 $_u_p 2>/dev/null && continue
        wait $_u_p 2>/dev/null
        stale_pid $_u_n $_u_p
        eval "${_u_c}_STUCK="
        glog "$_u_n pid $_u_p (it did not end after SIGKILL) is gone now: $_u_n may start again"
        DIRTY=1
    done
}

# g_check C: one round for daemon C
g_check() {
    eval "_k_p=\$${1}_PID _k_l=\$${1}_LATCH _k_x=\$${1}_NEXT _k_t0=\$${1}_T0"
    if test -n "$_k_p"; then
        if kill -0 $_k_p 2>/dev/null; then
            test $((T - _k_t0)) -ge $STABLE_T && eval "${1}_B=1"
            g_hb $1
        else
            g_ended $1
        fi
    elif test $_k_l = no && test $T -ge $_k_x; then
        g_start $1
    fi
}

# g_gate: receiver-ready exactly while airplayd (the pid this guard started, alive) says state=listening in its receiver state
# file, every round for the whole run; in the Mac test mode at once; otherwise it goes
g_gate() {
    _gw=no
    _gwhy=
    if test "$MODE_WAS" = mac; then
        _gw=yes
        _gwhy="mode=mac"
    elif test "$MODE_WAS" = rx && test -n "$ap_PID"; then
        _gs=
        _gp=
        if test -r $RSTATE; then
            while read _gl; do
                case "$_gl" in
                    state=*) _gs=${_gl#state=} ;;
                    pid=*) _gp=${_gl#pid=} ;;
                esac
            done < $RSTATE
        fi
        test -n "$_gs" || _gs=none
        test "$_gp" = "$ap_PID" || _gs=none
        if test "$_gs" = listening && kill -0 $ap_PID 2>/dev/null; then
            _gw=yes
            _gwhy="mode=receiver airplayd=$ap_PID"
        fi
        if test "$_gs" != "$ap_GS"; then
            if test "$_gs" = yielded; then ap_YS=yes; MD_EP=1; MD_DSEEN=; MD_GONE=; MD_ESEQ=$PI_SEQ; fi
            if test "$_gs" = listening; then
                ap_LT=$T
                ap_MDW=0
                test $ap_YS = yes && ap_MDW=$MDNSD_QUIET
                ap_YS=no
            fi
            if test $_gw = yes; then
                glog "airplayd pid $ap_PID listens (receiver state listening): receiver-ready created (wlcpd may send CarPlayStartSession)"
            elif test "$ap_GS" = listening; then
                glog "airplayd pid $ap_PID receiver state $_gs: receiver-ready removed (wlcpd holds CarPlayStartSession)"
            fi
            ap_GS=$_gs
        fi
    fi
    if test $_gw = yes; then
        if test ! -e $GATE; then { echo "v=1 $_gwhy" > $GATE.new; } 2>/dev/null && mv -f $GATE.new $GATE 2>/dev/null; DIRTY=1; fi
    elif test -e $GATE; then
        gate_off
        glog "receiver-ready removed (the receiver does not listen)"
        DIRTY=1
    fi
}

# g_stop REASON C...: SIGTERM to every running one, wait up to STOPW rounds, then SIGKILL; their records go. One that is still
# there after SIGKILL is not waited for (held as stuck, see g_stuck; its pid files stay for the card and the wrapper)
g_stop() {
    _t_r=$1
    shift
    _t_any=no
    for _t_c in "$@"; do
        eval "_t_p=\$${_t_c}_PID"
        test -n "$_t_p" && kill -0 $_t_p 2>/dev/null && kill $_t_p 2>/dev/null && _t_any=yes
    done
    _t_i=0
    while test $_t_any = yes && test $_t_i -lt $STOPW; do
        sleep $TICK
        _t_i=$((_t_i + 1))
        _t_any=no
        for _t_c in "$@"; do
            eval "_t_p=\$${_t_c}_PID"
            test -n "$_t_p" && kill -0 $_t_p 2>/dev/null && _t_any=yes
        done
    done
    for _t_c in "$@"; do
        eval "_t_p=\$${_t_c}_PID _t_n=\$${_t_c}_NAME"
        test -n "$_t_p" || continue
        _t_how="ended after SIGTERM"
        if kill -0 $_t_p 2>/dev/null; then
            kill -9 $_t_p 2>/dev/null
            _t_how="SIGKILL after $STOPW s"
            sleep $TICK
        fi
        if kill -0 $_t_p 2>/dev/null; then
            _t_how="$_t_how, it does NOT end (not waited for; $_t_n is not started again while that pid lives)"
            eval "${_t_c}_STUCK=$_t_p"
        else
            wait $_t_p 2>/dev/null
            stale_pid $_t_n $_t_p
        fi
        glog "$_t_n pid $_t_p stopped ($_t_r): $_t_how"
        eval "${_t_c}_PID="
    done
    DIRTY=1
}

g_state() {
    { echo "v=1"
      echo "guard=running pid=$$ t=$T"
      g_rxwhy; if test -z "$RX_TXT"; then echo "receiver=enabled"; else echo "receiver=disabled ($RX_TXT)"; fi
      echo "mode=${MODE_WAS:-none}"
      if test -e $GATE; then echo "receiver-ready=yes"; else echo "receiver-ready=no"; fi
      echo "firewall=${FW_NOTE:-none}"
      for _y_c in wd ap bj; do
          eval "_y_n=\$${_y_c}_NAME _y_p=\$${_y_c}_PID _y_s=\$${_y_c}_ST _y_l=\$${_y_c}_LATCH _y_m=\$${_y_c}_MISS _y_k=\$${_y_c}_STUCK"
          echo "$_y_n pid=${_y_p:-none} starts=$_y_s latched=$_y_l missing=$_y_m${_y_k:+ stuck=$_y_k}"
      done; } > $GSTATE.new 2>/dev/null && mv -f $GSTATE.new $GSTATE 2>/dev/null
    DIRTY=0
}

# g_fw_end: after "wlcp-fw.sh close", the watcher this guard started must be gone; it is never waited for while it lives (a close
# that could not run would leave both waiting for each other): FWW_MAX rounds, then SIGTERM (the watcher ends without loading
# anything), STOPW rounds, SIGKILL; reaped only once it is gone
g_fw_end() {
    _w_i=0
    while kill -0 $FW_PID 2>/dev/null && test $_w_i -lt $FWW_MAX; do sleep $TICK 2>/dev/null || sleep $TICK 2>/dev/null; _w_i=$((_w_i + 1)); done
    if kill -0 $FW_PID 2>/dev/null; then
        kill $FW_PID 2>/dev/null
        _w_i=0
        while kill -0 $FW_PID 2>/dev/null && test $_w_i -lt $STOPW; do sleep $TICK 2>/dev/null || sleep $TICK 2>/dev/null; _w_i=$((_w_i + 1)); done
        kill -0 $FW_PID 2>/dev/null && { kill -9 $FW_PID 2>/dev/null; sleep $TICK 2>/dev/null; }
        if kill -0 $FW_PID 2>/dev/null; then
            glog "wlcp-fw.sh pid $FW_PID did not end within $FWW_MAX s, nor after SIGTERM and SIGKILL: not waited for (the hotspot firewall may stay open until the next restart)"
            return 0
        fi
        glog "wlcp-fw.sh pid $FW_PID did not end within $FWW_MAX s: ended by a signal (the hotspot firewall may stay open until the next restart; fw-watch.log)"
    fi
    wait $FW_PID 2>/dev/null
}

# dnsmasq authoritative on the hotspot (2026-12-17; work/reviews/first-session-10s-20261217.md; default ON, kill switch
# DNSMASQ_AUTH_OFF, the card's "switch dnsmasq-auth"). After a unit start the iPhone joins the
# remembered hotspot by itself and asks for its old address (DHCP INIT-REBOOT). The factory dnsmasq keeps its leases in
# /ramdisk/dnsmasq.leases (lost at every start) and is not authoritative, so it stays silent (RFC 2131); after ~9 s the phone drops
# its address with every TCP connection (the AirPlay session being set up), then asks again (DISCOVER). "dhcp-authoritative" makes
# dnsmasq answer at once (ACK for a free address of its range, NAK for a wrong one). The factory /etc/dnsmasq.conf ends with
# "conf-file=/tmp/dnsmasq.sdis.conf" (startup.sh touches it, the SDIS feature of the connection manager writes dhcp-host lines into
# it), and dnsmasq reads its config only when it starts (SIGHUP does not re-read it). So, once per unit start (RAM marker
# dnsmasq-auth), as early as possible in the guard's run (the guard starts with btstack at ~10-15 s of uptime, the phone joins at
# ~20 s): while the receiver may run (mode rx or mac) and DNSMASQ_AUTH_OFF is absent, "pidin -p dnsmasq arg" (the factory
# restart_dnsmasq.sh's own query; in the background, ended after PIDIN_MAX rounds) must show exactly ONE dnsmasq server (its child
# that runs the dhcp-script is not counted, see DA_AWK), started without arguments (the factory start of startup.sh; the ULP start
# "-C /etc/dnsmasq_ulp.conf" or several servers: left untouched, one line; an unreadable list: asked again). When the include has no "dhcp-authoritative" line, that one line is appended IN PLACE (">>": the include keeps
# its inode, owner and mode; a copy of the old content in dnsmasq-auth.orig) and read back, and dnsmasq is restarted the factory way
# minus its destructive parts: no deauthentication of stations, the lease file kept (dnsmasq reads it at its start): SIGTERM to that
# one pid, SIGKILL after DA_TERMW rounds, then /eso/bin/apps/dnsmasq without arguments (it puts itself in the background), with the
# guard's start environment (no preload) and stdin/stdout/stderr on /dev/null. The new one must show in the list within DA_VERW
# rounds; else the include is put back as it was (in place: cp of .orig onto it), dnsmasq is started once more and a WARNING line
# says so (dnsmasq is the radio's DNS too: never left down; a second dnsmasq next to a running one cannot bind its ports and ends).
# Races with the connection manager (it may rewrite the include and restart dnsmasq at any time): an append whose line is gone when
# read back is not followed by a restart (the include left as that writer made it; looked at again, at most DA_RACEMAX times); a
# SIGTERM that fails (the pid ended meanwhile) starts nothing: the list is read again; a new dnsmasq seen in the check whose include
# lost the line again is handled like a restart by the unit (redo, below), with a log line that says so.
# Only early in the unit start (L2 of the review): the first restart is done only while this guard is within its first DA_LATE rounds
# and no earlier guard ran in this unit start (wlcp-guard.state existed when this guard started: DA_LATER); later one line "too late
# in this unit start: left factory" and nothing else (a restart then could cut a running session's DHCP/DNS for a second; the next
# unit start is early again). A dnsmasq that is not running (yet) is looked for every DA_INT rounds for DA_WAIT rounds, never started
# by the guard. Then every DA_WATCH rounds one kill -0 on the pid left running: when it is gone (the connection manager's
# restart_dnsmasq.sh after an SDIS change, which may have rewritten the include without our line) the list is read again; a new
# factory dnsmasq without the line gets it again and is restarted (at most DA_REDO times per unit start, at any time: the unit has
# just restarted it anyway), one with the line is only adopted. The marker (v=1, state=ok|failed, pid, redo; state=ok always with the
# pid of a dnsmasq seen running) carries this over a guard restart. dnsmasq-auth.restarting (the old pid, then its children) exists from the SIGTERM
# until the new dnsmasq was seen: a guard that stops during the restart starts dnsmasq and checks it before it ends; the orphan watch
# (the guard died) starts it blindly; a guard that finds the file at its start (an earlier guard died and its orphan watch did not
# run) starts dnsmasq once and checks it, if none runs (this also with DNSMASQ_AUTH_OFF or the receiver off: it only undoes our own
# half-done restart; the old pid alone in the list but gone when looked at counts as none; the old pid still running gets SIGTERM,
# SIGKILL after DA_TERMW rounds, then the start and the check). No restore when WL stops or the switch is set: an authoritative server is the right setting for the radio's
# own hotspot, where dnsmasq is the only DHCP server and all addresses are its own; the next unit start is the factory state anyway
# (/tmp and /ramdisk are RAM), so DNSMASQ_AUTH_OFF acts from the next unit start.
DNSMASQ_BIN=/eso/bin/apps/dnsmasq
SDISF=/tmp/dnsmasq.sdis.conf
DA_OFF=$P/DNSMASQ_AUTH_OFF
DAM=$R/dnsmasq-auth
DAQ=$R/dnsmasq-auth.pidin
DAO=$R/dnsmasq-auth.orig
DAR=$R/dnsmasq-auth.restarting
DA_LINE=dhcp-authoritative
DA_WAIT=60
DA_INT=2
DA_TERMW=3
DA_VERW=10
DA_FVERW=6
DA_WATCH=10
DA_REDO=3
DA_LATE=120
DA_RACEMAX=3
DA_MANYMAX=3
DA_ST=new
DA_FOR=first
DA_RF=
DA_T0=0
DA_T=0
DA_NEXT=0
DA_QPID=
DA_QK=arg
DA_K=
DA_KIDS=
DA_QT=0
DA_MANY=0
DA_R=
DA_N=0
DA_P=
DA_A=
DA_OLD=
DA_PID=
DA_SP=
DA_TRY=0
DA_REDOS=0
DA_RACES=0
DA_SAY=
DA_HAS=
DA_NOLF=
DA_SX=
DA_LATER=
# the program of the list(s): "unknown" without the header line of pidin, else "ok <servers> <pid or -> <its children a,b or -> <arguments of the last one>".
# One hotspot dnsmasq = two processes (car 2026-12-23): the server and its child, which runs the dhcp-script of /etc/dnsmasq.conf. So
# more than one process: "more" (da_query then appends "pidin -p dnsmasq family": pid name sid pgrp ppid ...), and only those whose
# parent is not a dnsmasq are servers. A process without a line there, or one server that is not a child of pid 1 (still on its way
# to the background): "unknown", asked again. IG = ",pid,pid,": children known from an earlier list (DA_KIDS) and our own start
# process (DA_SP, in the foreground until the server runs in the background), left out: such a child
# outlives its server while its script runs (lease_changed.sh sleeps 3.5 s) and must not be taken for the new server.
DA_AWK='$1 == "pid" { h = 1; f = 0; for (i = 3; i <= NF; i++) if ($i == "ppid") { f = i; F = 1 } next }
    $1 ~ /^[0-9]+$/ { k = split($2, a, "/"); if (a[k] != "dnsmasq" || index(IG, "," $1 ",")) next
        if (f) { par[$1] = $f; next }
        n++; q[n] = $1; is[$1] = 1; s = ""; for (i = 3; i <= NF; i++) s = s (i > 3 ? " " : "") $i; arg[n] = s }
    END { if (!h) { print "unknown"; exit }
        if (n < 2) { print "ok", n + 0, (n ? q[1] : "-"), "-", arg[1]; exit }
        if (!F) { print "more"; exit }
        for (i = 1; i <= n; i++) { if (par[q[i]] == "") { print "unknown"; exit } if (!(par[q[i]] in is)) { m++; r = i } }
        if (!m || (m == 1 && par[q[r]] != 1)) { print "unknown"; exit }
        c = ""; if (m == 1) for (i = 1; i <= n; i++) if (i != r) c = c (c == "" ? "" : ",") q[i]
        print "ok", m, (m == 1 ? q[r] : "-"), (c == "" ? "-" : c), arg[r] }'
da_say() { test "$1" = "$DA_SAY" && return 0; DA_SAY=$1; glog "dnsmasq: $2"; }
da_mark() {   # STATE: the RAM marker
    { echo "v=1"; echo "state=$1"; echo "pid=$DA_PID"; echo "redo=$DA_REDOS"; } > $DAM.new 2>/dev/null && mv -f $DAM.new $DAM 2>/dev/null \
        || glog "dnsmasq: the marker $DAM could not be written (a restarted guard would do it once more)"
}
da_qcancel() { test -n "$DA_QPID" && kill -9 $DA_QPID 2>/dev/null; DA_QPID=; rm -f $DAQ 2>/dev/null; }
# da_kids: the children of the server of the last list are remembered; all forgotten once none of them runs (their pids may come back)
da_kids() {
    test -n "$DA_K" && DA_KIDS=$DA_KIDS${DA_KIDS:+,}$DA_K
    DA_K=
    test -n "$DA_KIDS" || return 0
    _k_i=$IFS
    IFS=,
    set -- $DA_KIDS
    IFS=$_k_i
    for _k_p in "$@"; do kill -0 $_k_p 2>/dev/null && return 0; done
    DA_KIDS=
}
# da_qrun: one pidin list (arg or family) in the background, added to DAQ
da_qrun() {
    DA_QK=$1
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $PI_BIN -p dnsmasq $1 ) </dev/null >>$DAQ 2>/dev/null &
    DA_QPID=$!
    DA_QT=$T
}
# da_query: true when a list was read in this call (DA_R = ok|unknown, DA_N, DA_P, DA_A); otherwise starts one when due
da_query() {
    if test -z "$DA_QPID"; then
        test $T -ge $DA_NEXT || return 1
        if test -z "$PI_BIN" && ! g_pi_find; then DA_R=unknown; DA_N=0; DA_P=; DA_A=; return 0; fi
        rm -f $DAQ 2>/dev/null
        da_kids
        da_qrun arg
        return 1
    fi
    if kill -0 $DA_QPID 2>/dev/null; then
        test $((T - DA_QT)) -lt $PIDIN_MAX && return 1
        da_qcancel
        DA_R=unknown; DA_N=0; DA_P=; DA_A=
        return 0
    fi
    wait $DA_QPID 2>/dev/null
    DA_QPID=
    _q_r=`awk -v IG=",$DA_KIDS,$DA_SP," "$DA_AWK" $DAQ 2>/dev/null`
    if test "$_q_r" = more; then
        if test $DA_QK = arg; then da_qrun family; return 1; fi
        _q_r=unknown   # no usable family list
    fi
    rm -f $DAQ 2>/dev/null
    set -f
    set -- $_q_r
    set +f
    DA_R=unknown; DA_N=0; DA_P=; DA_A=; DA_K=
    test "$1" = ok || return 0
    DA_R=ok; DA_N=$2; DA_P=$3; DA_K=$4; shift 4; DA_A="$*"
    test "$DA_P" = - && DA_P=
    test "$DA_K" = - && DA_K=
    return 0
}
# da_qsync: one list, waited for here (only as the guard stops; at most PIDIN_MAX rounds)
da_qsync() {
    da_qcancel
    DA_NEXT=0
    while ! da_query; do sleep $TICK 2>/dev/null; T=$((T + 1)); done
}
# da_scan: DA_HAS = 1 when the include has the line, DA_NOLF = 1 when its last line has no LF; false when it exists but cannot be read
# or is longer than 4096 lines (builtins only)
da_scan() {
    DA_HAS=; DA_NOLF=
    test -e $SDISF || return 0
    test -r $SDISF || return 1
    _a_n=0
    _a_l=
    while :; do
        if IFS= read -r _a_l; then :; else test -n "$_a_l" || break; DA_NOLF=1; fi
        _a_n=$((_a_n + 1))
        test $_a_n -gt 4096 && return 1
        case "$_a_l" in "$DA_LINE"|"$DA_LINE "*|"$DA_LINE"[$CTL]*) DA_HAS=1 ;; esac
        _a_l=
        test -n "$DA_NOLF" && break
    done < $SDISF
    return 0
}
# da_write: the old content copied to DAO, the line appended in place (the include keeps its inode, owner and mode), read back.
# 0: the line is there; 1: not written (when the append itself failed the include is put back from DAO); 2: appended, but the line
# is gone when read back (the include rewritten meanwhile, e.g. by the connection manager: left as that writer made it)
da_write() {
    rm -f $DAO 2>/dev/null
    if test -e $SDISF; then cp $SDISF $DAO 2>/dev/null || return 1; else ( : > $DAO ) 2>/dev/null || return 1; fi
    if ! { { test -z "$DA_NOLF" || echo; echo "$DA_LINE"; } >> $SDISF; } 2>/dev/null; then da_restore; return 1; fi
    da_scan && test -n "$DA_HAS" && return 0
    return 2
}
# da_restore: the include as it was, in place (cp of DAO onto it: same inode, owner and mode)
da_restore() {
    test -r $DAO && cp $DAO $SDISF 2>/dev/null
}
da_start() {
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $DNSMASQ_BIN ) </dev/null >/dev/null 2>&1 &
    DA_SP=$!
    DA_SX=
    DA_TRY=$((DA_TRY + 1))
    DA_ST=verify
    DA_T=$T
    DA_NEXT=$((T + 1))
    glog "dnsmasq: $DNSMASQ_BIN started (no arguments, start $DA_TRY)"
}
# da_seen: the list shows the one new factory dnsmasq (not the old pid)
da_seen() { test "$DA_R" = ok && test "$DA_N" = 1 && test -z "$DA_A" && test "$DA_P" != "$DA_OLD"; }
da_vtext() {
    if test -n "$DA_SP" && ! kill -0 $DA_SP 2>/dev/null; then wait $DA_SP 2>/dev/null; DA_SX=$?; DA_SP=; fi
    _v_l="list: $DA_R, $DA_N running${DA_P:+, pid $DA_P}${DA_A:+, arguments $DA_A}; start exit status ${DA_SX:-unknown}"
}
# da_orph: a list while dnsmasq-auth.restarting of an earlier guard exists (DA_FOR = orphan; DA_RF: what follows)
da_orph() {
    # the old pid listed alone: still running -> taken over (the earlier guard may have died between writing the marker and its
    # SIGTERM, so SIGTERM first); listed but gone now (it ended after the list was read) -> "none runs" (the start below)
    _o_dead=
    if test "$DA_R" = ok && test "$DA_N" = 1 && test "$DA_P" = "$DA_OLD"; then
        if kill -0 $DA_OLD 2>/dev/null; then
            kill $DA_OLD 2>/dev/null
            glog "dnsmasq: the old pid $DA_OLD of that restart still runs (the earlier guard may have died before or after its SIGTERM): taken over (SIGTERM now, SIGKILL after $DA_TERMW s, then started and checked)"
            test "$DA_RF" = done && DA_REDOS=$DA_REDO
            DA_SAY=; DA_FOR=watch; DA_ST=term; DA_T=$T; DA_TRY=0
            return 0
        fi
        _o_dead=1
    fi
    if test "$DA_R" = ok && test "$DA_N" != 0 && test -z "$_o_dead"; then
        rm -f $DAR 2>/dev/null
        glog "dnsmasq: an earlier guard of this unit start died during its restart of dnsmasq (dnsmasq-auth.restarting, old pid $DA_OLD); $DA_N running now: none started"
        DA_SAY=
        if test "$DA_RF" = done; then DA_ST=done; else DA_FOR=$DA_RF; DA_ST=look; DA_NEXT=$((T + 1)); fi
        return 0
    fi
    if test "$DA_R" != ok && test $((T - DA_T0)) -lt $DA_VERW; then
        da_say unknown "pidin -p dnsmasq arg gave no usable list (an earlier guard died during its restart of dnsmasq): asked again in $DA_INT s"
        DA_NEXT=$((T + DA_INT))
        return 0
    fi
    if test -n "$_o_dead"; then _o_w="only its old pid was listed, gone now: none runs"; elif test "$DA_R" = ok; then _o_w="none runs"; else _o_w="the process list stays unusable"; fi
    glog "dnsmasq: an earlier guard of this unit start died during its restart of dnsmasq (dnsmasq-auth.restarting, old pid $DA_OLD) and $_o_w: started once (clean environment), then checked"
    test "$DA_RF" = done && DA_REDOS=$DA_REDO
    DA_SAY=
    DA_FOR=watch
    DA_TRY=0
    da_start
}
# da_found: a list in look (DA_FOR = first: the start of the run; watch: the pid left running is gone; orphan: see da_orph)
da_found() {
    if test "$DA_FOR" = orphan; then da_orph; return 0; fi
    if test "$DA_R" != ok; then
        da_say unknown "pidin -p dnsmasq arg gave no usable list: asked again in $DA_INT s (dnsmasq left as it is)"
        DA_NEXT=$((T + DA_INT))
        return 0
    fi
    if test "$DA_N" = 0; then
        if test "$DA_FOR" = watch; then
            da_say gone "dnsmasq pid ${DA_PID:-?} is gone and none runs: looked for again every $DA_WATCH s (WL never starts one)"
            DA_NEXT=$((T + DA_WATCH))
        elif test $((T - DA_T0)) -ge $DA_WAIT; then
            glog "dnsmasq: none runs $DA_WAIT s after the guard started: not started by WL, dhcp-authoritative not set"
            DA_ST=done
        else
            da_say none "none runs (yet): looked for every $DA_INT s for $DA_WAIT s (WL never starts one)"
            DA_NEXT=$((T + DA_INT))
        fi
        return 0
    fi
    if test "$DA_N" != 1; then
        # also for a moment while the unit restarts it (the child of the old server ends a little later): asked again first
        DA_MANY=$((DA_MANY + 1))
        if test $DA_MANY -lt $DA_MANYMAX; then DA_NEXT=$((T + DA_INT)); return 0; fi
        glog "dnsmasq: $DA_N servers run: left untouched, dhcp-authoritative not set"; DA_ST=done
        return 0
    fi
    DA_MANY=0
    if test -n "$DA_A"; then glog "dnsmasq pid $DA_P runs with arguments ($DA_A), not the factory hotspot start: left untouched"; DA_ST=done; return 0; fi
    DA_SAY=
    if ! da_scan; then glog "dnsmasq: $SDISF cannot be read: dnsmasq left untouched"; DA_ST=done; return 0; fi
    if test -n "$DA_HAS"; then
        if test "$DA_FOR" = watch; then glog "dnsmasq: pid $DA_P runs now (restarted by the unit), $DA_LINE still in $SDISF: watched"
        else glog "dnsmasq pid $DA_P: $DA_LINE is already in $SDISF: nothing to restart"; fi
        DA_PID=$DA_P; DA_ST=watch; DA_NEXT=$((T + DA_WATCH)); da_mark ok
        return 0
    fi
    if test "$DA_FOR" = watch; then
        if test $DA_REDOS -ge $DA_REDO; then
            glog "dnsmasq: pid $DA_P runs now (restarted by the unit) and $DA_LINE is gone from $SDISF again: already redone $DA_REDOS times in this unit start, left as it is"
            DA_PID=$DA_P; da_mark ok; DA_ST=done
            return 0
        fi
        DA_REDOS=$((DA_REDOS + 1))
        _f_w="pid $DA_P runs now (restarted by the unit, e.g. SDIS) and $DA_LINE is gone from $SDISF: redo $DA_REDOS of $DA_REDO"
    else
        if test -n "$DA_LATER" || test $T -ge $DA_LATE; then
            if test -n "$DA_LATER"; then _f_l="an earlier guard ran in this unit start"; else _f_l="guard round $T, restarts only before round $DA_LATE"; fi
            glog "dnsmasq pid $DA_P: too late in this unit start ($_f_l): left factory (no $DA_LINE, no restart)"
            DA_ST=done
            return 0
        fi
        _f_w="pid $DA_P (factory start, no arguments), $SDISF without $DA_LINE"
    fi
    da_write
    _f_r=$?
    if test $_f_r = 1; then glog "dnsmasq: $_f_w; $SDISF cannot be written: dnsmasq left untouched"; DA_ST=done; return 0; fi
    if test $_f_r = 2; then
        DA_RACES=$((DA_RACES + 1))
        if test $DA_RACES -ge $DA_RACEMAX; then
            glog "dnsmasq: $_f_w; $DA_LINE appended but gone when read back ($DA_RACES times in this guard: $SDISF is rewritten meanwhile): left as it is, not restarted"
            DA_ST=done
        else
            glog "dnsmasq: $_f_w; $DA_LINE appended but gone when read back ($SDISF rewritten meanwhile, the connection manager?): not restarted, looked at again in $DA_INT s"
            DA_ST=look; DA_NEXT=$((T + DA_INT))
        fi
        return 0
    fi
    DA_OLD=$DA_P
    da_kids
    { { echo "$DA_OLD"; echo "$DA_KIDS"; } > $DAR; } 2>/dev/null
    if ! kill $DA_OLD 2>/dev/null; then
        rm -f $DAR 2>/dev/null
        glog "dnsmasq: $_f_w: line appended in place (old content in $DAO), but SIGTERM to pid $DA_OLD failed (it ended meanwhile): no dnsmasq started, the list is read again in $DA_INT s"
        DA_ST=look; DA_NEXT=$((T + DA_INT))
        return 0
    fi
    DA_ST=term
    DA_T=$T
    DA_TRY=0
    glog "dnsmasq: $_f_w: line appended in place (old content in $DAO), SIGTERM to pid $DA_OLD to restart it (leases kept, no station deauthenticated)"
}
g_dnsauth() {
    case $DA_ST in
        done) return 0 ;;
        new|look|watch)
            # an earlier guard's half-done restart (dnsmasq-auth.restarting) is undone whatever the mode and the switch say
            if test "$DA_FOR" != orphan && { test $DA_ST != new || test ! -r $DAR; }; then
                if test "$M" = off; then da_qcancel; return 0; fi
                if test -e $DA_OFF; then da_qcancel; da_say off "DNSMASQ_AUTH_OFF: dnsmasq left as it is (no dhcp-authoritative)"; return 0; fi
                test "$DA_SAY" = off && DA_SAY=
            fi ;;
    esac
    case $DA_ST in
        new)
            if test ! -x $DNSMASQ_BIN; then glog "dnsmasq: $DNSMASQ_BIN not found: dhcp-authoritative not set"; DA_ST=done; return 0; fi
            DA_T0=$T; DA_NEXT=$T; DA_FOR=first; DA_ST=look; DA_RF=first
            if test -r $DAM; then
                _d_s=
                while read _d_l; do case "$_d_l" in state=*) _d_s=${_d_l#state=} ;; pid=*) DA_PID=${_d_l#pid=} ;; redo=*) DA_REDOS=${_d_l#redo=} ;; esac; done < $DAM
                case "$DA_PID" in *[!0-9]*) DA_PID= ;; esac
                case "$DA_REDOS" in ""|*[!0-9]*) DA_REDOS=$DA_REDO ;; esac
                if test "$_d_s" != ok; then
                    DA_RF=done
                    test -r $DAR || { glog "dnsmasq: an earlier guard of this unit start could not restart it ($DAM): not tried again"; DA_ST=done; return 0; }
                else
                    DA_RF=watch
                    glog "dnsmasq: already made authoritative in this unit start ($DAM, pid ${DA_PID:-unknown}): only watched"
                    DA_FOR=watch
                    if test -n "$DA_PID"; then DA_ST=watch; fi
                fi
            fi
            if test -r $DAR; then
                DA_OLD=
                { read DA_OLD; read DA_KIDS; } < $DAR
                case "$DA_OLD" in ""|*[!0-9]*) DA_OLD=none ;; esac
                case "$DA_KIDS" in *[!0-9,]*) DA_KIDS= ;; esac
                glog "dnsmasq: $DAR exists: an earlier guard of this unit start died during its restart of dnsmasq (old pid $DA_OLD): the list is read first"
                DA_FOR=orphan; DA_ST=look
            fi
            test $DA_ST = look && da_query && da_found ;;
        look) da_query && da_found ;;
        watch)
            test $T -ge $DA_NEXT || return 0
            DA_NEXT=$((T + DA_WATCH))
            kill -0 $DA_PID 2>/dev/null && return 0
            DA_FOR=watch; DA_ST=look; DA_NEXT=$T
            da_query && da_found ;;
        term|kill)
            if kill -0 $DA_OLD 2>/dev/null; then
                if test $DA_ST = term && test $((T - DA_T)) -ge $DA_TERMW; then
                    kill -9 $DA_OLD 2>/dev/null; DA_ST=kill; DA_T=$T
                    glog "dnsmasq pid $DA_OLD: SIGKILL (it did not end within $DA_TERMW s after SIGTERM)"
                elif test $DA_ST = kill && test $((T - DA_T)) -ge 2; then
                    glog "WARNING dnsmasq pid $DA_OLD does not end, not even after SIGKILL: no second one started ($SDISF keeps $DA_LINE)"
                    rm -f $DAR 2>/dev/null; DA_PID=$DA_OLD; da_mark failed; DA_ST=done
                fi
                return 0
            fi
            da_start ;;
        verify)
            da_query || return 0
            if da_seen; then
                rm -f $DAR 2>/dev/null
                DA_PID=$DA_P; DA_ST=watch; DA_NEXT=$((T + DA_WATCH)); da_mark ok
                if test $DA_TRY != 1; then glog "dnsmasq pid $DA_PID runs again (second start, the include as it was: not authoritative)"; return 0; fi
                if ! da_scan; then glog "dnsmasq pid $DA_PID runs again; $SDISF cannot be read now (authoritative or not: unknown): watched"; return 0; fi
                if test -n "$DA_HAS"; then glog "dnsmasq pid $DA_PID runs again, now authoritative ($DA_LINE in $SDISF)"; return 0; fi
                # the connection manager rewrote the include and restarted dnsmasq in parallel: handled like its restart (redo)
                glog "dnsmasq pid $DA_PID runs, but $DA_LINE is gone from $SDISF (rewritten meanwhile, the connection manager?): NOT authoritative; handled like a restart by the unit"
                DA_FOR=watch; DA_ST=look; DA_NEXT=$T
                return 0
            fi
            if test $((T - DA_T)) -lt $DA_VERW; then DA_NEXT=$((T + 1)); return 0; fi
            da_vtext
            if test $DA_TRY = 1; then
                if da_restore; then _v_r="$SDISF put back as it was"; else _v_r="$SDISF could NOT be put back"; fi
                glog "WARNING dnsmasq did not come back within $DA_VERW s after the restart ($_v_l): $_v_r, started once more"
                da_start
            else
                glog "WARNING dnsmasq still not seen $DA_VERW s after the second start ($_v_l): the radio's DNS and DHCP may be down until the next unit start"
                rm -f $DAR 2>/dev/null; DA_PID=; da_mark failed; DA_ST=done
            fi ;;
    esac
}
# da_fverify: the guard stops while its own start of dnsmasq is not checked yet: checked here (until DA_FVERW rounds after that start: the card waits 20 s for the guard to end);
# state=ok only with the pid seen, else the include put back and one more start (first start) and state=failed
da_fverify() {
    while :; do
        da_qsync
        if da_seen; then
            rm -f $DAR 2>/dev/null
            DA_PID=$DA_P; da_mark ok
            glog "dnsmasq pid $DA_PID runs (checked as the guard stops)"
            return 0
        fi
        test $((T - DA_T)) -ge $DA_FVERW && break
        sleep $TICK 2>/dev/null
        T=$((T + 1))
    done
    da_vtext
    if test $DA_TRY = 1; then
        if da_restore; then _v_r="$SDISF put back as it was"; else _v_r="$SDISF could NOT be put back"; fi
        ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $DNSMASQ_BIN ) </dev/null >/dev/null 2>&1 &
        glog "WARNING dnsmasq not seen $DA_FVERW s after its start (guard stopping; $_v_l): $_v_r, started once more (not checked: the guard ends)"
    else
        glog "WARNING dnsmasq still not seen $DA_FVERW s after the second start (guard stopping; $_v_l): the radio's DNS and DHCP may be down until the next unit start"
    fi
    rm -f $DAR 2>/dev/null; DA_PID=; da_mark failed
}
# da_finish: the guard stops (g_finish): never in the middle of the restart with dnsmasq down
da_finish() {
    da_qcancel
    case $DA_ST in
        look)
            if test "$DA_FOR" = orphan; then
                rm -f $DAR 2>/dev/null
                ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $DNSMASQ_BIN ) </dev/null >/dev/null 2>&1 &
                glog "dnsmasq: the guard stops before it checked the restart an earlier guard left half done: $DNSMASQ_BIN started (not checked; a second one next to a running one ends by itself)"
            fi ;;
        term|kill)
            _d_i=0
            while kill -0 $DA_OLD 2>/dev/null && test $_d_i -lt $DA_TERMW; do sleep $TICK 2>/dev/null; _d_i=$((_d_i + 1)); T=$((T + 1)); done
            kill -0 $DA_OLD 2>/dev/null && { kill -9 $DA_OLD 2>/dev/null; sleep $TICK 2>/dev/null; T=$((T + 1)); }
            if kill -0 $DA_OLD 2>/dev/null; then
                glog "WARNING dnsmasq pid $DA_OLD does not end (guard stopping): no second one started"
                rm -f $DAR 2>/dev/null; DA_PID=$DA_OLD; da_mark failed
                return 0
            fi
            glog "dnsmasq: the guard stops during its restart of dnsmasq: started before it ends, then checked"
            da_start
            da_fverify ;;
        verify) da_fverify ;;
    esac
}
# da_orphan: the orphan watch, while the restart marker exists (the guard died between SIGTERM and the check of the new dnsmasq)
da_orphan() {
    test -r $DAR || return 0
    _d_o=
    read _d_o < $DAR
    rm -f $DAR 2>/dev/null
    case "$_d_o" in ""|*[!0-9]*) ;; *)
        _d_i=0
        while kill -0 $_d_o 2>/dev/null && test $_d_i -lt $DA_TERMW; do sleep $TICK 2>/dev/null; _d_i=$((_d_i + 1)); done
        kill -0 $_d_o 2>/dev/null && { kill -9 $_d_o 2>/dev/null; sleep $TICK 2>/dev/null; } ;;
    esac
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $DNSMASQ_BIN ) </dev/null >/dev/null 2>&1 &
    glog "orphan watch: the guard died during the dnsmasq restart: $DNSMASQ_BIN started (a second one next to a running one ends by itself)"
}

# Client Wi-Fi off while WL runs (user decision 2026-12-17; replaces the V5-3 pause of a searching client during a session, which in
# the car never acted: it looked only 3 s into a session, and the client searches every ~16 s with DISCONNECTED in between). The
# radio's Wi-Fi client (wpa_supplicant 0.6.4 on mlan0) shares the chip with the hotspot; its scans go off the hotspot channel (visit
# 4: 1-1.5 s video gaps, lost audio; a tester 2026-12-16: switching the client off in the car's menu helped a lot).
# While the receiver may run (mode rx or mac) and CLIENT_PAUSE_DISABLED is absent: every CP_INT s the guard reads "wpa_cli status";
# the first time, whatever the state (also a connected client, COMPLETED), and later whenever the state is not DISCONNECTED (the
# connection manager reconnects after a profile change, wpa_supplicant restarted), it sends "wpa_cli disconnect": the command the
# factory connection manager sends for WLAN CLIENT OFF; wpa_supplicant then does not scan or associate by itself. Again at most once
# per CP_AGAIN s. Nothing is written to any file of the unit (RAM state of wpa_supplicant only: a restart of the unit is the old
# state); the car's menu still shows the client as it was.
# Restore ("wpa_cli reconnect") when the receiver may not run any more, on CLIENT_PAUSE_DISABLED, when the guard stops (after its
# daemons) and from the orphan watch; only when the client is known to have been active (CP_FIRST: the state before our first
# disconnect, or a later active state when the connection manager switched it on again; review #1) and is still DISCONNECTED. A
# client that only ever read DISCONNECTED / INACTIVE (off in the menu, nothing to search, or between two searches) stays off until
# the next restart of the unit. wpa_supplicant 0.6.4 cannot tell a client switched off in the menu during our pause from our pause.
# wpa_cli never blocks the guard (review #2): in the loop it runs in the background into CPF and is collected the next round (SIGKILL
# after CP_MAX s); a restore waits at most CP_MAX s. Its answer is read from CPF, no temp file of the shell (review #3).
# The RAM marker client-paused (v=1, t=, first=<state>) carries this over a guard restart and to the orphan watch.
CP_INT=5
CP_AGAIN=60
CP_MAX=3
CPF=$R/client-wpa.out
CP_ST=idle
CP_NEXT=0
CP_LAST=-$CP_AGAIN
CP_FIRST=
CP_SAY=
CP_PID=
CP_CMD=
CP_T=0
CP_W=
cp_marker_read() { CP_FIRST=; while read _c_l; do case $_c_l in first=*) CP_FIRST=${_c_l#first=} ;; esac; done < $CPM; }
if test -r $CPM; then CP_ST=paused; cp_marker_read; fi
cp_mark() {
    { echo "v=1"; echo "t=$T"; echo "first=$CP_FIRST"; } > $CPM 2>/dev/null \
        || glog "client Wi-Fi: the marker $CPM could not be written (a restarted guard would not know that WL switched the client off)"
}
cp_active() { case "$1" in DISCONNECTED|INACTIVE|"") return 1 ;; esac; return 0; }
cp_spawn() {   # CMD: wpa_cli CMD in the background into CPF
    rm -f $CPF 2>/dev/null
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec "$WPA_CLI" -p $WPA_CTL -i mlan0 $1 ) </dev/null >$CPF 2>/dev/null &
    CP_PID=$!
    CP_CMD=$1
    CP_T=$T
}
cp_read() {    # CPF -> CP_S (wpa_state, empty when none), CP_O (the line OK or FAIL..., empty when none)
    CP_S=
    CP_O=
    if test -r $CPF; then
        # the unit's wpa_cli puts a time stamp in front of every line ("00:07:50.411: wpa_state=INACTIVE", car 2026-12-17)
        while read _c_l; do
            case $_c_l in *": "*) case ${_c_l%%": "*} in *[!0-9:.]*) ;; *) _c_l=${_c_l#*": "} ;; esac ;; esac
            case $_c_l in wpa_state=*) CP_S=${_c_l#wpa_state=} ;; OK|FAIL*) CP_O=$_c_l ;; esac
        done < $CPF
    fi
    rm -f $CPF 2>/dev/null
}
cp_cancel() { test -n "$CP_PID" && kill -9 $CP_PID 2>/dev/null; CP_PID=; rm -f $CPF 2>/dev/null; }
cp_sync() {    # CMD: wpa_cli CMD, waited for at most CP_MAX s; false when it gave no answer (then SIGKILL)
    cp_cancel
    cp_spawn $1
    _c_i=0
    while kill -0 $CP_PID 2>/dev/null && test $_c_i -lt $CP_MAX; do sleep $TICK; _c_i=$((_c_i + 1)); done
    if kill -0 $CP_PID 2>/dev/null; then cp_cancel; CP_S=; CP_O=; return 1; fi
    wait $CP_PID 2>/dev/null
    CP_PID=
    cp_read
    return 0
}
cp_say() { test "$1" = "$CP_SAY" && return 0; CP_SAY=$1; glog "client Wi-Fi: $2"; }
cp_restore() {
    if ! cp_active "$CP_FIRST"; then
        glog "client Wi-Fi: $1: left off until the next restart of the unit (WL never saw it active: ${CP_FIRST:-unknown} before; off in the menu of the car, nothing to search, or between two searches)"
    elif ! cp_sync status; then
        glog "client Wi-Fi: $1: wpa_cli gave no answer within $CP_MAX s: left as it is"
    elif test "$CP_S" = DISCONNECTED; then
        if cp_sync reconnect; then glog "client Wi-Fi: $1: on again (wpa_cli reconnect: ${CP_O:-no answer}; it was $CP_FIRST)"
        else glog "client Wi-Fi: $1: wpa_cli reconnect gave no answer within $CP_MAX s"; fi
    else glog "client Wi-Fi: $1: wpa_state=${CP_S:-none}, not DISCONNECTED (changed meanwhile): left as it is"; fi
    rm -f $CPM 2>/dev/null
    CP_ST=idle
    CP_FIRST=
    CP_SAY=
    CP_NEXT=0
}
cp_decide() {  # the answer of status
    if test -z "$CP_S"; then
        cp_say none "wpa_cli gave no wpa_state (wpa_supplicant not running yet?): asked again every $CP_INT s"
        return 0
    fi
    if test "$CP_ST" = paused; then
        if test "$CP_S" = DISCONNECTED; then cp_say off "off (wpa_state=DISCONNECTED)"; return 0; fi
        if cp_active "$CP_S" && ! cp_active "$CP_FIRST"; then
            CP_FIRST=$CP_S
            cp_mark
            glog "client Wi-Fi: switched on by the car (wpa_state=$CP_S): it will be switched on again when WL stops"
        fi
        if test $((T - CP_LAST)) -lt $CP_AGAIN; then
            cp_say wait "on again (wpa_state=$CP_S) within $CP_AGAIN s of the last switch-off: switched off again at most once per $CP_AGAIN s"
            return 0
        fi
    fi
    CP_W=$CP_S
    cp_spawn disconnect
}
cp_done() {    # the answer of disconnect
    case "$CP_O" in
        OK)
            if test "$CP_ST" = paused; then glog "client Wi-Fi: on again (wpa_state=$CP_W): switched off again (wpa_cli disconnect)"
            else CP_FIRST=$CP_W; glog "client Wi-Fi: wpa_state=$CP_W: switched off while WL runs (wpa_cli disconnect)"; fi
            CP_ST=paused
            CP_LAST=$T
            CP_SAY=
            cp_mark ;;
        *)
            cp_say fail "wpa_cli disconnect did not answer OK (wpa_state=$CP_W, answer ${CP_O:-none}): tried again in $CP_AGAIN s"
            CP_NEXT=$((T + CP_AGAIN)) ;;
    esac
}
g_cpause() {
    if test -e $CP_OFF || test ! -x "$WPA_CLI" || test "$M" = off; then
        cp_cancel
        if test "$CP_ST" = paused; then
            if test ! -x "$WPA_CLI"; then rm -f $CPM 2>/dev/null; CP_ST=idle; CP_FIRST=
            elif test -e $CP_OFF; then cp_restore "CLIENT_PAUSE_DISABLED"
            else cp_restore "the receiver is off"; fi
        fi
        return 0
    fi
    if test -n "$CP_PID"; then
        if kill -0 $CP_PID 2>/dev/null; then
            test $((T - CP_T)) -lt $CP_MAX && return 0
            cp_cancel
            cp_say hang "wpa_cli $CP_CMD gave no answer within $CP_MAX s (wpa_supplicant hangs?): ended (SIGKILL), tried again in $CP_AGAIN s"
            CP_NEXT=$((T + CP_AGAIN))
            return 0
        fi
        wait $CP_PID 2>/dev/null
        CP_PID=
        cp_read
        case $CP_CMD in status) cp_decide ;; disconnect) cp_done ;; esac
        return 0
    fi
    test $T -ge $CP_NEXT || return 0
    CP_NEXT=$((T + CP_INT))
    cp_spawn status
}
# cp_orphan: the orphan watch gives the client back by the marker (review #4)
cp_orphan() {
    test -r $CPM && test -x "$WPA_CLI" || return 0
    cp_marker_read
    cp_restore "the guard is gone (orphan watch)"
}

# g_finish REASON: stop everything and end
g_finish() {
    glog "guard stopping: $1"
    da_finish
    test -n "$OW_PID" && kill $OW_PID 2>/dev/null
    g_stop "$1" bj ap wd
    cp_cancel
    test "$CP_ST" = paused && test -x "$WPA_CLI" && cp_restore "the guard stops"
    hint_off
    gate_off
    rm -f $STATUSF $STATUSF.new $GERR $GERR.new $APPF $APPF.new $POLICYF 2>/dev/null
    g_md_stop
    test -n "$PI_PID" && kill $PI_PID 2>/dev/null
    rm -f $PIF $PIF.r 2>/dev/null
    if test -n "$FW_PID"; then
        ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $FW_SH $FWS close ) </dev/null >/dev/null 2>&1
        _f_s=$?
        case $_f_s in
            126|127)
                ( : > $FWSTOP ) 2>/dev/null
                glog "wlcp-fw.sh close could not run (exit status $_f_s: $FWS or $FW_SH is missing): fw-watch.stop written; a watcher whose script is gone closes the firewall itself" ;;
            *) glog "hotspot firewall closed by wlcp-fw.sh close (exit status $_f_s; the details are in fw-watch.log)" ;;
        esac
        g_fw_end
    fi
    rm -f $GSTOP 2>/dev/null
    { echo "v=1"; echo "guard=stopped pid=$$ t=$T"; echo "reason=$1"; } > $GSTATE.new 2>/dev/null && mv -f $GSTATE.new $GSTATE 2>/dev/null
    _f_x=
    test -r $GPID && read _f_x < $GPID
    test "$_f_x" = "$$" && rm -f $GPID 2>/dev/null
    glog "guard ended"
    exit 0
}

# g_reset: the reset request (button or HMI package)
# A request file that cannot be removed is handled once: while it stays, the same seq is ignored (one log line), no restart storm.
# The request is renamed to .cur before it is read: one that arrives meanwhile is a new file, handled in the next round, never deleted
# unread. When the rename fails (or .cur is a directory, into which mv would move it) it is read and deleted where it is. A .cur left
# by a guard killed here is only overwritten by the next request.
g_reset() {
    _r_seq=0
    _r_from=other
    _r_f=$RESETF
    test -f $RESETF && test ! -d $RESETF.cur && mv -f $RESETF $RESETF.cur 2>/dev/null && _r_f=$RESETF.cur
    if test -f $_r_f && test -r $_r_f; then
        while read _r_l; do
            case "$_r_l" in
                seq=*) _r_seq=${_r_l#seq=} ;;
                from=*) _r_from=${_r_l#from=} ;;
            esac
        done < $_r_f
    fi
    case "$_r_seq" in ""|*[!0-9]*) _r_seq=0 ;; esac
    case "$_r_from" in gem|hmi|bt) ;; *) _r_from=other ;; esac
    rm -f $_r_f 2>/dev/null
    if test -e $_r_f; then
        test "$_r_seq" = "$RS_BAD" && return 0
        RS_BAD=$_r_seq
        glog "reset.request (seq $_r_seq) cannot be removed: handled this once; while it stays, a request with seq $_r_seq is ignored"
    else
        RS_BAD=
    fi
    glog "reset requested (from $_r_from, seq $_r_seq): airplayd, wlcp-bonjour and wlcpd are stopped and started again; Bluetooth is not touched"
    g_stop reset bj ap wd
    for _r_c in wd ap bj; do eval "${_r_c}_LATCH=no ${_r_c}_CR= ${_r_c}_B=1 ${_r_c}_NEXT=0"; done
    rm -f $SESS $SESS.new 2>/dev/null
    _r_list=
    g_start wd && _r_list=wlcpd
    if test "$MODE_WAS" = mac; then
        _r_rx=mac
    elif rx_on; then
        g_start ap && _r_list="${_r_list:+$_r_list,}airplayd"
        g_start bj && _r_list="${_r_list:+$_r_list,}wlcp-bonjour"
        hint_on
        _r_rx=enabled
    else
        _r_rx=disabled
    fi
    gate_off
    { echo "v=1"; echo "seq=$_r_seq"; echo "result=ok"; echo "started=${_r_list:-none}"; echo "receiver=$_r_rx"; } > $RESULTF.new 2>/dev/null \
        && mv -f $RESULTF.new $RESULTF 2>/dev/null
    glog "reset done (seq $_r_seq): started ${_r_list:-nothing}; receiver $_r_rx"
}

# g_orphan: run by the orphan watch (a background copy of this shell) once the guard's pid is gone without g_finish
g_orphan() {
    glog "wlcp-guard pid $GP is gone without its own stop: the orphan watch ends the daemons by their two pid files"
    _o_l=
    for _o_n in wlcp-bonjour airplayd wlcpd; do
        _o_p=
        _o_m=
        test -r $R/$_o_n.pid && read _o_p < $R/$_o_n.pid
        test -r $R/$_o_n.started && read _o_m < $R/$_o_n.started
        case "$_o_p" in ""|*[!0-9]*) continue ;; esac
        if test "$_o_p" != "$_o_m"; then glog "$_o_n pid $_o_p: not the one the guard started (${_o_m:-no record}), left alone"; continue; fi
        kill $_o_p 2>/dev/null && _o_l="$_o_l $_o_p" && glog "$_o_n pid $_o_p: SIGTERM"
    done
    _o_i=0
    while test -n "$_o_l" && test $_o_i -lt $STOPW; do sleep $TICK; _o_i=$((_o_i + 1)); done
    for _o_p in $_o_l; do kill -0 $_o_p 2>/dev/null && kill -9 $_o_p 2>/dev/null && glog "pid $_o_p: SIGKILL after $STOPW s"; done
    hint_off
    gate_off
    rm -f $STATUSF $STATUSF.new $GERR $GERR.new $APPF $APPF.new $POLICYF 2>/dev/null
    cp_orphan
    da_orphan
    if test -n "$FW_PID"; then
        ( exec $FW_SH $FWS close ) </dev/null >/dev/null 2>&1
        glog "orphan watch: hotspot firewall closed by wlcp-fw.sh close (exit status $?)"
    fi
    { echo "v=1"; echo "guard=gone pid=$GP"; echo "reason=the guard disappeared; the orphan watch stopped the daemons"; } > $GSTATE.new 2>/dev/null && mv -f $GSTATE.new $GSTATE 2>/dev/null
    _o_x=
    test -r $GPID && read _o_x < $GPID
    test "$_o_x" = "$GP" && rm -f $GPID 2>/dev/null
}

# g_sleep: one round; a sleep that fails (no process could be started) is tried again, and after that the guard waits longer (up to
# 10 s, more the more rounds failed in a row), so it never spins
g_sleep() {
    if sleep $TICK 2>/dev/null; then SL_F=; return 0; fi
    SL_F=$((${SL_F:-0} + 1))
    if test $SL_F = 1 || test $((SL_F % 60)) = 0; then glog "sleep failed ($SL_F rounds in a row; no process can be started?): the guard waits longer"; fi
    _z_n=$SL_F
    test $_z_n -gt 10 && _z_n=10
    sleep $_z_n 2>/dev/null || sleep $_z_n 2>/dev/null
}

# g_lspace: LOGOK exactly while the log directory exists (made here when missing) and its file system has LFLOOR KB free (the
# card's df rule: the word before the one that ends in %); an unreadable df counts as no room
g_lspace() {
    test -d $LOGD || mkdir -p $LOGD 2>/dev/null
    _l_o=`$DFB -k $LOGD 2>/dev/null`
    _l_v=""; _l_p=""
    set -f
    for _l_w in $_l_o; do
        case "$_l_w" in
            *%) _l_n=${_l_w%\%}
                case "$_l_n" in ""|*[!0-9]*) ;; *) case "$_l_p" in ""|*[!0-9]*) ;; *) _l_v=$_l_p ;; esac ;; esac ;;
        esac
        _l_p=$_l_w
    done
    set +f
    if test -d $LOGD && test -n "$_l_v" && test "$_l_v" -ge $LFLOOR; then
        test -e $LOGOK || ( : > $LOGOK ) 2>/dev/null
    else
        test -e $LOGOK && rm -f $LOGOK 2>/dev/null
    fi
    return 0
}
g_lspace

# one instance: a pid file that names a live process other than this one ends this start
if test -s $GPID; then
    _x=
    read _x < $GPID
    case "$_x" in
        ""|*[!0-9]*) ;;
        *) if test "$_x" != "$$" && kill -0 $_x 2>/dev/null; then glog "another guard runs (pid $_x): this start ($$) ends"; exit 0; fi ;;
    esac
fi
# an earlier guard of this unit start left its state file (RAM): no first dnsmasq restart by this one (DA_LATER, see g_dnsauth)
test -e $GSTATE && DA_LATER=1
{ echo $$ > $GPID; } 2>/dev/null
G_TERM=
trap 'G_TERM=1' TERM
g_ctl
D=`date 2>/dev/null`
glog "guard starting, pid $$, $D"
SB_DONE=
# wlcpd first: the wrapper waits for it before btstack starts
g_start wd
# the hotspot firewall (the phone may join the hotspot at any time after the start)
FW_NOTE=
if test ! -r $FWS; then FW_NOTE="not on this card"
elif test -e $AUTOFW_OFF; then FW_NOTE="AUTO_FW_DISABLED"
elif test -e $FWW_OFF; then FW_NOTE="FW_WATCH_DISABLED"
else
    ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; exec $FW_SH $FWS watch $GP auto ) </dev/null >/dev/null 2>&1 &
    FW_PID=$!
    FW_NOTE="wlcp-fw.sh pid $FW_PID"
fi
glog "auto firewall: $FW_NOTE"
# the orphan watch (see the head of this file)
# (a sleep that fails is tried once more; 30 failing rounds in a row end the watch instead of a spin)
( trap '' HUP; _w_f=0
  while kill -0 $GP 2>/dev/null; do
      if sleep $TICK 2>/dev/null; then _w_f=0
      else _w_f=$((_w_f + 1)); test $_w_f -ge 30 && exit 1; sleep $TICK 2>/dev/null; fi
  done
  g_orphan ) </dev/null >/dev/null 2>&1 &
OW_PID=$!
# ext_off: another installer switched WL off: EXT_PATH holds one line, the path of its switch file, and that file exists. EXT_PATH is
# read only here, never made or deleted. No EXT_PATH: no such switch; one without a plain absolute path (empty, not
# readable, a carriage return or any character but A-Za-z0-9/._-): off.
ext_off() {
    test -e $EXT_PATH || return 1
    EXT_F=
    { read EXT_F < $EXT_PATH; } 2>/dev/null
    case "$EXT_F" in *[!A-Za-z0-9/._-]*) return 0 ;; /*) test -e "$EXT_F" ;; *) return 0 ;; esac
}
MODE_WAS=
RX_WHY=
while :; do
    test -n "$G_TERM" && g_finish "SIGTERM"
    test -e $GSTOP && g_finish "stop file"
    test -e $P/ENABLED || g_finish "no ENABLED marker (bt-remove, or the wrapper is switched off)"
    test -e $P/BT_DISABLED && g_finish "BT_DISABLED (rescue card or by hand)"
    ext_off && g_finish "switched off by another installer (ext-disabled.path)"
    g_settings
    g_appstate
    g_btclient
    if mac_on; then M=mac; elif rx_on; then M=rx; else M=off; fi
    g_rxwhy
    if test "$M" != "$MODE_WAS"; then
        gate_off
        case $M in
        mac)
            glog "Mac test mode (mac-test, until the next restart): airplayd and wlcp-bonjour stop, wlcpd starts again with the overlay $MAC_CONF"
            g_stop "Mac test" bj ap wd
            hint_off
            wd_XARGS="-o $MAC_CONF"
            for c in wd ap bj; do eval "${c}_LATCH=no ${c}_CR= ${c}_B=1 ${c}_NEXT=0"; done ;;
        rx)
            if test "$MODE_WAS" = off; then
                case "$RX_WHY" in
                    "settings wireless=off") glog "settings: Wireless CarPlay on again: airplayd and wlcp-bonjour start again" ;;
                    "RECEIVER_DISABLED and settings wireless=off") glog "RECEIVER_DISABLED and settings wireless=off are both gone: airplayd and wlcp-bonjour start again" ;;
                    *) glog "RECEIVER_DISABLED is gone: airplayd and wlcp-bonjour start again" ;;
                esac
            fi
            RX_WHY=
            hint_on ;;
        off)
            RX_WHY=$RX_TXT
            case "$RX_TXT" in
                RECEIVER_DISABLED) glog "kill switch RECEIVER_DISABLED: airplayd and wlcp-bonjour do not run (wlcpd stays)" ;;
                "RECEIVER_DISABLED and settings wireless=off") glog "kill switch RECEIVER_DISABLED and settings wireless=off: airplayd and wlcp-bonjour do not run (wlcpd stays)" ;;
                *) glog "settings: Wireless CarPlay off (wireless=off): airplayd and wlcp-bonjour do not run (wlcpd stays)" ;;
            esac
            g_stop "$RX_TXT" bj ap
            hint_off ;;
        esac
        MODE_WAS=$M
        DIRTY=1
    elif test "$M" = off && test "$RX_TXT" != "$RX_WHY"; then   # still off, but for another reason
        glog "receiver stays off: the reason is now $RX_TXT (was: $RX_WHY)"
        RX_WHY=$RX_TXT
        DIRTY=1
    fi
    if test "$S_HS" != "$HS_WAS"; then   # G3: the hint follows hotspot_start while the receiver may run
        if test "$S_HS" = off; then hint_off; glog "settings: hotspot_start=off: no hotspot request to the HMI"
        else test "$M" = rx && hint_on; glog "settings: hotspot_start=on: the HMI is asked to switch the hotspot on"; fi
        HS_WAS=$S_HS
    fi
    g_dnsauth   # early: the phone may join the hotspot ~5-10 s after the guard starts
    test -e $RESETF && g_reset
    g_stuck
    g_pi_poll
    if test $M = rx; then
        for c in wd ap bj; do g_check $c; done
        test $((T % 30)) = 0 && g_pair_backup
        g_md_mine
        g_md_episode
        g_mdnsd_due && g_mdnsd
    else
        g_check wd
    fi
    test -z "$ID_CMP" && g_idcmp
    g_cpause
    g_gate
    g_status
    test $DIRTY = 1 && g_state
    g_sleep
    T=$((T + 1))
    test $((T % LSPACE_T)) = 0 && g_lspace
done
