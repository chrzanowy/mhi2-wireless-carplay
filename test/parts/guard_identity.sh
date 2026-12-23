# SPDX-License-Identifier: GPL-3.0-or-later
# title: wlcp-guard: the per-car identity made, checked and composed into run/<name>.conf
# runs: every shell
# quick: no
use guard
# ---- the per-car identity on the unit: compose run/<name>.conf = template + identity, wait for bt-local-addr, make identity/, refuse bad input
g_unit; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
e=0; for f in wlcpd airplayd wlcp-bonjour; do cat "$U/wlcp/bt/$f.conf" "$P/identity/$f.conf" | cmp -s - "$RD/run/$f.conf" || e=1; [ "$(perms "$RD/run/$f.conf")" = 600 ] || e=1; done
[ $e = 0 ] && grep -q "identity: $P/identity checked (values not logged)" "$GLOG" && ok "guard: run/<name>.conf = installed template + identity lines, mode 0600, before each start" || bad "composed configs: $(ls -l "$RD/run")"
g_reap
# a fresh unit: no identity, no address yet -> nothing starts (one line), then the address appears -> identity made, all relations
g_unit; rm -rf "$P/identity"; mkguard; g_run; wait_grep "$GLOG" "identity: none yet" 10; sleep 1
[ -z "$(pidof_d wlcpd)" ] && [ -z "$(pidof_d airplayd)" ] && [ -z "$(pidof_d wlcp-bonjour)" ] && [ ! -e "$WDREC/pids" ] && alive "$(gpid)" && [ "$(nlines "$GLOG" "identity: none yet")" = 1 ] \
    && ok "guard without identity and address: wlcpd, airplayd and wlcp-bonjour not started, one log line, the guard waits" || bad "no identity: $(tail -3 "$GLOG")"
echo "$TADDR" > "$P/bt-local-addr.new"; mv "$P/bt-local-addr.new" "$P/bt-local-addr"; wait_grep "$GLOG" "wlcp-bonjour started" 10
diff -r "$BUILD/idref" "$P/identity" >/dev/null && [ "$(perms "$P/identity/wlcpd.conf")$(perms "$P/identity/airplayd.conf")$(perms "$P/identity/wlcp-bonjour.conf")" = "600600600" ] \
    && [ ! -e "$P/identity.new" ] && grep -q "identity: made from the unit's Bluetooth address" "$GLOG" \
    && ok "  ... the address appears: identity/ made (the bytes of wlcp_card.identity_from_bt, mode 0600), the daemons start" || bad "identity made: $(cat "$P/identity"/*.conf 2>/dev/null | head -3)"
PYC - "$RD/run" "$TADDR" <<'PYEOF' && ok "  ... composed configs: bt_id = bt_addr = the unit's address, start_device_id = device_id = Bonjour's (locally administered unicast), names equal, serial WL+address" || bad "identity relations"
import pathlib, sys
d = pathlib.Path(sys.argv[1]); a = sys.argv[2]
def kv(n):
    out = {}
    for l in (d / (n + ".conf")).read_text().splitlines():
        l = l.strip()
        if l and not l.startswith("#") and "=" in l:
            k, v = l.split("=", 1); out[k.strip()] = v.strip()
    return out
w, ap, b = kv("wlcpd"), kv("airplayd"), kv("wlcp-bonjour")
assert w["bt_addr"] == ap["bt_id"] == a
assert w["start_device_id"] == ap["device_id"] == b["device_id"]
assert w["name"] == ap["name"] == b["name"] == "MHI2 CarPlay"
first = int(ap["device_id"][:2], 16); assert first & 3 == 2 and ap["device_id"] != a
assert w["serial"] == "WL" + a.replace(":", "")
assert w["model"] == ap["model"] and w["manufacturer"] == ap["manufacturer"]
PYEOF
grep -q "identity: bt-local-addr vs identity bt_addr: same" "$GLOG" && ok "  ... car check of the address: same (one line)" || bad "address check: $(grep 'vs identity' "$GLOG")"
[ -z "$(id_leak "$GLOG" "$LG" "$RD/wlcp-guard.state" "$RD/status")" ] && ! grep -q "$TADDR\|$TDEV\|$TSER" "$GLOG" && ok "  ... the guard log never holds the address, the device ID or the serial" || bad "guard log holds a value"
g_reap
# malformed address files: no identity, no start (one line each, not one per round)
for bad in "02:00:00:00:00:0g" "02:00:00:00:00:01 x" "02:00:00:00:00:01
02:00:00:00:00:02" "00:00:00:00:00:00" "02:00:00:00:00:0a" ""; do
    g_unit; rm -rf "$P/identity"; echo "$bad" > "$P/bt-local-addr"; mkguard; g_run; wait_grep "$GLOG" "is malformed" 10; sleep 1
    [ ! -e "$P/identity" ] && [ -z "$(pidof_d wlcpd)" ] && [ -z "$(pidof_d airplayd)" ] && [ "$(nlines "$GLOG" "is malformed")" = 1 ] && alive "$(gpid)" || { bad "malformed address [$bad]: $(tail -2 "$GLOG")"; continue; }
    g_reap
done
ok "guard: malformed bt-local-addr (bad hex, trailing text, two lines, all zero, lower case, empty): no identity, nothing started, one log line"
# a malformed identity: no start, one line naming keys, never a value
g_unit; grep -v '^device_id' "$BUILD/idref/wlcp-bonjour.conf" > "$P/identity/wlcp-bonjour.conf"; echo "secret = $TADDR" >> "$P/identity/airplayd.conf"
mkguard; g_run; wait_grep "$GLOG" "is malformed" 10; sleep 1
[ -z "$(pidof_d wlcpd)" ] && [ -z "$(pidof_d airplayd)" ] && grep -q "is malformed (bad .*airplayd.conf:line6.*wlcp-bonjour.conf:device_id" "$GLOG" && [ "$(nlines "$GLOG" "is malformed")" = 1 ] && ! grep -q "$TADDR\|$TDEV" "$GLOG" \
    && ok "guard: a malformed identity (an unknown key, a missing device_id): nothing started, one line naming file and key, no value" || bad "malformed identity: $(tail -3 "$GLOG")"
g_reap
# the car check of the bridge library's address against an existing identity: same / reversed / different, once per guard start
for c in "02:00:00:00:00:01:same" "01:00:00:00:00:02:reversed" "02:00:00:00:00:99:different"; do
    g_unit; echo "${c%:*}" > "$P/bt-local-addr"; mkguard; g_run; wait_grep "$GLOG" "bt-local-addr vs identity bt_addr" 10; sleep 0.5
    [ "$(nlines "$GLOG" "bt-local-addr vs identity bt_addr: ${c##*:}\$")" = 1 ] && [ "$(nlines "$GLOG" "bt-local-addr vs identity")" = 1 ] && diff -r "$BUILD/idref" "$P/identity" >/dev/null \
        && ! grep -q "${c%:*}\|$TADDR" "$GLOG" && ok "guard: an existing identity, bt-local-addr ${c##*:}: one line '${c##*:}', identity kept, no value logged" || bad "address check ${c##*:}: $(grep 'vs identity' "$GLOG")"
    g_reap
done
mkifc() { if [ -n "$1" ]; then printf '#!/bin/sh\n[ "$1" = mlan0 ] || exit 1\necho "mlan0: flags=8843<UP,BROADCAST,RUNNING> mtu 1500"\necho "\taddress: %s"\n' "$1" > "$W/fake-ifconfig"; chmod 755 "$W/fake-ifconfig"; else rm -f "$W/fake-ifconfig"; fi; }
# bt_addr/bt_id are the unit's own address: a made-up one (earlier cards) is set to it once, only when bt-local-addr and the
# Wi-Fi chip (mlan0 - 1) agree (user decision 2026-12-11 23:55)
setbt() { sed -i.x -e "s/^bt_addr = .*/bt_addr = $1/" "$P/identity/wlcpd.conf"; sed -i.x -e "s/^bt_id = .*/bt_id = $1/" "$P/identity/airplayd.conf"; rm -f "$P/identity"/*.x; }
for v in "02:57:4C:43:50:01" "02:00:00:00:00:77"; do
    g_unit; echo "$TADDR" > "$P/bt-local-addr"; setbt "$v"; mkifc 02:00:00:00:00:02; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
    diff -r "$BUILD/idref" "$P/identity" >/dev/null && [ "$(nlines "$GLOG" "bt_addr and bt_id set to the unit's Bluetooth address")" = 1 ] && ! grep -q "$v\|$TADDR" "$GLOG" \
        && [ "$(perms "$P/identity/wlcpd.conf")$(perms "$P/identity/airplayd.conf")" = 600600 ] && grep -q "^bt_id = $TADDR" "$RD/run/airplayd.conf" \
        && ok "guard: identity bt_addr $v -> the unit's address (chip agrees; device_id kept = a fresh unit's identity), composed, one line, no value" || bad "set real from $v: $(grep identity "$GLOG" | tail -3)"
    g_reap; mkifc ""
done
for m in "" "02:00:00:00:01:00"; do
    g_unit; echo "$TADDR" > "$P/bt-local-addr"; setbt 02:57:4C:43:50:01; cp -R "$P/identity" "$W/idmade"; mkifc "$m"; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
    diff -r "$W/idmade" "$P/identity" >/dev/null && ! grep -q "set to the unit" "$GLOG" && ok "  ... the chip ${m:+disagrees}${m:-not read}: the made-up address is left alone" || bad "unconfirmed address changed [$m]"
    rm -rf "$W/idmade"; g_reap; mkifc ""
done
g_unit; echo "$TADDR" > "$P/bt-local-addr"; mkifc 02:00:00:00:00:02; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
diff -r "$BUILD/idref" "$P/identity" >/dev/null && ! grep -q "set to the unit" "$GLOG" && ok "  ... an identity on the unit's address is left alone" || bad "real identity touched"
g_reap; mkifc ""
# the Wi-Fi chip check (mlan0 - 1, the Marvell combo chip; car visit 2026-12-11): same / different / not read, one line, no value
for c in "02:00:00:00:00:02|same" "02:00:00:00:01:00|different" "-|not read (mlan0)"; do
    m=${c%%|*}; e=${c#*|}; [ "$m" = - ] && m=
    g_unit; echo "$TADDR" > "$P/bt-local-addr"; mkifc "$m"; mkguard; g_run; wait_grep "$GLOG" "vs bt-local-addr" 10; sleep 0.3
    grep -qF "Wi-Fi chip address (mlan0 - 1) vs bt-local-addr: $e" "$GLOG" && [ "$(nlines "$GLOG" "vs bt-local-addr")" = 1 ] \
        && ! grep -q "$TADDR\|02:00:00:00:00:02\|02:00:00:00:01:00" "$GLOG" \
        && ok "guard: Wi-Fi chip check '$e': one line, no value logged" || bad "chip check '$e': $(grep 'vs bt-local-addr' "$GLOG")"
    g_reap
done
# borrow across octets: mlan0 ..:01:00 -> ..:00:FF
mkifc "02:00:00:00:01:00"; g_unit; echo "02:00:00:00:00:FF" > "$P/bt-local-addr"; mkguard; g_run; wait_grep "$GLOG" "vs bt-local-addr" 10; sleep 0.3
grep -q "Wi-Fi chip address (mlan0 - 1) vs bt-local-addr: same" "$GLOG" && ok "guard: chip address minus one borrows across octets" || bad "chip borrow: $(grep 'vs bt-local-addr' "$GLOG")"
g_reap
# fallback: no bt-local-addr after CHIP_WAIT rounds -> identity/ from mlan0 - 1 (the same bytes as from the address itself)
mkifc "02:00:00:00:00:02"; g_unit; rm -rf "$P/identity" "$P/bt-local-addr"; mkguard -e "s#^CHIP_WAIT=.*#CHIP_WAIT=20#"; g_run; wait_grep "$GLOG" "identity: none yet" 10
[ ! -e "$P/identity" ] && ok "  ... fallback: nothing before CHIP_WAIT rounds" || bad "fallback made identity too early"
wait_grep "$GLOG" "wlcp-bonjour started" 15
diff -r "$BUILD/idref" "$P/identity" >/dev/null && grep -q "identity: made from the Wi-Fi chip address (mlan0 - 1; no usable" "$GLOG" && ! grep -q "$TADDR\|02:00:00:00:00:02" "$GLOG" \
    && ok "guard: no bt-local-addr after CHIP_WAIT rounds -> identity/ made from mlan0 - 1 (same bytes), its own line, no value" || bad "chip fallback: $(grep identity "$GLOG" | tail -3)"
g_reap
# no fallback without a readable chip address: still waiting
mkifc ""; g_unit; rm -rf "$P/identity" "$P/bt-local-addr"; mkguard -e "s#^CHIP_WAIT=.*#CHIP_WAIT=5#"; g_run; wait_grep "$GLOG" "identity: none yet" 10; sleep 1.5
[ ! -e "$P/identity" ] && [ -z "$(pidof_d wlcpd)" ] && [ "$(nlines "$GLOG" "identity: none yet")" = 1 ] && ok "guard: no bt-local-addr and no chip address: still waiting, one line" || bad "no chip: $(tail -3 "$GLOG")"
g_reap; mkifc ""
# recovery: identity/ deleted, the next start makes it again from bt-local-addr
g_unit; echo "$TADDR" > "$P/bt-local-addr"; rm -rf "$P/identity"
mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10; diff -r "$BUILD/idref" "$P/identity" >/dev/null && ok "recovery: identity/ deleted -> the guard makes it again from bt-local-addr" || bad "recovery"
g_reap
part_end
