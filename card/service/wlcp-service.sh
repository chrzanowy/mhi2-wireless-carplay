#!/bin/ksh
# SPDX-License-Identifier: GPL-3.0-or-later
# wlcp service card: runs in update mode (the only mode in which the SD card is writable on MU1161). Chain: Swdlautorun.txt in
# the SD root -> the unit enters software update -> M.I.B. Launcher/final/finalScript.sh -> Launcher/stuff.sh -> this script
# (on RCC), modelled on the AID project's rescue and log cards. The two modes of one script:
#
#   rescue  (run at the START of stuff.sh)   own rescue path that needs none of the head unit's menus:
#       1. deletes /mnt/persist/wlcp/ENABLED and writes /mnt/persist/wlcp/BT_DISABLED and deletes the 2b test switch BT_ACCEPT_NO_DAEMON (the wrapper does nothing from now on);
#          then the daemons: a running wlcp-guard gets its stop file (it also ends by itself without ENABLED), a
#          wlcpd, airplayd or wlcp-bonjour named by both its /ramdisk/wlcp/<name>.pid and <name>.started (only possible when it was
#          started in this very boot: /ramdisk is volatile) gets SIGTERM on MMX, and their files /mnt/app/wlcp/bt/wlcpd, wlcpd.conf,
#          airplayd, airplayd.conf, wlcp-bonjour, wlcp-bonjour.conf, wlcp-guard.sh, wlcp-fw.sh and wlcpd-mac.conf are deleted (nothing else);
#       2. if /mnt/app/eso/bin/apps/btstack is not the factory file (size 1846500, sha1 of the factory sha256 77d99b88...) while
#          /mnt/app/wlcp/bt/real/btstack is exactly the factory file, puts the copy back with a temp file + rename and verifies
#          it. Fail closed: anything else is left as it is, the kept copy is never deleted, nothing else is ever written.
#       On a unit without anything of wlcp it changes nothing and only writes the result. EVERY run also hashes the live btstack
#       (read only, "HASH CHECK" in the log): a dry run on a clean unit therefore proves that sha1sum works in update mode and that
#       btstack equals the factory pin; without that proof the result is UNSURE_.
#   logs    (run at the END of stuff.sh, when M.I.B. has made the card writable)   copies the wireless logs to WLCP_LOGS/ on
#       the card: /mnt/app/wlcp/logs/*, the logs and marker list of /mnt/persist/wlcp, every log of /mnt/ota/wlcp/logs, the *.log an older card left in /ramdisk/wlcp (bt-wrapper,
#       bthook, wlcpd, fw-watch and its .1 copy, wlcp-guard and its .1 copy, airplayd and wlcp-bonjour with their .old copies, hmi,
#       the guard's state file; never a config or any other file of /mnt/app/wlcp/bt) if they
#       are still there (update mode is another boot: normally they are not; save them first with "WL save logs"). Read-only on the
#       unit; an existing file on the card is never overwritten (a number is added); the result line is last.
#   save-log   (END of stuff.sh, rescue card)  moves the RAM log of the rescue to the card.
#
# Lessons of the AID cards: in update mode the script runs on RCC with a poor PATH and the card is read-only until M.I.B.
# remounts it, so: M.I.B.'s PATH, log to RAM first, no action behind a redirect, no printf/tr/cut.
#
#   wlcp-service.sh rescue HW MEDIUM | logs HW MEDIUM | save-log MEDIUM

T=${WLCP_SERVICE_TEST_ROOT:-}
N=$T/net/mmx
SHM=$T/net/rcc/dev/shmem
export PATH=/proc/boot:/sbin:/bin:/usr/bin:/usr/sbin:/net/mmx/bin:/net/mmx/usr/bin:/net/mmx/usr/sbin:/net/mmx/sbin:/net/mmx/mnt/app/armle/bin:/net/mmx/mnt/app/armle/sbin:/net/mmx/mnt/app/armle/usr/bin:/net/mmx/mnt/app/armle/usr/sbin
export LD_LIBRARY_PATH=/net/mmx/mnt/app/root/lib-target:/net/mmx/mnt/eso/lib:/net/mmx/eso/lib:/net/mmx/mnt/app/usr/lib:/net/mmx/mnt/app/armle/lib:/net/mmx/mnt/app/armle/lib/dll:/net/mmx/mnt/app/armle/usr/lib
[ -n "$T" ] && export PATH=/bin:/usr/bin
unset LD_PRELOAD

MODE=$1
case "$MODE" in
    save-log) MED="${2:-$N/fs/sda0}" ;;
    rescue|logs) MED="${3:-$N/fs/sda0}" ;;
    *) echo "usage: wlcp-service.sh rescue|logs HW MEDIUM | save-log MEDIUM"; exit 0 ;;
esac
RAM="$SHM/wlcp-service.log"
( : >> "$RAM" ) 2>/dev/null || RAM=${T:-}/tmp/wlcp-service.log

APP="$N/mnt/app"
ROOT="$APP/wlcp"
BTS="$APP/eso/bin/apps/btstack"
KEPT="$ROOT/bt/real/btstack"
PERSIST="$N/mnt/persist/wlcp"
RAMD="$N/ramdisk/wlcp"
WD_BIN="$ROOT/bt/wlcpd"
WD_CONF="$ROOT/bt/wlcpd.conf"
RX_FILES="$ROOT/bt/airplayd $ROOT/bt/airplayd.conf $ROOT/bt/wlcp-bonjour $ROOT/bt/wlcp-bonjour.conf $ROOT/bt/wlcp-guard.sh $ROOT/bt/wlcp-fw.sh $ROOT/bt/wlcpd-mac.conf"
# the factory btstack of MU1161 (the unit has sha1sum only: the sha1 belongs to sha256 77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708)
FACTORY_SIZE=@@FACTORY_SIZE@@
FACTORY_SHA1=@@FACTORY_SHA1@@
FLOOR_APP_KB=2048
if [ -n "$T" ]; then SHA1="${WLCP_SERVICE_TEST_SHA1:-shasum -a 1}"; elif [ -x /usr/bin/sha1sum ]; then SHA1=/usr/bin/sha1sum; else SHA1="$MED/apps/sbin/sha1sum"; fi
DFBIN="${WLCP_SERVICE_TEST_DF:-df}"

log() { echo "$*" >> "$RAM" 2>/dev/null; }

# flush: the unit's files and the card both sit on MMX (/net/mmx...), and RCC, where this script runs, has no sync (car
# 2026-11-16): sync on MMX first, a local sync only as the fallback
flush() {
    if [ -z "$T" ]; then on -f mmx sync >/dev/null 2>&1 && return 0; fi
    sync >/dev/null 2>&1
    return 0
}

size_of() {
    l=`ls -ln "$1" 2>/dev/null` || return 1
    set -- $l
    echo "$5"
}

# sha1 of FILE, or nothing
sha1_of() {
    o=`$SHA1 "$1" 2>/dev/null`
    set -- $o
    echo "$1"
}

# is_factory FILE: the factory size and the factory sha1 (size first: hashing is slow)
is_factory() {
    [ -f "$1" ] || return 1
    _isz=`size_of "$1"`
    [ "$_isz" = "$FACTORY_SIZE" ] || return 1
    _ihs=`sha1_of "$1"`
    [ "$_ihs" = "$FACTORY_SHA1" ]
}

# free_kb PATH -> kilobytes free from df -k, or nothing: the word before the last one that is digits and % (Capacity), digits
# too. Pure shell: RCC has no awk (car 2026-11-16), and the unit's df -k prints no header line.
free_kb() {
    o=`$DFBIN -k "$1" 2>/dev/null`
    fv=""; fp=""
    set -f
    for fw in $o; do
        case "$fw" in
            *%) fn=${fw%\%}
                case "$fn" in ""|*[!0-9]*) ;; *) case "$fp" in ""|*[!0-9]*) ;; *) fv=$fp ;; esac ;; esac ;;
        esac
        fp=$fw
    done
    set +f
    [ -n "$fv" ] && echo "$fv"
    return 0
}

save_log() {    # the RAM log to RESULT_FILE on the card (append), at the end when the card is writable
    if [ ! -s "$RAM" ]; then rm -f "$RAM" 2>/dev/null; return 0; fi
    [ -n "$T" ] || mount -uw "$MED" 2>/dev/null
    if cat "$RAM" >> "$MED/$RESULT_FILE" 2>/dev/null; then
        rm -f "$RAM" 2>/dev/null
        flush
    fi
    return 0
}

if [ "$MODE" = save-log ]; then
    RESULT_FILE=WLCP_RESCUE_RESULT.txt
    save_log
    exit 0
fi

# ---------------------------------------------------------------- rescue
RESULT_FILE=WLCP_RESCUE_RESULT.txt

# F10 of the BT path review: a rescue on a unit with nothing of wlcp installed never hashed anything, so a dry run could not tell whether
# sha1sum works in update mode. Every rescue run therefore hashes the live btstack (read only), logs its size and sha1 and says whether it
# equals the factory pin. HASH_RES: ok (equals the pin), differs (a readable file that is not the factory one: wrapper or other), tool (the
# sha1 tool gave nothing for a file that exists: it does not work here), missing (no such file).
hash_report() {
    HASH_RES=missing
    if [ ! -f "$BTS" ]; then log "  live btstack $BTS: not found"; return 0; fi
    _hsz=`size_of "$BTS"`
    _hh=`sha1_of "$BTS"`
    if [ -z "$_hh" ]; then
        HASH_RES=tool
        log "  sha1 tool: $SHA1 gave NO sha1 for $BTS (size $_hsz): hashing does not work in this mode"
    elif [ "$_hsz" = "$FACTORY_SIZE" ] && [ "$_hh" = "$FACTORY_SHA1" ]; then
        HASH_RES=ok
        log "  sha1 tool: works ($SHA1); live btstack size $_hsz sha1 $_hh EQUALS the factory pin (size $FACTORY_SIZE sha1 $FACTORY_SHA1)"
    else
        HASH_RES=differs
        log "  sha1 tool: works ($SHA1); live btstack size $_hsz sha1 $_hh does NOT equal the factory pin (size $FACTORY_SIZE sha1 $FACTORY_SHA1)"
    fi
}

state() {
    for f in "$BTS" "$KEPT" "$PERSIST/ENABLED" "$PERSIST/BT_DISABLED" "$WD_BIN" "$WD_CONF" "$RAMD/wlcpd.pid" $RX_FILES "$RAMD/wlcp-guard.pid"; do
        if [ -e "$f" ]; then _fsz=`size_of "$f"`; log "  present: $f ($_fsz B)"; else log "  absent: $f"; fi
    done
}

# the daemons: SIGTERM to the pid that its own pid file AND the guard's record (<name>.started) name (no name check: pidin
# cuts names to 18 characters; on MMX, where it runs; this script runs on RCC, whose pids are others),
# then its two files go. The pid file lives in /ramdisk: it exists only when wlcpd was started in this boot (update mode is a boot of its
# own). Sets WD_RES for the log.
# term_named NAME WHO: SIGTERM to the pid that NAME.pid and NAME.started (written by WHO) both name
term_named() {
    [ -f "$RAMD/$1.pid" ] || return 0
    wp=""; wm=""
    read wp < "$RAMD/$1.pid"
    [ -f "$RAMD/$1.started" ] && read wm < "$RAMD/$1.started"
    [ "$wm" = "$wp" ] || wp="x$wp"
    case "$wp" in
        ""|*[!0-9]*) log "  $1.pid ($wp) is not the pid the $2 started (${wm:-no record}): nothing signalled" ;;
        *) if [ -n "$T" ]; then kill "$wp" 2>/dev/null; else on -f mmx /bin/ksh -c "kill $wp" >/dev/null 2>&1; fi
           log "  $1 pid $wp (from its pid file): SIGTERM sent on MMX" ;;
    esac
}

wd_rescue() {
    WD_RES="no daemon files"
    if [ -f "$RAMD/wlcp-guard.pid" ]; then
        { echo stop > "$RAMD/wlcp-guard.stop"; } 2>/dev/null
        log "  wlcp-guard: stop file written (it also ends by itself without ENABLED)"
    fi
    term_named wlcp-bonjour guard
    term_named airplayd guard
    term_named wlcpd guard
    _rx_any=no
    for f in $RX_FILES; do [ -e "$f" ] && _rx_any=yes; done
    if [ -e "$WD_BIN" ] || [ -e "$WD_CONF" ] || [ $_rx_any = yes ]; then
        rm -f "$WD_BIN" "$WD_CONF" $RX_FILES 2>/dev/null
        _rx_any=no
        for f in "$WD_BIN" "$WD_CONF" $RX_FILES; do [ -e "$f" ] && _rx_any=yes; done
        if [ $_rx_any = yes ]; then WD_RES="daemon files could NOT be deleted"; else WD_RES="daemon files deleted"; fi
        log "  wlcpd and receiver: $WD_RES"
    fi
}

# one attempt, only the steps of the header; sets R_STATE
attempt() {
    R_STATE=
    [ -d "$APP/eso/bin/apps" ] || { R_STATE=unreachable; return 0; }
    [ -n "$T" ] || mount -uw "$N/mnt/app" 2>/dev/null
    [ -n "$T" ] || mount -uw "$N/mnt/persist" 2>/dev/null
    # 1. switch the wrapper off, but only where something of wlcp exists (a unit without it is left untouched)
    if [ -d "$PERSIST" ] || [ -d "$ROOT" ]; then
        rm -f "$PERSIST/ENABLED" 2>/dev/null
        rm -f "$PERSIST/BT_ACCEPT_NO_DAEMON" 2>/dev/null     # the hand-made 2b test switch must not outlive a rescue (review N5)
        mkdir -p "$PERSIST" 2>/dev/null
        touch "$PERSIST/BT_DISABLED" 2>/dev/null
        if [ -e "$PERSIST/ENABLED" ] || [ ! -e "$PERSIST/BT_DISABLED" ]; then R_STATE=switch-failed; return 0; fi
        wd_rescue
    else
        R_STATE=nothing; return 0
    fi
    # 2. the factory file back
    if is_factory "$BTS"; then R_STATE=factory; return 0; fi
    if [ ! -f "$KEPT" ]; then R_STATE=no-copy; return 0; fi
    if ! is_factory "$KEPT"; then R_STATE=copy-bad; return 0; fi
    k=`free_kb "$APP"`
    case "$k" in ""|*[!0-9]*) R_STATE=space-unknown; return 0 ;; esac
    [ "$k" -ge "$FLOOR_APP_KB" ] || { R_STATE=low-space; return 0; }
    rm -f "$BTS.wlcp-rescue" 2>/dev/null
    cp "$KEPT" "$BTS.wlcp-rescue" 2>/dev/null
    if is_factory "$BTS.wlcp-rescue"; then
        chmod 755 "$BTS.wlcp-rescue" 2>/dev/null
        mv -f "$BTS.wlcp-rescue" "$BTS" 2>/dev/null
        flush
        if is_factory "$BTS"; then R_STATE=restored; else R_STATE=restore-failed; fi
    else
        rm -f "$BTS.wlcp-rescue" 2>/dev/null
        R_STATE=stage-failed
    fi
    return 0
}

if [ "$MODE" = rescue ]; then
    log "=== WLCP RESCUE start ==="
    log "`date 2>&1`"
    log "medium=$MED hw=$2"
    [ -n "$T" ] || mount -uw "$MED" 2>/dev/null
    log "--- BEFORE:"
    state
    i=0; R_STATE=unreachable
    while [ $i -lt 6 ]; do
        attempt
        [ "$R_STATE" != unreachable ] && break
        log "attempt $i: MMX not reachable, again in 10 s"
        sleep ${WLCP_SERVICE_TEST_SLEEP:-10}
        i=$((i + 1))
    done
    log "--- AFTER:"
    state
    log "--- HASH CHECK (read only):"
    hash_report
    case "$R_STATE" in
        nothing)
            if [ "$HASH_RES" = tool ] || [ "$HASH_RES" = missing ]; then
                log "RESULT=UNSURE_HASH_TOOL_NOT_USABLE_IN_THIS_MODE (nothing of wlcp is on this unit and nothing was changed, but the live btstack could not be hashed: a real rescue could not verify the factory file; do not run WL install)"
            elif [ "$HASH_RES" = differs ]; then
                log "RESULT=UNSURE_BTSTACK_IS_NOT_THE_FACTORY_FILE (nothing of wlcp is on this unit and nothing was changed; the hash tool works, but btstack differs from the pin: do not run WL install)"
            else
                log "RESULT=OK_NOTHING_OF_WLCP_ON_THIS_UNIT (nothing was changed; sha1 tool works, live btstack equals the factory pin)"
            fi ;;
        factory)   log "RESULT=OK (wrapper switched off: ENABLED removed, BT_DISABLED written; btstack is the factory file, verified)" ;;
        restored)  log "RESULT=OK (wrapper switched off; the factory btstack was put back from the kept copy and verified)" ;;
        copy-bad)  log "RESULT=UNSURE_KEPT_COPY_NOT_FACTORY (wrapper switched off by ENABLED removal and BT_DISABLED; btstack was NOT replaced: the kept copy does not verify; nothing was overwritten)" ;;
        no-copy)   log "RESULT=UNSURE_NO_KEPT_COPY (wrapper switched off; btstack is not the factory file and there is no kept copy; nothing was overwritten)" ;;
        low-space|space-unknown) log "RESULT=UNSURE_$R_STATE (wrapper switched off; btstack not replaced: /mnt/app free space below $FLOOR_APP_KB KB or unreadable)" ;;
        stage-failed|restore-failed) log "RESULT=UNSURE_$R_STATE (wrapper switched off; the factory file could not be put back and verified)" ;;
        switch-failed) log "RESULT=UNSURE_SWITCH_OFF_FAILED (ENABLED/BT_DISABLED could not be changed; nothing else was done)" ;;
        *)         log "RESULT=UNSURE_MMX_NOT_REACHABLE (nothing was changed; keep this log and ask for help)" ;;
    esac
    log "=== WLCP RESCUE end ==="
    save_log
    exit 0
fi

# ---------------------------------------------------------------- logs
OUT="$MED/WLCP_LOGS"
RES="$OUT/WLCP_LOGS_RESULT.txt"
[ -n "$T" ] || mount -uw "$MED" 2>/dev/null
mkdir -p "$OUT" 2>/dev/null
rlog() { echo "$*" >> "$RES" 2>/dev/null; }

# first free name on the card: NAME, NAME-2, NAME-3 ... (never overwrite)
free_name() {
    _b=${1%.txt}
    _d="$OUT/$1"; _i=2
    while [ -e "$_d" ]; do _d="$OUT/$_b-$_i.txt"; _i=$((_i + 1)); done
    echo "$_d"
}

COPIED=0
FAILED=0
copy_one() {    # SRC DESTNAME
    [ -f "$1" ] || return 0
    _dst=`free_name "$2"`
    cp "$1" "$_dst" 2>/dev/null
    _ssz=`size_of "$1"`
    _dsz=`size_of "$_dst"`
    if [ -n "$_ssz" ] && [ "$_dsz" = "$_ssz" ]; then
        COPIED=$((COPIED + 1)); rlog "copied $1 -> ${_dst##*/} ($_dsz B)"
    else
        FAILED=$((FAILED + 1)); rlog "FAILED $1 -> ${_dst##*/}"
    fi
}

rlog "=== WLCP LOGS start"
rlog "`date 2>&1`"
rlog "medium=$MED"
for f in "$ROOT/logs"/*; do
    [ -f "$f" ] && copy_one "$f" "app-${f##*/}"
done
for n in wifi-test.log.1 wifi-test.log gem.log.1 gem.log wifi-test.count probe.log.1 probe.log; do
    f="$PERSIST/$n"
    [ -f "$f" ] && copy_one "$f" "persist-$n.txt"
done
# every WL log (since 2026-11-28 in /mnt/ota/wlcp/logs; older cards: /ramdisk/wlcp below)
for f in "$N/mnt/ota/wlcp/logs"/*.log.1 "$N/mnt/ota/wlcp/logs"/*.log.old "$N/mnt/ota/wlcp/logs"/*.log; do
    [ -f "$f" ] && copy_one "$f" "logs-${f##*/}.txt"
done
for f in "$RAMD"/*.log "$RAMD/fw-watch.log.1" "$RAMD/wlcp-guard.log.1" "$RAMD"/*.log.old "$RAMD/wlcp-guard.state"; do
    [ -f "$f" ] && copy_one "$f" "ram-${f##*/}.txt"
done
# the state markers as a list (names and sizes only), no content
LIST="$OUT/wlcp-markers.txt"
LIST=`free_name wlcp-markers.txt`
{ echo "persist (/mnt/persist/wlcp):"; ls -l "$PERSIST" 2>&1; ls -l "$N/mnt/ota/wlcp/logs" 2>&1
  echo "app (/mnt/app/wlcp):"; ls -l "$ROOT" 2>&1; ls -l "$ROOT/bt" 2>&1; ls -l "$ROOT/logs" 2>&1
  echo "ramdisk (/ramdisk/wlcp):"; ls -l "$RAMD" 2>&1
  echo "install record (/mnt/app/wlcp/bt/INSTALLED):"; cat "$ROOT/bt/INSTALLED" 2>&1; } > "$LIST" 2>/dev/null
rlog "listed markers -> ${LIST##*/}"
flush
if [ $FAILED -gt 0 ]; then
    rlog "RESULT=FAILED copied=$COPIED failed=$FAILED"
elif [ $COPIED -eq 0 ]; then
    rlog "RESULT=NO_LOGS copied=0 (use WL save logs first; the volatile logs of the normal run are gone after the restart)"
else
    rlog "RESULT=OK copied=$COPIED"
fi
rlog "=== WLCP LOGS end"
flush
exit 0
