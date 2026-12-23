#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# wlcp Bluetooth stack wrapper: replaces /mnt/app/eso/bin/apps/btstack (connectivity_launcher starts it at boot and again after
# each failure). Runs the factory btstack, copied by the WL install to /mnt/app/wlcp/bt/real/btstack (same file name, it is the
# process name), always with "exec" and the original arguments.
#
# DEFAULT OFF: it does anything at all (log, guard, preload) only while /mnt/persist/wlcp/ENABLED exists (the WL install creates it
# as its last step, the uninstall deletes it first) and neither the switch file of another installer
# (its path is in /mnt/persist/wlcp/ext-disabled.path, see ext_off) nor /mnt/persist/wlcp/BT_DISABLED (written by the wlcp rescue card) exists. Without ENABLED, or when
# /ramdisk/wlcp cannot be made, the factory btstack starts with an untouched environment and nothing is written.
#
# With ENABLED: btstack starts with the bridge library bt/libwlcp_bthook_bridge.so preloaded (WLCP_BTHOOK=bridge; the library checks
# the identity of btstack itself and stays passive on any other build), and BEFORE that the supervisor bt/wlcp-guard.sh is started
# (wlcpd, airplayd, wlcp-bonjour; see below), unless the crash guard says no.
# Crash guard (review F2, F3), three rules, all of them end in the factory btstack for the rest of this boot:
#   1. At most HOOK_MAX (3) hooked starts per boot: a hooked start finds bt-count >= HOOK_MAX (that many earlier hooked starts of
#      this boot, each of which lived at least 90 s: a crash after 90 s, a hang that the launcher killed) -> bt-off, factory btstack.
#      A healthy btstack is started once per boot; a btstack that dies within 90 s ends the hooked starts at once (rule 2).
#      (Car 2026-12-17: one crash after 106 s left WL off until the next unit restart; 3 lets WL come back after a rare late crash.)
#   2. A hooked start writes /ramdisk/wlcp/bt-pending; a background subshell removes it only after "sleep 90 && kill -0 <pid>", i.e.
#      only on evidence of survival: if sleep cannot run (no sleep on the launcher's PATH, killed, failing) the marker stays, and the
#      next start of this boot finds it -> bt-off. So a btstack that dies within 90 s is the factory one at its next start.
#   3. Before hooking, the tools of that guard (sleep, kill, rm) must be found (`type`); if one is missing the factory btstack is
#      started and nothing is marked. The wrapper never sets PATH: it uses what the launcher gives it.
# The next boot (a restart of the unit) tries the library again: /ramdisk is empty then.
#
# wlcp-guard: on every hooked start, BEFORE the preload is exported, bt/wlcp-guard.sh starts detached (a subshell that forks it and
# ends, so btstack, which this process becomes by exec, is not its parent and never waits for it), with LD_PRELOAD (also one the
# launcher may have set) and WLCP_BTHOOK removed and the descriptors 3..9 closed. The guard starts wlcpd first and records its pid
# in /ramdisk/wlcp/wlcpd.started; the wrapper waits at most about 3 s until wlcpd's pid file names that pid and wlcpd.log says it
# listens, writes the outcome to bt-wrapper.log and starts btstack with the bridge library whatever happened (a wlcpd that is late is
# no harm: the library connects at each RFCOMM open of the phone, the guard restarts a wlcpd that ends).
# Every start WITHOUT the library (the crash guard's factory start, a kill switch) writes the guard's stop file when a guard pid file
# exists: the guard then ends wlcpd, airplayd and wlcp-bonjour (SIGTERM, then SIGKILL) and itself. When the guard's pid no longer runs
# (it was killed), the daemons it left are sent SIGTERM here, each only by the pid that both its <name>.pid and <name>.started name.
#
# Volatile files: only under /ramdisk/wlcp (a few bytes each). Logs (user decision 2026-11-28): bt-wrapper.log in
# /mnt/ota/wlcp/logs, 4 KB then bt-wrapper.log.1, only while that file system has LFLOOR KB free (the marker
# /ramdisk/wlcp/log-space-ok, kept by the guard; the wrapper checks once itself before the guard runs).
# No hashing here: the WL install verified every file, and btstack must start within the launcher's timeouts.
# Wi-Fi driver trial (one-shot switch /mnt/persist/wlcp/WLDRV_TRIAL): on the first hooked start, bt/wlcp-wldrv.sh reloads the Wi-Fi
# driver before anything else (see that script); it adds the reload time (about 5-15 s) to this start of btstack.
BT=/mnt/app/wlcp/bt
REAL=$BT/real/btstack
LIB=$BT/libwlcp_bthook_bridge.so
P=/mnt/persist/wlcp
EXT_PATH=$P/ext-disabled.path
R=/ramdisk/wlcp
LOGD=/mnt/ota/wlcp/logs
LOGOK=$R/log-space-ok
LFLOOR=1024
DFB=df
L=$LOGD/bt-wrapper.log
HOOK_MAX=3
GD=$BT/wlcp-guard.sh
GD_SH=/bin/sh
GD_PID=$R/wlcp-guard.pid
GD_STOP=$R/wlcp-guard.stop
WD_PID=$R/wlcpd.pid
WD_LOG=$LOGD/wlcpd.log
WD_MINE=$R/wlcpd.started
if test ! -x "$REAL"; then
    exit 127
fi
# ext_off: another installer switched WL off: EXT_PATH holds one line, the path of its switch file, and that file exists. EXT_PATH is
# read only here, never made or deleted. No EXT_PATH: no such switch; one without a plain absolute path (empty, not
# readable, a carriage return or any character but A-Za-z0-9/._-): off.
ext_off() {
    test -e $EXT_PATH || return 1
    EXT_F=
    { read EXT_F < $EXT_PATH; } 2>/dev/null
    case "$EXT_F" in *[!A-Za-z0-9/._-]*) return 0 ;; /*) test -e "$EXT_F" ;; *) return 0 ;; esac
}
# factory start, untouched environment, nothing written
if test ! -e $P/ENABLED || ext_off || test -e $P/BT_DISABLED; then
    exec "$REAL" "$@"
fi
if test ! -d $R; then mkdir -p $R 2>/dev/null; fi
if test ! -d $R; then
    exec "$REAL" "$@"
fi
# LOGOK when the log directory exists and has LFLOOR KB free (df: the word before the one that ends in %); once, before the guard
if test ! -e $LOGOK && test -d $LOGD; then
    WS_V=""; WS_P=""
    set -f
    for WS_W in `$DFB -k $LOGD 2>/dev/null`; do
        case "$WS_W" in
            *%) WS_N=${WS_W%\%}
                case "$WS_N" in ""|*[!0-9]*) ;; *) case "$WS_P" in ""|*[!0-9]*) ;; *) WS_V=$WS_P ;; esac ;; esac ;;
        esac
        WS_P=$WS_W
    done
    set +f
    if test -n "$WS_V" && test "$WS_V" -ge $LFLOOR; then ( : > $LOGOK ) 2>/dev/null; fi
fi
# one line into the wrapper log while LOGOK exists; at 4 KB it becomes bt-wrapper.log.1 (the positional parameters stay: the
# work is in a subshell; an existing log whose size cannot be read, e.g. no usable ls, is not appended to: the cap must hold)
logline() {
    test -e $LOGOK || return 0
    ( if test -e $L; then set -- `ls -ln $L 2>/dev/null`; case "$5" in ""|*[!0-9]*) exit 1 ;; esac
          if test "$5" -ge 4096; then mv -f $L $L.1 2>/dev/null || exit 1; fi; fi ) && echo "$1" >> $L 2>/dev/null
}
tool_ok() { type "$1" >/dev/null 2>&1; }
# wd_up PID: wlcpd's pid file holds PID, PID is alive, and wlcpd.log says "listening on bridge port" after "wlcpd starting, pid PID"
wd_up() {
    WD_F=
    test -r $WD_PID && read WD_F < $WD_PID
    test "$WD_F" = "$1" || return 1
    kill -0 "$1" 2>/dev/null || return 1
    test -r $WD_LOG || return 1
    WD_S=no
    WD_N=0
    while read WD_X; do
        WD_N=$((WD_N + 1))
        test $WD_N -gt 2000 && return 1   # wlcpd.log keeps earlier starts now (persistent, at most 64 KB)
        case "$WD_X" in
        *"wlcpd starting, pid $1") WD_S=started ;;
        *"listening on bridge port"*) test $WD_S = started && return 0 ;;
        esac
    done < $WD_LOG
    return 1
}
USE=no
N=0
HS=0
if test -e $R/bt-off; then
    :
elif test ! -r $LIB; then
    logline "wlcp-bt: the bridge library is not installed or not readable ($LIB): factory btstack"
else
    test -r $R/bt-count && read N < $R/bt-count
    case "$N" in ""|*[!0-9]*) N=0 ;; esac
    if test -e $R/bt-pending; then
        logline "wlcp-bt: the last hooked start of this boot did not survive 90 s (or its guard timer could not run), factory btstack until the next boot"
        echo off > $R/bt-off 2>/dev/null
    elif test "$N" -ge $HOOK_MAX; then
        logline "wlcp-bt: hooked start limit of this boot reached ($N of $HOOK_MAX), factory btstack until the next boot"
        echo off > $R/bt-off 2>/dev/null
    elif ! tool_ok sleep || ! tool_ok kill || ! tool_ok rm; then
        logline "wlcp-bt: sleep, kill or rm not found on this PATH: the crash guard cannot be armed, factory btstack (nothing marked)"
    else
        USE=yes
    fi
fi
if test $USE = yes; then
    # Wi-Fi driver trial start (one-shot switch WLDRV_TRIAL, deleted by the script first): the driver reload runs here, before
    # btstack and the guard, so nothing uses the shared chip yet (bt/wlcp-wldrv.sh; visit 5: a reload under a running btstack is
    # undone by the launcher)
    if test -e $P/WLDRV_TRIAL && test -r $BT/wlcp-wldrv.sh; then
        ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; /bin/sh $BT/wlcp-wldrv.sh ) </dev/null >/dev/null 2>&1
        WL_DS=
        test -r $R/wldrv-state && read WL_DS < $R/wldrv-state
        logline "wlcp-bt: Wi-Fi driver trial start before btstack: ${WL_DS:-no outcome written}"
    fi
    # the guard first (with wlcpd), detached and without the preload; then the library for btstack
    # A hooked start after a late crash (rule 1 allows HOOK_MAX) can find the guard of the earlier hooked start alive: it is kept
    # (one guard; its wlcpd.started stays) and asked to start its daemons again (reset.request, from=bt), because the system
    # power-cycles the shared Wi-Fi/Bluetooth chip after a btstack crash (car 2026-12-17).
    GD_LV=
    test -r $GD_PID && read GD_LV < $GD_PID
    case "$GD_LV" in ""|*[!0-9]*) GD_LV= ;; esac
    test -n "$GD_LV" && ! kill -0 $GD_LV 2>/dev/null && GD_LV=
    if test -n "$GD_LV"; then
        rm -f $GD_STOP 2>/dev/null
        # written beside and renamed, so the guard never reads half of it (its own .new name: the button and the HMI use reset.request.new)
        { echo v=1; echo seq=$((N + 9000)); echo from=bt; } > $R/reset.request.bt 2>/dev/null && mv -f $R/reset.request.bt $R/reset.request 2>/dev/null
        logline "wlcp-bt: hooked start $((N + 1)): wlcp-guard pid $GD_LV of an earlier start still runs: kept, asked to start its daemons again (reset.request); btstack starts with the bridge library"
    else
    rm -f $WD_MINE $GD_STOP 2>/dev/null
    if test ! -r $GD; then
        logline "wlcp-bt: wlcp-guard not installed or not readable ($GD): btstack starts with the bridge library alone (it refuses the phone without wlcpd)"
    else
        ( LD_PRELOAD=; unset LD_PRELOAD WLCP_BTHOOK; ( exec $GD_SH $GD ) </dev/null >/dev/null 2>&1 3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&- & ) </dev/null >/dev/null 2>&1
        WD_I=0
        WD_P=
        while test $WD_I -lt 3; do
            WD_P=
            test -r $WD_MINE && read WD_P < $WD_MINE
            test -n "$WD_P" && wd_up $WD_P && break
            sleep 1
            WD_I=$((WD_I + 1))
        done
        if test -n "$WD_P" && wd_up $WD_P; then
            logline "wlcp-bt: wlcp-guard started; wlcpd pid $WD_P listens (after $WD_I s): btstack starts with the bridge library"
        else
            logline "wlcp-bt: wlcp-guard started; wlcpd does not listen after $WD_I s (pid ${WD_P:-none}): btstack starts with the bridge library anyway (the guard restarts a wlcpd that ends; until one listens the library refuses the phone)"
        fi
    fi
    fi
    N=$((N + 1))
    HS=$N
    echo $N > $R/bt-count 2>/dev/null
    if echo "start=$N pid=$$" > $R/bt-pending 2>/dev/null && test -s $R/bt-pending; then
        # the marker goes only after the sleep really ran for 90 s AND the pid is still alive; any other outcome leaves it
        ( sleep 90 && kill -0 $$ 2>/dev/null && rm -f $R/bt-pending ) >/dev/null 2>&1 </dev/null &
        export WLCP_BTHOOK=bridge
        export LD_PRELOAD=$LIB${LD_PRELOAD:+:$LD_PRELOAD}
    else
        USE=no
        logline "wlcp-bt: the crash guard marker cannot be written: factory btstack (the guard started above ends at the next start of btstack)"
    fi
elif test -r $GD_PID; then
    echo stop > $GD_STOP 2>/dev/null
    logline "wlcp-bt: start without the bridge library: the running wlcp-guard was asked to stop (stop file); it ends wlcpd, airplayd and wlcp-bonjour"
    GD_P=
    read GD_P < $GD_PID
    case "$GD_P" in ""|*[!0-9]*) GD_P=1 ;; esac
    if ! kill -0 $GD_P 2>/dev/null; then
        for GD_N in wlcp-bonjour airplayd wlcpd; do
            GD_A=
            GD_B=
            test -r $R/$GD_N.pid && read GD_A < $R/$GD_N.pid
            test -r $R/$GD_N.started && read GD_B < $R/$GD_N.started
            case "$GD_A" in ""|*[!0-9]*) continue ;; esac
            if test "$GD_A" = "$GD_B" && kill -0 $GD_A 2>/dev/null; then
                kill $GD_A 2>/dev/null
                logline "wlcp-bt: the wlcp-guard is gone: $GD_N pid $GD_A (both pid files) sent SIGTERM"
            fi
        done
    fi
fi
D=`date 2>/dev/null`
logline "date=$D pid=$$ ppid=$PPID use=$USE start=$HS cwd=`pwd` argv0=$0 args=$* LD_PRELOAD=${LD_PRELOAD:-} WLCP_BTHOOK=${WLCP_BTHOOK:-} LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-} PATH=${PATH:-}"
echo "use=$USE start=$HS" > $R/bt-last 2>/dev/null
exec "$REAL" "$@"
