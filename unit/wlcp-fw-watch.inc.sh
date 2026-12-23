# SPDX-License-Identifier: GPL-3.0-or-later
# The body of the hotspot firewall watcher (runs on the MMX node, needs nothing from the SD card):
#   /mnt/app/wlcp/bt/wlcp-fw.sh made by the card builder (card/wlcp_card.py fw_script) on a card with the automatic firewall: the
#                               fw definitions of unit/wlcp-fw-defs.inc.sh, then this body; PFCTL and CANDS empty (found here), the
#                               rules file written from RULESTEXT. wlcp-guard runs it at its start (every unit start with WL on).
#                               (PFCTL and CANDS may also be set in the header; the tests do that.)
# Arguments: [watch [GUARD_PID [auto]]] | close
#   watch   the watcher (one instance, fw-watch.pid): every INT s the live rules; exactly one base live (NAT decides between
#           equal ones) -> that base with our rules above its uap0 block line, checked with -nvf (shape, NAT) before and after the
#           load (otherwise the base again). With GUARD_PID: when that pid is gone the watcher closes the firewall (as close) and
#           ends. "auto": the first apply is the open at the guard's start (the log says so); it counts as one of MAX.
#           Every round it also ends by itself (closing the firewall first, as when the guard is gone) when its own script file
#           is gone (uninstall, install or the rescue card: "close" can no longer run) or, under a guard, when
#           /mnt/persist/wlcp/ENABLED is gone. Right before a load the live rules and NAT are read once more: a base reloaded
#           by the firmware in between -> nothing loaded, the next round looks again.
#   close   the watcher is stopped first (stop file, at most 10 s; one that does not end: nothing
#           is loaded), then, when exactly one base is live WITH our rules (NAT decides), that base is loaded again and checked
#           (filter rules = the base, NAT, anchor wlan_data and blacklist unchanged); anything else: one log line, nothing loaded.
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/bin:/mnt/app/armle/usr/sbin
LC_ALL=C
LANG=C
export PATH LC_ALL LANG
unset LD_PRELOAD
D=$WR/ramdisk/wlcp
# the log on persistent storage (user decision 2026-11-28), only while the guard keeps the free-space marker
LOG=$WR/mnt/ota/wlcp/logs/fw-watch.log
LOGOK=$D/log-space-ok
PIDF=$D/fw-watch.pid
STOP=$D/fw-watch.stop
CNT=$D/fw-watch.count
RULES=$D/fw-watch.rules
OFF=$WR/mnt/persist/wlcp/FW_WATCH_DISABLED
EN=$WR/mnt/persist/wlcp/ENABLED
SELF=$0
T=$D/fw-watch.tmp
ACT=${1:-watch}
GUARD=${2:-}
HOW=${3:-}
case "$GUARD" in *[!0-9]*) GUARD="" ;; esac
# the script finds pfctl and the base files itself when its header leaves them empty
if [ -z "$PFCTL" ]; then
    for _d in /mnt/app/armle/sbin /sbin /usr/sbin /bin /usr/bin; do
        if [ -x "$WR$_d/pfctl" ]; then PFCTL=$WR$_d/pfctl; break; fi
    done
fi
if [ -z "$CANDS" ]; then
    [ -f "$WR/etc/pf.conf" ] || CANDS=/mnt/system/etc/pf.conf
    for _d in $CANDLIST; do CANDS="$CANDS $_d"; done
fi

fsize() {
    _z=`ls -ln "$1" 2>/dev/null` || { echo 0; return 0; }
    set -- $_z
    case "$5" in ""|*[!0-9]*) echo 0 ;; *) echo "$5" ;; esac
}
# one line into the log; above CAP bytes the log becomes fw-watch.log.1 (the older copy is replaced)
wlog() {
    [ -e "$LOGOK" ] || return 0
    _s=`fsize "$LOG"`
    if [ "$_s" -gt "$CAP" ]; then mv -f "$LOG" "$LOG.1" 2>/dev/null || rm -f "$LOG" 2>/dev/null; fi
    _d=`date 2>/dev/null`
    { echo "[$_d] $*" >> "$LOG"; } 2>/dev/null
}
LAST=""
# KEY TEXT: TEXT into the log only when KEY differs from the last one (a state is logged once, not every round)
note() {
    [ "$1" = "$LAST" ] && return 0
    LAST=$1
    shift
    wlog "$*"
}
# free KB on /ramdisk (the card's rule: the word before the one that ends in %), empty when unknown
freekb() {
    _o=`$DFB -k "$WR/ramdisk" 2>/dev/null`
    _v=""
    _p=""
    set -f
    for _w in $_o; do
        case "$_w" in
            *%) _n=${_w%\%}
                case "$_n" in ""|*[!0-9]*) ;; *) case "$_p" in ""|*[!0-9]*) ;; *) _v=$_p ;; esac ;; esac ;;
        esac
        _p=$_w
    done
    set +f
    echo "$_v"
}
same() {
    awk 'FILENAME == ARGV[1] { a[++n] = $0; next } { m++; if (m > n || a[m] != $0) d = 1 } END { exit (d || m != n) ? 1 : 0 }' "$1" "$2" 2>/dev/null
}
shape() {
    awk -v blk="$BLK" "$SHAPE" "$1" "$2" > "$T.shape" 2>/dev/null
    R=""
    read R < "$T.shape" 2>/dev/null
    [ -n "$R" ] || R=other
}
lines() { awk 'END { print NR + 0 }' "$1" 2>/dev/null; }
# the live filter rules -> $T.sel; false when pfctl fails or prints no rule
live() {
    "$PFCTL" -sr > "$T.r" 2>/dev/null || { rm -f "$T.r"; return 1; }
    awk "$SEL" "$T.r" > "$T.sel" 2>/dev/null
    rm -f "$T.r"
    [ -s "$T.sel" ]
}
# the live NAT rules -> FILE
livenat() {
    "$PFCTL" -sn > "$T.n" 2>/dev/null || { rm -f "$T.n"; return 1; }
    awk "$NATSEL" "$T.n" > "$1" 2>/dev/null
    rm -f "$T.n"
    return 0
}
anch() { "$PFCTL" -a wlan_data -sr > "$1" 2>/dev/null; }
# NV FILE OUT: OUT = the -nvf output NV of the pf file FILE cut to its main ruleset (FW_MAIN of the fw definitions: the rules of
# its "load anchor" lines, which -sr does not show, are cut off by content); false when that cannot be done safely
mainonly() {
    ( : > "$T.anc" ) 2>/dev/null || return 1
    awk "$FW_LOADS" "$2" > "$T.ld" 2>/dev/null || { rm -f "$T.ld" "$T.anc"; return 1; }
    while read _a; do
        case "$_a" in /*) ;; *) rm -f "$T.ld" "$T.anc"; return 1 ;; esac
        "$PFCTL" -nvf "$WR$_a" >> "$T.anc" 2>/dev/null || { rm -f "$T.ld" "$T.anc"; return 1; }
    done < "$T.ld"
    awk "$FW_MAIN" "$T.anc" "$1" > "$3" 2>/dev/null
    _r=$?
    rm -f "$T.ld" "$T.anc"
    return $_r
}
stop_now() {
    rm -f "$T".* 2>/dev/null
    _q=""
    read _q < "$PIDF" 2>/dev/null
    [ "$_q" = "$$" ] && rm -f "$PIDF" 2>/dev/null
    exit 0
}

# INDEX BASE: the base was reloaded by the firmware: our block again above its uap0 block line, checked before and after
reapply() {
    _i=$1
    _b=$2
    if [ "$N" -ge "$MAX" ]; then
        wlog "$_b was reloaded, but the limit of $MAX re-applies in this boot is reached: the watcher ends (a restart of the unit starts it again)"
        stop_now
    fi
    _f=`freekb`
    case "$_f" in ""|*[!0-9]*) note nofree "$_b was reloaded; the free space on /ramdisk cannot be read: not re-applied"; return 0 ;; esac
    if [ "$_f" -lt "$FLOOR" ]; then note lowfree "$_b was reloaded; only $_f KB free on /ramdisk ($FLOOR needed): not re-applied"; return 0; fi
    "$PFCTL" -t blacklist -T show > "$T.t" 2>/dev/null
    _n=`lines "$T.t"`
    rm -f "$T.t"
    if [ "${_n:-0}" != 0 ]; then note black "$_b was reloaded; the blacklist has $_n entries (a reload would empty it): not re-applied"; return 0; fi
    awk -v re="$RE" "$INS" "$RULES" "$WR$_b" > "$T.new" 2>/dev/null
    if ! "$PFCTL" -nvf "$T.new" > "$T.nv" 2>/dev/null; then
        rm -f "$T.nv" "$T.new"
        note rej "$_b was reloaded; pfctl rejects the rebuilt file: not loaded"
        return 0
    fi
    if ! mainonly "$T.nv" "$T.new" "$T.mv"; then
        rm -f "$T.nv" "$T.mv" "$T.new"
        note anc "$_b was reloaded; the rules of the rebuilt file's load anchor lines are not those of its anchor files: not loaded"
        return 0
    fi
    awk "$SEL" "$T.mv" > "$T.ns" 2>/dev/null
    awk "$NATSEL" "$T.mv" > "$T.nn" 2>/dev/null
    rm -f "$T.nv" "$T.mv"
    shape "$T.b$_i.sel" "$T.ns"
    case "$R" in
        "ours "*) _k=${R#ours } ;;
        *) rm -f "$T.new" "$T.ns" "$T.nn"; note shape "$_b was reloaded; the rebuilt file is not the base plus one block above its uap0 block line: not loaded"; return 0 ;;
    esac
    if ! same "$T.nn" "$T.ln"; then
        rm -f "$T.new" "$T.ns" "$T.nn"
        note nat "$_b was reloaded; the rebuilt file would change the NAT rules: not loaded"
        return 0
    fi
    rm -f "$T.nn"
    anch "$T.a0"
    [ -e "$STOP" ] && return 0
    # the live rules once more right before the load: still exactly this base with its NAT (a reload by the firmware since the
    # check above would otherwise be overwritten with a file built from the old base)
    if ! live || ! livenat "$T.l2"; then
        rm -f "$T.new" "$T.ns" "$T.a0" "$T.l2"
        note race "$_b was reloaded; the live rules could not be read again right before the load: not loaded"
        return 0
    fi
    shape "$T.b$_i.sel" "$T.sel"
    if [ "$R" != same ] || ! same "$T.l2" "$T.ln"; then
        rm -f "$T.new" "$T.ns" "$T.a0" "$T.l2"
        note race "$_b was reloaded; the live rules changed again while the new file was checked: not loaded (the next round looks again)"
        return 0
    fi
    rm -f "$T.l2"
    N=$((N + 1))
    { echo "$N" > "$CNT"; } 2>/dev/null
    LAST=""
    if "$PFCTL" -f "$T.new" > /dev/null 2>&1 && live && livenat "$T.an" && anch "$T.a1"; then
        shape "$T.ns" "$T.sel"
        if [ "$R" = same ] && same "$T.ln" "$T.an" && same "$T.a0" "$T.a1"; then
            if [ "$HOW" = auto ] && [ -z "$OPENED" ]; then
                wlog "guard start (wlcp-guard, auto firewall): our $_k rules applied above the uap0 block line of $_b; NAT and anchor unchanged (apply $N of $MAX)"
            else
                wlog "$_b was reloaded (connectionmanager): our $_k rules re-applied above its uap0 block line; NAT and anchor unchanged (re-apply $N of $MAX)"
            fi
            OPENED=yes
            rm -f "$T.new" "$T.ns" "$T.an" "$T.a0" "$T.a1"
            return 0
        fi
    fi
    wlog "re-apply $N of $MAX on $_b: the rules after loading are not as expected: loading $_b again"
    if "$PFCTL" -f "$WR$_b" > /dev/null 2>&1 && live; then
        shape "$T.b$_i.sel" "$T.sel"
        if [ "$R" = same ]; then wlog "$_b loaded again and checked (CarPlay ports on the hotspot closed)"
        else wlog "$_b loaded again, but the live rules differ from it"; fi
    else
        wlog "loading $_b again failed"
    fi
    rm -f "$T.new" "$T.ns" "$T.an" "$T.a0" "$T.a1"
    return 0
}

# one round: what is live, and what to do about it
check() {
    if ! live; then note noread "pfctl -sr failed or printed no rule: nothing done"; return 0; fi
    HIT=""
    NH=0
    for i in $BL; do
        shape "$T.b$i.sel" "$T.sel"
        case "$R" in
            "ours "*) read BN < "$T.b$i.name"; note "open$i" "our rules are live (base $BN, ${R#ours } rules)"; return 0 ;;
            same) HIT="$HIT $i"; NH=$((NH + 1)) ;;
        esac
    done
    if [ $NH = 0 ]; then note unknown "the live rules are no base file, with or without ours (unknown): left alone"; return 0; fi
    if ! livenat "$T.ln"; then note nonat "pfctl -sn failed: nothing done"; return 0; fi
    PICK=""
    NM=0
    for i in $HIT; do
        if same "$T.b$i.nat" "$T.ln"; then PICK=$i; NM=$((NM + 1)); fi
    done
    if [ $NM != 1 ]; then note "amb$NH.$NM" "the live rules equal $NH base file(s) and the NAT rules match $NM of them (unknown): left alone"; return 0; fi
    read BN < "$T.b$PICK.name"
    reapply "$PICK" "$BN"
}

# the filter and NAT rules of every base file -> BL (indexes), BNAMES; false when none can be read (the files do not change while
# the unit runs)
load_bases() {
    BL=""
    NB=0
    BNAMES=""
    for c in $CANDS; do
        [ -f "$WR$c" ] || continue
        NB=$((NB + 1))
        if ! "$PFCTL" -nvf "$WR$c" > "$T.nv" 2>/dev/null; then wlog "base $c: pfctl -nvf failed, not watched"; continue; fi
        if ! mainonly "$T.nv" "$WR$c" "$T.mv"; then wlog "base $c: the rules of its load anchor lines are not those of its anchor files, not watched"; continue; fi
        awk "$SEL" "$T.mv" > "$T.b$NB.sel" 2>/dev/null
        awk "$NATSEL" "$T.mv" > "$T.b$NB.nat" 2>/dev/null
        { echo "$c" > "$T.b$NB.name"; } 2>/dev/null
        BL="$BL $NB"
        BNAMES="$BNAMES $c"
    done
    rm -f "$T.nv" "$T.mv"
    [ -n "$BL" ]
}

# the base files are loaded (load_bases): exactly one base live WITH our rules (NAT decides) -> that base again, checked
close_restore() {
    if ! live; then wlog "close: pfctl -sr failed or printed no rule: nothing loaded"; return 1; fi
    OURS=""
    NST=0
    for i in $BL; do
        shape "$T.b$i.sel" "$T.sel"
        case "$R" in "ours "*) OURS="$OURS $i" ;; same) NST=$((NST + 1)) ;; esac
    done
    if [ -z "$OURS" ]; then
        if [ $NST -gt 0 ]; then wlog "close: a base file is live as it is (CarPlay ports on the hotspot closed): nothing to do"
        else wlog "close: the live rules are no base file, with or without ours (unknown): nothing loaded (a restart loads the factory rules)"; fi
        return 0
    fi
    if ! livenat "$T.ln"; then wlog "close: pfctl -sn failed: nothing loaded"; return 1; fi
    PICK=""
    NM=0
    for i in $OURS; do
        if same "$T.b$i.nat" "$T.ln"; then PICK=$i; NM=$((NM + 1)); fi
    done
    if [ $NM != 1 ]; then wlog "close: our rules are live on base files whose NAT rules match $NM of them (unknown): nothing loaded"; return 1; fi
    read BN < "$T.b$PICK.name"
    anch "$T.a0"
    "$PFCTL" -t blacklist -T show > "$T.t0" 2>/dev/null
    if "$PFCTL" -f "$WR$BN" > /dev/null 2>&1 && live && livenat "$T.an" && anch "$T.a1"; then
        "$PFCTL" -t blacklist -T show > "$T.t1" 2>/dev/null
        shape "$T.b$PICK.sel" "$T.sel"
        if [ "$R" = same ] && same "$T.ln" "$T.an" && same "$T.a0" "$T.a1" && same "$T.t0" "$T.t1"; then
            wlog "close: $BN loaded again and checked (CarPlay ports on the hotspot closed; NAT, anchor wlan_data and blacklist unchanged)"
            rm -f "$T.ln" "$T.an" "$T.a0" "$T.a1" "$T.t0" "$T.t1"
            return 0
        fi
    fi
    wlog "close: after loading $BN the rules are NOT as expected: restart the unit (that loads the factory rules)"
    rm -f "$T.ln" "$T.an" "$T.a0" "$T.a1" "$T.t0" "$T.t1"
    return 1
}

# close: the watcher first (it would put our rules back), then the base
close_main() {
    [ -d "$D" ] || exit 0
    if [ -z "$PFCTL" ]; then wlog "close: no pfctl found: nothing loaded"; exit 1; fi
    if [ -f "$PIDF" ]; then
        ( : > "$STOP" ) 2>/dev/null
        _i=0
        while [ -f "$PIDF" ] && [ $_i -lt 10 ]; do sleep 1; _i=$((_i + 1)); done
        if [ -f "$PIDF" ]; then
            _q=""
            read _q < "$PIDF" 2>/dev/null
            case "$_q" in
                ""|*[!0-9]*) ;;
                *) if kill -0 "$_q" 2>/dev/null; then wlog "close: the watcher (pid $_q) did not end within 10 s: nothing loaded (it ends at its next round)"; exit 1; fi ;;
            esac
            rm -f "$PIDF" 2>/dev/null
        fi
    fi
    rm -f "$STOP" 2>/dev/null
    if ! load_bases; then wlog "close: no base file could be read: nothing loaded"; rm -f "$T".* 2>/dev/null; exit 1; fi
    close_restore
    _r=$?
    rm -f "$T".* 2>/dev/null
    exit $_r
}

case "$ACT" in
    close) close_main ;;
    watch) ;;
    *) exit 2 ;;
esac
[ -d "$D" ] || exit 0
if [ -f "$PIDF" ]; then
    _q=""
    read _q < "$PIDF" 2>/dev/null
    case "$_q" in ""|*[!0-9]*) ;; *) if [ "$_q" != "$$" ] && kill -0 "$_q" 2>/dev/null; then exit 0; fi ;; esac
fi
if [ -z "$PFCTL" ]; then wlog "no pfctl found: the watcher does not start"; exit 0; fi
{ echo "$$" > "$PIDF"; } 2>/dev/null
trap 'wlog "signal: the watcher ends"; stop_now' TERM INT
trap '' HUP
# the guard's start: a stop file left by an earlier close of this boot is not meant for this watcher
[ -n "$GUARD" ] && rm -f "$STOP" 2>/dev/null
# the script carries the rules itself (RULESTEXT of its header)
if [ -n "$RULESTEXT" ]; then { echo "$RULESTEXT" > "$RULES"; } 2>/dev/null; fi
N=0
[ -f "$CNT" ] && read N < "$CNT"
case "$N" in ""|*[!0-9]*) N=0 ;; esac
OPENED=""
if ! load_bases; then wlog "no base file could be read: the watcher ends"; stop_now; fi
if [ -n "$GUARD" ]; then wlog "watcher started by wlcp-guard (pid $GUARD), pid $$, every $INT s; base files:$BNAMES; applies in this boot so far: $N of $MAX"
else wlog "watcher started, pid $$, every $INT s; base files:$BNAMES; re-applies in this boot so far: $N of $MAX"; fi
while :; do
    if [ ! -f "$SELF" ]; then
        wlog "its own script $SELF is gone (uninstall, install or rescue card): the watcher closes the firewall and ends"
        close_restore
        stop_now
    fi
    if [ -n "$GUARD" ] && [ ! -e "$EN" ]; then
        wlog "ENABLED is gone (WL switched off): the watcher closes the firewall and ends"
        close_restore
        stop_now
    fi
    if [ -e "$STOP" ]; then wlog "stop file found: the watcher ends"; stop_now; fi
    if [ -e "$OFF" ]; then wlog "kill switch FW_WATCH_DISABLED found: the watcher ends"; stop_now; fi
    _q=""
    read _q < "$PIDF" 2>/dev/null
    [ "$_q" = "$$" ] || { wlog "the pid file no longer names this watcher: it ends"; stop_now; }
    if [ -n "$GUARD" ] && ! kill -0 "$GUARD" 2>/dev/null; then
        wlog "wlcp-guard (pid $GUARD) is gone: the watcher closes the firewall and ends"
        close_restore
        stop_now
    fi
    check
    sleep "$INT"
done
