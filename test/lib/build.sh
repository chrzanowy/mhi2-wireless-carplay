# SPDX-License-Identifier: GPL-3.0-or-later
# The inputs of the test build (fakes of the factory btstack, of the daemons and of the bridge library; configs of an earlier
# install; the reference identity) and the shared test build of wlcp/. Needs $R, PYC and lib/check.sh's H1 and H256.
build_inputs() {   # DIR: fakes, pins and idref/ in DIR; sets FAKEBT S1 S256 SZ and FK_ARGS, the arguments of card/gen_wlcp.py
    local B=$1; FAKEBT=$B/btstack.fake
    head -c 60000 /dev/urandom > "$FAKEBT"
    S1=$($H1 "$FAKEBT" | awk '{print $1}'); S256=$($H256 "$FAKEBT" | awk '{print $1}'); SZ=$(wc -c < "$FAKEBT" | tr -d ' ')
    echo "$S1 $S256 $SZ" > "$B/pin"
    # the full configs of an earlier install (cards before the templates carried the identity in them): placeholder values only
    # (locally administered addresses), odd spacing and quotes on purpose: WL install must copy the identity lines byte for byte
    { echo "# placeholder config of the host tests (no real value)"; echo "name = Placeholder Unit"; echo "model=PH-MODEL-1"
      echo "  manufacturer = \"Placeholder Maker\""; echo "serial = PLACEHOLDERSERIAL0001"; echo "firmware = 0.0.1"; echo "hardware = 0.0.1"
      echo "bt_addr = 02:00:00:00:00:55"; echo "wifi_source = uaputl"; echo "log_level = info"; echo "session_port = 57343"
      echo "start_device_id = 02:00:00:00:00:42"; echo "ident_route_guidance = yes"; echo "uaputl_path = /mnt/app/armle/sbin/uaputl"; } > "$B/wlcpd-old.conf"
    { echo "# placeholder airplayd config of the host tests (no real value)"; echo "name = Placeholder Car"; echo "device_id = 02:00:00:00:00:42"
      echo "setup_code = 3939"; echo "features = 0x6144540380"; echo "bt_id = 02:00:00:00:00:55"; echo "iap2_session = yes"
      echo "log_path = /mnt/ota/wlcp/logs/airplayd.log"; } > "$B/airplayd-old.conf"
    { echo "# made by the card builder from the private airplayd config (no wlcp-bonjour config was given)"; echo "name = Placeholder Car"
      echo "device_id = 02:00:00:00:00:42"; echo "port = 5000"; } > "$B/bonjour-old.conf"
    # the identity of the test unit's Bluetooth address (made on the unit by wlcp-guard; the reference: wlcp_card.identity_from_bt)
    TADDR=02:00:00:00:00:01
    PYC - "$R" "$B/idref" "$TADDR" <<'PYEOF2' || { echo "identity reference failed"; return 1; }
import pathlib, sys
sys.path.insert(0, sys.argv[1] + "/card"); import wlcp_card as C
d = pathlib.Path(sys.argv[2]); d.mkdir()
for n, b in C.identity_from_bt(sys.argv[3]).items():
    (d / (n + ".conf")).write_bytes(b)
PYEOF2
    # fake wlcpd: a shell script that writes its pid file and log like the real one; WLCP_FAKE_WD_REC: where it records its
    # environment, a child's and its pids; its pid file in WLCP_FAKE_WD_DIR (the ramdisk dir), its log in WLCP_FAKE_WD_LOGDIR (the
# persistent log dir, made when missing, like the real one's log_path); the heartbeat wlcpd.hb every 0.1 s (hb-wlcpd of the record directory: none = an older
    # binary that writes none, late = 5 beats, then its main loop hangs)
    cat > "$B/fake-wlcpd" <<'WEOF'
#!/bin/sh
# fake wlcpd of the host tests: [-c CONF]; mode file: fail (exit 2 at once), mute (never says it listens)
conf=; [ "$1" = -c ] && conf=$2; ov=; [ "$3" = -o ] && ov=$4
REC=${WLCP_FAKE_WD_REC:?}; D=${WLCP_FAKE_WD_DIR:?}; L=${WLCP_FAKE_WD_LOGDIR:?}
echo "pid=$$ args=$*" >> "$REC/args"
echo "pid=$$ preload=[${LD_PRELOAD:-}] preload_set=[${LD_PRELOAD+set}] hook=[${WLCP_BTHOOK:-}] conf=$conf${ov:+ overlay=$ov}" >> "$REC/env"
sh -c 'echo "child preload=[${LD_PRELOAD:-}] preload_set=[${LD_PRELOAD+set}]"' >> "$REC/env"
mode=`cat "$REC/mode" 2>/dev/null`
[ "$mode" = fail ] && exit 2
echo $$ >> "$REC/pids"
echo $$ > "$D/wlcpd.pid"
mkdir -p "$L" 2>/dev/null
echo "[10] INFO wlcpd starting, pid $$" >> "$L/wlcpd.log"
[ "$mode" = mute ] || echo "[11] INFO listening on bridge port 57342" >> "$L/wlcpd.log"
trap 'echo "[99] INFO wlcpd stopping (signal)" >> "$L/wlcpd.log"; rm -f "$D/wlcpd.pid"; exit 0' TERM
hbm=`cat "$REC/hb-wlcpd" 2>/dev/null`
i=0
while :; do
    sleep 0.1; i=$((i + 1))
    case "$hbm" in none) ;; late) [ $i -le 5 ] && echo $i > "$D/wlcpd.hb.new" && mv -f "$D/wlcpd.hb.new" "$D/wlcpd.hb" ;; *) echo $i > "$D/wlcpd.hb.new" && mv -f "$D/wlcpd.hb.new" "$D/wlcpd.hb" ;; esac
done
WEOF
    # fake airplayd / wlcp-bonjour: one script, its name from $0; writes <name>.pid (WLCP_FAKE_WD_DIR) and <name>.log (WLCP_FAKE_WD_LOGDIR) like the real ones and records its
    # environment; mode-<name>: fail = exit 3 at once, stubborn = ignores SIGTERM, mute = never listens, late = listens only after 8 s,
    # hang = no heartbeat (a hung main loop, or for wlcp-bonjour an older binary that writes none), hangstub = hang and ignores
    # SIGTERM, hanglate = 5 beats, then a hang. Both write the heartbeat <name>.hb every 0.1 s like the real ones every 2 s; as
    # airplayd it also writes receiver-state (state=listening, or the word in state-airplayd of the record directory).
    cat > "$B/fake-rxd" <<'WEOF'
#!/bin/sh
# fake airplayd / wlcp-bonjour of the host tests: [-c CONF]
n=${0##*/}; conf=; [ "$1" = -c ] && conf=$2
if ( : >&7 ) 2>/dev/null; then echo "fd7=open" > "${WLCP_FAKE_WD_REC:?}/fds-$n"; else echo "fd7=closed" > "${WLCP_FAKE_WD_REC:?}/fds-$n"; fi
REC=${WLCP_FAKE_WD_REC:?}; D=${WLCP_FAKE_WD_DIR:?}; L=${WLCP_FAKE_WD_LOGDIR:?}
echo "name=$n pid=$$ preload=[${LD_PRELOAD:-}] preload_set=[${LD_PRELOAD+set}] hook=[${WLCP_BTHOOK:-}] conf=$conf" >> "$REC/env-$n"
echo "pid=$$ args=$*" >> "$REC/args-$n"
mode=`cat "$REC/mode-$n" 2>/dev/null`
[ "$mode" = fail ] && exit 3
echo $$ >> "$REC/pids"
echo $$ > "$D/$n.pid"
mkdir -p "$L" 2>/dev/null
echo "[1] INFO $n starting, pid $$" >> "$L/$n.log"
[ "$n" = airplayd ] && [ "$mode" != mute ] && echo "[2] INFO airplayd started: port 5000, 0 peers known" >> "$L/$n.log"
if [ "$mode" = stubborn ] || [ "$mode" = hangstub ]; then trap '' TERM; else trap 'echo "[9] INFO $n stopping (signal)" >> "$L/$n.log"; rm -f "$D/$n.pid"; exit 0' TERM; fi
i=0
while :; do
    sleep 0.1; i=$((i + 1))
    case "$mode" in hang|hangstub) ;; hanglate) [ $i -le 5 ] && echo $i > "$D/$n.hb.new" && mv -f "$D/$n.hb.new" "$D/$n.hb" ;; *) echo $i > "$D/$n.hb.new" && mv -f "$D/$n.hb.new" "$D/$n.hb" ;; esac
    [ "$n" = airplayd ] || continue
    s=listening; [ "$mode" = mute ] && s=idle; [ "$mode" = late ] && [ $i -lt 80 ] && s=idle
    [ -r "$REC/state-airplayd" ] && s=`cat "$REC/state-airplayd"`
    p=$$; [ -r "$REC/pid-airplayd" ] && p=`cat "$REC/pid-airplayd"`
    { echo v=1; echo state=$s; echo pid=$p; echo port=5000; } > "$D/receiver-state.new" && mv -f "$D/receiver-state.new" "$D/receiver-state"
done
WEOF
    printf '\177ELF fake bridge library of the host tests\n' > "$B/fake-lib"
    FK_ARGS=(--test-build --stock-sha1 "$S1" --stock-sha256 "$S256" --stock-size "$SZ" --wlcpd-bin "$B/fake-wlcpd"
             --airplayd-bin "$B/fake-rxd" --bonjour-bin "$B/fake-rxd" --bridge-lib "$B/fake-lib")
}
build_shared() {   # DIR: what every part gets as $BUILD: the inputs, wlcp/ (the card), wlcp-mac/ (the Mac test card)
    local B=$1; build_inputs "$B" || return 1
    PYC "$R/card/gen_wlcp.py" "$B/wlcp" "${FK_ARGS[@]}" && PYC "$R/card/gen_wlcp.py" "$B/wlcp-mac" "${FK_ARGS[@]}" --start-target 10.173.189.20:7100 --no-auto-fw
}
