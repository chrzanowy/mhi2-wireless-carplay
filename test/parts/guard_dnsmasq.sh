# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: dnsmasq authoritative (g_dnsauth alone, fake dnsmasq and pidin)
# runs: every shell
# quick: no
# ---- dnsmasq authoritative (2026-12-17): g_dnsauth and helpers cut out of the guard, run under this shell with a fake pidin
# ("pidin -p dnsmasq arg": a header and one line per live pid of $d/dq/<pid>, whose content is the argument list) and a fake dnsmasq
# (records its environment and whether the include had the line, then leaves a "sleep" as the daemon, like the real one that puts
# itself in the background; a file fail<n> makes our start n fail). Short limits here: DA_WAIT=4, DA_INT=1, DA_TERMW=2, DA_VERW=3,
# DA_WATCH=2, DA_REDO=2. Steps: rx / off / mac (mode), sw / nosw (DNSMASQ_AUTH_OFF), up (the factory start of one more dnsmasq),
# sdis (what the connection manager does: the include rewritten with a dhcp-host line, dnsmasq ended, the factory one started),
# sdisq (only the include rewritten), race (the include rewritten by "the connection manager" right after our append, before the
# read-back), die (every dnsmasq ends by itself), late (guard round 1000), later (an earlier guard ran in this unit start),
# rst (dnsmasq-auth.restarting of a dead earlier guard, old pid dead), rstlive (the same with the pid of the running dnsmasq), ghost
# (rst whose old pid 99998 the next list still shows once, dead by the time it is read), orphan (the guard dies: its orphan watch runs da_orphan),
# stop (da_finish, as when the guard stops), - (a round).
{ echo 'glog() { echo "LOG $*"; }'
  echo 'd=$1; P=$d/p; R=$d/r; T=0; M=rx; TICK=0.1; PIDIN_MAX=10; PI_BIN=$d/pidin'
  echo 'g_pi_find() { test -n "$PI_BIN"; }'
  sed -n '/^g_ctl() {/,/^}/p' "$R/unit/wlcp-guard.sh"
  sed -n '/^DNSMASQ_BIN=/,/^# Client Wi-Fi off while WL runs/p' "$R/unit/wlcp-guard.sh" | sed '$d' | sed 's/^da_scan() {/da_scan_real() {/'
  echo 'DA_SC=0; da_scan() { if test -e $d/race; then DA_SC=$((DA_SC + 1)); if test $DA_SC = 2; then rm -f $d/race; echo "dhcp-host=02:00:00:00:00:88,SDIS2,10.173.189.101" > $SDISF; fi; fi; da_scan_real; }'
  echo 'g_ctl; DNSMASQ_BIN=$d/dnsmasq; SDISF=$d/sdis.conf; DA_WAIT=4; DA_INT=1; DA_TERMW=2; DA_VERW=${DA_TV:-3}; DA_FVERW=${DA_TV:-3}; DA_WATCH=2; DA_REDO=2'
  echo 'while read cmd; do case $cmd in rx|off|mac) M=$cmd ;; sw) : > $DA_OFF ;; nosw) rm -f $DA_OFF ;; up) DQ_FACT=1 $d/dnsmasq ;; sdis) $d/sdis ;; stop) da_finish ;;'
  echo '  sdisq) echo "dhcp-host=02:00:00:00:00:77,SDIS1,10.173.189.100" > $SDISF ;; race) : > $d/race ;; late) T=1000 ;; later) DA_LATER=1 ;; rst) echo 99998 > $DAR ;; rstkid) { echo 99998; for f in $d/par/*; do echo ${f##*/}; done; } > $DAR ;;'
  echo '  rstlive) for f in $d/dq/*; do test -f $f && echo ${f##*/} > $DAR; done ;; ghost) echo 99998 > $DAR; echo "99998 /eso/bin/apps/dnsmasq" > $d/ghost ;;'
  echo '  die) for f in $d/dq/*; do test -f $f && kill -9 ${f##*/} 2>/dev/null; done; sleep 0.2 ;; orphan) da_orphan; DA_ST=done ;; esac'
  echo '  case $cmd in stop|orphan) ;; *) g_dnsauth ;; esac; i=0; while test -n "$DA_QPID" && kill -0 $DA_QPID 2>/dev/null && test $i -lt 10; do sleep 0.1; i=$((i + 1)); done'
  echo '  sleep 0.1; echo "ST $DA_ST"; T=$((T + 1)); done'
} > "$W/dnsauth-harness.sh"
da_reap() { local f; for f in "$W/da"/dq/*; do [ -f "$f" ] && kill -9 "${f##*/}" 2>/dev/null; done; }
da_case() {   # FACTORY (none | "" = plain | its arguments) INCLUDE (none | content) STEPS... -> $W/da/out, our starts in $W/da/starts;
              # DA_KEEP=1: the same unit (dir, processes, marker), a new guard; DA_STUB=1: the factory dnsmasq ignores SIGTERM; DA_FAIL="n...": our start n fails
    local d="$W/da" n
    if [ "${DA_KEEP:-}" != 1 ]; then
        da_reap; rm -rf "$d"; mkdir -p "$d/p" "$d/r" "$d/dq" "$d/par"; [ -z "${DA_HELPER:-}" ] || : > "$d/helper"; [ -z "${DA_NOFAM:-}" ] || : > "$d/nofam"; [ -z "${DA_LINGER:-}" ] || echo "$DA_LINGER" > "$d/linger"
        { echo '#!/bin/sh'; echo 'd='"$d"; echo 'if [ "$*" = "-p dnsmasq family" ]; then [ -e $d/nofam ] && exit 1; echo "     pid name                   sid    pgrp    ppid sibling   child"'
          echo '  for f in $d/dq/*; do [ -f "$f" ] || continue; p=${f##*/}; kill -0 $p 2>/dev/null && echo "$p o/bin/apps/dnsmasq 7 7 $(q=$(cat $d/par/$p 2>/dev/null); if [ "$q" = 4242 ] || kill -0 $q 2>/dev/null; then echo $q; else echo 1; fi)"; done; exit 0; fi'
          echo '[ "$*" = "-p dnsmasq arg" ] || exit 9'; echo 'echo "     pid Arguments"'
          echo 'for f in $d/dq/*; do [ -f "$f" ] || continue; p=${f##*/}; kill -0 $p 2>/dev/null && echo "$p $(cat $f)"; done'
          echo '[ -f $d/ghost ] && { cat $d/ghost; rm -f $d/ghost; }; exit 0'; } > "$d/pidin"
        { echo '#!/bin/sh'; echo 'd='"$d"
          echo 'if [ -z "$DQ_FACT" ]; then n=$(cat $d/startn 2>/dev/null || echo 0); n=$((n + 1)); echo $n > $d/startn'
          echo '  echo "start $n preload=[${LD_PRELOAD:-}] hook=[${WLCP_BTHOOK:-}] args=[$*]" >> $d/starts; [ -e $d/slow$n ] && { echo /eso/bin/apps/dnsmasq > $d/dq/$$; sleep 2.5; }; [ -e $d/fail$n ] && exit 2'
          echo '  if grep -qx dhcp-authoritative $d/sdis.conf 2>/dev/null; then echo "conf $n auth" >> $d/starts; else echo "conf $n plain" >> $d/starts; fi; fi'
          echo 'if [ -n "$DQ_STUB" ]; then sh -c "trap \"\" TERM; exec sleep 300" </dev/null >/dev/null 2>&1 & else sleep 300 </dev/null >/dev/null 2>&1 & fi'
          echo 's=$!; echo "/eso/bin/apps/dnsmasq${DQ_ARGS:+ $DQ_ARGS}" > $d/dq/$s; [ -e $d/helper ] || exit 0'
          # the child that runs the dhcp-script: ends a moment (linger) after its server, then a child of pid 1
          echo '( while kill -0 $s 2>/dev/null; do sleep 0.05; done; sleep $(cat $d/linger 2>/dev/null || echo 0.3) ) </dev/null >/dev/null 2>&1 & c=$!; echo $s > $d/par/$c; echo "/eso/bin/apps/dnsmasq${DQ_ARGS:+ $DQ_ARGS}" > $d/dq/$c; exit 0'; } > "$d/dnsmasq"
        { echo '#!/bin/sh'; echo 'd='"$d"; echo 'echo "dhcp-host=02:00:00:00:00:77,SDIS1,10.173.189.100" > $d/sdis.conf'
          echo 'for f in $d/dq/*; do [ -f "$f" ] && kill ${f##*/} 2>/dev/null; done; sleep 0.2; DQ_FACT=1 $d/dnsmasq'; } > "$d/sdis"
        chmod +x "$d/pidin" "$d/dnsmasq" "$d/sdis"
        [ "$2" = none ] || printf '%s' "$2" > "$d/sdis.conf"
        echo "leases" > "$d/leases"
        [ "$1" = none ] || DQ_FACT=1 DQ_ARGS=$1 DQ_STUB=${DA_STUB:-} "$d/dnsmasq"
    fi
    for n in ${DA_FAIL:-}; do : > "$d/fail$n"; done; [ -z "${DA_SLOW:-}" ] || : > "$d/slow$DA_SLOW"
    shift 2; for n in "$@"; do echo "$n"; done | ( LD_PRELOAD=/lib/launcher-test.so WLCP_BTHOOK=bridge; export LD_PRELOAD WLCP_BTHOOK; exec $SH "$W/dnsauth-harness.sh" "$d" ) > "$d/out" 2>&1
}
da_pids() { local f; for f in "$W/da"/dq/*; do [ -f "$f" ] && kill -0 "${f##*/}" 2>/dev/null && echo "${f##*/}"; done; }
da_live() { da_pids | grep -c . ; }
da_starts() { grep -c '^start' "$W/da/starts" 2>/dev/null || true; }
D0='dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100
'
da_case "" "$D0" - - - - - - -
OLD=$(ls "$W/da/dq"); NEW=$(da_pids)
[ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100
dhcp-authoritative" ] && [ "$(cat "$W/da/starts")" = "start 1 preload=[] hook=[] args=[]
conf 1 auth" ] && [ "$(da_live)" = 1 ] && [ -n "$NEW" ] && [ "$(echo "$OLD" | grep -cvx "$NEW")" = 1 ] \
  && grep -q "SIGTERM to pid .* to restart it (leases kept, no station deauthenticated)" "$W/da/out" && grep -q "dnsmasq pid $NEW runs again, now authoritative" "$W/da/out" \
  && grep -qx "state=ok" "$W/da/r/dnsmasq-auth" && grep -qx "pid=$NEW" "$W/da/r/dnsmasq-auth" && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] && [ "$(cat "$W/da/leases")" = leases ] \
  && [ "$(cat "$W/da/r/dnsmasq-auth.orig")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100" ] && [ "$(tail -1 "$W/da/out")" = "ST watch" ] && [ ! -e "$W/da/sdis.conf.new" ] \
  && ok "dnsmasq authoritative: the line appended to the include (old content kept), the factory dnsmasq restarted once (SIGTERM, start without arguments, no preload), checked, marker; then watched" \
  || bad "dnsmasq authoritative: $(cat "$W/da/out" "$W/da/starts" "$W/da/sdis.conf" 2>&1)"
# a second guard of the same unit start: the marker -> only watched, no restart
DA_KEEP=1 da_case x x - - - - -
[ "$(da_starts)" = 1 ] && grep -q "already made authoritative in this unit start" "$W/da/out" && [ "$(da_pids)" = "$NEW" ] \
  && ok "dnsmasq authoritative: the marker of this unit start: a restarted guard only watches (no second restart)" || bad "marker: $(cat "$W/da/out" "$W/da/starts")"
# SDIS rewrites the include and restarts dnsmasq: redone, at most DA_REDO (2) times per unit start
DA_KEEP=1 da_case x x - - sdis - - - - - - - sdis - - - - - - - sdis - - - - - - -
[ "$(da_starts)" = 3 ] && [ "$(grep -c '^conf . auth' "$W/da/starts")" = 3 ] && [ "$(grep -c 'is gone from .* redo [12] of 2' "$W/da/out")" = 2 ] \
  && [ "$(grep -c 'is gone from .* again: already redone 2 times in this unit start, left as it is' "$W/da/out")" = 1 ] && [ "$(da_live)" = 1 ] && [ "$(tail -1 "$W/da/out")" = "ST done" ] \
  && ! grep -qx dhcp-authoritative "$W/da/sdis.conf" && grep -qx 'redo=2' "$W/da/r/dnsmasq-auth" \
  && ok "dnsmasq authoritative: SDIS rewrote the include and restarted dnsmasq -> line added and restarted again, at most DA_REDO times per unit start (logged)" \
  || bad "SDIS redo: $(cat "$W/da/out" "$W/da/starts")"
# the line already there -> no restart
da_case "" "dhcp-authoritative
" - - - -
[ ! -e "$W/da/starts" ] && [ "$(da_live)" = 1 ] && grep -q "dhcp-authoritative is already in .*: nothing to restart" "$W/da/out" && [ "$(cat "$W/da/sdis.conf")" = dhcp-authoritative ] \
  && ok "dnsmasq authoritative: the line already in the include -> nothing written, no restart" || bad "present: $(cat "$W/da/out")"
# the kill switch; then the receiver off; then both allow it -> acts
da_case "" "" sw - - - nosw off - - rx - - - - -
[ "$(grep -c "DNSMASQ_AUTH_OFF: dnsmasq left as it is" "$W/da/out")" = 1 ] && [ "$(da_starts)" = 1 ] && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && [ "$(sed -n '1,9p' "$W/da/out" | grep -c 'SIGTERM')" = 0 ] \
  && ok "dnsmasq authoritative: nothing with DNSMASQ_AUTH_OFF (one line) or while the receiver is off; done once both allow it" || bad "switch: $(cat "$W/da/out")"
da_case "" "" sw - - - - -
[ ! -e "$W/da/starts" ] && [ ! -s "$W/da/sdis.conf" ] && [ ! -e "$W/da/r/dnsmasq-auth" ] && [ "$(da_live)" = 1 ] && ok "  ... DNSMASQ_AUTH_OFF: include, dnsmasq and marker untouched" || bad "switch untouched: $(cat "$W/da/out")"
da_case "" "" off - - - -
[ ! -e "$W/da/starts" ] && [ ! -s "$W/da/sdis.conf" ] && [ ! -e "$W/da/r/dnsmasq-auth" ] && ! grep -q LOG "$W/da/out" && ok "  ... receiver off (WL off): nothing touched, nothing logged" || bad "mode off: $(cat "$W/da/out")"
# no dnsmasq: never started by the guard; looked for for DA_WAIT rounds, then given up
da_case none "" - - - - - - - -
[ ! -e "$W/da/starts" ] && [ "$(da_live)" = 0 ] && [ "$(grep -c "none runs (yet)" "$W/da/out")" = 1 ] && grep -q "none runs 4 s after the guard started: not started by WL" "$W/da/out" && [ "$(tail -1 "$W/da/out")" = "ST done" ] && [ ! -s "$W/da/sdis.conf" ] \
  && ok "dnsmasq authoritative: no dnsmasq runs -> none started, include untouched, looked for DA_WAIT rounds (one line), then given up" || bad "absent: $(cat "$W/da/out")"
# a dnsmasq that appears after the guard started (the factory start later) is taken
da_case none "" - - up - - - - - - -
[ "$(da_starts)" = 1 ] && grep -q "now authoritative" "$W/da/out" && [ "$(da_live)" = 1 ] && ok "dnsmasq authoritative: a dnsmasq that starts after the guard is taken when it appears" || bad "late: $(cat "$W/da/out")"
# the ULP start (with arguments) and two of them: untouched
da_case "-C /etc/dnsmasq_ulp.conf" "" - - - -
[ ! -e "$W/da/starts" ] && [ "$(da_live)" = 1 ] && [ ! -s "$W/da/sdis.conf" ] && grep -q "runs with arguments (-C /etc/dnsmasq_ulp.conf), not the factory hotspot start: left untouched" "$W/da/out" \
  && ok "dnsmasq authoritative: a dnsmasq with arguments (ULP mode) is left untouched (include too)" || bad "args: $(cat "$W/da/out")"
da_case "" "" up - - - - - - - - - -
[ ! -e "$W/da/starts" ] && [ "$(da_live)" = 2 ] && grep -q "2 servers run: left untouched" "$W/da/out" && [ "$(tail -1 "$W/da/out")" = "ST done" ] && ok "dnsmasq authoritative: two dnsmasq servers -> asked again, then untouched" || bad "two: $(cat "$W/da/out")"
# the unit's real picture (car 2026-12-23): one server and its child (dhcp-script): the server is taken, not counted as two
srv() { local p; for p in $(da_pids); do [ -e "$W/da/par/$p" ] || echo "$p"; done; }
DA_TV=9 DA_HELPER=1 da_case "" "$D0" - - - - - - - - - - - - - -
[ "$(da_starts)" = 1 ] && [ "$(srv | grep -c .)" = 1 ] && [ "$(da_live)" = 2 ] && grep -qx "conf 1 auth" "$W/da/starts" && grep -q "dnsmasq pid $(srv) runs again, now authoritative" "$W/da/out" \
  && grep -qx "pid=$(srv)" "$W/da/r/dnsmasq-auth" && ! grep -q "left untouched" "$W/da/out" && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "dnsmasq authoritative: the server with its dhcp-script child -> the server restarted once, authoritative, its pid in the marker" || bad "child: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
DA_TV=9 DA_KEEP=1 da_case x x - - sdis - - - - - - - - - - - - - - - -
[ "$(da_starts)" = 2 ] && [ "$(srv | grep -c .)" = 1 ] && grep -qx "conf 2 auth" "$W/da/starts" && grep -q "redo 1 of 2" "$W/da/out" && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "  ... restarted by the unit (SDIS): redone, the ending child of the old server is no second server" || bad "child sdis: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
DA_HELPER=1 da_case "-C /etc/dnsmasq_ulp.conf" "" - - - - - -
[ ! -e "$W/da/starts" ] && grep -q "runs with arguments (-C /etc/dnsmasq_ulp.conf)" "$W/da/out" && ok "  ... a server with arguments and its child: untouched" || bad "child args: $(cat "$W/da/out")"
DA_HELPER=1 da_case "" "" up - - - - - - - - - -
[ ! -e "$W/da/starts" ] && [ ! -s "$W/da/sdis.conf" ] && grep -q "2 servers run: left untouched" "$W/da/out" && ok "  ... two servers with a child each: untouched" || bad "two with children: $(cat "$W/da/out")"
DA_NOFAM=1 DA_HELPER=1 da_case "" "" - - - - - - - -
[ ! -e "$W/da/starts" ] && [ ! -s "$W/da/sdis.conf" ] && grep -q "gave no usable list: asked again" "$W/da/out" && [ "$(grep -c 'no usable list' "$W/da/out")" = 1 ] && ok "  ... no family list: nothing touched, asked again (one line)" || bad "no family: $(cat "$W/da/out")"
# B1 (review of ab001e8): the old child outlives its server (its script sleeps 3.5 s): never taken for the new server
DA_LINGER=30 DA_TV=9 DA_HELPER=1 DA_FAIL=1 da_case "" "$D0" - - - - - - - - - - - - - - - - - - - - - - - - - - - -
[ "$(da_starts)" = 2 ] && grep -q "WARNING dnsmasq did not come back within 9 s after the restart .*put back as it was, started once more" "$W/da/out" && ! grep -q "now authoritative" "$W/da/out" \
  && grep -q "runs again (second start, the include as it was: not authoritative)" "$W/da/out" && [ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100" ] && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "  ... the old child lingers and our start fails: seen as failed, the include put back, started once more (B1)" || bad "B1 fail: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
DA_LINGER=30 DA_TV=9 DA_HELPER=1 da_case "" "$D0" - - - - - - - - - - - - - -
[ "$(da_starts)" = 1 ] && grep -q "runs again, now authoritative" "$W/da/out" && ! grep -q WARNING "$W/da/out" && grep -qx state=ok "$W/da/r/dnsmasq-auth" && ! grep -qx "$(sed -n 's/^pid=//p' "$W/da/r/dnsmasq-auth")" <<< "$(ls "$W/da/par")" \
  && ok "  ... the old child lingers and our start works: one start, authoritative, no warning (B1)" || bad "B1 ok: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
DA_LINGER=30 DA_TV=5 DA_HELPER=1 DA_FAIL=1 da_case "" "$D0" - - - stop
sleep 0.3
grep -qx state=failed "$W/da/r/dnsmasq-auth" && ! grep -q "checked as the guard stops" "$W/da/out" && grep -q "WARNING dnsmasq not seen 5 s after its start (guard stopping" "$W/da/out" && [ "$(da_starts)" = 2 ] \
  && ok "  ... the same as the guard stops: failed, started once more (B1)" || bad "B1 stop: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# S3 (review of 2b7d4a5): our start is still in the foreground when the list is read, then fails: not taken for the server
DA_SLOW=1 DA_TV=20 DA_HELPER=1 DA_FAIL=1 da_case "" "$D0" - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
[ "$(da_starts)" = 2 ] && ! grep -q "now authoritative" "$W/da/out" && grep -q "WARNING dnsmasq did not come back" "$W/da/out" && grep -q "runs again (second start" "$W/da/out" \
  && ok "  ... a slow start of ours that fails: not taken for the server, started once more (S3)" || bad "S3: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# S1: a half-done restart of a dead guard and only the old child listed -> none runs: started
DA_LINGER=30 DA_TV=9 DA_HELPER=1 da_case "" "${D0}dhcp-authoritative
"; kill -9 "$(srv)"; sleep 0.2
DA_TV=9 DA_KEEP=1 da_case x x rstkid - - - - - - - -
[ "$(da_starts)" = 1 ] && grep -q "and none runs: started once" "$W/da/out" && ! grep -q "none started" "$W/da/out" && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "  ... a dead guard's restart, only the old child listed: started (S1)" || bad "S1: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# a server that is not yet a child of pid 1 (going to the background) is not taken
DA_HELPER=1 da_case "" "" ; echo 4242 > "$W/da/par/$(srv)"
DA_KEEP=1 da_case x x - - - - - -
[ ! -e "$W/da/starts" ] && [ ! -s "$W/da/sdis.conf" ] && grep -q "gave no usable list: asked again" "$W/da/out" && ok "  ... a server whose parent is not pid 1: not taken yet, asked again" || bad "unsettled: $(cat "$W/da/out")"
# the first start fails -> the include put back, started once more, WARNING; both fail -> WARNING, marker failed
DA_FAIL=1 da_case "" "$D0" - - - - - - - - - - -
[ "$(da_starts)" = 2 ] && [ "$(grep '^conf' "$W/da/starts")" = "conf 2 plain" ] && grep -q "WARNING dnsmasq did not come back within 3 s after the restart (.*start exit status 2): .* put back as it was, started once more" "$W/da/out" \
  && grep -q "runs again (second start, the include as it was: not authoritative)" "$W/da/out" && [ "$(da_live)" = 1 ] && [ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100" ] \
  && ok "dnsmasq authoritative: the restarted dnsmasq does not come back -> the include as it was, started once more, WARNING line" || bad "restart failure: $(cat "$W/da/out" "$W/da/starts")"
DA_FAIL="1 2" da_case "" "$D0" - - - - - - - - - - - - -
[ "$(da_starts)" = 2 ] && grep -q "WARNING dnsmasq still not seen 3 s after the second start" "$W/da/out" && grep -qx "state=failed" "$W/da/r/dnsmasq-auth" && [ "$(tail -1 "$W/da/out")" = "ST done" ] \
  && ok "  ... both starts fail: one more WARNING (DNS and DHCP may be down), marker failed, no third start" || bad "double failure: $(cat "$W/da/out" "$W/da/starts")"
DA_KEEP=1 da_case x x - - -
[ "$(da_starts)" = 2 ] && grep -q "could not restart it .*: not tried again" "$W/da/out" && ok "  ... a later guard of the same unit start does not try again" || bad "failed marker: $(cat "$W/da/out")"
# a dnsmasq that ignores SIGTERM: SIGKILL after DA_TERMW rounds (only that pid), then started
DA_STUB=1 da_case "" "" - - - - - - - - -
grep -q "SIGKILL (it did not end within 2 s after SIGTERM)" "$W/da/out" && [ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && grep -q "now authoritative" "$W/da/out" \
  && ok "dnsmasq authoritative: a dnsmasq that ignores SIGTERM gets SIGKILL, then the new one starts" || bad "stubborn: $(cat "$W/da/out")"
# an include whose last line has no LF; the guard stops between SIGTERM and the new start -> dnsmasq started before it ends
da_case "" "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100" - - stop
[ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100
dhcp-authoritative" ] && ok "dnsmasq authoritative: an include whose last line has no LF gets the line on a line of its own" || bad "no LF: $(cat "$W/da/sdis.conf")"
sleep 0.3
grep -q "the guard stops during its restart of dnsmasq: started before it ends, then checked" "$W/da/out" && [ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] \
  && grep -q "dnsmasq pid $(da_pids) runs (checked as the guard stops)" "$W/da/out" && grep -qx "state=ok" "$W/da/r/dnsmasq-auth" && grep -qx "pid=$(da_pids)" "$W/da/r/dnsmasq-auth" \
  && ok "dnsmasq authoritative: the guard stops in the middle of the restart -> dnsmasq started before it ends (never left down), checked, its pid in the marker" || bad "stop mid-restart: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# M1: the append is in place: the include keeps its inode and mode; the restore after a failed start too
da_case "" "$D0" ; chmod 640 "$W/da/sdis.conf"; I0=$(ls -i "$W/da/sdis.conf" | awk '{ print $1 }')
DA_KEEP=1 da_case x x - - - - - -
[ "$(ls -i "$W/da/sdis.conf" | awk '{ print $1 }')" = "$I0" ] && [ "$(ls -l "$W/da/sdis.conf" | cut -c1-10)" = "-rw-r-----" ] && grep -qx dhcp-authoritative "$W/da/sdis.conf" \
  && grep -q "line appended in place" "$W/da/out" && [ "$(ls "$W/da" | grep -c 'sdis.conf.')" = 0 ] \
  && ok "dnsmasq authoritative: the line is appended in place (same inode, mode 640 kept, no .new file)" || bad "in place: $(cat "$W/da/out"; ls -li "$W/da")"
da_case "" "$D0" ; chmod 640 "$W/da/sdis.conf"; I0=$(ls -i "$W/da/sdis.conf" | awk '{ print $1 }')
DA_FAIL=1 DA_KEEP=1 da_case x x - - - - - - - - - - -
[ "$(ls -i "$W/da/sdis.conf" | awk '{ print $1 }')" = "$I0" ] && [ "$(ls -l "$W/da/sdis.conf" | cut -c1-10)" = "-rw-r-----" ] && [ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100" ] \
  && grep -q "put back as it was, started once more" "$W/da/out" && ok "  ... the include put back in place after a failed start (same inode, mode kept)" || bad "restore in place: $(cat "$W/da/out"; ls -li "$W/da")"
# the orphan watch: the guard dies between SIGTERM and the check -> started by the orphan watch; the next guard only adopts it
da_case "" "$D0" - - orphan
sleep 0.3
[ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && grep -q "orphan watch: the guard died during the dnsmasq restart: .* started" "$W/da/out" && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] \
  && grep -qx "conf 1 auth" "$W/da/starts" && ok "dnsmasq authoritative: the guard dies during the restart -> its orphan watch starts dnsmasq (marker .restarting gone)" || bad "orphan: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
DA_KEEP=1 da_case x x - - - -
[ "$(da_starts)" = 1 ] && grep -q "is already in .*: nothing to restart" "$W/da/out" && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "  ... the next guard finds the line and the running dnsmasq: only watched" || bad "after orphan: $(cat "$W/da/out")"
# M2: a .restarting left by a dead earlier guard (its orphan watch did not run) and no dnsmasq: started once, checked; also with the switch
DA1="${D0}dhcp-authoritative
"
da_case none "$DA1" rst - - - - - -
[ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && grep -q "dnsmasq-auth.restarting exists: an earlier guard of this unit start died" "$W/da/out" \
  && grep -q "died during its restart of dnsmasq (dnsmasq-auth.restarting, old pid 99998) and none runs: started once (clean environment), then checked" "$W/da/out" \
  && grep -qx "start 1 preload=\[\] hook=\[\] args=\[\]" "$W/da/starts" && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] && grep -qx "pid=$(da_pids)" "$W/da/r/dnsmasq-auth" && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "dnsmasq authoritative: a .restarting of a dead earlier guard and no dnsmasq -> started once (clean environment), checked, marker ok with its pid (M2)" || bad "M2: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
da_case none "$DA1" sw rst - - - - - -
[ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] && ok "  ... also with DNSMASQ_AUTH_OFF (it only undoes the half-done restart)" || bad "M2 switch: $(cat "$W/da/out")"
da_case "" "$DA1" rst - - - -
[ ! -e "$W/da/starts" ] && [ "$(da_live)" = 1 ] && grep -q "1 running now: none started" "$W/da/out" && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] \
  && ok "  ... a dnsmasq runs: none started, the marker removed, then the normal way" || bad "M2 running: $(cat "$W/da/out")"
# R1 (review of 74bfe94): the list shows only the old pid of the dead guard's restart, but it is gone when looked at -> none runs: started
da_case none "$DA1" ghost - - - - - -
[ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && grep -q "old pid 99998) and only its old pid was listed, gone now: none runs: started once (clean environment), then checked" "$W/da/out" \
  && ! grep -q "running now: none started" "$W/da/out" && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] && grep -qx "pid=$(da_pids)" "$W/da/r/dnsmasq-auth" && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "dnsmasq authoritative: a .restarting whose old pid is listed alone but already gone -> none runs: started once, checked (R1)" || bad "R1 ghost: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# R2: the old pid of the dead guard's restart still runs (it may never have had its SIGTERM) -> SIGTERM now, then started and checked
da_case "" "$DA1" rstlive - - - - - - -
[ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && grep -q "still runs (the earlier guard may have died before or after its SIGTERM): taken over (SIGTERM now, SIGKILL after 2 s" "$W/da/out" \
  && ! grep -q "SIGKILL (it did not end" "$W/da/out" && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "dnsmasq authoritative: the old pid of a dead guard's restart still runs -> SIGTERM now (it ends, no SIGKILL), started once, checked (R2)" || bad "R2 term: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
DA_STUB=1 da_case "" "$DA1" rstlive - - - - - - - - -
[ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && grep -q "SIGTERM now, SIGKILL after 2 s" "$W/da/out" && grep -q "SIGKILL (it did not end within 2 s after SIGTERM)" "$W/da/out" && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "  ... one that ignores SIGTERM: SIGKILL after DA_TERMW, then started and checked" || bad "R2 kill: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# L1: the pid ended between the list and the SIGTERM -> no second dnsmasq, the list read again
da_case "" "$D0" - die - - up - - - -
[ ! -e "$W/da/starts" ] && [ "$(da_live)" = 1 ] && grep -q "but SIGTERM to pid .* failed (it ended meanwhile): no dnsmasq started, the list is read again" "$W/da/out" \
  && grep -q "is already in .*: nothing to restart" "$W/da/out" && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "dnsmasq authoritative: SIGTERM to a pid that ended meanwhile fails -> nothing started, the list read again; the next dnsmasq has the line (L1)" || bad "stale pid: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# L1: the connection manager rewrites the include and restarts dnsmasq during our check -> the line gone: logged so, redone
da_case "" "$D0" - - - sdis - - - - - - - - - -
[ "$(da_starts)" = 2 ] && [ "$(grep -c '^conf . auth' "$W/da/starts")" = 2 ] && grep -q "but dhcp-authoritative is gone from .* NOT authoritative; handled like a restart by the unit" "$W/da/out" \
  && grep -q "redo 1 of 2" "$W/da/out" && [ "$(da_live)" = 1 ] && grep -qx dhcp-authoritative "$W/da/sdis.conf" \
  && [ "$(grep -c "runs again, now authoritative" "$W/da/out")" = 1 ] && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "dnsmasq authoritative: the connection manager restarts dnsmasq without the line during our check -> logged as not authoritative, redone (L1)" || bad "verify race: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# the include rewritten right after our append (before the read-back): not restarted, the writer's content kept; next look appends again
da_case "" "$D0" - race - - - - - - - -
grep -q "appended but gone when read back (.* rewritten meanwhile, the connection manager?): not restarted" "$W/da/out" && [ "$(da_starts)" = 1 ] && grep -qx "conf 1 auth" "$W/da/starts" \
  && [ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:88,SDIS2,10.173.189.101
dhcp-authoritative" ] && [ "$(da_live)" = 1 ] && [ "$(tail -1 "$W/da/out")" = "ST watch" ] \
  && ok "dnsmasq authoritative: the include rewritten during our append -> no restart on it, the writer's content kept (no restore over it), appended again on the next look" || bad "write race: $(cat "$W/da/out" "$W/da/starts" "$W/da/sdis.conf" 2>&1)"
# the include rewritten (no restart) while we wait for the old dnsmasq to end: the new one starts without the line -> redo
da_case "" "$D0" - - sdisq - - - - - - - - - -
[ "$(da_starts)" = 2 ] && grep -qx "conf 1 plain" "$W/da/starts" && grep -qx "conf 2 auth" "$W/da/starts" && grep -q "NOT authoritative; handled like a restart" "$W/da/out" && [ "$(da_live)" = 1 ] \
  && ok "  ... the include rewritten between our append and the restart: the check sees it and redoes it" || bad "rewrite before start: $(cat "$W/da/out" "$W/da/starts" 2>&1)"
# L3: the guard stops while its start is being checked -> checked before it ends, the pid in the marker; a start that fails -> failed
da_case "" "$D0" - - - stop
sleep 0.3
[ "$(da_starts)" = 1 ] && [ "$(da_live)" = 1 ] && grep -q "dnsmasq pid $(da_pids) runs (checked as the guard stops)" "$W/da/out" && grep -qx "state=ok" "$W/da/r/dnsmasq-auth" && grep -qx "pid=$(da_pids)" "$W/da/r/dnsmasq-auth" \
  && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] && ok "dnsmasq authoritative: the guard stops during the check -> checked, state=ok only with the pid (L3)" || bad "stop in verify: $(cat "$W/da/out" "$W/da/r/dnsmasq-auth" 2>&1)"
DA_FAIL=1 da_case "" "$D0" - - - stop
sleep 0.3
grep -qx "state=failed" "$W/da/r/dnsmasq-auth" && grep -qx "pid=" "$W/da/r/dnsmasq-auth" && grep -q "WARNING dnsmasq not seen 3 s after its start (guard stopping; .*put back as it was, started once more (not checked: the guard ends)" "$W/da/out" \
  && [ "$(da_live)" = 1 ] && [ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100" ] && [ ! -e "$W/da/r/dnsmasq-auth.restarting" ] \
  && ok "  ... its start failed: include put back, started once more, marker failed (never ok with an empty pid)" || bad "stop in verify, failed: $(cat "$W/da/out" "$W/da/r/dnsmasq-auth" 2>&1)"
# L2: the first restart only early in the unit start
da_case "" "$D0" late - - - -
[ ! -e "$W/da/starts" ] && [ "$(grep -c "too late in this unit start (guard round 10.., restarts only before round 120): left factory" "$W/da/out")" = 1 ] && [ "$(cat "$W/da/sdis.conf")" = "dhcp-host=02:00:00:00:00:66,SDIS1,10.173.189.100" ] \
  && [ ! -e "$W/da/r/dnsmasq-auth" ] && [ "$(tail -1 "$W/da/out")" = "ST done" ] && ok "dnsmasq authoritative: guard round >= 120 -> one line too late in this unit start, left factory (L2)" || bad "late: $(cat "$W/da/out")"
da_case "" "$D0" later - - - -
[ ! -e "$W/da/starts" ] && grep -q "too late in this unit start (an earlier guard ran in this unit start): left factory" "$W/da/out" && ok "  ... also for a guard after an earlier one of this unit start" || bad "later: $(cat "$W/da/out")"
da_reap
part_end
