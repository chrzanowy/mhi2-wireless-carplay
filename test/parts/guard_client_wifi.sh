# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: the radio's Wi-Fi client off while WL runs (g_cpause alone, fake wpa_cli)
# runs: every shell
# quick: no
# ---- client Wi-Fi off while WL runs (2026-12-17): g_cpause and helpers cut out of the guard, run under this shell with a fake
# wpa_cli (disconnect -> DISCONNECTED, reconnect -> SCANNING; NONE = no wpa_state; a file fail = disconnect answers FAIL; a file
# hang = status sleeps 30 s). CP_INT=1, CP_AGAIN=4, CP_MAX=2 rounds here; wpa_cli runs in the background and is collected the next
# round (each step waits up to 1 s for it to end). Steps: rx / mac / off (mode), cpoff / cpon (CLIENT_PAUSE_DISABLED), fail, hang,
# - (nothing), else the client's state.
{ echo 'glog() { echo "LOG $*"; }'
  echo 'W=$1; P=$W/p; R=$W/r; WPA_CLI=$W/wpa_cli; WPA_CTL=/x; CP_OFF=$P/CLIENT_PAUSE_DISABLED; CPM=$R/client-paused; T=0; M=rx; TICK=0.1'
  sed -n '/^CP_INT=5$/,/^# g_finish REASON/p' "$R/unit/wlcp-guard.sh" | sed '$d'
  echo 'CP_INT=1; CP_AGAIN=4; CP_MAX=2; CP_LAST=-4'
  echo 'while read cmd; do case $cmd in rx|off|mac) M=$cmd ;; cpoff) : > $CP_OFF ;; cpon) rm -f $CP_OFF ;; fail|hang) : > $W/$cmd ;; -) : ;; *) echo "$cmd" > $W/wstate ;; esac'
  echo '  g_cpause; i=0; while test -n "$CP_PID" && kill -0 $CP_PID 2>/dev/null && test $i -lt 10; do sleep 0.1; i=$((i + 1)); done'
  echo '  echo "ST $CP_ST"; T=$((T + 1)); done'
} > "$W/cpause-harness.sh"
cp_case() {   # NAME FIRST-STATE STEPS... -> output in $W/cp/out; calls of the fake wpa_cli in $W/cp/calls; a marker: $W/cp-marker
    local d="$W/cp"; rm -rf "$d"; mkdir -p "$d/p" "$d/r"
    [ -e "$W/cp-marker" ] && mv "$W/cp-marker" "$d/r/client-paused"
    { echo '#!/bin/sh'; echo 'd='"$d"; echo 'echo "$*" | sed "s/^.* mlan0 //" >> $d/calls'
      # like the unit's wpa_cli (car 2026-12-17): a time stamp in front of every line; CP_PLAIN=1: without
      echo 'p="00:07:50.411: "; [ -e $d/plain ] && p='
      echo 'case "$*" in'
      echo '  *status) [ -e $d/hang ] && sleep 30; [ "$(cat $d/wstate)" = NONE ] || { echo "${p}bssid=x"; echo "${p}wpa_state=$(cat $d/wstate)"; echo "${p}ip_address=y"; } ;;'
      echo '  *disconnect) if [ -e $d/fail ]; then echo "${p}FAIL"; else echo DISCONNECTED > $d/wstate; echo "${p}OK"; fi ;;'
      echo '  *reconnect) echo SCANNING > $d/wstate; echo "${p}OK" ;;'
      echo 'esac'; } > "$d/wpa_cli"
    chmod +x "$d/wpa_cli"; echo "$2" > "$d/wstate"; [ "${CP_PLAIN:-}" = 1 ] && : > "$d/plain"
    shift 2; for st in "$@"; do echo "$st"; done | $SH "$W/cpause-harness.sh" "$d" > "$d/out" 2>&1
}
calls() { tr '\n' ' ' < "$W/cp/calls"; }
cp_case scan SCANNING - - - - - - - off -
[ "$(calls)" = "status disconnect status status status reconnect " ] && grep -q "wpa_state=SCANNING: switched off while WL runs (wpa_cli disconnect)" "$W/cp/out" \
  && [ "$(grep -c "client Wi-Fi: off (wpa_state=DISCONNECTED)" "$W/cp/out")" = 1 ] && grep -q "the receiver is off: on again (wpa_cli reconnect: OK; it was SCANNING)" "$W/cp/out" \
  && [ ! -e "$W/cp/r/client-paused" ] && [ ! -e "$W/cp/r/client-wpa.out" ] && [ "$(tail -1 "$W/cp/out")" = "ST idle" ] \
  && ok "client Wi-Fi off: a searching client switched off (state named), checked every round (one line), on again when the receiver goes off, marker gone" \
  || bad "client Wi-Fi off: $(cat "$W/cp/out"; calls)"
CP_PLAIN=1 cp_case scan SCANNING - - - - - - - off -
[ "$(calls)" = "status disconnect status status status reconnect " ] && grep -q "wpa_state=SCANNING: switched off while WL runs (wpa_cli disconnect)" "$W/cp/out" \
  && [ "$(grep -c "client Wi-Fi: off (wpa_state=DISCONNECTED)" "$W/cp/out")" = 1 ] && grep -q "the receiver is off: on again (wpa_cli reconnect: OK; it was SCANNING)" "$W/cp/out" \
  && [ ! -e "$W/cp/r/client-paused" ] && [ ! -e "$W/cp/r/client-wpa.out" ] && [ "$(tail -1 "$W/cp/out")" = "ST idle" ] \
  && ok "client Wi-Fi off (wpa_cli without time stamps): a searching client switched off (state named), checked every round (one line), on again when the receiver goes off, marker gone" \
  || bad "client Wi-Fi off: $(cat "$W/cp/out"; calls)"
cp_case mac SCANNING mac - - -
grep -q "switched off while WL runs" "$W/cp/out" && ok "client Wi-Fi off: also in the Mac test mode (the hotspot is in use)" || bad "mac: $(cat "$W/cp/out"; calls)"
cp_case conn COMPLETED - - - cpoff
[ "$(calls)" = "status disconnect status reconnect " ] && grep -q "wpa_state=COMPLETED: switched off" "$W/cp/out" && grep -q "CLIENT_PAUSE_DISABLED: on again (wpa_cli reconnect: OK; it was COMPLETED)" "$W/cp/out" \
  && ok "client Wi-Fi off: a connected client (COMPLETED) is switched off too; CLIENT_PAUSE_DISABLED gives it back at once" || bad "connected: $(cat "$W/cp/out"; calls)"
cp_case menuoff DISCONNECTED - - - off
[ "$(calls)" = "status disconnect " ] && grep -q "wpa_state=DISCONNECTED: switched off" "$W/cp/out" && grep -q "the receiver is off: left off until the next restart of the unit (WL never saw it active: DISCONNECTED before" "$W/cp/out" \
  && ok "client Wi-Fi off: a client never seen active (menu off, nothing to search) is sent disconnect too, never switched on afterwards (said so)" || bad "menu off: $(cat "$W/cp/out"; calls)"
cp_case seen DISCONNECTED - - - SCANNING - - - - off
[ "$(calls)" = "status disconnect status status disconnect status reconnect " ] && grep -q "switched on by the car (wpa_state=SCANNING): it will be switched on again when WL stops" "$W/cp/out" \
  && grep -q "on again (wpa_cli reconnect: OK; it was SCANNING)" "$W/cp/out" \
  && ok "client Wi-Fi off: first read DISCONNECTED, later switched on by the car -> remembered as active (marker), switched off again, on again at the end (review #1a)" || bad "seen: $(cat "$W/cp/out"; calls)"
cp_case woken SCANNING - - - SCANNING - - - -
[ "$(grep -c "^disconnect" "$W/cp/calls")" = 2 ] && [ "$(grep -c "switched off again at most once per 4 s" "$W/cp/out")" = 1 ] \
  && grep -q "on again (wpa_state=SCANNING): switched off again (wpa_cli disconnect)" "$W/cp/out" \
  && ok "client Wi-Fi off: woken again (profile change, wpa_supplicant restart) -> switched off again, at most once per CP_AGAIN (one line while waiting)" || bad "woken: $(cat "$W/cp/out"; calls)"
cp_case none NONE - - - - SCANNING - -
[ "$(grep -c "wpa_cli gave no wpa_state" "$W/cp/out")" = 1 ] && [ "$(calls)" = "status status status disconnect " ] \
  && ok "client Wi-Fi off: no wpa_state yet (wpa_supplicant starts later): asked again, one line; switched off once it answers" || bad "none: $(cat "$W/cp/out"; calls)"
cp_case changed SCANNING - - - COMPLETED - off
! grep -q reconnect "$W/cp/calls" && grep -q "wpa_state=COMPLETED, not DISCONNECTED (changed meanwhile): left as it is" "$W/cp/out" \
  && ok "client Wi-Fi off: changed meanwhile (connected by the user) -> no reconnect at the end" || bad "changed: $(cat "$W/cp/out"; calls)"
cp_case failed SCANNING fail - - - - - - - -
[ "$(grep -c "^disconnect" "$W/cp/calls")" = 2 ] && [ "$(grep -c "did not answer OK" "$W/cp/out")" = 1 ] && grep -q "wpa_cli disconnect did not answer OK (wpa_state=SCANNING, answer FAIL): tried again in 4 s" "$W/cp/out" && [ "$(tail -1 "$W/cp/out")" = "ST idle" ] \
  && ok "client Wi-Fi off: a disconnect without OK is logged once and tried again after CP_AGAIN, not marked off" || bad "fail: $(cat "$W/cp/out"; calls)"
cp_case killsw SCANNING cpoff - - cpon - -
[ "$(calls)" = "status disconnect " ] && [ "$(grep -c "^ST idle" "$W/cp/out")" = 5 ] \
  && ok "client Wi-Fi off: with CLIENT_PAUSE_DISABLED the client is not even read; without it again: switched off" || bad "kill switch first: $(cat "$W/cp/out"; calls)"
t0=$(date +%s); cp_case hang SCANNING hang - - - -; t1=$(date +%s)
[ "$(grep -c "wpa_cli status gave no answer within 2 s (wpa_supplicant hangs?): ended (SIGKILL), tried again in 4 s" "$W/cp/out")" = 1 ] && [ $((t1 - t0)) -lt 10 ] \
  && ! grep -q "^disconnect" "$W/cp/calls" && [ "$(grep -c "^ST" "$W/cp/out")" = 5 ] \
  && ok "client Wi-Fi off: a hanging wpa_cli never blocks the guard: SIGKILL after CP_MAX rounds, one line, tried again after CP_AGAIN (review #2)" || bad "hang: $(cat "$W/cp/out"; calls) $((t1 - t0)) s"
printf 'v=1\nt=9\nfirst=SCANNING\n' > "$W/cp-marker"; cp_case restart DISCONNECTED - - off
[ "$(calls)" = "status status reconnect " ] && grep -q "client Wi-Fi: off (wpa_state=DISCONNECTED)" "$W/cp/out" && grep -q "on again (wpa_cli reconnect: OK; it was SCANNING)" "$W/cp/out" \
  && ok "client Wi-Fi off: a restarted guard takes the marker over (paused, first=SCANNING) and gives the client back at the end" || bad "restart: $(cat "$W/cp/out"; calls)"
printf 'v=1\nt=9\n' > "$W/cp-marker"; cp_case oldmark DISCONNECTED - - off
! grep -q reconnect "$W/cp/calls" && grep -q "left off until the next restart of the unit (WL never saw it active: unknown before" "$W/cp/out" \
  && ok "client Wi-Fi off: a marker of the earlier V5-3 guard (no first=): left off, said so" || bad "old marker: $(cat "$W/cp/out"; calls)"
part_end
