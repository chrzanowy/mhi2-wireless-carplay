# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: the settings parser on the shared fixtures, the settings app's switches, status and err files
# runs: every shell
# quick: no
use guard
# ---- the settings parser against the shared fixtures (test/fixtures/settings, the same files as the C test of wlcpd): g_ctl and
# g_settings cut out of the guard and run under this shell for every fixture; then again with a failing awk (the fallback for the control set)
{ echo 'glog() { :; }'; echo 'LC_ALL=C; SETF=$1; SETMAX=1024; CTL='; sed -n '/^g_ctl() {/,/^}/p;/^g_settings() {/,/^}/p' "$R/unit/wlcp-guard.sh"
  echo '[ -n "$2" ] && awk() { return 1; }'; echo 'g_ctl; g_settings'; echo 'echo "$S_BAD|$S_SEQ|$S_WL|${S_AC:--}|$S_HS|$S_PH|$S_ST"'; } > "$W/settings-harness.sh"
fx_run() {   # EXTRA: every fixture; prints one line per mismatch
    local n kind seq wl ac hs ph want got fails=0 cnt=0
    while read n kind seq wl ac hs ph; do
        case "$n" in ""|"#"*) continue ;; esac
        cnt=$((cnt + 1))
        got=$($SH "$W/settings-harness.sh" "$R/test/fixtures/settings/$n" ${1:-} 2>&1)
        if [ "$kind" = bad ]; then want="1|0|on|-|on|all|bad"; else want="|$seq|$wl|$ac|$hs|$ph|ok"; fi
        [ "$got" = "$want" ] || { echo "FAIL fixture $n: got [$got] want [$want]"; fails=$((fails + 1)); }
    done < "$R/test/fixtures/settings/expect"
    echo "fixtures $cnt fails $fails"
}
fx=$(fx_run)
[ "$(echo "$fx" | tail -1)" = "fixtures 27 fails 0" ] && ok "settings parser (guard, $SH): all 27 shared fixtures give the expected S_BAD, seq, wireless, auto_connect, hotspot_start, phones" || bad "settings parser: $fx"
fx=$(fx_run awkfail)
[ "$(echo "$fx" | tail -1)" = "fixtures 27 fails 0" ] && ok "settings parser: awk failing at the start -> the fallback control set still catches TAB and CR (all 27 fixtures)" || bad "settings parser, no awk: $fx"
# ---- the settings app (hmi/APP-DESIGN.md 3.3): G1 wireless=off, G2 the guard's status file, G3 hotspot_start, G4 BT_CLIENT_ON,
# the peers backup with an empty peers file; DEFAULT OFF first: without /mnt/persist/wlcp/settings nothing of it acts
g_unit; touch "$P/BT_CLIENT_ON"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); sleep 0.5
rm -f "$P/BT_CLIENT_ON"; sleep 0.5
[ ! -e "$P/BT_CLIENT_ON" ] && [ ! -e "$RD/status" ] && [ ! -e "$RD/wlcp-guard.err" ] && [ "$(cat "$RD/hmi-hint" 2>/dev/null)" = "hotspot=want" ] \
    && ! grep -q "settings:" "$GLOG" && grep -q "^receiver=enabled" "$RD/wlcp-guard.state" \
    && ok "settings app, default off: no settings file -> BT_CLIENT_ON stays GEM-managed (neither kept nor made), hint as before, no status or err file while wlcpd runs, nothing logged" \
    || bad "default off: $(ls "$P" "$RD" | tr '\n' ' ') $(grep settings "$GLOG")"
# G4: auto_connect follows into BT_CLIENT_ON (one write per change); the key gone: the marker stays as it is
setf "v=1
seq=1
auto_connect=on"
wait_file "$P/BT_CLIENT_ON" 5 && grep -q "settings: auto_connect=on: BT_CLIENT_ON written" "$GLOG" && ok "G4: auto_connect=on -> BT_CLIENT_ON written" || bad "G4 on: $(grep settings "$GLOG")"
setf "v=1
seq=2
auto_connect=off"
wait_gone "$P/BT_CLIENT_ON" 5 && ok "G4: auto_connect=off -> BT_CLIENT_ON removed" || bad "G4 off"
touch "$P/BT_CLIENT_ON"; wait_gone "$P/BT_CLIENT_ON" 5 && ok "  ... a marker made by hand while the key says off: removed again (the key is the one source)" || bad "G4 hand"
setf "v=1
seq=3"
sleep 0.4; touch "$P/BT_CLIENT_ON"; sleep 0.5
[ -e "$P/BT_CLIENT_ON" ] && [ "$(grep -c 'BT_CLIENT_ON' "$GLOG")" = 3 ] && ok "  ... without the key: the marker is GEM-managed again (left as it is)" || bad "G4 no key: $(grep BT_CLIENT "$GLOG")"
# G3: hotspot_start=off -> no hint; a reset keeps it off; on -> the hint again
setf "v=1
hotspot_start=off"
wait_gone "$RD/hmi-hint" 5 && grep -q "settings: hotspot_start=off" "$GLOG" && ok "G3: hotspot_start=off -> hmi-hint removed" || bad "G3 off: $(ls "$RD")"
{ echo v=1; echo seq=77; echo from=hmi; } > "$RD/reset.request.new"; mv "$RD/reset.request.new" "$RD/reset.request"
wait_grep "$GLOG" "reset done (seq 77)" 10; sleep 0.3
[ ! -e "$RD/hmi-hint" ] && grep -q "result=ok" "$RD/reset.result" && ok "  ... the restart (reset.request from=hmi) does not bring the hint back" || bad "G3 reset: $(ls "$RD")"
setf "v=1
hotspot_start=on"
wait_file "$RD/hmi-hint" 5 && [ "$(cat "$RD/hmi-hint")" = "hotspot=want" ] && ok "G3: hotspot_start=on -> hotspot=want again" || bad "G3 on"
# G1: wireless=off -> the receiver off as with RECEIVER_DISABLED; wlcpd stays; on again -> back
APP=$(pidof_d airplayd); BJP=$(pidof_d wlcp-bonjour); WDP=$(pidof_d wlcpd)
setf "v=1
wireless=off"
wait_grep "$GLOG" "airplayd pid $APP stopped (settings wireless=off)" 10; sleep 0.3
! alive "$APP" && ! alive "$BJP" && alive "$WDP" && [ ! -e "$RD/hmi-hint" ] && [ ! -e "$RD/receiver-ready" ] && grep -q "^receiver=disabled (settings wireless=off)" "$RD/wlcp-guard.state" \
    && grep -q "settings: Wireless CarPlay off (wireless=off)" "$GLOG" && ok "G1: wireless=off -> airplayd and wlcp-bonjour stopped, wlcpd runs, hint and gate gone, state says why" || bad "G1 off: $(tail -4 "$GLOG")"
sleep 0.5; [ -z "$(pidof_d airplayd)" ] && ok "  ... and not started again while it says off" || bad "G1 restarted"
setf "v=1
wireless=on"
wait_grep "$GLOG" "settings: Wireless CarPlay on again" 5 && wait_file "$RD/wlcp-bonjour.pid" 5
alive "$(pidof_d airplayd)" && [ "$(cat "$RD/hmi-hint" 2>/dev/null)" = "hotspot=want" ] && ok "G1: wireless=on -> both run again, hint back" || bad "G1 on"
# damaged or too large: the defaults (the receiver stays on: never stopped for the settings, state enabled, the hint stays), one line
# (judged by the guard's own record, not by one pid: under load the fake receiver may be restarted for other reasons)
NS=$(nlines "$GLOG" "stopped (settings wireless=off)")
rx_kept() { [ "$(nlines "$GLOG" "stopped (settings wireless=off)")" = "$NS" ] && grep -q "^receiver=enabled" "$RD/wlcp-guard.state" && [ -e "$RD/hmi-hint" ]; }
setf "v=2
wireless=off"
wait_grep "$GLOG" "settings: $P/settings is damaged or larger than 1024 bytes: defaults used" 5; sleep 0.5
rx_kept && ok "settings: a damaged file (v=2) -> defaults, the receiver runs" || bad "damaged settings: $(tail -6 "$GLOG")"
{ echo v=1; echo wireless=off; i=0; while [ $i -lt 60 ]; do echo "padding_key_$i=xxxxxxxxxx"; i=$((i + 1)); done; } > "$P/settings.new"; mv -f "$P/settings.new" "$P/settings"
sleep 0.6; rx_kept && ok "settings: larger than 1 KB (with wireless=off in it) -> refused, the receiver runs" || bad "oversize settings: $(tail -6 "$GLOG")"
setf "v=1
wireless=maybe"
sleep 0.6; rx_kept && ok "settings: a bad value -> defaults" || bad "bad value: $(tail -6 "$GLOG")"
rm -f "$P/settings"; sleep 0.3
# G2: wlcpd latched -> the guard writes the status file (writer=guard, err=E_LATCHED, hb its round); airplayd latched -> wlcp-guard.err
echo fail > "$WDREC/mode"; kill -9 "$(pidof_d wlcpd)"; wait_grep "$GLOG" "LATCHED: wlcpd" 20; sleep 0.3
H1=$(sed -n 's/^hb=//p' "$RD/status" 2>/dev/null); sleep 0.3; H2=$(sed -n 's/^hb=//p' "$RD/status" 2>/dev/null)
grep -q "^v=1$" "$RD/status" && grep -q "^writer=guard$" "$RD/status" && grep -q "^state=off$" "$RD/status" && grep -q "^err=E_LATCHED$" "$RD/status" \
    && [ -n "$H1" ] && [ "$H2" -gt "$H1" ] && ok "G2: wlcpd latched -> status writer=guard, state=off, err=E_LATCHED, heartbeat moving" || bad "G2: $(cat "$RD/status" 2>/dev/null)"
echo fail > "$WDREC/mode-airplayd"; kill -9 "$(pidof_d airplayd)"; wait_grep "$GLOG" "LATCHED: airplayd" 20; sleep 0.3
[ "$(tr '\n' ' ' < "$RD/wlcp-guard.err" 2>/dev/null)" = "v=1 code=E_LATCHED ts_ms=0 detail=airplayd " ] && ok "G2: airplayd latched -> wlcp-guard.err E_LATCHED for wlcpd's status" || bad "guard err: $(cat "$RD/wlcp-guard.err" 2>/dev/null)"
rm -f "$WDREC/mode" "$WDREC/mode-airplayd"
{ echo v=1; echo seq=78; echo from=hmi; } > "$RD/reset.request.new"; mv "$RD/reset.request.new" "$RD/reset.request"
wait_grep "$GLOG" "reset done (seq 78)" 10; sleep 0.4
[ ! -e "$RD/wlcp-guard.err" ] && alive "$(pidof_d wlcpd)" && alive "$(pidof_d airplayd)" && ok "  ... the restart (reset.request) clears both latches: wlcp-guard.err gone" || bad "G2 reset: $(ls "$RD")"
echo "v=1
writer=wlcpd" > "$RD/status"; sleep 0.3
grep -q "^writer=wlcpd" "$RD/status" && ok "  ... while wlcpd runs the guard does not write the status file" || bad "guard wrote over wlcpd's status"
# the peers backup: an EMPTY peers file (the last pairing forgotten) is copied like any other and never filled again from peers.bak
mkdir -p "$P/pairing"; echo "11111111-2222-4333-8444-555555555555" > "$P/pairing/pi"; echo "seed-x" > "$P/pairing/ltsk"; echo "peer-x" > "$P/pairing/peers"
wait_grep "$P/pairing/peers.bak" "peer-x" 10; sleep 1.1; : > "$P/pairing/peers"
i=0; while [ -s "$P/pairing/peers.bak" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
[ -e "$P/pairing/peers.bak" ] && [ ! -s "$P/pairing/peers.bak" ] && ok "pairing backup: an empty peers file is copied to peers.bak (the forgotten pairing is not kept in a copy)" || bad "empty peers backup: $(ls -l "$P/pairing")"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
[ ! -e "$RD/status" ] && [ ! -e "$RD/wlcp-guard.err" ] && ok "the guard's end removes the status file" || bad "status after the end"
echo "peer-x" > "$P/pairing/peers.bak"; rm -f "$P/pairing/ltsk"; : > "$P/pairing/peers"; echo "seed-x" > "$P/pairing/ltsk.bak"; echo "11111111-2222-4333-8444-555555555555" > "$P/pairing/pi.bak"
mkguard; g_run; wait_file "$RD/airplayd.pid" 10
[ "$(cat "$P/pairing/ltsk" 2>/dev/null)" = "seed-x" ] && [ -e "$P/pairing/peers" ] && [ ! -s "$P/pairing/peers" ] && ! grep -q "peers restored from peers.bak" "$GLOG" \
    && ok "pairing restore: a lost ltsk comes back, an EMPTY peers file stays empty (only a missing one is restored)" || bad "empty peers restore: $(grep pairing "$GLOG")"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
g_reap
part_end
