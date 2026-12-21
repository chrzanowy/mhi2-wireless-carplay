#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host tests of the unit-side scripts: wlcp.sh (generated), btstack.wrapper.sh, wlcp-guard.sh, wlcp-fw.sh and the service card
# script, against a fake unit tree under a temp dir with fake tools. No firmware file is needed: the test build pins a fake btstack
# and fake daemons. Needs bash, python3, awk, shasum or sha1sum, and at least one of ksh / mksh.
#
#   test/test_wlcp.sh [SHELL...]       FULL run: every section, in ksh and mksh (whichever exist; each in its own process, in parallel)
#   test/test_wlcp.sh --quick [SHELL]  QUICK run (card/build_card.py runs it before every build): the static checks and the sections
#                                      install, wrapper and service, in ONE shell (the first of ksh, mksh)
#   WLCP_MIB=<M.I.B. 3.6.0 tree>       also tests the service card builder (skipped with a note when not given or not there);
#                                      the GEM card builder, verify_card.py and write_card.py are always tested (no M.I.B. needed)
#
# Sections: [static] generator, pins, menu, configs, unit-side rules; [install] WL install from zero, over the current install, over
# a staged install from before visit 4, after a half install (power cut at every step), refusals, defaults of the switches,
# uninstall, logs-clear and logs-save; [wrapper] the btstack wrapper at run time (kill switches, crash guard, guard start);
# [service] the rescue and logs card; FULL only: [telnet], [rx] wlcp-guard and the receiver end to end (gate, latch, reset, Mac
# test, media and switch buttons), [fw] the automatic firewall (bt/wlcp-fw.sh), [rcc] the script on RCC (awk through on -f mmx).
# Exit status: the number of failed checks (at most 255).
set -u
R=$(cd "$(dirname "$0")/.." && pwd)
PYC() { python3 -I "$@"; }

if [ "${1:-}" = "--child" ]; then
    SH=$2; WD=$3; FAKEBT=$4; WORK=$5; MIBT=${6:-}; QUICK=${7:-0}
    shift 7
else
    QUICK=0
    [ "${1:-}" = "--quick" ] && { QUICK=1; shift; }
    SHELLS=("$@")
    if [ ${#SHELLS[@]} -eq 0 ]; then
        for s in ksh mksh; do command -v "$s" >/dev/null 2>&1 && SHELLS+=("$(command -v "$s")"); done
    fi
    [ ${#SHELLS[@]} -gt 0 ] || { echo "no ksh or mksh found"; exit 255; }
    [ $QUICK = 1 ] && SHELLS=("${SHELLS[0]}")
    WORK=$(mktemp -d /tmp/wlcp-test.XXXXXX)
    trap 'rm -rf "$WORK"' EXIT
    FAILS=0
    OKS=0
    T0=$SECONDS
    ok()  { echo "  ok   $*"; OKS=$((OKS+1)); }
    bad() { echo "  FAIL $*"; FAILS=$((FAILS+1)); }
    [ $QUICK = 1 ] && echo "QUICK run (static, install, wrapper, service; one shell). The full run: bash test/test_wlcp.sh"

    echo "[static] generator, pins, menu, private configs, unit-side scripts: syntax, forbidden commands, namespaces, protected files"
    FAKEBT=$WORK/btstack.fake
    head -c 60000 /dev/urandom > "$FAKEBT"
    if command -v shasum >/dev/null 2>&1; then H1="shasum -a 1"; H256="shasum -a 256"; else H1=sha1sum; H256=sha256sum; fi
    S1=$($H1 "$FAKEBT" | awk '{print $1}'); S256=$($H256 "$FAKEBT" | awk '{print $1}'); SZ=$(wc -c < "$FAKEBT" | tr -d ' ')
    echo "$S1 $S256 $SZ" > "$WORK/pin"
    # the full configs of an earlier install (cards before the templates carried the identity in them): placeholder values only
    # (locally administered addresses), odd spacing and quotes on purpose: WL install must copy the identity lines byte for byte
    { echo "# placeholder config of the host tests (no real value)"; echo "name = Placeholder Unit"; echo "model=PH-MODEL-1"
      echo "  manufacturer = \"Placeholder Maker\""; echo "serial = PLACEHOLDERSERIAL0001"; echo "firmware = 0.0.1"; echo "hardware = 0.0.1"
      echo "bt_addr = 02:00:00:00:00:55"; echo "wifi_source = uaputl"; echo "log_level = info"; echo "session_port = 57343"
      echo "start_device_id = 02:00:00:00:00:42"; echo "ident_route_guidance = yes"; echo "uaputl_path = /mnt/app/armle/sbin/uaputl"; } > "$WORK/wlcpd-old.conf"
    { echo "# placeholder airplayd config of the host tests (no real value)"; echo "name = Placeholder Car"; echo "device_id = 02:00:00:00:00:42"
      echo "setup_code = 3939"; echo "features = 0x6144540380"; echo "bt_id = 02:00:00:00:00:55"; echo "iap2_session = yes"
      echo "log_path = /mnt/ota/wlcp/logs/airplayd.log"; } > "$WORK/airplayd-old.conf"
    { echo "# made by the card builder from the private airplayd config (no wlcp-bonjour config was given)"; echo "name = Placeholder Car"
      echo "device_id = 02:00:00:00:00:42"; echo "port = 5000"; } > "$WORK/bonjour-old.conf"
    # the identity of the test unit's Bluetooth address (made on the unit by wlcp-guard; the reference: wlcp_card.identity_from_bt)
    TADDR=02:00:00:00:00:01
    PYC - "$R" "$WORK/idref" "$TADDR" <<'PYEOF2' || { echo "identity reference failed"; exit 255; }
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
    cat > "$WORK/fake-wlcpd" <<'WEOF'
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
    cat > "$WORK/fake-rxd" <<'WEOF'
#!/bin/sh
# fake airplayd / wlcp-bonjour of the host tests: [-c CONF]
n=${0##*/}; conf=; [ "$1" = -c ] && conf=$2
if { : >&7; } 2>/dev/null; then echo "fd7=open" > "${WLCP_FAKE_WD_REC:?}/fds-$n"; else echo "fd7=closed" > "${WLCP_FAKE_WD_REC:?}/fds-$n"; fi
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
    printf '\177ELF fake bridge library of the host tests\n' > "$WORK/fake-lib"
    WD=$WORK/wlcp
    FK_ARGS=(--test-build --stock-sha1 "$S1" --stock-sha256 "$S256" --stock-size "$SZ" --wlcpd-bin "$WORK/fake-wlcpd"
             --airplayd-bin "$WORK/fake-rxd" --bonjour-bin "$WORK/fake-rxd" --bridge-lib "$WORK/fake-lib")
    PYC "$R/card/gen_wlcp.py" "$WD" "${FK_ARGS[@]}" > "$WORK/gen.out" 2>&1 \
        && ok "test build of wlcp/ generated ($(cat "$WORK/gen.out"))" || { bad "generator failed"; cat "$WORK/gen.out"; exit 255; }
    # a second build of the same inputs: the same version (the version is a hash of everything on the card)
    PYC "$R/card/gen_wlcp.py" "$WORK/wlcp-again" "${FK_ARGS[@]}" > "$WORK/gen2.out" 2>&1 && [ "$(cat "$WORK/gen2.out")" = "$(cat "$WORK/gen.out")" ] \
        && ok "the same inputs give the same version" || bad "version not reproducible: $(cat "$WORK/gen2.out")"
    V0=$(sed -n 's/^WLCP_VERSION="\(.*\)"$/\1/p' "$WD/wlcp.sh")
    echo "$V0" | grep -Eq '^wlcp-20[0-9]{10}-test$' && ok "a test build is named by date: $V0 (wlcp-YYYYMMDDHHMM-test)" || bad "test build version: '$V0'"
    # the Mac test card (--start-target): the wlcpd template carries the key file and version CarPlayStartSession needs
    PYC "$R/card/gen_wlcp.py" "$WORK/wlcp-mac" --test-build --stock-sha1 "$S1" --stock-sha256 "$S256" --stock-size "$SZ" --wlcpd-bin "$WORK/fake-wlcpd" \
        --airplayd-bin "$WORK/fake-rxd" --bonjour-bin "$WORK/fake-rxd" --bridge-lib "$WORK/fake-lib" --start-target 10.173.189.20:7100 --no-auto-fw > "$WORK/gen-mac.out" 2>&1 \
        && ok "test build of wlcp/ with the Mac test (--start-target, --no-auto-fw) generated" || { bad "generator with the Mac test failed"; cat "$WORK/gen-mac.out"; }
    # the GEM menu: exactly these buttons, these labels (the GEM texts the car steps quote)
    PYC - "$R" "$WD" "$WORK/wlcp-mac" <<'PYEOF' && ok "GEM: exactly the 24 buttons of the WL card (3 ducking modes among them) (and WL Mac test on the Mac card, no switch auto-fw there), exact labels and arguments" || bad "GEM buttons"
import pathlib, re, sys
R, wd, mac = (pathlib.Path(a) for a in sys.argv[1:4])
want = [
 ("verify", "verify", "Check card and unit (read-only)"),
 ("wl-install", "wl-install", "WL install: everything in place, from zero or over any earlier WL install (keeps switches, pairing, logs)"),
 ("wl-status", "wl-status", "WL status (read-only): install, Bluetooth wrapper, daemons, switches, last log lines"),
 ("wl-reset", "wl-reset", "WL Reset Wireless CarPlay (restarts receiver, wlcpd, Bonjour and the HMI session; Bluetooth stays)"),
 ("wl-logs-save", "wl-logs-save", "WL save logs: keep this start's WL logs on the unit (at most 5 files)"),
 ("logs-clear", "logs-clear", "Delete all WL logs and temporary files on the unit"),
 ("telnet-wifi-on", "telnet-wifi-on", "Telnet on Wi-Fi, closes by itself after 60 minutes (diagnostics; port 49152)"),
 ("telnet-wifi-off", "telnet-wifi-off", "Telnet on Wi-Fi off (also ends its open sessions)"),
 ("wldrv-trial", "wldrv-trial", "WL Wi-Fi driver rx3: one trial start (copies the driver from this card; the next restart loads it before Bluetooth, once)"),
 ("wldrv-stock", "wldrv-stock", "WL Wi-Fi driver: stock (deletes the trial switch and the driver file)"),
 ("wl-uninstall", "wl-uninstall", "WL uninstall: factory Bluetooth stack back (verified); switches, pairing and logs stay")]
sw = [("receiver", "RECEIVER_DISABLED"), ("auto-fw", "AUTO_FW_DISABLED"), ("fw-watch", "FW_WATCH_DISABLED"), ("mdnsd", "MDNSD_DISABLED"), ("hmi", "HMI_DISABLED"),
      ("bt-delete", "BT_DELETE_WATCH_OFF"), ("bt-prio", "BT_PRIO_OFF"),
      ("client-wifi", "CLIENT_PAUSE_DISABLED"), ("bt-client", "BT_CLIENT_ON"), ("dnsmasq-auth", "DNSMASQ_AUTH_OFF")]
want += [("sw-" + n, "switch " + n, "WL switch %s on/off (toggles /mnt/persist/wlcp/%s; shows every switch)" % (n, f)) for n, f in sw]
want += [("duck-soft", "duck soft", "WL ducking: soft - lower music under prompts (default; from the next WL Reset or restart)"),
         ("duck-factory", "duck factory", "WL ducking: factory - v2.2.2, music pauses (from the next WL Reset or restart)"),
         ("duck-off", "duck off", "WL ducking: off - no ducking (from the next WL Reset or restart)")]
def menu(d):
    out = {}
    for p in sorted((d / "menu").glob("*.sh")):
        t = p.read_text()
        out[p.stem] = (re.search(r"^/bin/ksh /net/mmx/fs/sda0/wlcp/wlcp.sh (.*)$", t, re.M).group(1), re.search(r'^echo "wlcp: (.*)"$', t, re.M).group(1))
    return out
got = menu(wd)
assert got == dict((n, (a, l)) for n, a, l in want) and len(want) == 24, sorted(set(got) ^ set(n for n, _, _ in want))
gm = menu(mac)
assert set(gm) == set(got) - {"sw-auto-fw"} | {"wl-mac-test"}, sorted(gm)
assert gm["wl-mac-test"] == ("wl-mac-test", "WL Mac test: send the phone to the Mac (IP:PORT from the card) until the next restart; receiver off meanwhile")
for n, (a, l) in got.items():
    assert l.isascii() and '"' not in l, n
for gone in ("wifi-test", "wl-diag", "bt-on", "bt-confirm", "bt-retry", "fw-status", "fw-open", "fw-close", "wifi-shape", "nvss", "display-restore", "textprobe", "bt-remove", "bt-status", "bt-log-save"):
    assert not [n for n in got if n.startswith(gone)], gone
PYEOF
    # the payload: the wrapper of unit/, the guard, the firewall script, the configs = templates + card lines
    PYC - "$R" "$WORK" <<'PYEOF' && ok "payload: wrapper = unit/btstack.wrapper.sh, guard, bridge library and daemons as given, configs = templates + card lines (no identity; picture, sound and mic always on), no media overlays, firewall script = fw definitions + watcher body; manifest rows in order" || bad "payload"
import hashlib, pathlib, re, sys
R, W = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]); sys.path.insert(0, str(R / "card"))
import wlcp_card as C
pb = W / "wlcp/payload/bt"
assert (pb / "btstack.wrapper.sh").read_bytes() == (R / "unit/btstack.wrapper.sh").read_bytes()
assert (pb / "wlcp-guard.sh").read_bytes() == (R / "unit/wlcp-guard.sh").read_bytes()
assert (pb / "libwlcp_bthook_bridge.so").read_bytes() == (W / "fake-lib").read_bytes()
fake = (W / "fake-rxd").read_bytes()
assert (pb / "airplayd").read_bytes() == fake == (pb / "wlcp-bonjour").read_bytes() and (pb / "wlcpd").read_bytes() == (W / "fake-wlcpd").read_bytes()
assert (pb / "wlcpd.conf").read_bytes() == (R / "card/templates/wlcpd.conf").read_bytes()
ac = (pb / "airplayd.conf").read_text(); bc = (pb / "wlcp-bonjour.conf").read_text()
assert ac.startswith((R / "card/templates/airplayd.conf").read_text())
for l in ("log_path = /mnt/ota/wlcp/logs/airplayd.log", "log_cap_kb = 64", "log_floor_kb = 1024", "stats_log_path = /mnt/ota/wlcp/logs/airplayd-stats.log",
          "stats_log_kb = 16", "pid_path = /ramdisk/wlcp/airplayd.pid", "pi_file = /mnt/persist/wlcp/pairing/pi",
          "ltsk_file = /mnt/persist/wlcp/pairing/ltsk", "hmi_session_path = /ramdisk/wlcp/hmi/session", "hmi_hint_path = /ramdisk/wlcp/hmi-hint",
          "video_backend = nvss", "audio_sink = nvaudio", "mic_source = nvaudio"):
    assert ("\n" + l + "\n") in ac, l
for l in ("port = 5000", "txt.features = 0x44540380,0x61", "txt.srcvers = 950.7.1",
          "log_path = /mnt/ota/wlcp/logs/wlcp-bonjour.log", "pid_path = /ramdisk/wlcp/wlcp-bonjour.pid", "log_cap_kb = 32", "pk_file = /mnt/persist/wlcp/pairing/pk.hex"):
    assert ("\n" + l + "\n") in bc, l
assert "video_dmdt" not in ac and not list(pb.glob("airplayd-*.conf"))
fws = (pb / "wlcp-fw.sh").read_text(); defs_src = (R / "unit/wlcp-fw-defs.inc.sh").read_text()
defs = defs_src[defs_src.index(C.FW_DEFS_BEGIN):defs_src.index(C.FW_DEFS_END)]
assert defs in fws and fws.endswith(C.fww_body()) and fws.startswith("#!/bin/ksh\n") and "\nWR=''\nPFCTL=''\nCANDS=''\n" in fws
t = (W / "wlcp/wlcp.sh").read_text()
m = t.split("MANIFEST='\n", 1)[1].split("\n'\n", 1)[0]
keys = [l.split()[0] for l in m.split("\n")]
assert keys == ["BT_WRAPPER", "BT_HOOK", "WLCPD", "WLCPD_CONF", "RX_GUARD", "AIRPLAYD", "AIRPLAYD_CONF", "BONJOUR", "BONJOUR_CONF",
                "WLDRV", "OEM_ICON", "RX_FW"], keys
for l in m.split("\n"):
    k, h, s, p = l.split()
    d = (W / "wlcp/payload" / p).read_bytes()
    assert hashlib.sha256(d).hexdigest() == h and len(d) == int(s) and (h + " " + hashlib.sha1(d).hexdigest()) in t, k
assert sorted(p.name for p in pb.iterdir()) == sorted(l.split()[3][3:] for l in m.split("\n"))
blk = t.split("WLCPD_UAP='\n", 1)[1].split("\n'\n", 1)[0].split("\n")
conf = (R / "card/templates/wlcpd.conf").read_bytes()
assert [l.split()[0] for l in blk] == ["/mnt/app/armle/sbin", "/sbin", "/usr/sbin", "/bin", "/usr/bin"], blk
for l in blk:
    d, h, n = l.split(); c = conf + ("uaputl_path = %s/uaputl\n" % d).encode()
    assert hashlib.sha256(c).hexdigest() == h and len(c) == int(n) and (h + " " + hashlib.sha1(c).hexdigest()) in t
sw = t.split("SWITCHES='\n", 1)[1].split("\n'\n", 1)[0].split("\n")
assert [l.split()[0] for l in sw] == [n for n, _, _ in C.SWITCHES] and all(l.split()[2] == ("on" if l.split()[0] in C.INVERTED else "off") for l in sw)
assert 'DEFAULT_ON_FRESH="BT_CLIENT_ON BT_RELEASE_ON DNSMASQ_AUTH_OFF"' in t and 'DEFAULT_ON_UPDATE="BT_CLIENT_ON BT_RELEASE_ON DNSMASQ_AUTH_OFF"' in t
assert 'OBSOLETE_SWITCH_FILES="VIDEO_ON AUDIO_ON MIC_ON DISPLAY_ON METADATA_TRIAL MEDIA_DEFAULTS_2"' in t and "DEFAULT_ON_ONCE" not in t
assert "@@" not in t
g = (R / "unit/wlcp-guard.sh").read_text()
assert ("\n" + g[g.index("\nID_AWK='") + 1:g.index("\n", g.index("\n}'", g.index("\nID_AWK='")) + 1)]) in t, "ID_AWK of the guard not in wlcp.sh"
for d, keys in C.IDENTITY_KEYS.items():
    for k in keys:
        assert not re.search(r"(?m)^[ \t]*%s[ \t]*=" % re.escape(k), (pb / (d + ".conf")).read_text()), (d, k)
assert C.WLCPD_FIXED["log_path"] == "/mnt/ota/wlcp/logs/wlcpd.log" and C.WLCPD_FIXED["pid_path"] == "/ramdisk/wlcp/wlcpd.pid"
assert not [l for l in ac.splitlines() + bc.splitlines() if l.startswith(("log_path", "stats_log_path")) and "/ramdisk/" in l]
mm = (W / "wlcp-mac/wlcp.sh").read_text().split("MANIFEST='\n", 1)[1].split("\n'\n", 1)[0]
mk = [l.split()[0] for l in mm.split("\n")]
assert "MAC_CONF" in mk and "RX_FW" not in mk, mk
ov = (W / "wlcp-mac/payload/bt/wlcpd-mac.conf").read_text()
assert [l.split(" = ")[0] for l in ov.splitlines() if l and not l.startswith("#")] == ["send_start_session", "start_ip", "start_port"]
assert "start_ip = 10.173.189.20\n" in ov and "start_port = 7100\n" in ov
PYEOF
    # the builder: refusals that never print a value of a template; the in-session link keys; the pins; never into the repository
    PYC - "$R" "$WORK" <<'PYEOF' && ok "builder: templates with an identity key or a secret, that move a card path, turn a test feature on, name an unknown key, disagree with each other (session port) or use a port the firewall does not open are refused without any value; other templates for test builds only; the identity derivation; session_port, ident_route_guidance and iap2_session accepted" || bad "builder refusals"
import os, pathlib, re, shutil, sys
R, W = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]); sys.path.insert(0, str(R / "card"))
import wlcp_card as C
SECRET = "SeCrEtVaLuE4242"
wbase = (R / "card/templates/wlcpd.conf").read_bytes(); abase = (R / "card/templates/airplayd.conf").read_bytes()
fk = dict(test_build=True, wlcpd_bin=W / "fake-wlcpd", airplayd_bin=W / "fake-rxd", bonjour_bin=W / "fake-rxd", bridge_lib=W / "fake-lib")
def gen(wconf=wbase, aconf=abase, **kw):
    a = W / "t-ap.conf"; a.write_bytes(aconf); w = W / "t-wd.conf"; w.write_bytes(wconf)
    o = W / "never"; shutil.rmtree(o, ignore_errors=True)
    args = dict(fk); args.update(kw)
    C.generate(o, wlcpd_tpl=args.pop("wlcpd_tpl", w), airplayd_tpl=args.pop("airplayd_tpl", a), **args)
    return o
def refused(want, **kw):
    try:
        gen(**kw)
    except SystemExit as e:
        m = str(e); assert want in m and SECRET not in m, (want, m); return
    raise AssertionError("accepted: " + want)
S = SECRET.encode()
for k in C.IDENTITY_KEYS["wlcpd"]:
    refused("sets %s, a key of the per-car identity" % k, wconf=wbase + b"%s = %s\n" % (k.encode(), S))
for k in C.IDENTITY_KEYS["airplayd"]:
    refused("sets %s, a key of the per-car identity" % k, aconf=abase + b"%s = %s\n" % (k.encode(), S))
for k in C.NEVER_IN_TEMPLATE["wlcpd"]:
    refused("sets %s, a secret" % k, wconf=wbase + b"  %s=%s\n" % (k.encode(), S))
refused("sets pid_path", wconf=wbase + b"pid_path = /tmp/%s\n" % S)
refused("sets bridge_port", wconf=wbase + b"bridge_port = 4242\n")
refused("has no '='", wconf=wbase + b"%s\n" % S)
refused("too large", wconf=wbase + b"# " + b"x" * 290 + b"\n" + (b"# " + b"y" * 200 + b"\n") * 75)
refused("session_port equals bridge_port", wconf=wbase + b"session_port = 57342\n")
refused("session_port is not airplayd's iap2_session_port", wconf=wbase + b"session_port = 0\n")
refused("session_port is not airplayd's iap2_session_port", aconf=abase + b"iap2_session_port = 57399\n")
refused("sets pi_file", aconf=abase + b"pi_file = /mnt/app/wlcp/pairing/%s\n" % S)
refused("sets hmi_session_path", aconf=abase + b"hmi_session_path = /ramdisk/%s\n" % S)
refused("test setting", aconf=abase + b"test_hooks = yes\n")
refused("test setting", aconf=abase + b"auth_signer = fake\n")
refused("test setting", aconf=abase + b"allow_ephemeral_ports = yes\n")
refused("unknown key secret_key_x", aconf=abase + b"secret_key_x = 1\n")
refused("has no '='", aconf=abase + b"%s\n" % S)
refused("event_port is not a TCP port the hotspot firewall opens", aconf=abase + b"event_port = 5002\n")
refused("screen_port is not a TCP port", aconf=abase + b"screen_port = 0\n")
refused("keepalive_port is not a UDP port", aconf=abase + b"keepalive_port = 5020\n")
refused("audio_port_base is not a UDP port", aconf=abase + b"audio_port_base = 7071\n")
refused("data_port is not a TCP port", aconf=abase + b"data_port = 6020\n")
refused("test builds only", test_build=False)
refused("test builds only", test_build=False, bridge_lib=None, wlcpd_bin=None, airplayd_bin=None, bonjour_bin=None)
# accepted: the in-session link off on both sides, on with another port
gen(wconf=wbase.replace(b"session_port = 57343\n", b""), aconf=abase.replace(b"iap2_session = yes\n", b"iap2_session = no\n"))
o = gen(wconf=wbase + b"session_port = 57400\nident_route_guidance_bt = no\n", aconf=abase + b"iap2_session_port = 57400\n")
bj = (o / "payload/bt/wlcp-bonjour.conf").read_text()
assert "\ntxt.features = 0x44540380,0x61\n" in bj and not re.search(r"(?m)^(name|device_id|host_name) *=", bj), bj
assert C.fw_ports() == ({5000, 5001, 6030, 6031, 7001}, {5353, 6020, 7010, 7070, 7071, 7072, 7073, 7074, 7075}), C.fw_ports()
tpl = W / "fw-tpl.sh"
for bad_tpl, want in ((b"FW_UDP='5353'\n", "FW_TCP must be set exactly once"), (b"FW_TCP='5000, 5000'\nFW_UDP='5353'\n", "bad or repeated"),
                      (b"FW_TCP='5000, 5001, 6030, 6031, 7001'\nFW_UDP='6020, 7010, 7070, 7071, 7072, 7073, 7074, 7075'\n", "lacks 5353")):
    tpl.write_bytes(bad_tpl)
    try:
        C.rx_fw_check({}, tpl); raise AssertionError("accepted template: " + want)
    except SystemExit as e:
        assert want in str(e), str(e)
nokey = re.sub(rb"(?m)^start_public_key_file = .*\n", b"", wbase)
for tgt, conf, want in (("127.0.0.1:7100", wbase, "not a usable"), ("10.173.189.20", wbase, "IPv4:PORT"), ("10.173.189.20:7100", nokey, "start_public_key")):
    try:
        gen(wconf=conf, start_target=tgt); raise AssertionError("accepted " + tgt)
    except SystemExit as e:
        assert want in str(e), (tgt, str(e))
# the identity of a fresh unit: the derivation (locally administered unicast, XOR 0x5A), refusals of bad addresses
i = C.identity_from_bt("02:00:00:00:00:01")
assert i["wlcpd"] == (b"name = MHI2 CarPlay\nmodel = MHI2-WCP\nmanufacturer = mhi2-wireless-carplay\nserial = WL020000000001\nfirmware = 1.0\n"
                      b"hardware = MHI2\nbt_addr = 02:00:00:00:00:01\nstart_device_id = 02:5A:5A:5A:5A:5B\n"), i["wlcpd"]
assert i["airplayd"] == b"name = MHI2 CarPlay\nmodel = MHI2-WCP\nmanufacturer = mhi2-wireless-carplay\ndevice_id = 02:5A:5A:5A:5A:5B\nbt_id = 02:00:00:00:00:01\n"
assert i["wlcp-bonjour"] == b"name = MHI2 CarPlay\ndevice_id = 02:5A:5A:5A:5A:5B\n"
assert C.identity_from_bt("FD:FF:00:A5:5A:10")["airplayd"].split(b"device_id = ")[1][:17] == b"FE:A5:5A:FF:00:4A"
assert C.identity_from_bt("FD:FF:00:A5:5A:10")["airplayd"].split(b"bt_id = ")[1][:17] == b"FD:FF:00:A5:5A:10"
for bad in ("02:00:00:00:00:0g", "02:00:00:00:00:01\n", "02-00-00-00-00-01", "00:00:00:00:00:00", "FF:FF:FF:FF:FF:FF", "02:00:00:00:00:0a"):
    try:
        C.identity_from_bt(bad); raise AssertionError("accepted " + repr(bad))
    except ValueError:
        pass
# never into the repository; a real build carries exactly the pinned prebuilt files and the templates
try:
    C.generate(R / "card/never-out"); raise AssertionError("output inside the repository accepted")
except SystemExit as e:
    assert "outside the repository" in str(e) and not (R / "card/never-out").exists()
for pin in (C.PINNED_BRIDGE_LIB, C.PINNED_WLCPD, C.PINNED_AIRPLAYD, C.PINNED_BONJOUR):
    ld = W / ("libs-" + pin[0]); shutil.rmtree(ld, ignore_errors=True); shutil.copytree(R / "prebuilt", ld)
    (ld / pin[0]).write_bytes(b"x" + (ld / pin[0]).read_bytes())
    try:
        C.generate(W / ("never-" + pin[0]), libdir=ld); raise AssertionError("unpinned " + pin[0])
    except SystemExit as e:
        assert "is not the pinned" in str(e), str(e)
os.environ["WLCP_STAMP"] = "202611282145"   # a real build from a tree under test may be uncommitted
C.generate(W / "real")
for n in ("airplayd", "wlcp-bonjour", "wlcpd", "libwlcp_bthook_bridge.so"):
    assert (W / "real/payload/bt" / n).read_bytes() == (R / "prebuilt" / n).read_bytes(), n
assert (W / "real/payload/bt/wlcpd.conf").read_bytes() == wbase
_v = (W / "real/wlcp.sh").read_text().split('WLCP_VERSION="', 1)[1].split('"', 1)[0]
assert re.match(r"^wlcp-20[0-9]{10}$", _v), _v
PYEOF
    # the pins: every pinned file is the prebuilt one and in SHA256SUMS; ELF ARM; no AID names
    (cd "$R/prebuilt" && $H256 -c SHA256SUMS >/dev/null 2>&1) && ok "prebuilt/SHA256SUMS matches the files" || bad "prebuilt hash list"
    PYC - "$R" <<'PYEOF' && ok "prebuilt bridge library, wlcpd, airplayd, wlcp-bonjour = the PINNED_* rows and SHA256SUMS; ELF ARM; the factory btstack pin" || bad "pinned prebuilt files"
import hashlib, pathlib, sys
R = pathlib.Path(sys.argv[1]); sys.path.insert(0, str(R / "card"))
import wlcp_card as C
sums = dict(l.split()[::-1] for l in (R / "prebuilt/SHA256SUMS").read_text().splitlines() if l.strip())
for n, h, s in (C.PINNED_BRIDGE_LIB, C.PINNED_WLCPD, C.PINNED_AIRPLAYD, C.PINNED_BONJOUR):
    d = (R / "prebuilt" / n).read_bytes()
    assert hashlib.sha256(d).hexdigest() == h == sums[n] and len(d) == s, n
    et = b"\x03\x00" if n.endswith(".so") else b"\x02\x00"
    assert d[:4] == b"\x7fELF" and d[16:18] == et and d[18:20] == b"\x28\x00", n + ": ELF ARM"
    assert n in ("airplayd", "wlcpd") or b"pmcp" not in d.lower(), n   # airplayd links the bridge's producer library (its ring paths);
    # wlcpd writes the route-guidance mailbox the AID's rg reads (/ramdisk/pmcp-wl-rg, agreed with CP, V5-11); nothing else does
assert C.STOCK_BT_SHA256 == "77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708" and C.STOCK_BT_SIZE == 1846500
assert C.STOCK_BT_PATH == "/mnt/app/eso/bin/apps/btstack"
PYEOF
    RB=${WLCP_BTSTACK:-}
    if [ -f "$RB" ]; then
        [ "$($H256 "$RB" | awk '{print $1}')" = 77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708 ] && [ "$(wc -c < "$RB" | tr -d ' ')" = 1846500 ] \
            && [ "$($H1 "$RB" | awk '{print $1}')" = "$(PYC -c 'import sys; sys.path.insert(0, sys.argv[1]); import wlcp_card as C; print(C.STOCK_BT_SHA1)' "$R/card")" ] \
            && ok "the pinned MU1161 btstack identity (sha256, sha1, size) matches the research copy" || bad "pinned btstack identity differs from $RB"
    else echo "  skip the research btstack copy (WLCP_BTSTACK) is not set"; fi
    # every log a component writes (since 2026-11-28 in /mnt/ota/wlcp/logs; older ones in /ramdisk/wlcp) is named *.log (rotated:
    # *.log.1, *.log.old): logs-clear and the logs card take every one of them by that pattern (log-space-ok is the guard's marker, no log)
    n=$(grep -rhoE '/ramdisk/wlcp/[A-Za-z0-9_.-]*log[A-Za-z0-9_.-]*|/mnt/ota/wlcp/logs/[A-Za-z0-9_.-]+' "$R/unit" "$R/card/wlcp.sh.in" "$R/airplayd/src" "$R/airplayd/airplayd.conf.example" \
        "$R/wlcpd" "$R/bthook" "$R/bonjour" "$R/cluster/src" "$R/cluster/cluster.conf.example" "$R/hmi/src" "$R/audio" --include='*.c' --include='*.h' \
        --include='*.sh' --include='*.in' --include='*.java' --include='*.example' 2>/dev/null | sort -u)
    e=$(echo "$n" | grep -Ev '\.log$|\.log\.1$|\.log\.old$|^/ramdisk/wlcp/hmi$|^/ramdisk/wlcp/log-space-ok$')
    echo "$n" | grep -q '^/mnt/ota/wlcp/logs/' || e="$e (no /mnt/ota/wlcp/logs path found)"
    [ -n "$n" ] && [ -z "$e" ] && ok "every log path of the sources ($(echo "$n" | wc -l | tr -d ' ') names) is *.log, *.log.1 or *.log.old" || bad "log names outside the pattern: $e"
    UNIT_SCRIPTS=("$WD/wlcp.sh" "$R/unit/btstack.wrapper.sh" "$R/card/service/wlcp-service.sh" "$WD"/menu/*.sh "$R/unit/wlcp-guard.sh"
                  "$WD/payload/bt/wlcp-fw.sh" "$WORK/wlcp-mac/wlcp.sh" "$WORK/wlcp-mac/menu/wl-mac-test.sh")
    # syntax in every available shell
    for sh in bash ksh mksh; do
        command -v $sh >/dev/null 2>&1 || continue
        e=0; for f in "${UNIT_SCRIPTS[@]}"; do $sh -n "$f" >/dev/null 2>&1 || { e=1; echo "     syntax: $sh $f"; }; done
        [ $e = 0 ] && ok "$sh -n: wlcp.sh, wrapper, guard, firewall, service script, menu scripts (${#UNIT_SCRIPTS[@]} files)" || bad "$sh -n"
    done
    e=0; for f in "${UNIT_SCRIPTS[@]}"; do bash --posix -n "$f" >/dev/null 2>&1 || { e=1; echo "     syntax: bash --posix $f"; }; done
    [ $e = 0 ] && ok "bash --posix -n: all ${#UNIT_SCRIPTS[@]} unit-side files" || bad "bash --posix -n"
    # no printf, tr, cut, rmdir as commands (the unit has none of them)
    n=0
    for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in" "$R/unit/wlcp-fw-defs.inc.sh" "$R/unit/wlcp-fw-watch.inc.sh"; do
        grep -v '^[[:space:]]*#' "$f" | grep -Eq '(^|[ ;|&(`{])(printf|tr|cut|rmdir)([ ;|&)`]|$)' && { n=$((n+1)); echo "     uses printf/tr/cut/rmdir: $f"; }
    done
    [ $n = 0 ] && ok "no unit-side script calls printf, tr, cut or rmdir" || bad "forbidden command in $n unit-side script(s)"
    grep -q '\${[A-Za-z_]*:-[^}]*'"'" "$WD/wlcp.sh" "$R/unit/btstack.wrapper.sh" "$R/unit/wlcp-guard.sh" "$WD/payload/bt/wlcp-fw.sh" && bad "an apostrophe inside \${x:-..}" || ok "no apostrophe inside \${x:-..} (the unit's ksh trips on it)"
    # namespaces: the only AID path that appears is the one read of /mnt/persist/pmcp/DISABLED
    CSRC=("$R"/bthook/*.c "$R"/bthook/*.h "$R"/wlcpd/*.c "$R"/wlcpd/*.h)
    n=0
    for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in" "${CSRC[@]}"; do
        if grep -En '/mnt/persist/pmcp|/mnt/app/carplaymaps|/ramdisk/pmcp|/ramdisk/carplay|pmcp|carplaymaps' "$f" | grep -v 'persist/pmcp/DISABLED' | grep -vq '^[0-9]*:[[:space:]]*#\|^[0-9]*:[[:space:]]*\*\|^[0-9]*:[[:space:]]*/\*'; then
            n=$((n+1)); echo "     AID name in $f:"; grep -En 'pmcp|carplaymaps|/ramdisk/carplay' "$f" | grep -v 'persist/pmcp/DISABLED' | head -3
        fi
        grep -v '^[[:space:]]*#' "$f" | grep -o '/mnt/persist/pmcp[^ "]*' | grep -vx '/mnt/persist/pmcp/DISABLED' && n=$((n+1))
        grep -v '^[[:space:]]*#' "$f" | grep '/mnt/persist/pmcp/DISABLED' | grep -Evq '(test|\[) +-e +[^ ]*/mnt/persist/pmcp/DISABLED|AID_OFF=' && { n=$((n+1)); echo "     DISABLED not a read-only test in $f"; }
    done
    [ $n = 0 ] && ok "namespace: no AID path in unit-side scripts or C sources except one read of /mnt/persist/pmcp/DISABLED" || bad "AID namespace ($n problems)"
    PYC "$R/test/check_backticks.py" "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in" > "$WORK/bt.out" 2>&1 && ok "no unit-side script nests a double quote inside backticks inside double quotes" || { bad "nested quotes in backticks"; cat "$WORK/bt.out"; }
    printf 'x="`echo "a"`"\n' > "$WORK/bt-selftest.sh"; PYC "$R/test/check_backticks.py" "$WORK/bt-selftest.sh" >/dev/null 2>&1 && bad "check_backticks.py missed the bad form" || ok "check_backticks.py finds the bad form"
    # AID-pinned factory files are never a write target
    n=0
    for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in"; do
        for name in ipod-drvr-iap2.so iap2.cfg lsd.sh dio_manager '/gal'; do
            if grep -v '^[[:space:]]*#' "$f" | grep -E "(>>?|cp|mv|rm|chmod|touch|ln|mkdir|dd of=|sed -i|slay|kill)[^;|&]*$name" | grep -Ev '^\s*(wl|say|glog) ' | grep -q .; then
                n=$((n+1)); echo "     $name as a write target in $f"; fi
        done
    done
    [ $n = 0 ] && ok "no unit-side script writes ipod-drvr-iap2.so, iap2.cfg, lsd.sh, dio_manager or gal" || bad "protected file as write target"
    # slay/pkill/killall: never; kill never names an AID process
    n=0
    for f in "${UNIT_SCRIPTS[@]}" "$R/card/wlcp.sh.in"; do
        grep -Ev '^[[:space:]]*#' "$f" | grep -E '\b(slay|pkill|killall)\b' && n=$((n+1))
        grep -Ev '^[[:space:]]*#' "$f" | grep -E '(slay|pkill|killall|kill)\b.*(carplay|dio_manager|altscreen|rgi-observer|[^a-z]gal[^a-z]|pmcp)' && n=$((n+1))
    done
    [ $n = 0 ] && ok "no slay, pkill or killall; kill never names an AID process" || bad "slay/kill pattern ($n)"
    # the GEM card builder: the slim tree (our own menu file + wlcp/ + README + manifest, no M.I.B. file), verify_card.py, write_card.py
    BC=(--skip-tests)
    if WLCP_STAMP=202601010000 PYC "$R/card/build_card.py" "$WORK/card" "${BC[@]}" > "$WORK/bc.out" 2>&1; then ok "build_card.py, no M.I.B. tree: $(cat "$WORK/bc.out")"
    else bad "build_card.py"; cat "$WORK/bc.out"; fi
    PYC "$R/card/verify_card.py" "$WORK/card" > "$WORK/vc.out" 2>&1 && ok "verify_card.py on the built card: $(cat "$WORK/vc.out")" || { bad "verify_card.py"; cat "$WORK/vc.out"; }
    PYC - "$WORK/card" <<'PYEOF' && ok "card tree: only esd/Launcher-sda0.esd, wlcp/, WLCP_README.txt, the manifest; menu file ASCII + CRLF, ONE screen '=>M.I.B.<= main', version line, all 24 buttons, every button path in the tree, wl-screen.json + package.json, no AID names" || bad "card tree / menu file"
import pathlib, re, sys
card = pathlib.Path(sys.argv[1])
files = sorted(p.relative_to(card).as_posix() for p in card.rglob("*") if p.is_file())
assert [f for f in files if not f.startswith("wlcp/")] == ["WLCP_CARD_MANIFEST.txt", "WLCP_README.txt", "esd/Launcher-sda0.esd"], files
assert not [f for f in files if f.startswith("wlcp/") and not re.match(r"^wlcp/(wlcp\.sh|bin/selftest\.bin|payload/bt/[^/]+|menu/([a-z0-9-]+\.sh|wl-screen\.json)|package\.json)$", f)], files
raw = (card / "esd/Launcher-sda0.esd").read_bytes()
assert raw.isascii() and raw.endswith(b"\r\n") and raw.count(b"\n") == raw.count(b"\r\n") == raw.count(b"\r")
lines = raw.decode("ascii").split("\r\n")
assert [l for l in lines if l.startswith("screen")] == ["screen   =>M.I.B.<= main"], [l for l in lines if l.startswith("screen")]
assert lines[0].startswith("#") and "M.I.B. - More Incredible Bash (MIBonk & MIB-Wiki, GPL)" in raw.decode()
ver = (card / "WLCP_CARD_MANIFEST.txt").read_text().splitlines()[0]
assert '    label   "%s"' % ver in lines and lines.index("screen   =>M.I.B.<= main") < lines.index('    label   "%s"' % ver)
paths = [re.match(r'^    value   sys 1 0x0100 "/net/mmx/fs/sda0/(.*)"$', l).group(1) for l in lines if l.startswith("    value   sys 1 ")]
btn = sorted(p.stem for p in (card / "wlcp/menu").glob("*.sh"))
# menu/wl-screen.json (interface v1 of the joint experimental card): in the manifest, one source with the menu file
import json
js = card / "wlcp/menu/wl-screen.json"
jr = js.read_bytes()
assert jr.isascii() and jr.endswith(b"}\n") and b"\r" not in jr and jr.count(b"\n") == 1
assert "wlcp/menu/wl-screen.json" in [l.split()[-1] for l in (card / "WLCP_CARD_MANIFEST.txt").read_text().splitlines()[1:]]
j = json.loads(jr)
assert list(j) == ["v", "screen", "version", "notes", "buttons"] and j["v"] == 1 and j["screen"] == "WL"
assert len(j["buttons"]) == lines.count("script") == 24 and all(list(b) == ["id", "script", "rel", "label"] for b in j["buttons"])
i0 = lines.index("screen   =>M.I.B.<= main") + 2   # the block after the screen header line (+ the blank line)
want = []
def _kv(t): want.extend(["keyValue", "    value   String sys 0x00000000 0", '    label   "%s"' % t, "    poll    0", ""])
for t in [j["version"]] + j["notes"]: _kv(t)
for b in j["buttons"]:
    want.extend(["script", '    value   sys 1 0x0100 "%s"' % b["script"], '    label   "%s"' % b["label"], ""])
assert lines[i0:] == want + [""] or lines[i0:] == want, "json does not reproduce the esd block"
assert j["version"] == ver and len(j["notes"]) == 3
assert [b["script"] for b in j["buttons"]] == ["/net/mmx/fs/sda0/" + r for r in [l for l in paths]]
assert all(b["script"] == "/net/mmx/fs/sda0/wlcp/menu/%s.sh" % b["id"] and b["rel"] == "wlcp/menu/%s.sh" % b["id"] and (card / b["rel"]).is_file() for b in j["buttons"])
# wlcp/package.json (WL package descriptor, interface v1 with the CP installer): in the manifest, values = what wlcp.sh prints
pr = (card / "wlcp/package.json").read_bytes()
assert pr.isascii() and pr.endswith(b"}\n") and b"\r" not in pr and pr.count(b"\n") == 1 and b": " not in pr and b", " not in pr
assert "wlcp/package.json" in [l.split()[-1] for l in (card / "WLCP_CARD_MANIFEST.txt").read_text().splitlines()[1:]]
pk = json.loads(pr)
assert list(pk) == ["v", "id", "provider", "version", "build", "kind", "label", "shell", "command", "result_ok_prefix", "result_fail_prefix",
                    "uninstall_command", "uninstall_ok_prefix", "manifest", "restart", "exit_status_authoritative", "pairs_with"], list(pk)
assert (pk["v"], pk["id"], pk["provider"], pk["kind"], pk["restart"], pk["exit_status_authoritative"]) == (1, "wl", "WL", "delegated", "unit", True)
assert pk["manifest"] == "WLCP_CARD_MANIFEST.txt" and (card / pk["manifest"]).is_file()
assert list(pk["pairs_with"]) == ["id", "note"] and pk["pairs_with"]["id"] == "wl-jar"
sh = (card / "wlcp/wlcp.sh").read_text()
assert re.findall(r"^WLCP_VERSION=['\"]?([^'\"\s]+)", sh, re.M) == [pk["version"]] and pk["version"] == ver, (pk["version"], ver)
assert re.findall(r"^WLCP_BUILD=['\"]?([^'\"\s]+)", sh, re.M) == [pk["build"]], pk["build"]
assert pk["shell"] == "/bin/ksh" and pk["command"] == "wlcp/wlcp.sh wl-install" and pk["uninstall_command"] == "wlcp/wlcp.sh wl-uninstall"
assert (card / pk["command"].split()[0]).is_file() and (card / pk["uninstall_command"].split()[0]).is_file()
assert "sda0" not in pr.decode() and "wl-install)" in sh and "wl-uninstall)" in sh
assert ('say "%sversion=$WLCP_VERSION build=$WLCP_BUILD ' % pk["result_ok_prefix"]) in sh
assert ('say "%s$1"' % pk["result_fail_prefix"]) in sh and ('say "%s (' % pk["uninstall_ok_prefix"]) in sh
assert len(paths) == lines.count("script") == len(btn) == 24, (len(paths), btn)
for rel in paths: assert (card / rel).is_file(), rel
assert sorted(pathlib.PurePosixPath(r).stem for r in paths) == btn
labels = [l for l in lines if l.startswith("    label ")]
assert labels[4:] == ['    label   "%s"' % re.search(r'^echo "wlcp: (.*)"$', (card / r).read_text(), re.M).group(1) for r in paths]
readme = (card / "WLCP_README.txt").read_text()
assert "Hold MENU ~10 s -> =>M.I.B.<=" in readme and "has run once" in readme and "wl_diagnostics" not in readme
assert "pmcp" not in raw.decode().lower()
assert not [p for p in card.rglob("*") if p.name.upper().startswith("PMCP") or "pmcp" in p.parts]
PYEOF
    cp -R "$WORK/card" "$WORK/card2"; echo x >> "$WORK/card2/wlcp/wlcp.sh"
    PYC "$R/card/verify_card.py" "$WORK/card2" >/dev/null 2>&1 && bad "verify_card.py passed a changed wlcp.sh" || ok "verify_card.py fails on a changed file"
    cp -R "$WORK/card" "$WORK/card3"; echo junk > "$WORK/card3/._wlcp"; PYC "$R/card/verify_card.py" "$WORK/card3" >/dev/null 2>&1 && bad "AppleDouble file accepted" || ok "verify_card.py fails on an AppleDouble file"
    cp -R "$WORK/card" "$WORK/card4"; PYC - "$WORK/card4" <<'PYEOF'
import pathlib, sys
card = pathlib.Path(sys.argv[1])
e = card / "esd/Launcher-sda0.esd"; e.write_bytes(e.read_bytes().replace(b"/wlcp/menu/verify.sh", b"/wlcp/menu/verifx.sh"))
PYEOF
    PYC - "$R" "$WORK/card4" <<'PYEOF' > /dev/null 2>&1 && ok "verify_card.py: a menu button whose file is not on the card fails" || bad "verify_card.py passed a dangling menu button"
import pathlib, sys
sys.path.insert(0, sys.argv[1] + "/card"); import verify_card as V
bad = V.gem_menu_problems(pathlib.Path(sys.argv[2]), V.read_manifest(sys.argv[2])[2])
assert any("not on the card" in b for b in bad) and any("without a button" in b for b in bad), bad
PYEOF
    cp -R "$WORK/card" "$WORK/card5"; PYC - "$WORK/card5" <<'PYEOF'
import pathlib, sys
e = pathlib.Path(sys.argv[1]) / "esd/Launcher-sda0.esd"; e.write_bytes(e.read_bytes().replace(b"\r\n", b"\n", 3))
PYEOF
    PYC - "$R" "$WORK/card5" <<'PYEOF' > /dev/null 2>&1 && ok "verify_card.py: a menu file with LF line ends fails" || bad "verify_card.py passed LF line ends"
import pathlib, sys
sys.path.insert(0, sys.argv[1] + "/card"); import verify_card as V
assert any("CRLF" in b for b in V.gem_menu_problems(pathlib.Path(sys.argv[2]), V.read_manifest(sys.argv[2])[2]))
PYEOF
    PYC "$R/card/build_card.py" "$WORK/cardbad2" --wlcpd-conf "$WORK/wlcpd-old.conf" --skip-tests >/dev/null 2>&1 && bad "build_card.py still takes a private config" || ok "build_card.py takes no private config any more"
    [ ! -e "$WORK/cardbad2" ] && ok "refused build leaves no output" || bad "output left"
    WLCP_STAMP=202601010000 PYC "$R/card/build_card.py" "$R/card/never-card" --skip-tests >/dev/null 2>&1 && bad "build_card.py built into the repository" || ok "build_card.py refuses an output inside the repository"
    [ ! -e "$R/card/never-card" ] && ok "  ... and leaves nothing there" || { bad "output left in the repository"; rm -rf "$R/card/never-card"; }
    PYC "$R/card/build_card.py" "$WORK/cardbad3" --mib /nonexistent "${BC[@]}" >/dev/null 2>&1 && bad "build_card.py still takes --mib" || ok "build_card.py has no --mib option any more"
    ! grep -n 'MIB_\|check_mib_tree\|copy_tree' "$R/card/build_card.py" "$R/card/wlcp_card.py" "$R/card/write_card.py" && ok "the GEM card tools read no M.I.B. pin or tree" || bad "M.I.B. pin left in the GEM card tools"
    PYC "$R/test/test_write_card.py" > "$WORK/wc.out" 2>&1 && ok "write_card.py on fake cards: $(tail -3 "$WORK/wc.out" | head -1)" || { bad "write_card.py tests"; tail -30 "$WORK/wc.out"; }
    # the WL bundle for the joint installer (card/build_bundle.py), checked with the companion project's loader (wl_bundle.load), which
    # is imported by path and never copied here (WL_BUNDLE_PY; default: the companion project's checkout next to this repository)
    printf 'PK\003\004dummy jar of the host tests\n' > "$WORK/dummy.jar"
    if PYC "$R/card/build_bundle.py" "$WORK/bundle" --jar "$WORK/dummy.jar" --allow-dirty --skip-tests > "$WORK/bb.out" 2>&1 \
        && PYC "$R/card/build_bundle.py" "$WORK/bundle2" --jar "$WORK/dummy.jar" --allow-dirty --skip-tests > "$WORK/bb2.out" 2>&1; then
        ok "build_bundle.py: $(grep '^sha256\|^size' "$WORK/bb.out" | tr -s ' ' | tr '\n' ' ')"
    else bad "build_bundle.py"; cat "$WORK/bb.out" "$WORK/bb2.out"; fi
    WLB=${WL_BUNDLE_PY:-$R/../../work/most-fixes/installer/wl_bundle.py}
    if [ -f "$WLB" ]; then
        PYC - "$R" "$WORK" "$WLB" <<'PYEOF' && ok "bundle: the companion loader accepts it (pin, MANIFEST, members); wlcp/ = the generated tree, jar, NOTICE files; byte-identical twice; modes, owners, mtime; no identity line in any member" || bad "bundle check"
import hashlib, importlib.util, io, pathlib, re, sys, tarfile
R, W = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]); sys.path.insert(0, str(R / "card"))
import wlcp_card as C
spec = importlib.util.spec_from_file_location("wl_bundle", sys.argv[3]); B = importlib.util.module_from_spec(spec); spec.loader.exec_module(B)
out = dict(l.split(None, 1) for l in (W / "bb.out").read_text().splitlines())
tars = list((W / "bundle").glob("wl-bundle-*.tar")); assert len(tars) == 1, tars
data = tars[0].read_bytes()
assert hashlib.sha256(data).hexdigest() == out["sha256"].strip() and len(data) == int(out["size"])
assert data == next((W / "bundle2").glob("wl-bundle-*.tar")).read_bytes(), "not deterministic"
b = B.load(data, out["sha256"].strip(), len(data))
v = b["version"]; assert tars[0].name == "wl-bundle-%s.tar" % v and re.match(r"^20\d{10}$", v)
assert b["commit"] == out["version"].split("commit ")[1].strip()
f = b["files"]
assert f["jar/pmcp-wl.jar"] == (W / "dummy.jar").read_bytes()
for src, dst in (("NOTICE", "NOTICE/NOTICE"), ("LICENSE", "NOTICE/LICENSE"), ("airplayd/LICENSES/LGPL-2.1.txt", "NOTICE/LGPL-2.1.txt"),
                 ("pairing/vendor/libsodium-LICENSE", "NOTICE/libsodium-LICENSE"), ("audio/vendor/opus-COPYING", "NOTICE/opus-COPYING"),
                 ("audio/vendor/faad2-COPYING", "NOTICE/faad2-COPYING")):
    assert f[dst] == (R / src).read_bytes(), dst
assert b["commit"] in f["NOTICE/WL-SOURCE.txt"].decode()
w = sorted(p[5:] for p in f if p.startswith("wlcp/"))
assert "wlcp.sh" in w and "bin/selftest.bin" in w and "payload/bt/wlcpd.conf" in w and not any(p.startswith("menu/") for p in w), w
assert ('WLCP_VERSION="wlcp-%s"' % v) in f["wlcp/wlcp.sh"].decode()
assert f["wlcp/payload/bt/wlcpd.conf"] == (R / "card/templates/wlcpd.conf").read_bytes()
for n in ("wlcpd", "airplayd", "wlcp-bonjour", "libwlcp_bthook_bridge.so"):
    assert f["wlcp/payload/bt/" + n] == (R / "prebuilt" / n).read_bytes(), n
keys = sorted(set(k for ks in C.IDENTITY_KEYS.values() for k in ks))
rx = re.compile(r"(?m)^[ \t]*(%s)[ \t]*=" % "|".join(keys))
bad = [p for p, d in f.items() if not p.startswith("jar/") and d[:4] != b"\x7fELF" and rx.search(d.decode("latin-1"))]
assert not bad, bad
with tarfile.open(fileobj=io.BytesIO(data)) as tar:
    ms = tar.getmembers()
    assert [m.name for m in ms] == ["MANIFEST"] + sorted(f), "order"
    for m in ms:
        assert m.uid == m.gid == 0 and m.uname == m.gname == "" and m.isreg(), m.name
        ex = m.name.endswith(".sh") or (f.get(m.name, b"")[:4] == b"\x7fELF" and not m.name.endswith(".so"))
        assert m.mode == (0o755 if ex else 0o644), (m.name, oct(m.mode))
    assert len(set(m.mtime for m in ms)) == 1
    assert tar.getmember("wlcp/wlcp.sh").mode == 0o755 and tar.getmember("wlcp/payload/bt/airplayd").mode == 0o755
assert data[257:263] == b"ustar\x00", data[257:265]
PYEOF
    else echo "  skip the bundle check with the companion loader: $WLB not found (set WL_BUNDLE_PY)"; fi
    printf 'not a zip\n' > "$WORK/bad.jar"
    PYC "$R/card/build_bundle.py" "$WORK/bundle3" --jar "$WORK/bad.jar" --allow-dirty --skip-tests > "$WORK/bb3.out" 2>&1 && bad "bundle with a jar that is no zip accepted" \
        || { grep -q "not a zip file" "$WORK/bb3.out" && [ -z "$(ls "$WORK/bundle3" 2>/dev/null)" ] && ok "build_bundle.py refuses a jar that is no zip file (nothing written)" || bad "bad jar: $(cat "$WORK/bb3.out")"; }
    PYC "$R/card/build_bundle.py" "$R/card/never-bundle" --jar "$WORK/dummy.jar" --allow-dirty --skip-tests > /dev/null 2>&1 && bad "bundle into the repository" \
        || { [ ! -e "$R/card/never-bundle" ] && ok "build_bundle.py refuses an output inside the repository" || { bad "bundle output in the repository"; rm -rf "$R/card/never-bundle"; }; }
    if [ -n "$(git -C "$R" status --porcelain 2>/dev/null)" ]; then
        PYC "$R/card/build_bundle.py" "$WORK/bundle4" --jar "$WORK/dummy.jar" --skip-tests > "$WORK/bb4.out" 2>&1 && bad "bundle from a dirty tree without --allow-dirty" \
            || { grep -q "uncommitted changes" "$WORK/bb4.out" && ok "build_bundle.py refuses a tree with uncommitted changes without --allow-dirty" || bad "dirty: $(cat "$WORK/bb4.out")"; }
    else echo "  skip the dirty-tree refusal of build_bundle.py: the tree is clean"; fi
    # the service cards (they still need the user's M.I.B. tree: the autorun chain)
    MIBT=${WLCP_MIB:-}
    if [ -n "$MIBT" ] && [ -f "$MIBT/esd/Launcher-sda0.esd" ]; then
        for m in rescue logs; do
            WLCP_STAMP=202601010000 PYC "$R/card/build_service_card.py" "$WORK/svc-$m" --mib "$MIBT" --mode $m >/dev/null 2>&1 && PYC "$R/card/verify_card.py" "$WORK/svc-$m" >/dev/null 2>&1 \
                && [ -f "$WORK/svc-$m/Swdlautorun.txt" ] && [ ! -e "$WORK/svc-$m/_Swdlautorun.txt" ] && ok "service card $m: built, verified, autorun armed" || bad "service card $m"
        done
    else
        echo "  skip service card builder tests: no M.I.B. tree (set WLCP_MIB=<unzipped M.I.B. 3.6.0 folder>)"
    fi
    echo "  static part: $((SECONDS - T0)) s"
    # the shell runs, in parallel
    i=0
    for s in "${SHELLS[@]}"; do
        mkdir -p "$WORK/sh$i"
        bash "$0" --child "$s" "$WD" "$FAKEBT" "$WORK/sh$i" "$MIBT" "$QUICK" > "$WORK/sh$i.log" 2>&1 &
        i=$((i+1))
    done
    wait
    i=0
    for s in "${SHELLS[@]}"; do
        n=$(basename "$s")
        sed "s#^  FAIL #  FAIL [$n] #" "$WORK/sh$i.log" | grep -v '^FAILED CHECKS: '
        f=$(sed -n 's/^FAILED CHECKS: //p' "$WORK/sh$i.log"); [ -n "$f" ] || { echo "  FAIL [$n] no result (run died)"; f=1; }
        FAILS=$((FAILS + f)); i=$((i+1))
    done
    echo "checks passed: $OKS static + $(cat "$WORK"/sh*.log | grep -c '^  ok ') in the shell runs; duration $((SECONDS - T0)) s"
    echo "FAILED CHECKS: $FAILS"
    [ $FAILS -gt 255 ] && exit 255
    exit $FAILS
fi
# ======================================================================================== child: one shell
FAILS=0
W=$WORK
BTP=/mnt/app/eso/bin/apps/btstack
export WLCP_TEST_GEMLOG="$W/gem.log"
export WLCP_TEST_DF="$W/fakebin/df" WLCP_FAKE_DF_DIR="$W/df"
# the unit-side sha1 of the tests: openssl starts fastest (its -r output is "sha1 *file": the first word is used, as from sha1sum)
if command -v openssl >/dev/null 2>&1 && [ "$(echo x | openssl dgst -sha1 -r 2>/dev/null | awk '{print $1}')" = 6fcf9dfbd479ed82697fee719b9f8c610a11ff2a ]; then export WLCP_TEST_SHA1="openssl dgst -sha1 -r"
elif command -v shasum >/dev/null 2>&1; then export WLCP_TEST_SHA1="shasum -a 1"; else export WLCP_TEST_SHA1="sha1sum"; fi
read S1 S256 SZ < "$W/../pin"
ok()  { echo "  ok   $*"; }
bad() { echo "  FAIL $*"; FAILS=$((FAILS+1)); }
expect_out() { grep -q -- "$1" "$W/out" && ok "$2" || { bad "$2 (wanted '$1')"; sed 's/^/       | /' "$W/out" | tail -8; }; }
rc_is() { [ "$(cat "$W/rc")" = "$1" ] && ok "exit $1" || { bad "exit $(cat "$W/rc"), wanted $1"; sed 's/^/       | /' "$W/out" | tail -5; }; }
snapshot() { (cd "$1" && find . -type f -exec shasum -a 256 {} + 2>/dev/null | sort -k2); }
snap_unit() { snapshot "$W/unit" | grep -v '/ramdisk/'; }
h() { shasum -a 256 < "$1" | awk '{print $1}'; }
first8() { echo "$1" | awk '{print substr($1, 1, 8)}'; }
size_of() { wc -c < "$1" | tr -d ' '; }
U="$W/unit/mnt/app"; P="$W/unit/mnt/persist/wlcp"; RD="$W/unit/ramdisk/wlcp"; BTS="$W/unit$BTP"; BTD="$U/wlcp/bt"
LG="$W/unit/mnt/ota/wlcp/logs"   # every WL log since 2026-11-28 (/mnt/ota/wlcp/logs); /ramdisk/wlcp holds only state, pid files and the marker log-space-ok
MMAN() { sed -n "/^MANIFEST='/,/^'/p" "$W/sd/wlcp/wlcp.sh"; }
# the per-car identity of the tests: the test unit's Bluetooth address and what it becomes (wlcp_card.identity_from_bt -> $W/../idref)
TADDR=02:00:00:00:00:01; TDEV=02:5A:5A:5A:5A:5B; TSER=WL020000000001
IDKEYS_W="name|model|manufacturer|serial|firmware|hardware|bt_addr|start_device_id"; IDKEYS_A="name|model|manufacturer|device_id|bt_id"; IDKEYS_B="name|device_id|host_name"
id_put() { mkdir -p "$P"; rm -rf "$P/identity"; cp -R "$W/../idref" "$P/identity"; chmod 700 "$P/identity"; chmod 600 "$P/identity"/*.conf; }
id_lines() { grep -E "^[[:space:]]*($2)[[:space:]]*=" "$1"; }   # FILE KEYS: its identity lines as they are
perms() { stat -f %Lp "$1" 2>/dev/null || stat -c %a "$1"; }   # the octal mode, e.g. 600
# no value of the test identity (or of the old placeholder configs) in output, logs or saved files; identity/ and run/ hold them on purpose
id_leak() { grep -rlE "$TADDR|$TDEV|$TSER|02:00:00:00:00:55|02:00:00:00:00:42|PLACEHOLDERSERIAL0001|Placeholder (Maker|Car|Unit)" --exclude-dir=identity --exclude-dir=run --exclude-dir=idsave "$@" 2>/dev/null; }

mkfakes() {
    mkdir -p "$W/fakebin" "$W/df"
    cat > "$W/fakebin/df" <<'FEOF'
#!/bin/sh
for a in "$@"; do p=$a; done
case "$p" in */ramdisk*) f=ram ;; */mnt/persist*) f=persist ;; */mnt/ota*) f=ota ;; */mnt/app*) f=app ;; *) f=other ;; esac
v=`cat "$WLCP_FAKE_DF_DIR/$f" 2>/dev/null`
[ -n "$v" ] || v=100000
if [ "$v" = garbage ]; then echo "df: cannot read"; exit 1; fi
# the unit's df -k prints no header (car 2026-11-16); a header only when the test asks for one
[ -e "$WLCP_FAKE_DF_DIR/header" ] && echo "Filesystem  1024-blocks      Used Available Capacity Mounted on"
if [ -e "$WLCP_FAKE_DF_DIR/wrap" ]; then echo "/net/mmx/dev/a-very-long-device-name0t177"; echo "               200000      1000 $v     1% /$f"
else echo "/dev/hd0t177   200000      1000 $v     1% /$f"; fi
FEOF
    chmod 755 "$W/fakebin/df"
}
dfset() { echo "$2" > "$W/df/$1"; }
mkfakes

fresh_unit() {
    rm -rf "$W/unit" "$W/sd" "$W/df"; mkdir -p "$W/df"
    mkdir -p "$W/unit/ramdisk" "$W/unit/mnt/app/eso/bin/apps" "$W/unit/mnt/persist/etc" "$W/unit/mnt/app/armle/usr/bin" "$W/unit/mnt/app/armle/sbin"
    cp "$FAKEBT" "$BTS"; chmod 755 "$BTS"
    echo "factory persist content" > "$W/unit/mnt/persist/etc/ffs3.2ver"
    cp -R "$WD" "$W/sd"; mkdir -p "$W/sd"; mv "$W/sd" "$W/sd.tmp"; mkdir "$W/sd"; mv "$W/sd.tmp" "$W/sd/wlcp"
    rm -f "$W/gem.log" "$W/gem.log.1"
    # a unit without printf, tr, cut: stand-ins that fail like the unit
    awk '{print} /^unset LD_PRELOAD$/ && !d {
        print "printf() { echo \"printf: cannot execute\" >&2; return 1; }"
        print "tr() { echo \"tr: cannot execute\" >&2; return 1; }"
        print "cut() { echo \"cut: cannot execute\" >&2; return 1; }"
        print "rmdir() { echo \"rmdir: cannot execute\" >&2; return 1; }"; d=1}' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp.sh.t" && mv "$W/sd/wlcp/wlcp.sh.t" "$W/sd/wlcp/wlcp.sh"
    grep -q '^printf() {' "$W/sd/wlcp/wlcp.sh" || { echo "stand-ins not applied"; exit 99; }
    new_start
}
# wait_file PATH [SECONDS]: wait for a file to exist (a generous upper bound, not a fixed pause: the tests must not depend on the load)
wait_file() { _w_i=0; _w_max=$(( ${2:-60} * 10 )); while [ ! -e "$1" ] && [ $_w_i -lt $_w_max ]; do sleep 0.1; _w_i=$((_w_i + 1)); done; [ -e "$1" ]; }
new_start() { rm -rf "$W/unit/ramdisk"; mkdir -p "$W/unit/ramdisk"; }
run() { WLCP_TEST_ROOT="$W/unit" $SH "$W/sd/wlcp/wlcp.sh" "$@" > "$W/out" 2>&1; echo $? > "$W/rc"; grep "cannot execute" "$W/out" | sed "s|^|$*: |" >> "$W/noexec"; }

T0=$SECONDS
section() { echo "[$1] $2 (t=$((SECONDS - T0))s)"; }
VER=$(sed -n 's/^WLCP_VERSION="\(.*\)"$/\1/p' "$WD/wlcp.sh")
mval() { MMAN | sed -n "s/^$1 \([0-9a-f]*\) .*/\1/p"; }
export WLCP_WT_TICK=0.02 WLCP_WT_LIM_PROBE=150 BTG=0.3
WDREC="$W/wdrec"; export WLCP_FAKE_WD_REC="$WDREC" WLCP_FAKE_WD_DIR="$RD" WLCP_FAKE_WD_LOGDIR="$LG"
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }
pidof_d() { cat "$RD/$1.pid" 2>/dev/null; }
reap() {   # every process a test left: the guard of the pid file, the fake daemons, the fake guard
    local p
    p=$(cat "$RD/wlcp-guard.pid" 2>/dev/null); [ -n "$p" ] && kill "$p" 2>/dev/null
    for p in $(cat "$WDREC/pids" 2>/dev/null) $(cat "$W/fg.pids" 2>/dev/null); do kill -9 "$p" 2>/dev/null; done
    rm -f "$W/fg.pids"; sleep 0.1
}
wl_unit() {   # a fresh unit, the card in the slot, a uaputl in /mnt/app/armle/sbin, an empty record folder
    reap; fresh_unit; rm -rf "$WDREC"; mkdir -p "$WDREC"
    printf '#!/bin/sh\nexit 0\n' > "$W/unit/mnt/app/armle/sbin/uaputl"; chmod 755 "$W/unit/mnt/app/armle/sbin/uaputl"
}
inject() {   # SHELLTEXT OUT: the card's wlcp.sh with SHELLTEXT right after "unset LD_PRELOAD" -> $W/sd/wlcp/OUT
    T="$1" awk '{ print } /^unset LD_PRELOAD$/ && !d { print ENVIRON["T"]; d=1 }' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/$2"
}
runx() {   # SCRIPT ARGS...: a variant of wlcp.sh made by inject
    local s=$1; shift
    WLCP_TEST_ROOT="$W/unit" $SH "$W/sd/wlcp/$s" "$@" > "$W/out" 2>&1; echo $? > "$W/rc"
}
cutrun() {   # PATTERN ARGS...: wlcp.sh in which a mv whose arguments match the glob PATTERN is the last thing that happens (exit 99)
    local pat=$1; shift
    inject "mv() { command mv \"\$@\" || return \$?; case \"\$*\" in $pat) exit 99 ;; esac; return 0; }" wlcp-cut.sh
    runx wlcp-cut.sh "$@"
}
flip() { python3 -I -c 'import sys; b = bytearray(open(sys.argv[1], "rb").read()); b[int(sys.argv[2])] ^= 1; open(sys.argv[1], "wb").write(b)' "$1" "${2:-100}"; }
# a staged install from before visit 4, made by hand: an old wrapper, level markers, trial and confirm markers, BT_BOOT, the old
# libraries, the 2b test knob; switches, pairing and a saved log that must stay
old_install() {
    mkdir -p "$BTD/real" "$P/pairing" "$RD" "$U/wlcp/logs"
    cp "$FAKEBT" "$BTD/real/btstack"; chmod 755 "$BTD/real/btstack"
    printf '#!/bin/sh\n# wlcp wrapper of an earlier card\nexec /mnt/app/wlcp/bt/real/btstack "$@"\n' > "$BTS"; chmod 755 "$BTS"
    echo "bt-bridge-11111111-22222222-33333333 bridge" > "$BTD/BT_BOOT"
    for f in libwlcp_bthook.so libwlcp_bthook_probe.so libwlcp_bthook_reg.so wlcpd wlcpd.conf airplayd wlcp-guard.sh; do echo "old $f" > "$BTD/$f"; done
    for l in plain log probe arm register bridge; do echo "bt-$l-x" > "$P/stage-ok.$l"; done
    touch "$P/bt-ok.bt-bridge-11111111-22222222-33333333" "$P/bt-trial.bt-bridge-11111111-22222222-33333333" "$P/BT_ACCEPT_NO_DAEMON" "$P/ENABLED" "$RD/bt-trial.bt-bridge-x"
    echo set > "$P/RECEIVER_DISABLED"; echo set > "$P/METADATA_TRIAL"
    echo keep-pi > "$P/pairing/pi"; echo keep-ltsk > "$P/pairing/ltsk"
    echo "saved log" > "$U/wlcp/logs/bt-1.txt"
}
is_installed() {   # every installed file of this card in place, nothing left over
    local k h s p e=0
    [ "$(h "$BTS")" = "$(mval BT_WRAPPER)" ] && [ -x "$BTS" ] && cmp -s "$BTD/real/btstack" "$FAKEBT" && [ -x "$BTD/real/btstack" ] || e=1
    while read k h s p; do
        case $k in BT_WRAPPER|WLCPD_CONF|"") continue ;; esac
        cmp -s "$W/sd/wlcp/payload/$p" "$BTD/${p#bt/}" || { e=1; echo "     differs: $p"; }
    done <<EOF
$(MMAN | sed '1d;$d')
EOF
    { cat "$W/sd/wlcp/payload/bt/wlcpd.conf"; echo "uaputl_path = /mnt/app/armle/sbin/uaputl"; } | cmp -s - "$BTD/wlcpd.conf" || e=1
    [ -x "$BTD/wlcpd" ] && [ -x "$BTD/airplayd" ] && [ -x "$BTD/wlcp-bonjour" ] && [ -x "$BTD/wlcp-guard.sh" ] || e=1
    [ ! -e "$U/wlcp/.bt-new" ] && [ ! -e "$U/wlcp/.bt-old" ] && [ ! -e "$BTS.wlcp-new" ] && [ ! -e "$BTS.wlcp-restore" ] || e=1
    [ -e "$P/ENABLED" ] || e=1
    return $e
}
no_old() { [ -z "$(ls "$P" "$RD" 2>/dev/null | grep '^stage-ok\.\|^bt-ok\.\|^bt-trial\.\|^BT_ACCEPT_NO_DAEMON$')" ] && [ ! -e "$BTD/BT_BOOT" ] && [ ! -e "$BTD/libwlcp_bthook_reg.so" ]; }

# ------------------------------------------------------------------------------------------ install
section install "WL install from zero, over the current install, over a staged install from before visit 4, after a half install; refusals; defaults; uninstall; logs"
wl_unit; base0=$(snap_unit)
run verify; rc_is 0; expect_out "WLCP_VERIFY_OK wl=off" "verify on a factory unit: off"; expect_out "WL: off (factory btstack" "  ... says so"
run wl-status; rc_is 0; expect_out "WLCP_STATUS_OK wl=off" "WL status on a factory unit"
[ "$base0" = "$(snap_unit)" ] && ok "read-only buttons changed nothing" || bad "a read-only button changed the unit"
run bogus; rc_is 1; expect_out "WLCP_FAIL=UNKNOWN_ACTION_bogus" "unknown action refused"
sed -n '/^case "$ACTION" in$/,/^esac$/p' "$W/sd/wlcp/wlcp.sh" | grep -o '^    [a-z-]*)' | tr -d ' )' | tr '\n' ' ' > "$W/actions"
[ "$(cat "$W/actions")" = "verify wl-install wl-status wl-reset wl-mac-test wl-logs-save logs-clear telnet-wifi-on telnet-wifi-off wl-uninstall switch duck wldrv-trial wldrv-stock " ] \
    && ok "wlcp.sh answers exactly the actions of the buttons (bt-on, bt-confirm, bt-retry, wifi-test, wl-diag, fw-*, wifi-shape, probes are gone)" || bad "actions: $(cat "$W/actions")"
# ---- the OEM icon travels inside airplayd's /info answer (16384 bytes in all, ctrl_conn.c BODY_CAP): with the card's icon, its
# config (picture, sound and mic on) and a long identity, /info must be built and leave 2 KB (car visit 2026-12-11: an 18.8 KB icon made it fail)
BPT="$R/airplayd/build/bplist_tool"
[ -x "$BPT" ] || make -C "$R/airplayd" -s build/bplist_tool >/dev/null 2>&1
if [ -x "$BPT" ]; then
    B="$W/sd/wlcp/payload/bt"
    { cat "$B/airplayd.conf"
      echo "name = A Rather Long Car Name 1234567890"; echo "model = MHI2-WCP"; echo "manufacturer = mhi2-wireless-carplay"
      echo "device_id = 02:11:22:33:44:55"; echo "bt_id = 00:11:22:33:44:55"; echo "oem_icon_file = $B/oem-icon.png"; } > "$W/info.conf"
    rm -f "$W/info.bin"; "$BPT" info "$W/info.conf" "$W/info.bin" > "$W/out" 2>&1
    isz=$(size_of "$W/info.bin" 2>/dev/null || echo 99999)
    [ -s "$W/info.bin" ] && [ "$isz" -le 14336 ] && ok "/info with the card's OEM icon: $isz bytes (at most 14336 of 16384)" \
        || { bad "/info with the card's OEM icon: ${isz} bytes, at most 14336 wanted"; tail -3 "$W/out"; }
else bad "bplist_tool not built: /info size not checked"; fi
# ---- from zero
touch "$W/t.mark"; sleep 1
run wl-install; rc_is 0; expect_out "WL_INSTALL_OK version=$VER" "WL install from zero"
expect_out "New install (no earlier WL install on this unit)" "  ... a new install"
is_installed && ok "  ... btstack = the wrapper, the factory copy, every file of the card, wlcpd.conf + uaputl line, programs executable, no staging, ENABLED" || bad "install from zero: $(ls -a "$U/wlcp" "$BTD")"
for f in BT_CLIENT_ON BT_RELEASE_ON; do grep -q "switch file $f created: ON (default of a new install)" "$W/out" && [ -e "$P/$f" ] || bad "default $f"; done
grep -q "switch file DNSMASQ_AUTH_OFF created: dnsmasq-auth OFF (default of a new install)" "$W/out" && ! grep -q "DNSMASQ_AUTH_OFF created: ON" "$W/out" && [ -e "$P/DNSMASQ_AUTH_OFF" ] \
    && grep -q '^DA_OFF=\$P/DNSMASQ_AUTH_OFF$' "$R/unit/wlcp-guard.sh" && ok "  ... a new install creates DNSMASQ_AUTH_OFF (the guard's kill-switch file): dnsmasq-auth OFF, said so, not as ON" || bad "default DNSMASQ_AUTH_OFF"
[ -z "$(ls "$P" | grep -x 'VIDEO_ON\|AUDIO_ON\|MIC_ON\|DISPLAY_ON\|METADATA_TRIAL\|MEDIA_DEFAULTS_2')" ] && ! grep -q "removed switch" "$W/out" \
    && ok "  ... defaults of a new install: BT_CLIENT_ON, BT_RELEASE_ON on (one line each); no media switch files, nothing to delete" || bad "defaults: $(ls "$P")"
# ---- integration after a new install: every switch is shown, and picture, sound and mic reach airplayd through its installed config
# alone (2026-12-16: no media switches; issue #10: a release user has no switch buttons, so it must work as installed)
run wl-status; rc_is 0; e=0
for n in receiver auto-fw fw-watch mdnsd hmi bt-delete bt-prio client-wifi bt-client dnsmasq-auth; do grep -q "^  switch $n: " "$W/out" || { e=1; echo "     $n not shown"; }; done
for sn in bt-client; do grep -q "^  switch $sn: ON (" "$W/out" || { e=1; echo "     $sn not ON"; }; done
for sn in receiver auto-fw fw-watch mdnsd hmi bt-delete bt-prio client-wifi; do grep -q "^  switch $sn: on - " "$W/out" || { e=1; echo "     $sn not on"; }; done
grep -q "^  switch dnsmasq-auth: OFF (DNSMASQ_AUTH_OFF exists)" "$W/out" || { e=1; echo "     dnsmasq-auth not OFF"; }
[ "$(grep -c "^  switch " "$W/out")" = 10 ] && [ -e "$P/BT_RELEASE_ON" ] || { e=1; echo "     not 10 switches or no BT_RELEASE_ON"; }
grep -q "^  dnsmasq authoritative in this unit start: not set by wlcp-guard (no marker" "$W/out" || { e=1; echo "     no dnsmasq-auth line"; }
[ $e = 0 ] && ok "  ... WL status after a new install: the 10 switches shown (dnsmasq-auth OFF by default); bt-client ON; the other kill switches on; BT_RELEASE_ON there (no button); the dnsmasq-auth marker line" || bad "switches after install"
grep -qx "video_backend = nvss" "$BTD/airplayd.conf" && grep -qx "audio_sink = nvaudio" "$BTD/airplayd.conf" && grep -qx "mic_source = nvaudio" "$BTD/airplayd.conf" \
    && ! grep -q "video_dmdt" "$BTD/airplayd.conf" && [ -z "$(ls "$BTD" | grep '^airplayd-.*\.conf$')" ] \
    && ok "  ... the installed airplayd config has picture, sound and mic on (no display context); no overlay files" || bad "installed airplayd config: $(grep 'video_backend\|audio_sink\|mic_source\|dmdt' "$BTD/airplayd.conf"; ls "$BTD")"
! grep -q -- "-o \$BT/airplayd-\|METADATA_TRIAL\|-m\"" "$BTD/wlcp-guard.sh" && ok "  ... the installed guard gives airplayd no overlays and wlcpd no -m" || bad "guard still reads removed switches"
run switch video; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN" "  ... switch video: no longer a switch"
[ "$(head -1 "$BTD/INSTALLED")" = "version $VER" ] && [ "$(grep -c '^file ' "$BTD/INSTALLED")" = $(( $(MMAN | sed '1d;$d' | wc -l) + 1 )) ] \
    && grep -q "^file $S1 $SZ /mnt/app/wlcp/bt/real/btstack\$" "$BTD/INSTALLED" && ok "  ... the install record: version, one line per installed file (sha1 as the unit computes it)" || bad "INSTALLED: $(cat "$BTD/INSTALLED")"
find "$W/unit" -type f -newer "$W/t.mark" | grep -v '/ramdisk/' | sed "s#$W/unit##" | grep -v '^/mnt/app/wlcp/\|^/mnt/persist/wlcp/\|^/mnt/app/eso/bin/apps/btstack$' | grep -q . \
    && bad "WL install wrote outside /mnt/app/wlcp, /mnt/persist/wlcp and btstack" || ok "  ... it touched only /mnt/app/wlcp, /mnt/persist/wlcp and btstack"
[ "$(ls -A "$W/unit/mnt/persist")" = "etc
wlcp" ] && ok "  ... /mnt/persist: only the factory etc and our wlcp" || bad "persist top level: $(ls "$W/unit/mnt/persist")"
run verify; rc_is 0; expect_out "WLCP_VERIFY_OK wl=on" "verify: on"; expect_out "install record: version $VER, $(grep -c '^file ' "$BTD/INSTALLED") files, 0 differ" "  ... the install record checked"
run wl-status; rc_is 0; expect_out "WL: installed, this card's version $VER" "WL status: installed"; ! grep -q "switch bt-release" "$W/out" && ok "  ... bt-release not shown (no switch, always on)" || bad "bt-release shown"
expect_out "switch mdnsd: on - mdnsd for the hotspot" "  ... and the mdnsd switch"
expect_out "switch bt-delete: on - Bluetooth delete watch of wl" "  ... and the bt-delete switch (the delete watch, bt-trusted and its reads)"
echo set > "$P/BT_DELETE_WATCH_OFF"; run wl-status; rc_is 0
expect_out "switch bt-delete: OFF (BT_DELETE_WATCH_OFF exists) - Bluetooth delete watch of wl and wlcpd" "  ... bt-delete OFF shown in WL status"
expect_out "When OFF it is an emergency stop: .*wlcpd takes no new deletion and does not remove the phones and the forget all it took before .*airplayd keeps a forget.pending with all=1 .*Not stopped: the slow forget" "  ... its text: an emergency stop in wl, wlcpd and airplayd; the slow path not stopped"
rm -f "$P/BT_DELETE_WATCH_OFF"
# ---- over the current install: switches as they are, except BT_CLIENT_ON and BT_RELEASE_ON (on when absent); the files of removed
# switches deleted (one line each); pairing and logs stay
rm -f "$P/BT_RELEASE_ON" "$P/DNSMASQ_AUTH_OFF"; for f in VIDEO_ON AUDIO_ON MIC_ON DISPLAY_ON METADATA_TRIAL MEDIA_DEFAULTS_2; do echo set > "$P/$f"; done; echo set > "$P/MDNSD_DISABLED"; mkdir -p "$P/pairing" "$U/wlcp/logs"; echo keep > "$P/pairing/pi"; echo log > "$U/wlcp/logs/bt-1.txt"
echo "changed" >> "$BTD/airplayd"
run verify; expect_out "WLCP_VERIFY_OK wl=other" "a changed installed file: verify says other"; expect_out "differs from the install record: /mnt/app/wlcp/bt/airplayd" "  ... and names the file"
run wl-install; rc_is 0; expect_out "Earlier WL install found ($VER)" "WL install over the current install: updated in place"
is_installed && ok "  ... every file right again" || bad "over the current install"
[ -e "$P/MDNSD_DISABLED" ] && [ -e "$P/BT_RELEASE_ON" ] && [ -e "$P/BT_CLIENT_ON" ] && grep -q "switch file BT_RELEASE_ON created: ON (default of every install over an earlier one)" "$W/out" \
    && [ -e "$P/DNSMASQ_AUTH_OFF" ] && grep -q "switch file DNSMASQ_AUTH_OFF created: dnsmasq-auth OFF (default of every install over an earlier one)" "$W/out" \
    && ! grep -q "switch file BT_CLIENT_ON created" "$W/out" && ok "  ... switches kept (mdnsd off); BT_RELEASE_ON on again (one line), BT_CLIENT_ON was there" || bad "update defaults: $(ls "$P")"
e=0; for f in VIDEO_ON AUDIO_ON MIC_ON DISPLAY_ON METADATA_TRIAL MEDIA_DEFAULTS_2; do
    [ ! -e "$P/$f" ] && [ "$(grep -c "file $f of a removed switch deleted" "$W/out")" = 1 ] || { e=1; echo "     $f"; }
done
[ $e = 0 ] && ok "  ... the files of the removed switches (video, audio, mic, display, metadata, the media marker) deleted, one line each" || bad "removed switches: $(ls "$P")"
run wl-install; rc_is 0; ! grep -q "removed switch" "$W/out" && ok "  ... the next install: nothing left to delete, no line" || bad "removed switches again"
[ -e "$P/DNSMASQ_AUTH_OFF" ] && ! grep -q "DNSMASQ_AUTH_OFF created" "$W/out" && ok "  ... DNSMASQ_AUTH_OFF present: stays, no line" || bad "DNSMASQ_AUTH_OFF present"
rm -f "$P/DNSMASQ_AUTH_OFF"; run switch dnsmasq-auth on; run wl-install; rc_is 0; [ -e "$P/DNSMASQ_AUTH_OFF" ] && grep -q "DNSMASQ_AUTH_OFF created: dnsmasq-auth OFF" "$W/out" \
    && ok "  ... switched on by hand: the next install sets it OFF again" || bad "DNSMASQ_AUTH_OFF after on"
[ "$(cat "$P/pairing/pi")" = keep ] && [ "$(cat "$U/wlcp/logs/bt-1.txt")" = log ] && ok "  ... pairing and saved logs kept" || bad "pairing or logs lost"
# ---- over a staged install from before visit 4
wl_unit; old_install
run wl-status; rc_is 0; expect_out "WL: an earlier, other or half-finished WL install" "WL status on a staged install from before visit 4"
expect_out "markers of a staged install before visit 4 (WL install deletes them): .*stage-ok.bridge" "  ... names its markers"; expect_out "install record: none" "  ... no install record"
run wl-install; rc_is 0; expect_out "Earlier WL install found (no install record" "WL install over a staged install from before visit 4: no refusal, no remove first"
expect_out "10 marker file(s) of the staged installs before visit 4 deleted" "  ... its markers deleted (one line)"
is_installed && no_old && ok "  ... installed; stage-ok, bt-ok, bt-trial, BT_ACCEPT_NO_DAEMON, BT_BOOT and the old libraries gone" || bad "over the old install: $(ls "$P" "$BTD")"
[ -e "$P/RECEIVER_DISABLED" ] && [ ! -e "$P/METADATA_TRIAL" ] && [ -e "$P/BT_CLIENT_ON" ] && [ -e "$P/BT_RELEASE_ON" ] && [ "$(cat "$P/pairing/pi")" = keep-pi ] && [ "$(cat "$P/pairing/ltsk")" = keep-ltsk ] && [ "$(cat "$U/wlcp/logs/bt-1.txt")" = "saved log" ] \
    && ok "  ... switches, pairing and the saved log kept; an update: BT_CLIENT_ON and BT_RELEASE_ON on; METADATA_TRIAL of the removed switch deleted" || bad "old install state: $(ls "$P")"
# an earlier install whose live btstack is already the factory file (bt/ still there): also an update
wl_unit; old_install; cp "$FAKEBT" "$BTS"; run wl-install; rc_is 0; expect_out "Earlier WL install found" "factory btstack live but bt/ there: an update"; is_installed && no_old && ok "  ... installed" || bad "factory + old bt/"
# the rescue card's BT_DISABLED: deleted by the install (one line), the AID switch never touched
wl_unit; mkdir -p "$P" "$W/unit/mnt/persist/pmcp"; touch "$P/BT_DISABLED" "$W/unit/mnt/persist/pmcp/DISABLED"
run wl-install; rc_is 0; expect_out "BT_DISABLED (the rescue card's switch) deleted: this install switches WL on again" "BT_DISABLED: deleted by the install, said so"
[ ! -e "$P/BT_DISABLED" ] && [ -e "$W/unit/mnt/persist/pmcp/DISABLED" ] && ok "  ... and the AID project's DISABLED stays" || bad "BT_DISABLED / AID switch"
run wl-status; expect_out "the AID project's DISABLED switch exists: the wrapper does nothing" "WL status names the AID switch"; rm -rf "$W/unit/mnt/persist/pmcp"
# the switch file of airplayd's removed wired probe: deleted by the install, without a line
wl_unit; mkdir -p "$P"; touch "$P/WIRED_PROBE_OFF"
run wl-install; rc_is 0
[ ! -e "$P/WIRED_PROBE_OFF" ] && ! grep -q WIRED_PROBE "$W/out" && ok "leftover WIRED_PROBE_OFF: deleted by the install, not logged" || bad "WIRED_PROBE_OFF left or logged"
# ---- refusals before anything is written
wl_unit; flip "$BTS"; s1=$(snap_unit)
run wl-install; rc_is 1; expect_out "WLCP_FAIL=NO_VERIFIED_FACTORY_BTSTACK" "btstack is not the factory file, no copy: refused"
[ "$s1" = "$(snap_unit)" ] && [ ! -e "$U/wlcp" ] && ok "  ... nothing written, no folder made" || bad "refusal wrote"
wl_unit; run wl-install; rc_is 0; flip "$BTD/real/btstack" 7; s1=$(snap_unit)
run wl-install; rc_is 1; expect_out "WLCP_FAIL=NO_VERIFIED_FACTORY_BTSTACK" "installed, but the factory copy does not verify: refused"
[ "$s1" = "$(snap_unit)" ] && [ -e "$P/ENABLED" ] && ok "  ... nothing changed, the running install stays on" || bad "refusal changed the install"
run verify; expect_out "WLCP_VERIFY_OK wl=unknown" "verify: unknown"
wl_unit; run wl-install; rc_is 0; cp "$W/sd/wlcp/payload/bt/airplayd" "$W/ap.keep"; echo x >> "$W/sd/wlcp/payload/bt/airplayd"; s1=$(snap_unit)
run wl-install; rc_is 1; expect_out "HASH_MISMATCH_AIRPLAYD" "a corrupt file on the card: refused"; [ "$s1" = "$(snap_unit)" ] && ok "  ... nothing changed" || bad "corrupt card changed the unit"
cp "$W/ap.keep" "$W/sd/wlcp/payload/bt/airplayd"
dfset persist 300; run wl-install; rc_is 1; expect_out "WLCP_FAIL=LOW_SPACE_PERSIST_300_KB_FREE_NEED_512" "persist below 512 KB free: refused"
dfset persist 100000; dfset app 1000; run wl-install; rc_is 1; expect_out "WLCP_FAIL=LOW_SPACE_APP_1000_KB_FREE_NEED_4096" "/mnt/app below 4096 KB free: refused"
dfset app garbage; run wl-install; rc_is 1; expect_out "WLCP_FAIL=FREE_SPACE_UNKNOWN_APP" "df unreadable: refused (fail closed)"
dfset app 100000; [ "$s1" = "$(snap_unit)" ] && ok "  ... refusals for space wrote nothing" || bad "a space refusal wrote"
# a failure while staging: the staging goes, the running install is untouched (ENABLED stays)
inject 'cp() { case "$*" in *payload/bt/airplayd\ *) return 1 ;; esac; command cp "$@"; }' wlcp-cpfail.sh; runx wlcp-cpfail.sh wl-install
rc_is 1; expect_out "WLCP_FAIL=COPY_AIRPLAYD" "a copy fails while staging: failed"
[ "$s1" = "$(snap_unit)" ] && [ ! -e "$U/wlcp/.bt-new" ] && [ ! -e "$BTS.wlcp-new" ] && [ -e "$P/ENABLED" ] && ok "  ... staging removed, the running install and ENABLED untouched" || bad "staging failure: $(ls -a "$U/wlcp")"
# ---- a power cut after each step of the switch-over (the script ends right after that mv): WL is off, WL install finishes
for cut in '*btstack.wlcp-restore*' '*.bt-old' '*.bt-new\ *' '*btstack.wlcp-new\ *'; do
    wl_unit; old_install; cutrun "$cut" wl-install; rc_is 99
    st=ok; [ -e "$P/ENABLED" ] && st="ENABLED still there"
    cmp -s "$BTS" "$FAKEBT" || grep -q 'exec "\$REAL" "\$@"\|exec /mnt/app/wlcp/bt/real/btstack' "$BTS" || st="btstack is neither factory nor a wrapper"
    { [ -x "$BTD/real/btstack" ] || cmp -s "$BTS" "$FAKEBT"; } || st="no factory btstack reachable"
    [ "$st" = ok ] && ok "cut after mv $cut: no ENABLED (every start is the factory one), a factory btstack reachable" || bad "cut $cut: $st"
    run wl-install; rc_is 0; is_installed && no_old && [ -e "$P/RECEIVER_DISABLED" ] && [ "$(cat "$P/pairing/pi")" = keep-pi ] && ok "  ... WL install again: installed, old markers gone, switches and pairing kept" || bad "after cut $cut: $(ls -a "$U/wlcp" "$BTD")"
done
wl_unit; run wl-install; cutrun '*btstack.wlcp-new\ *' wl-install; rc_is 99; run wl-uninstall; rc_is 0; cmp -s "$BTS" "$FAKEBT" && [ ! -e "$BTD" ] && ok "a cut install: the uninstall finishes it too" || bad "uninstall after a cut"
# ---- uninstall
wl_unit; old_install; run wl-install; rc_is 0; echo set > "$P/MDNSD_DISABLED"
run wl-uninstall; rc_is 0; expect_out "WLCP_UNINSTALL_OK (factory btstack verified" "uninstall"
cmp -s "$BTS" "$FAKEBT" && [ -x "$BTS" ] && [ ! -e "$BTD" ] && [ ! -e "$P/ENABLED" ] && [ -e "$P/MDNSD_DISABLED" ] && [ -e "$P/RECEIVER_DISABLED" ] && [ "$(cat "$P/pairing/pi")" = keep-pi ] && [ "$(cat "$U/wlcp/logs/bt-1.txt")" = "saved log" ] \
    && ok "  ... factory btstack back, bt/ gone, ENABLED gone; switches, pairing and the saved log stay" || bad "uninstall: $(ls -a "$U/wlcp" "$P")"
run verify; expect_out "WLCP_VERIFY_OK wl=off" "  ... verify: off"
run wl-uninstall; rc_is 0; expect_out "WLCP_UNINSTALL_OK (nothing of WL was installed" "uninstall again: nothing to do, OK"
rm -f "$P/BT_CLIENT_ON"; run wl-install; rc_is 0; expect_out "New install" "install after an uninstall: a new install"; [ -e "$P/BT_CLIENT_ON" ] && ok "  ... BT_CLIENT_ON on again (documented)" || bad "bt-client after reinstall"
wl_unit; old_install; run wl-uninstall; rc_is 0; cmp -s "$BTS" "$FAKEBT" && [ ! -e "$BTD" ] && no_old && ok "uninstall of a staged install from before visit 4: factory btstack back, its markers gone" || bad "uninstall old: $(ls "$P")"
wl_unit; run wl-install; flip "$BTD/real/btstack" 9; cp "$BTS" "$W/wr.keep"
run wl-uninstall; rc_is 1; expect_out "NO_VERIFIED_FACTORY_BTSTACK" "uninstall with a corrupt factory copy: refused"
[ ! -e "$P/ENABLED" ] && cmp -s "$BTS" "$W/wr.keep" && ok "  ... but ENABLED is deleted first (the wrapper does nothing), nothing overwritten" || bad "uninstall refusal"
# ---- the per-car identity: never on the card; WL install keeps it or migrates it from the configs of an earlier install, byte for byte;
# the uninstall never touches it
wl_unit; run wl-install; rc_is 0; expect_out "identity: none yet: wlcp-guard makes it from the unit's Bluetooth address" "fresh install: no identity (wlcp-guard makes it on the unit), said so"
[ ! -e "$P/identity" ] && [ ! -e "$P/identity.new" ] && ok "  ... no identity/ written by the install" || bad "fresh install wrote an identity: $(ls "$P")"
e=0; for f in wlcpd airplayd wlcp-bonjour; do grep -Eq "^[[:space:]]*($IDKEYS_W|$IDKEYS_A)[[:space:]]*=" "$BTD/$f.conf" && e=1; done
[ $e = 0 ] && ok "  ... the installed configs (templates) hold no identity key" || bad "identity key in an installed config"
run wl-status; expect_out "identity: not made yet (waiting for the Bluetooth address" "  ... WL status: waiting for the Bluetooth address"
echo "$TADDR" > "$P/bt-local-addr"; run wl-status; expect_out "identity: not made yet (the Bluetooth address is known" "  ... WL status: the address is known"; rm -f "$P/bt-local-addr"
# over an install whose configs still carry the identity (cards before the templates)
wl_unit; run wl-install; rc_is 0; cp "$W/../wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$W/../airplayd-old.conf" "$BTD/airplayd.conf"; cp "$W/../bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
run wl-install; rc_is 0; expect_out "identity: kept from the earlier install's configs" "update over full configs: the identity migrated"
cmp -s <(id_lines "$W/../wlcpd-old.conf" "$IDKEYS_W") "$P/identity/wlcpd.conf" && cmp -s <(id_lines "$W/../airplayd-old.conf" "$IDKEYS_A") "$P/identity/airplayd.conf" \
    && cmp -s <(id_lines "$W/../bonjour-old.conf" "$IDKEYS_B") "$P/identity/wlcp-bonjour.conf" && [ "$(wc -l < "$P/identity/wlcpd.conf" | tr -d ' ')" = 8 ] \
    && ok "  ... only the identity lines, byte for byte (spacing, quotes), all eight of wlcpd" || bad "migrated identity: $(cat "$P/identity"/*.conf | wc -l)"
[ "$(perms "$P/identity/wlcpd.conf")$(perms "$P/identity/airplayd.conf")$(perms "$P/identity/wlcp-bonjour.conf")" = "600600600" ] && [ ! -e "$P/identity.new" ] \
    && ok "  ... mode 0600, no identity.new left" || bad "identity modes: $(ls -l "$P/identity")"
is_installed && ok "  ... and the templates installed (every file of the card)" || bad "templates not installed after the migration"
[ -z "$(id_leak "$W/out" "$W/gem.log")" ] && ok "  ... no identity value on the screen or in the GEM log" || bad "migration printed a value"
# an existing identity is kept as it is, even when old full configs are installed again
id_put; cp "$W/../wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$W/../airplayd-old.conf" "$BTD/airplayd.conf"; cp "$W/../bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
run wl-install; rc_is 0; expect_out "identity: kept as it is" "reinstall with an identity: kept"
diff -r "$W/../idref" "$P/identity" >/dev/null && ok "  ... identity/ unchanged" || bad "identity changed on reinstall"
run wl-install; rc_is 0; diff -r "$W/../idref" "$P/identity" >/dev/null && ok "  ... and again over this card's own install" || bad "identity changed"
# the uninstall keeps it
run wl-uninstall; rc_is 0; diff -r "$W/../idref" "$P/identity" >/dev/null && [ ! -e "$BTD" ] && ok "uninstall keeps identity/ (and the rest of /mnt/persist/wlcp)" || bad "uninstall touched the identity"
run wl-install; rc_is 0; diff -r "$W/../idref" "$P/identity" >/dev/null && expect_out "identity: kept as it is" "install after an uninstall: the same identity"
# configs of an earlier install without a complete identity: nothing migrated (the guard makes a new one)
wl_unit; run wl-install; rc_is 0; grep -v '^device_id' "$W/../airplayd-old.conf" > "$BTD/airplayd.conf"; cp "$W/../wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$W/../bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
run wl-install; rc_is 0; expect_out "identity: none yet: the installed configs hold no complete identity (bad .*airplayd.conf:device_id" "old configs without a complete identity: not migrated, the missing key named"
[ ! -e "$P/identity" ] && [ ! -e "$P/identity.new" ] && [ -z "$(id_leak "$W/out")" ] && ok "  ... no identity/ written, no value shown" || bad "incomplete identity migrated"
# the copy cannot be written: refused before anything is replaced (the old configs are the only copy)
wl_unit; run wl-install; rc_is 0; cp "$W/../wlcpd-old.conf" "$BTD/wlcpd.conf"; cp "$W/../airplayd-old.conf" "$BTD/airplayd.conf"; cp "$W/../bonjour-old.conf" "$BTD/wlcp-bonjour.conf"
s1=$(snap_unit); chmod 555 "$P"; run wl-install; chmod 755 "$P"; rc_is 1; expect_out "WLCP_FAIL=IDENTITY_NOT_WRITTEN" "identity cannot be written: refused"
[ "$s1" = "$(snap_unit)" ] && [ -e "$P/ENABLED" ] && [ ! -e "$U/wlcp/.bt-new" ] && ok "  ... nothing changed (old configs, ENABLED, no staging)" || bad "identity failure changed the unit"
# the sub-installer contract of the joint installer: the tree under pmcp/payload/wlcp/, one result line per action, exit 0
rm -rf "$W/jc"; mkdir -p "$W/jc/pmcp/payload"; cp -R "$W/sd/wlcp" "$W/jc/pmcp/payload/wlcp"
jrun() { WLCP_TEST_ROOT="$W/unit" $SH "$W/jc/pmcp/payload/wlcp/wlcp.sh" "$@" > "$W/out" 2>&1 < /dev/null; echo $? > "$W/rc"; }
nres() { grep -Ec '^WLCP_FAIL=|_OK$|_OK ' "$W/out"; }
wl_unit; e=0
for a in wl-uninstall wl-status logs-clear wl-install wl-status logs-clear wl-install wl-uninstall wl-uninstall; do
    jrun $a; [ "$(cat "$W/rc")" = 0 ] && [ "$(nres)" = 1 ] || { e=1; echo "     $a: rc $(cat "$W/rc"), $(nres) result lines: $(grep -E '^WLCP_FAIL=|_OK$|_OK ' "$W/out" | tr '\n' '|')"; }
done
[ $e = 0 ] && cmp -s "$BTS" "$FAKEBT" && ok "joint installer: wlcp.sh from pmcp/payload/wlcp/ (no card root), every action exit 0 with exactly one result line (uninstall on a unit without WL, install, update, status, logs-clear)" || bad "sub-installer contract"
jrun wl-install; grep -q '^WL_INSTALL_OK ' "$W/out" && is_installed && ok "  ... WL_INSTALL_OK, everything installed from that path" || bad "install from pmcp/payload/wlcp"
jrun bogus; [ "$(cat "$W/rc")" = 1 ] && [ "$(nres)" = 1 ] && grep -q '^WLCP_FAIL=UNKNOWN_ACTION_bogus$' "$W/out" && ok "  ... a failure: exit 1, one WLCP_FAIL= line" || bad "failure contract: $(cat "$W/out")"
fresh_unit

# ---- logs: saved (every log in /mnt/ota/wlcp/logs, and what an older card left in /ramdisk/wlcp), at most 5 files; logs-clear
# takes every log and nothing else
wl_unit; run wl-install; rc_is 0; mkdir -p "$RD" "$LG"
run wl-logs-save; rc_is 1; expect_out "WLCP_FAIL=LOG_EMPTY_NO_WL_LOG_IN_THIS_START" "save logs without any log: refused"
LOGS_ALL="bt-wrapper.log bt-wrapper.log.1 bthook.log wlcpd.log wlcpd.log.1 wlcp-guard.log wlcp-guard.log.1 airplayd.log airplayd.log.old airplayd-stats.log wlcp-bonjour.log wlcp-bonjour.log.old fw-watch.log fw-watch.log.1 hmi.log cluster.log audio_relay.log"
LOGS_OLD="bt-wrapper.log wlcpd.log fw-watch.log.1 airplayd.log.old wt-run.log probe-run.log"   # in /ramdisk/wlcp by an older card
for f in $LOGS_ALL; do echo "line of $f" > "$LG/$f"; done
for f in $LOGS_OLD; do echo "old line of $f" > "$RD/$f"; done
STATE_RD="bt-count bt-last bt-pending bt-off wlcpd.pid wlcpd.started airplayd.pid airplayd.started wlcp-guard.pid wlcp-guard.state fw-watch.count fw-watch.pid hmi-hint receiver-ready log-space-ok"
for f in $STATE_RD; do echo 1 > "$RD/$f"; done
for f in gem.log gem.log.1 wifi-test.log wifi-test.log.1 wifi-test.count probe.log probe.log.1; do echo x > "$P/$f"; done
mkdir -p "$P/pairing"; echo keep > "$P/pairing/pi"; echo set > "$P/MDNSD_DISABLED"; echo x > "$P/x.tmp"
run wl-logs-save; rc_is 0; expect_out "WLCP_LOGS_SAVED /mnt/app/wlcp/logs/bt-1.txt" "save logs"
e=0; for f in $LOGS_ALL; do grep -q "^=== $f\$" "$U/wlcp/logs/bt-1.txt" && grep -q "^line of $f\$" "$U/wlcp/logs/bt-1.txt" || { e=1; echo "     not saved: $f"; }; done
for f in $LOGS_OLD; do grep -q "^old line of $f\$" "$U/wlcp/logs/bt-1.txt" || { e=1; echo "     not saved (ramdisk): $f"; }; done
grep -q "^=== INSTALLED" "$U/wlcp/logs/bt-1.txt" && [ $e = 0 ] && ok "  ... every log of /mnt/ota/wlcp/logs, the leftovers of /ramdisk/wlcp and the install record in one file" || bad "saved log"
head -1 "$U/wlcp/logs/bt-1.txt" | grep -q "^wlcp $VER (build [^)]*) wl-logs-save" && grep -q "^--- logs: .*bt-wrapper.log" "$U/wlcp/logs/bt-1.txt" \
    && ok "  ... its header names version and build; a listing line of /mnt/ota/wlcp/logs" || bad "saved log header: $(head -5 "$U/wlcp/logs/bt-1.txt")"
for i in 2 3 4 5 6; do run wl-logs-save; done; [ "$(ls "$U/wlcp/logs")" = "bt-2.txt
bt-3.txt
bt-4.txt
bt-5.txt
bt-6.txt" ] && ok "  ... at most 5 files: the oldest goes" || bad "rotation: $(ls "$U/wlcp/logs")"
mkdir -p "$U/wlcp/.bt-new/real"; echo x > "$U/wlcp/.bt-new/airplayd"; echo x > "$U/wlcp/.bt-new/real/btstack"
run logs-clear; rc_is 0; expect_out "WLCP_LOGS_CLEAR_OK" "logs-clear"
expect_out "WL logs (/mnt/ota/wlcp/logs and /ramdisk/wlcp: \*.log, \*.log.1, \*.log.old): $(( $(echo $LOGS_ALL $LOGS_OLD | wc -w) ))" "  ... counts the logs of both folders"
e=0; for f in $LOGS_ALL; do [ -e "$LG/$f" ] && { e=1; echo "     left: logs/$f"; }; done
for f in $LOGS_OLD; do [ -e "$RD/$f" ] && { e=1; echo "     left: ramdisk/$f"; }; done
for f in $STATE_RD; do [ -e "$RD/$f" ] || { e=1; echo "     state gone: $f"; }; done
[ $e = 0 ] && [ -d "$LG" ] && [ -z "$(ls -A "$LG")" ] && ok "  ... every log gone from /mnt/ota/wlcp/logs (wrapper, library, wlcpd, guard, receiver, Bonjour, firewall, HMI, cluster) and from /ramdisk/wlcp (older cards); every state file and log-space-ok stay" || bad "logs-clear of the logs: $(ls -A "$LG")"
[ ! -e "$U/wlcp/logs" ] && [ ! -e "$U/wlcp/.bt-new" ] && [ -z "$(ls "$P" | grep 'log\|count\|tmp')" ] && [ "$(cat "$P/pairing/pi")" = keep ] && [ -e "$P/MDNSD_DISABLED" ] && [ -e "$P/ENABLED" ] && is_installed \
    && ok "  ... saved logs, persist logs, temp files and an interrupted staging gone; pairing, switches, ENABLED and the install stay" || bad "logs-clear: $(ls "$P")"
mkdir -p "$U/wlcp/.bt-new"; echo x > "$U/wlcp/.bt-new/wlcpd"; echo $$ > "$RD/bt-op.pid"; run logs-clear
[ -e "$U/wlcp/.bt-new/wlcpd" ] && expect_out "the staging of a running WL install was left alone" "logs-clear leaves the staging of a running install alone" || bad "running staging removed"
rm -rf "$U/wlcp/.bt-new" "$RD/bt-op.pid"
# ---- the switch buttons (every one; bt-release has none since 2026-12-17: always on)
wl_unit; run switch bt-release; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN" "switch bt-release: no longer a switch"
run switch mdnsd; rc_is 0; expect_out "RESULT=SWITCH_mdnsd_OFF" "switch mdnsd (a kill switch): OFF"; [ -e "$P/MDNSD_DISABLED" ] && ok "  ... MDNSD_DISABLED written (read by wlcp-guard)" || bad "mdnsd file"
expect_out "switch mdnsd: OFF (MDNSD_DISABLED exists)" "  ... shown"; run switch mdnsd; [ ! -e "$P/MDNSD_DISABLED" ] && ok "  ... and back on" || bad "mdnsd back"
e=0
for n in receiver:RECEIVER_DISABLED:OFF auto-fw:AUTO_FW_DISABLED:OFF fw-watch:FW_WATCH_DISABLED:OFF hmi:HMI_DISABLED:OFF bt-delete:BT_DELETE_WATCH_OFF:OFF bt-prio:BT_PRIO_OFF:OFF client-wifi:CLIENT_PAUSE_DISABLED:OFF bt-client:BT_CLIENT_ON:ON dnsmasq-auth:DNSMASQ_AUTH_OFF:OFF; do
    IFS=: read sn sf sv <<EOF
$n
EOF
    run switch $sn; grep -q "RESULT=SWITCH_${sn}_$sv" "$W/out" && [ -e "$P/$sf" ] || { e=1; echo "     $sn"; }
    run switch $sn; [ ! -e "$P/$sf" ] || { e=1; echo "     $sn back"; }
done
[ $e = 0 ] && ok "every other switch toggles its file both ways (receiver, auto-fw, fw-watch, hmi, bt-delete, bt-prio, client-wifi, bt-client, dnsmasq-auth)" || bad "switches"
run switch dnsmasq-auth; expect_out "RESULT=SWITCH_dnsmasq-auth_OFF (the factory hotspot dnsmasq answers at once (dhcp-authoritative)" "switch dnsmasq-auth (kill switch DNSMASQ_AUTH_OFF, default on): OFF, said when it acts (next restart)"
mkdir -p "$RD"; printf 'v=1\nstate=ok\npid=4242\nredo=1\n' > "$RD/dnsmasq-auth"; : > "$RD/dnsmasq-auth.restarting"
run wl-status; expect_out "switch dnsmasq-auth: OFF (DNSMASQ_AUTH_OFF exists)" "  ... WL status shows it OFF"
expect_out "dnsmasq authoritative in this unit start (/ramdisk/wlcp/dnsmasq-auth): state=ok pid=4242 redo=1" "  ... and the guard's marker of this unit start"
expect_out "dnsmasq: wlcp-guard is restarting it now (dnsmasq-auth.restarting)" "  ... and a restart in progress"
rm -f "$RD/dnsmasq-auth" "$RD/dnsmasq-auth.restarting"; run switch dnsmasq-auth; expect_out "RESULT=SWITCH_dnsmasq-auth_ON" "  ... and back ON"; [ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... DNSMASQ_AUTH_OFF deleted" || bad "dnsmasq-auth back"
run switch bogus; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN (one of: receiver auto-fw fw-watch mdnsd hmi bt-delete bt-prio client-wifi bt-client dnsmasq-auth)" "unknown switch name: refused, the names listed"
# "switch NAME on|off": sets the state without toggling (idempotent; the RC rescue button: switch dnsmasq-auth off)
rm -f "$P/DNSMASQ_AUTH_OFF" "$W/gem.log"; run switch dnsmasq-auth off; rc_is 0; expect_out "RESULT=SWITCH_dnsmasq-auth_OFF (" "switch dnsmasq-auth off: OFF"
[ -e "$P/DNSMASQ_AUTH_OFF" ] && grep -q "^=== .* switch dnsmasq-auth off " "$W/gem.log" && ok "  ... DNSMASQ_AUTH_OFF written, the GEM log names the argument" || bad "switch off: $(ls "$P"; cat "$W/gem.log")"
run switch dnsmasq-auth off; rc_is 0; expect_out "RESULT=SWITCH_dnsmasq-auth_OFF (" "  ... again: still OFF (no toggle)"
expect_out "DNSMASQ_AUTH_OFF already exists: nothing changed" "  ... said so"; [ -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... the file stays" || bad "switch off twice toggled"
run switch dnsmasq-auth on; rc_is 0; expect_out "RESULT=SWITCH_dnsmasq-auth_ON (" "switch dnsmasq-auth on: ON"; [ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... DNSMASQ_AUTH_OFF deleted" || bad "switch on"
run switch dnsmasq-auth on; rc_is 0; expect_out "DNSMASQ_AUTH_OFF is already absent: nothing changed" "  ... again: still ON, said so"; [ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... no file" || bad "switch on twice toggled"
run switch bt-client off; rc_is 0; expect_out "RESULT=SWITCH_bt-client_OFF" "an inverted switch (bt-client: the file means ON): off deletes BT_CLIENT_ON"; [ ! -e "$P/BT_CLIENT_ON" ] && ok "  ... gone" || bad "bt-client off"
run switch bt-client on; rc_is 0; expect_out "RESULT=SWITCH_bt-client_ON" "  ... on writes it"; [ -e "$P/BT_CLIENT_ON" ] && ok "  ... there" || bad "bt-client on"
run switch dnsmasq-auth Off; rc_is 1; expect_out "WLCP_FAIL=SWITCH_ARGUMENT_UNKNOWN_Off (on, off or none: none toggles)" "switch with an unknown argument: refused (fail closed)"
[ ! -e "$P/DNSMASQ_AUTH_OFF" ] && ok "  ... nothing written" || bad "unknown argument wrote"
run switch bogus off; rc_is 1; expect_out "SWITCH_NAME_UNKNOWN" "  ... an unknown name with off: refused"
dfset persist 100; run switch receiver; rc_is 1; expect_out "LOW_SPACE_PERSIST" "switch on a full persist: refused"; dfset persist 100000
# ---- the ducking mode (user decision 2026-12-21): duck soft|factory|off edits only the line duck_mode of airplayd's tuning overlay
TF="$P/airplayd-tune.conf"
# airplayd's own parser of the overlay (bplist_tool tune: ap_conf_load_tune as at airplayd's start), over the card's airplayd.conf
make -C "$R/airplayd" -s "$R/airplayd/build/bplist_tool" >/dev/null 2>&1
if "$BPT" tune /dev/null /dev/null 2>&1 | grep -q "usage"; then BPT_TUNE=no; bad "bplist_tool without the tune mode (build it: make -C airplayd \$PWD/airplayd/build/bplist_tool SODIUM=.. CODECS=..): the overlay is not checked by airplayd's parser"
else BPT_TUNE=yes; fi
{ cat "$W/sd/wlcp/payload/bt/airplayd.conf"; echo "name = Tune Test"; echo "model = MHI2-WCP"; echo "manufacturer = mhi2-wireless-carplay"
  echo "device_id = 02:11:22:33:44:55"; echo "bt_id = 00:11:22:33:44:55"; } > "$W/tune-base.conf"
tune_is() {   # MODE WORD: airplayd's parser takes the overlay ($TF) with ducking MODE (WORD: applied, absent)
    [ $BPT_TUNE = yes ] || return 0
    _o=$("$BPT" tune "$W/tune-base.conf" "$TF" 2>&1); [ "$_o" = "$2 ducking=$1" ] || { echo "     parser: $_o"; return 1; }
}
no_new() { [ ! -e "$TF.new" ]; }
wl_unit; run wl-install; rc_is 0; rm -f "$TF"
run duck factory; rc_is 0; expect_out "RESULT=DUCK_factory effective=factory (v2.2.2 behaviour: the car's factory ducking, CarPlay music pauses under prompts; applies at the next start of airplayd: after WL Reset Wireless CarPlay or the next unit restart)" "duck factory from no file: factory, said when it applies"
[ "$(cat "$TF")" = "duck_mode = factory" ] && [ "$(wc -l < "$TF" | tr -d ' ')" = 1 ] && no_new && tune_is factory applied \
    && ok "  ... the overlay holds exactly 'duck_mode = factory', no .new left; airplayd's parser applies it: factory" || bad "duck factory: $(cat "$TF" 2>&1)"
expect_out "ducking: factory (tune overlay)" "  ... the mode in force shown"
cp "$TF" "$W/tf.1"; run duck factory; rc_is 0; expect_out "already gives duck_mode factory: nothing changed" "duck factory again: idempotent"
cmp -s "$TF" "$W/tf.1" && ok "  ... the file unchanged" || bad "duck factory twice changed the file"
run duck off; rc_is 0; expect_out "RESULT=DUCK_off effective=off (no ducking" "duck off: off"
[ "$(cat "$TF")" = "duck_mode = off" ] && tune_is off applied && ok "  ... 'duck_mode = off', airplayd's parser applies it" || bad "duck off: $(cat "$TF")"
run duck soft; rc_is 0; expect_out "RESULT=DUCK_soft effective=soft (CarPlay music is lowered" "duck soft: soft (the default)"
[ ! -e "$TF" ] && no_new && expect_out "airplayd-tune.conf deleted (it held only the duck_mode line)" "  ... the overlay that held only duck_mode is deleted" || bad "duck soft left $(ls "$P" | grep tune)"
run duck soft; rc_is 0; expect_out "nothing changed" "duck soft without an overlay: nothing changed"; [ ! -e "$TF" ] && ok "  ... no file made" || bad "duck soft made a file"
expect_out "ducking: soft (default)" "  ... shown as the default"
# an overlay with other keys (a CRLF comment, quotes, two duck_mode lines, no line end at the end): only duck_mode lines change
printf '# my tuning\r\nprio_audio = 20\n  duck_mode = "off"  \naudio_latency_ms=120\nduck_mode = soft\nmain_fps = 30' > "$TF"
cp "$TF" "$W/tf.0"; run duck factory; rc_is 0; expect_out "RESULT=DUCK_factory effective=factory" "duck factory over an overlay with other keys"
printf '# my tuning\r\nprio_audio = 20\nduck_mode = factory\naudio_latency_ms=120\nmain_fps = 30\n' > "$W/tf.want"
cmp -s "$TF" "$W/tf.want" && no_new && tune_is factory applied && expect_out "duck_mode = factory written in /mnt/persist/wlcp/airplayd-tune.conf (other lines kept as they were: 4)" \
    "  ... the first duck_mode line replaced in place, the second dropped, every other line byte for byte (CRLF too), parser: factory" || bad "duck factory over keys: $(od -c "$TF" | head -5)"
run duck soft; rc_is 0; printf '# my tuning\r\nprio_audio = 20\naudio_latency_ms=120\nmain_fps = 30\n' > "$W/tf.want"
cmp -s "$TF" "$W/tf.want" && no_new && tune_is soft applied && expect_out "duck_mode line removed in /mnt/persist/wlcp/airplayd-tune.conf (other lines kept as they were: 4)" \
    "duck soft over other keys: only the duck_mode line removed, the file stays, parser: soft with the other keys applied" || bad "duck soft over keys: $(cat "$TF")"
run duck off; rc_is 0; printf '# my tuning\r\nprio_audio = 20\naudio_latency_ms=120\nmain_fps = 30\nduck_mode = off\n' > "$W/tf.want"
cmp -s "$TF" "$W/tf.want" && tune_is off applied && ok "duck off over other keys: the line appended at the end, parser: off" || bad "duck off over keys: $(cat "$TF")"
run wl-status; rc_is 0; expect_out "ducking: off (tune overlay) - no ducking" "WL status: ducking off (tune overlay)"
mkdir -p "$LG"; echo "[5] INFO ducking: off (logged only)" > "$LG/airplayd.log"; run wl-status; expect_out "airplayd at its last start: \[5\] INFO ducking: off (logged only)" "  ... and airplayd's own line of its last start"; rm -f "$LG/airplayd.log"
# refusals: nothing written
cp "$TF" "$W/tf.1"
run duck loud; rc_is 1; expect_out "WLCP_FAIL=DUCK_MODE_UNKNOWN_loud (soft, factory or off)" "duck with an unknown mode: refused (fail closed)"
run duck; rc_is 1; expect_out "WLCP_FAIL=DUCK_MODE_UNKNOWN_none" "  ... no mode: refused"
run duck off now; rc_is 1; expect_out "WLCP_FAIL=DUCK_ARGUMENT_UNKNOWN_now" "  ... an extra argument: refused"
cmp -s "$TF" "$W/tf.1" && no_new && ok "  ... the overlay unchanged" || bad "a refused duck changed the overlay"
printf 'prio_audio 20\nduck_mode = off\n' > "$TF"; cp "$TF" "$W/tf.1"; run duck factory; rc_is 1
expect_out "WLCP_FAIL=TUNE_FILE_DAMAGED_LINE_1" "an overlay airplayd ignores (a line without =): refused untouched"; cmp -s "$TF" "$W/tf.1" && no_new && ok "  ... unchanged" || bad "damaged overlay changed"
run wl-status; expect_out "ducking: soft (default: the tuning overlay is damaged, airplayd ignores all of it)" "  ... WL status: soft, the overlay damaged"
[ $BPT_TUNE = no ] || { "$BPT" tune "$W/tune-base.conf" "$TF" | grep -q "^ignored ducking=soft" && ok "  ... airplayd's parser agrees: ignored, soft" || bad "parser on a damaged overlay"; }
awk 'BEGIN { for (i = 0; i < 200; i++) print "# filler line of the tuning overlay test, long enough" }' > "$TF"; run duck off; rc_is 1
expect_out "WLCP_FAIL=TUNE_FILE_TOO_BIG_" "an overlay over 4096 bytes: refused"
rm -f "$TF"; mkdir "$TF"; run duck off; rc_is 1; expect_out "WLCP_FAIL=TUNE_FILE_NOT_A_FILE" "an overlay that is a directory: refused"; rm -rf "$TF"
printf 'duck_mode = loud\n' > "$TF"; run wl-status; expect_out "ducking: soft (default: a bad duck_mode value" "WL status: a bad duck_mode value means soft (the overlay ignored)"
run duck off; rc_is 0; [ "$(cat "$TF")" = "duck_mode = off" ] && ok "  ... duck off repairs it" || bad "duck off over a bad value"
dfset persist 100; rm -f "$TF"; run duck factory; rc_is 1; expect_out "LOW_SPACE_PERSIST" "duck on a full persist: refused"; [ ! -e "$TF" ] && ok "  ... nothing written" || bad "full persist wrote"; dfset persist 100000
echo "duck_relay = no" >> "$BTD/airplayd.conf"; run duck factory; rc_is 0
expect_out "RESULT=DUCK_factory effective=off" "duck_relay = no in airplayd.conf wins: effective off, said so"; expect_out "ducking: off (duck_relay = no in airplayd.conf wins)" "  ... named"
# ---- Wi-Fi driver trial (visit 5): the GEM buttons and unit/wlcp-wldrv.sh
wl_unit; run wl-install; rc_is 0
[ -s "$BTD/wlcp-wldrv.sh" ] && ok "wl-install puts bt/wlcp-wldrv.sh in place" || bad "wlcp-wldrv.sh not installed"
PV="$W/sd/wlcp-private/wldrv"; rm -rf "$W/sd/wlcp-private"
run wldrv-trial; rc_is 1; expect_out "NO_DRIVER_FILE_ON_THIS_CARD" "driver trial without the private file on the card: refused"; [ ! -e "$P/WLDRV_TRIAL" ] && ok "  ... no switch" || bad "switch without file"
mkdir -p "$PV"; head -c 5000 /dev/urandom > "$PV/devnp-mrvl_wlan-sdiorm.rx3.so"; (cd "$PV" && shasum devnp-mrvl_wlan-sdiorm.rx3.so > devnp-mrvl_wlan-sdiorm.rx3.so.sha1)
cp "$PV/devnp-mrvl_wlan-sdiorm.rx3.so.sha1" "$W/sha1.keep"; echo "0000000000000000000000000000000000000000  x" > "$PV/devnp-mrvl_wlan-sdiorm.rx3.so.sha1"
run wldrv-trial; rc_is 1; expect_out "DRIVER_ON_CARD_SHA1_MISMATCH" "driver on the card that does not match its .sha1: refused"; [ ! -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so" ] && ok "  ... nothing written" || bad "written on mismatch"
cp "$W/sha1.keep" "$PV/devnp-mrvl_wlan-sdiorm.rx3.so.sha1"
run wldrv-trial; rc_is 0; expect_out "RESULT=WLDRV_TRIAL_ARMED" "driver trial: armed"
cmp -s "$PV/devnp-mrvl_wlan-sdiorm.rx3.so" "$W/unit/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so" && [ -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so.new" ] \
    && ok "  ... the driver copied to /mnt/app/wlcp/wldrv/devnp-mrvl_wlan-rx3.so, the one-shot switch WLDRV_TRIAL written" || bad "trial files"
run wl-status; expect_out "Wi-Fi driver trial: armed" "WL status shows the armed trial"
run wldrv-stock; rc_is 0; expect_out "RESULT=WLDRV_STOCK" "driver stock"; [ ! -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv" ] && ok "  ... switch and driver folder deleted" || bad "stock left files"
run wldrv-trial; rc_is 0; run wl-uninstall; rc_is 0; [ ! -e "$P/WLDRV_TRIAL" ] && [ ! -e "$W/unit/mnt/app/wlcp/wldrv" ] && ok "wl-uninstall also deletes the driver trial (switch and file)" || bad "uninstall left the trial"
rm -rf "$W/sd/wlcp-private"
# unit/wlcp-wldrv.sh itself, against a fake reset_bt.sh that records the DEVNP it would mount
DW="$W/wldrv-t"; rm -rf "$DW"; mkdir -p "$DW/p" "$DW/r" "$DW/logs" "$DW/drv"; : > "$DW/r/log-space-ok"; echo drv > "$DW/drv/devnp-mrvl_wlan-rx3.so"
{ echo '#!/bin/sh'; echo 'info "Resetting BT/Wifi chip." 2>/dev/null'; echo 'DEVNP=/lib/dll/devnp-mrvl_wlan-sdiorm.so'; echo 'if [ 1 = 0 ]; then'; echo '    DEVNP=/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so'; echo 'fi'; echo "echo \"mount \$DEVNP\" >> $DW/mounts"; } > "$DW/reset_bt.sh"
wldrv() { env WLCP_WLDRV_PERSIST="$DW/p" WLCP_WLDRV_RAM="$DW/r" WLCP_WLDRV_STOCK="${1:-$DW/reset_bt.sh}" WLCP_WLDRV_FILE="$DW/drv/devnp-mrvl_wlan-rx3.so" WLCP_WLDRV_LOGD="$DW/logs" $SH "$R/unit/wlcp-wldrv.sh"; }
rm -f "$DW/mounts"; wldrv; [ ! -e "$DW/mounts" ] && [ ! -e "$DW/r/wldrv-state" ] && ok "wlcp-wldrv.sh without the switch: nothing at all" || bad "wldrv ran without switch"
echo set > "$DW/p/WLDRV_TRIAL"; wldrv
[ "$(cat "$DW/mounts" 2>/dev/null)" = "mount $DW/drv/devnp-mrvl_wlan-rx3.so" ] && [ ! -e "$DW/p/WLDRV_TRIAL" ] && grep -q "^reloaded with $DW/drv/devnp-mrvl_wlan-rx3.so before btstack" "$DW/r/wldrv-state" \
    && ok "wlcp-wldrv.sh: switch deleted first, the stock script run with only DEVNP changed (the QC line untouched), outcome in wldrv-state" || bad "wldrv run: $(cat "$DW/mounts" 2>/dev/null) / $(cat "$DW/r/wldrv-state" 2>/dev/null)"
grep -q "    DEVNP=/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$DW/r/wldrv/reload.sh" && grep -q "wldrv: trial start" "$DW/logs/wldrv.log" && ok "  ... QC line kept, wldrv.log written" || bad "reload.sh / log"
rm -f "$DW/mounts"; wldrv; [ ! -e "$DW/mounts" ] && ok "  ... once only: the next run (next restart) does nothing" || bad "ran twice"
sed 's#^DEVNP=/lib/dll/.*#DEVNP=/other#' "$DW/reset_bt.sh" > "$DW/reset_other.sh"; echo set > "$DW/p/WLDRV_TRIAL"; rm -f "$DW/mounts"; wldrv "$DW/reset_other.sh"
[ ! -e "$DW/mounts" ] && [ ! -e "$DW/p/WLDRV_TRIAL" ] && grep -q "^skipped: the line DEVNP=/lib/dll/devnp-mrvl_wlan-sdiorm.so is in .* 0 times" "$DW/r/wldrv-state" && ok "  ... a stock script without the exact DEVNP line: nothing run, switch gone" || bad "unexpected stock: $(cat "$DW/r/wldrv-state")"
echo set > "$DW/p/WLDRV_TRIAL"; mv "$DW/drv/devnp-mrvl_wlan-rx3.so" "$DW/drv/x"; rm -f "$DW/mounts"; wldrv; mv "$DW/drv/x" "$DW/drv/devnp-mrvl_wlan-rx3.so"
[ ! -e "$DW/mounts" ] && grep -q "^skipped: no driver file" "$DW/r/wldrv-state" && ok "  ... no driver file: nothing run" || bad "no driver file"

# ------------------------------------------------------------------------------------------ wrapper
section wrapper "the btstack wrapper at run time: default off, kill switches, crash guard (90 s, at most 3 hooked starts per boot, tools), guard start, logs"
wl_unit; run wl-install; rc_is 0
mkdir -p "$LG"   # the log folder of an earlier start (the guard makes it)
grep -q '^LOGD=/mnt/ota/wlcp/logs$' "$BTS" && grep -q '^L=$LOGD/bt-wrapper.log$' "$BTS" && grep -q '^WD_LOG=$LOGD/wlcpd.log$' "$BTS" && grep -q '^LOGOK=$R/log-space-ok$' "$BTS" && grep -q '^LFLOOR=1024$' "$BTS" \
    && ok "wrapper logs: bt-wrapper.log and the wlcpd.log it reads in /mnt/ota/wlcp/logs, the marker /ramdisk/wlcp/log-space-ok, floor 1024 KB" || bad "wrapper log paths"
grep -q '^AID_OFF=/mnt/persist/pmcp/DISABLED$' "$BTS" && grep -q '^P=/mnt/persist/wlcp$' "$BTS" && grep -q '^R=/ramdisk/wlcp$' "$BTS" && grep -q '^BT=/mnt/app/wlcp/bt$' "$BTS" \
    && grep -q '^LIB=$BT/libwlcp_bthook_bridge.so$' "$BTS" && ok "wrapper paths: /mnt/app/wlcp/bt (bridge library), /mnt/persist/wlcp, /ramdisk/wlcp, AID DISABLED read-only" || bad "wrapper paths"
# the fake factory btstack: what it saw, and whether wlcpd was already listening when it started; BT_FAKE_WAIT: it lives until the
# crash guard's marker is gone (it survived the window), else it ends at once
WFAKE="$W/fake-btstack"
{ echo '#!/bin/sh'; echo "wd=none; [ -s \"$RD/wlcpd.pid\" ] && grep -q 'listening on bridge port' \"$LG/wlcpd.log\" 2>/dev/null && wd=listening"
  echo "echo \"args=\$* preload=\${LD_PRELOAD:-} hook=\${WLCP_BTHOOK:-} wd=\$wd\" > \"$W/bt-real.out\""
  echo "if [ -n \"\${BT_FAKE_WAIT:-}\" ]; then i=0; while [ -e $RD/bt-pending ] && [ \$i -lt 600 ]; do sleep 0.1; i=\$((i + 1)); done; fi"; echo 'exit ${BT_FAKE_RC:-0}'; } > "$WFAKE"; chmod 755 "$WFAKE"
# a fake guard: records its environment, writes its pid file, starts the installed (fake) wlcpd like the real guard (its .started
# record), ends at its stop file, ENABLED gone or after 60 s
FGUARD="$W/fake-guard.sh"
cat > "$FGUARD" <<FEOF
#!/bin/sh
echo "guard pid=\$\$ preload=[\${LD_PRELOAD:-}] preload_set=[\${LD_PRELOAD+set}] hook=[\${WLCP_BTHOOK:-}]" >> "$W/guard.env"
echo \$\$ >> "$W/fg.pids"
echo \$\$ > "$RD/wlcp-guard.pid"
"$BTD/wlcpd" -c "$BTD/wlcpd.conf" < /dev/null > /dev/null 2>&1 &
echo \$! > "$RD/wlcpd.started"
i=0; while [ ! -e "$RD/wlcp-guard.stop" ] && [ -e "$P/ENABLED" ] && [ \$i -lt 600 ]; do sleep 0.1; i=\$((i + 1)); done
kill \`cat "$RD/wlcpd.started"\` 2>/dev/null; rm -f "$RD/wlcp-guard.pid"; echo "guard ended" >> "$W/guard.env"
FEOF
mkbtw() {   # the installed wrapper, run against the fake unit: fake factory btstack, fake guard, 90 s shortened (only in this copy)
    # BT_NO_TOOLS="sleep kill": the helper tool_ok answers "not found" for those names
    sed -e "s#^BT=.*#BT=$BTD#" -e "s#^REAL=.*#REAL=${BT_REAL:-$WFAKE}#" -e "s#^P=.*#P=$P#" -e "s#^R=.*#R=$RD#" -e "s#^AID_OFF=.*#AID_OFF=$W/unit/mnt/persist/pmcp/DISABLED#" \
        -e "s#^LOGD=.*#LOGD=$LG#" -e "s#^DFB=.*#DFB=$W/fakebin/df#" \
        -e "s#sleep 90#sleep \${BTG:-90}#" -e "s#^GD=.*#GD=${BT_GUARD:-$FGUARD}#" -e "s#^GD_SH=.*#GD_SH=$SH#" \
        -e 's#^tool_ok() .*#tool_ok() { case " $BT_NO_TOOLS " in *" $1 "*) return 1 ;; esac; type "$1" >/dev/null 2>\&1; }#' "$BTS" > "$W/bt-wrapper.sh"
}
bt_run() {  # one unit start of btstack through the wrapper (the launcher's preload WPRE): prints what the fake factory btstack saw
    mkbtw; rm -f "$W/bt-real.out"
    if [ -n "${WPRE:-}" ]; then ( cd "$W" && env -u WLCP_BTHOOK LD_PRELOAD="$WPRE" BT_NO_TOOLS="${BT_NO_TOOLS:-}" $SH "$W/bt-wrapper.sh" btstack 1 > /dev/null 2>&1; echo $? > "$W/bt-rc" )
    else ( cd "$W" && env -u WLCP_BTHOOK -u LD_PRELOAD BT_NO_TOOLS="${BT_NO_TOOLS:-}" $SH "$W/bt-wrapper.sh" btstack 1 > /dev/null 2>&1; echo $? > "$W/bt-rc" ); fi
    sed "s#$W/unit##g" "$W/bt-real.out" 2>/dev/null
}
snap_all() { snapshot "$W/unit"; }
FACT="args=btstack 1 preload= hook= wd=none"
LIBU=/mnt/app/wlcp/bt/libwlcp_bthook_bridge.so
# DEFAULT OFF: no ENABLED, wiped persist, AID switch, BT_DISABLED, unusable /ramdisk/wlcp: the factory btstack, nothing written, no guard
chk_off() {   # LABEL: a start must be the factory one and write nothing at all
    new_start; mkdir -p "$RD"; mkdir -p "$LG"; echo keep > "$LG/bt-wrapper.log"; rm -f "$W/guard.env"; s1=$(snap_all)
    o=$(bt_run); s2=$(snap_all)
    [ "$o" = "$FACT" ] && [ "$(cat "$W/bt-rc")" = 0 ] && [ "$s1" = "$s2" ] && [ ! -e "$RD/log-space-ok" ] && [ ! -e "$W/guard.env" ] && ok "$1: factory start, untouched environment, nothing written (no log line, no df, no log-space-ok), no guard" || bad "$1: $o (written: $(diff <(echo "$s1") <(echo "$s2") | head -3))"
}
mv "$P/ENABLED" "$W/enabled.keep"; chk_off "without ENABLED"; mv "$W/enabled.keep" "$P/ENABLED"
mkdir -p "$W/unit/mnt/persist/pmcp"; touch "$W/unit/mnt/persist/pmcp/DISABLED"; chk_off "with the AID DISABLED switch"; rm -rf "$W/unit/mnt/persist/pmcp"
mv "$P" "$W/persist.keep"; chk_off "with /mnt/persist/wlcp wiped"; mv "$W/persist.keep" "$P"
touch "$P/BT_DISABLED"; chk_off "with BT_DISABLED"; rm -f "$P/BT_DISABLED"
new_start; echo block > "$W/unit/ramdisk/wlcp"; o=$(bt_run); [ "$o" = "$FACT" ] && [ -f "$W/unit/ramdisk/wlcp" ] && [ "$(ls "$W/unit/ramdisk")" = wlcp ] \
    && ok "/ramdisk/wlcp cannot be made: factory start, nothing written" || bad "no ramdisk dir: $o"
o=$(BT_REAL=$W/nonexistent bt_run); [ "$(cat "$W/bt-rc")" = 127 ] && ok "no factory copy: exit 127" || bad "missing copy: rc $(cat "$W/bt-rc")"
# the hooked start: the guard first (no preload), wlcpd listens, then btstack with the bridge library in front of the launcher's preload
new_start; rm -f "$W/guard.env"; o=$(BT_FAKE_WAIT=1 WPRE=/lib/launcher-test.so bt_run)
[ "$o" = "args=btstack 1 preload=$LIBU:/lib/launcher-test.so hook=bridge wd=listening" ] && ok "hooked start: wlcpd (from the guard) listens BEFORE btstack starts; btstack gets the bridge library, WLCP_BTHOOK=bridge" || bad "hooked start: $o"
GP=$(cat "$RD/wlcp-guard.pid" 2>/dev/null); WDP=$(cat "$RD/wlcpd.started" 2>/dev/null)
grep -q "^guard pid=$GP preload=\[\] preload_set=\[\] hook=\[\]\$" "$W/guard.env" && ok "  ... the guard sees NO LD_PRELOAD (not even the launcher's) and no WLCP_BTHOOK" || bad "guard environment: $(cat "$W/guard.env")"
grep -q "wlcp-bt: wlcp-guard started; wlcpd pid $WDP listens" "$LG/bt-wrapper.log" && grep -q "use=yes start=1 " "$LG/bt-wrapper.log" && [ "$(cat "$RD/bt-last")" = "use=yes start=1" ] && [ "$(cat "$RD/bt-count")" = 1 ] \
    && ok "  ... wrapper log: guard started, wlcpd listens, use=yes start=1; bt-last, bt-count" || bad "wrapper log: $(cat "$LG/bt-wrapper.log")"
[ ! -e "$RD/bt-pending" ] && ok "  ... it survived the (shortened) 90 s window: the crash guard's marker is gone" || bad "pending stays"
run wl-status; expect_out "last start of btstack: use=yes start=1" "WL status: the last start"; expect_out "wlcpd: running (pid file $WDP" "  ... wlcpd running"
# rule 1: after HOOK_MAX (3) hooked starts in one boot the next is the factory one, bt-off, the guard is asked to stop and ends its wlcpd
echo 3 > "$RD/bt-count"
o=$(bt_run); [ "$o" = "args=btstack 1 preload= hook= wd=listening" ] || [ "$o" = "$FACT" ] && grep -q "hooked start limit of this boot reached (3 of 3)" "$LG/bt-wrapper.log" && [ -e "$RD/bt-off" ] \
    && ok "crash guard: the fourth start in the same boot runs the factory btstack, bt-off written" || bad "fourth start: $o $(tail -2 "$LG/bt-wrapper.log")"
i=0; while { alive "$GP" || alive "$WDP"; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
grep -q "the running wlcp-guard was asked to stop" "$LG/bt-wrapper.log" && ! alive "$GP" && ! alive "$WDP" && ok "  ... the guard got its stop file and ended with its wlcpd" || bad "guard after the factory start"
run wl-status; expect_out "crash guard: bt-off, the factory btstack runs for the rest of this boot" "WL status names bt-off"
o=$(bt_run); [ "$o" = "$FACT" ] && ok "  ... every later start of this boot: factory" || bad "later start: $o"
# the wrapper runs it on the first hooked start only, before btstack (an installed fake that records the order)
wl_unit; run wl-install; rc_is 0; mkdir -p "$LG"
{ echo '#!/bin/sh'; echo "[ -e \"$P/WLDRV_TRIAL\" ] || exit 0"; echo "rm -f \"$P/WLDRV_TRIAL\""; echo "[ -e \"$W/bt-real.out\" ] && echo after >> \"$W/wldrv.order\" || echo before >> \"$W/wldrv.order\""
  echo "echo \"preload=[\${LD_PRELOAD:-}]\" >> \"$W/wldrv.order\""; echo "echo 'reloaded (fake)' > \"$RD/wldrv-state\""; } > "$BTD/wlcp-wldrv.sh"
new_start; rm -f "$W/wldrv.order" "$W/guard.env"; echo set > "$P/WLDRV_TRIAL"; o=$(BT_FAKE_WAIT=1 WPRE=/lib/launcher-test.so bt_run)
[ "$(head -1 "$W/wldrv.order" 2>/dev/null)" = before ] && grep -q "^preload=\[\]$" "$W/wldrv.order" && [ "$o" = "args=btstack 1 preload=$LIBU:/lib/launcher-test.so hook=bridge wd=listening" ] \
    && grep -q "Wi-Fi driver trial start before btstack: reloaded (fake)" "$LG/bt-wrapper.log" && ok "wrapper: with WLDRV_TRIAL the driver script runs before btstack, without any preload; then the normal hooked start" || bad "wrapper trial: $o / $(cat "$W/wldrv.order" 2>/dev/null)"
reap; new_start; rm -f "$W/wldrv.order"; o=$(BT_FAKE_WAIT=1 bt_run); [ ! -e "$W/wldrv.order" ] && ok "  ... without the switch the script is not run" || bad "ran without switch"
reap
# rule 2: a btstack that dies within the window: its marker stays, the next start of the boot is the factory one
new_start; o=$(bt_run); sleep 0.6; [ -e "$RD/bt-pending" ] && ok "a hooked btstack that ended at once leaves the crash guard's marker" || bad "no pending marker"
o=$(bt_run); case "$o" in "args=btstack 1 preload= hook= wd="*) o=$FACT ;; esac; [ "$o" = "$FACT" ] && grep -q "did not survive 90 s" "$LG/bt-wrapper.log" && [ -e "$RD/bt-off" ] && ok "  ... the next start: factory btstack, bt-off" || bad "crash within the window: $o"
reap
# the next boot tries the library again
new_start; o=$(BT_FAKE_WAIT=1 bt_run); case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) ok "the next boot: hooked again" ;; *) bad "next boot: $o" ;; esac
reap
# rule 1: a start after one or two hooked starts that lived past 90 s (no bt-pending) is hooked again, counted on
new_start; mkdir -p "$RD"; echo 2 > "$RD/bt-count"; o=$(BT_FAKE_WAIT=1 bt_run)
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) [ "$(cat "$RD/bt-count")" = 3 ] && [ ! -e "$RD/bt-off" ] && grep -q "use=yes start=3 " "$LG/bt-wrapper.log" \
    && ok "crash guard: the third hooked start of a boot (the earlier two lived past 90 s) is hooked, bt-count 3" || bad "third start: count $(cat "$RD/bt-count")" ;; *) bad "third start: $o" ;; esac
# a hooked start that finds the guard of an earlier hooked start alive: that guard is kept (no second one, wlcpd.started stays)
# and gets a reset request from=bt
reap; new_start; mkdir -p "$RD"; sleep 30 & KP=$!; disown $KP 2>/dev/null; echo $KP > "$RD/wlcp-guard.pid"; echo 4242 > "$RD/wlcpd.started"
echo 1 > "$RD/bt-count"; rm -f "$W/guard.env"; o=$(BT_FAKE_WAIT=1 bt_run)
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) w=ok ;; *) w="$o" ;; esac
[ "$w" = ok ] && [ ! -e "$W/guard.env" ] && [ "$(cat "$RD/wlcpd.started")" = 4242 ] && grep -q "^from=bt$" "$RD/reset.request" && grep -q "^seq=9001$" "$RD/reset.request" \
    && grep -q "hooked start 2: wlcp-guard pid $KP of an earlier start still runs: kept, asked to start its daemons again" "$LG/bt-wrapper.log" && [ "$(cat "$RD/bt-count")" = 2 ] \
    && ok "crash guard: a hooked restart keeps the live guard (no second guard, wlcpd.started kept), reset.request from=bt, bt-count 2" || bad "live guard restart: $w $(tail -1 "$LG/bt-wrapper.log")"
kill $KP 2>/dev/null; echo 3 > "$RD/bt-count"
# logs-clear in the middle of a boot does not reopen the guard (bt-count, bt-pending, bt-off are state)
run logs-clear; rc_is 0; o=$(bt_run); [ "$o" = "args=btstack 1 preload= hook= wd=listening" ] || [ "$o" = "$FACT" ] && ok "logs-clear keeps the crash guard's state: a later start of the boot is still factory" || bad "after logs-clear: $o"
reap
# rule 3: a tool of the guard missing: factory, nothing marked
new_start; rm -f "$W/guard.env"; o=$(BT_NO_TOOLS="sleep" bt_run); [ "$o" = "$FACT" ] && grep -q "sleep, kill or rm not found on this PATH" "$LG/bt-wrapper.log" && [ ! -e "$RD/bt-count" ] && [ ! -e "$RD/bt-pending" ] && [ ! -e "$W/guard.env" ] \
    && ok "no sleep on the launcher's PATH: factory btstack, nothing marked, no guard" || bad "no tools: $o"
# the library missing: factory, logged; the guard missing: btstack with the library alone, logged
new_start; mv "$BTD/libwlcp_bthook_bridge.so" "$W/lib.keep"; o=$(bt_run); mv "$W/lib.keep" "$BTD/libwlcp_bthook_bridge.so"
[ "$o" = "$FACT" ] && grep -q "the bridge library is not installed or not readable" "$LG/bt-wrapper.log" && [ ! -e "$RD/bt-count" ] && ok "bridge library missing: factory btstack, logged" || bad "no library: $o"
new_start; rm -f "$W/guard.env"; o=$(BT_GUARD=$W/no-guard BT_FAKE_WAIT=1 bt_run)
[ "$o" = "args=btstack 1 preload=$LIBU hook=bridge wd=none" ] && grep -q "wlcp-guard not installed or not readable" "$LG/bt-wrapper.log" && ok "guard missing: btstack with the library alone, logged" || bad "no guard: $o"
# a wlcpd that never listens: the wrapper waits about 3 s, then btstack starts with the library anyway
reap; new_start; echo mute > "$WDREC/mode"; t0=$SECONDS; o=$(BT_FAKE_WAIT=1 bt_run); rm -f "$WDREC/mode"
[ "$o" = "args=btstack 1 preload=$LIBU hook=bridge wd=none" ] && grep -q "wlcpd does not listen after 3 s" "$LG/bt-wrapper.log" && [ $((SECONDS - t0)) -le 8 ] \
    && ok "wlcpd does not listen: after about 3 s btstack starts with the library anyway, logged" || bad "mute wlcpd: $o $(tail -1 "$LG/bt-wrapper.log")"
reap
# a guard that is gone (pid file of a dead process) and a factory start: the daemons it left get SIGTERM by their two pid files
new_start; mkdir -p "$RD"; sleep 30 & OP=$!; disown $OP 2>/dev/null; sleep 30 & XP=$!; disown $XP 2>/dev/null
echo 999999 > "$RD/wlcp-guard.pid"; echo $OP > "$RD/airplayd.pid"; echo $OP > "$RD/airplayd.started"; echo $XP > "$RD/wlcpd.pid"; echo 1 > "$RD/wlcpd.started"; touch "$RD/bt-off"
o=$(bt_run); sleep 0.2
[ "$o" = "$FACT" ] && ! alive $OP && alive $XP && grep -q "the wlcp-guard is gone: airplayd pid $OP (both pid files) sent SIGTERM" "$LG/bt-wrapper.log" \
    && ok "guard gone: a factory start ends the daemon both pid files name, and only that one" || bad "orphans: $(tail -2 "$LG/bt-wrapper.log")"
kill $OP $XP 2>/dev/null
# the wrapper log: at 4 KB it becomes bt-wrapper.log.1 (the older copy replaced), so 8 KB at most
reap; new_start; mkdir -p "$RD"; rm -f "$LG"/bt-wrapper.log*; head -c 4096 /dev/zero > "$LG/bt-wrapper.log"; echo old > "$LG/bt-wrapper.log.1"; o=$(BT_FAKE_WAIT=1 bt_run)
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) w=ok ;; *) w="$o" ;; esac
[ "$w" = ok ] && [ "$(size_of "$LG/bt-wrapper.log.1")" = 4096 ] && [ "$(size_of "$LG/bt-wrapper.log")" -lt 4096 ] && grep -q "use=yes start=1 " "$LG/bt-wrapper.log" \
    && ok "wrapper log at 4 KB: becomes bt-wrapper.log.1 (the older copy replaced), new lines in a new bt-wrapper.log; btstack still starts" || bad "wrapper log rotation: $w $(ls -l "$LG")"
reap
# room for logs: the wrapper's own df check (before any guard) writes /ramdisk/wlcp/log-space-ok; without the log folder or with less than
# 1024 KB free on /mnt/ota: no log-space-ok, no line, btstack starts as ever
new_start; rm -f "$LG"/bt-wrapper.log*; o=$(BT_FAKE_WAIT=1 bt_run)
[ -e "$RD/log-space-ok" ] && [ -s "$LG/bt-wrapper.log" ] && ok "wrapper with room (fake df: 100000 KB free): log-space-ok written, its lines logged" || bad "wrapper log-space-ok: $(ls "$RD")"
reap; new_start; rm -f "$LG"/bt-wrapper.log*; dfset ota 1023; o=$(BT_FAKE_WAIT=1 bt_run); dfset ota 100000
case "$o" in "args=btstack 1 preload=$LIBU hook=bridge"*) w=ok ;; *) w="$o" ;; esac
[ "$w" = ok ] && [ ! -e "$RD/log-space-ok" ] && [ ! -e "$LG/bt-wrapper.log" ] && [ "$(cat "$RD/bt-last" 2>/dev/null)" = "use=yes start=1" ] \
    && ok "wrapper with 1023 KB free on /mnt/ota: no log-space-ok, not one log line; the hooked start as ever" || bad "wrapper low room: $w $(ls "$RD" "$LG")"
reap; new_start; rm -f "$LG"/bt-wrapper.log*; dfset ota garbage; o=$(BT_FAKE_WAIT=1 bt_run); dfset ota 100000
[ ! -e "$RD/log-space-ok" ] && [ ! -e "$LG/bt-wrapper.log" ] && ok "wrapper with an unreadable df: no log-space-ok, no log line (fail closed)" || bad "wrapper df garbage: $(ls "$RD" "$LG")"
reap; mv "$LG" "$W/lg.keep"; new_start; o=$(BT_FAKE_WAIT=1 bt_run)
[ ! -e "$RD/log-space-ok" ] && [ ! -e "$LG/bt-wrapper.log" ] && ok "wrapper without the log folder: no log-space-ok (the guard makes the folder), no line" || bad "wrapper no log folder: $(ls "$RD")"
reap; rm -rf "$LG"; mv "$W/lg.keep" "$LG"
[ "$(ls "$W/unit/ramdisk")" = "wlcp" ] && ok "nothing loose in /ramdisk: everything under /ramdisk/wlcp" || bad "ramdisk: $(ls "$W/unit/ramdisk")"

# ------------------------------------------------------------------------------------------ service
section service "rescue and logs modes of the service card script"
SVC="$W/wlcp-service.sh"; python3 -I "$R/test/service_script.py" "$SVC" "$S1" "$SZ"
SR="$W/svc"
svc() {   # MODE ; the unit is $W/unit, the card is $W/med
    rm -rf "$SR"; mkdir -p "$SR/net/rcc/dev/shmem" "$W/med"; ln -s "$W/unit" "$SR/net/mmx"
    WLCP_SERVICE_TEST_ROOT="$SR" WLCP_SERVICE_TEST_SLEEP=0 WLCP_SERVICE_TEST_DF="$WLCP_TEST_DF" WLCP_SERVICE_TEST_SHA1="${SVC_SHA1:-$WLCP_TEST_SHA1}" $SH "$SVC" $1 HW "$W/med" > "$W/svc.out" 2>&1
    if [ "$1" = rescue ]; then WLCP_SERVICE_TEST_ROOT="$SR" WLCP_SERVICE_TEST_SHA1="$WLCP_TEST_SHA1" $SH "$SVC" save-log "$W/med" >> "$W/svc.out" 2>&1; fi
}
lastres() { grep '^RESULT=' "$W/med/$1" | tail -1; }
# WL installed, a guard and wlcpd of this boot -> the factory btstack back, the daemons ended, their files deleted, BT_DISABLED
wl_unit; run wl-install; rc_is 0; new_start; o=$(BT_FAKE_WAIT=1 bt_run); GP=$(cat "$RD/wlcp-guard.pid"); WDP=$(pidof_d wlcpd)
echo "$WDP" > "$RD/wlcpd.started"; touch "$P/BT_ACCEPT_NO_DAEMON"; cp "$BTD/real/btstack" "$W/real.keep"; rm -rf "$W/med"; svc rescue; sleep 0.3
cmp -s "$BTS" "$FAKEBT" && [ -x "$BTS" ] && ok "rescue: the factory btstack is back, bit-identical, executable" || bad "rescue did not restore: $(cat "$W/svc.out")"
[ ! -e "$P/ENABLED" ] && [ -e "$P/BT_DISABLED" ] && [ ! -e "$P/BT_ACCEPT_NO_DAEMON" ] && ok "rescue: ENABLED deleted, BT_DISABLED written, the old 2b test knob deleted" || bad "rescue markers"
! alive "$WDP" && [ ! -e "$BTD/wlcpd" ] && [ ! -e "$BTD/airplayd" ] && [ ! -e "$BTD/wlcp-guard.sh" ] && grep -q "wlcpd pid $WDP (from its pid file): SIGTERM sent" "$W/med/WLCP_RESCUE_RESULT.txt" \
    && ok "rescue: wlcpd of this boot ended (both pid files), daemon and receiver files deleted" || bad "rescue daemons: $(tail -5 "$W/med/WLCP_RESCUE_RESULT.txt")"
cmp -s "$BTD/real/btstack" "$W/real.keep" && [ ! -e "$BTS.wlcp-rescue" ] && ok "rescue: the kept copy is still there, no temp file left" || bad "kept copy / temp file"
lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK (wrapper switched off; the factory btstack was put back' && ok "rescue: result file on the card, RESULT=OK" || bad "rescue result: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
[ "$(ls "$W/med")" = "WLCP_RESCUE_RESULT.txt" ] && ok "the only file written to the card is WLCP_RESCUE_RESULT.txt" || bad "card: $(ls "$W/med")"
rm -f "$W/med/WLCP_RESCUE_RESULT.txt"; svc rescue; lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK (wrapper switched off.*btstack is the factory file, verified' && ok "rescue twice: idempotent" || bad "second rescue: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
reap
run wl-install; rc_is 0; expect_out "BT_DISABLED (the rescue card's switch) deleted" "WL install after the rescue: BT_DISABLED deleted"; is_installed && ok "  ... installed again over what the rescue left" || bad "install after rescue"
# a factory unit -> untouched; the dry run proves the hash tool
fresh_unit; snapB=$(snapshot "$W/unit"); rm -rf "$W/med"; svc rescue
[ "$snapB" = "$(snapshot "$W/unit")" ] && [ ! -e "$W/unit/mnt/persist/wlcp" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK_NOTHING_OF_WLCP_ON_THIS_UNIT' && grep -q "EQUALS the factory pin" "$W/med/WLCP_RESCUE_RESULT.txt" \
    && ok "rescue on a factory unit: untouched (no folder made), the live btstack hashed (read only), result says so" || bad "factory unit: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
fresh_unit; snapB=$(snapshot "$W/unit"); rm -rf "$W/med"; SVC_SHA1=false svc rescue
[ "$snapB" = "$(snapshot "$W/unit")" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_HASH_TOOL_NOT_USABLE_IN_THIS_MODE' && ok "F10: no working sha1 tool on a clean unit: UNSURE, nothing changed" || bad "no sha1 tool: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
fresh_unit; flip "$BTS"; snapB=$(snapshot "$W/unit"); rm -rf "$W/med"; svc rescue
[ "$snapB" = "$(snapshot "$W/unit")" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_BTSTACK_IS_NOT_THE_FACTORY_FILE' && ok "F10: clean unit whose btstack differs from the pin: UNSURE, nothing changed" || bad "differing btstack: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
# a corrupt kept copy, no kept copy, low space: nothing overwritten, the wrapper still switched off
wl_unit; run wl-install; flip "$BTD/real/btstack" 7; cp "$BTS" "$W/wrap.keep"; rm -rf "$W/med"; svc rescue
cmp -s "$BTS" "$W/wrap.keep" && [ ! -e "$P/ENABLED" ] && [ -e "$P/BT_DISABLED" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_KEPT_COPY_NOT_FACTORY' && ok "rescue with a corrupt kept copy: nothing overwritten, switched off, UNSURE" || bad "corrupt copy: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
rm -f "$BTD/real/btstack"; rm -rf "$W/med"; svc rescue; cmp -s "$BTS" "$W/wrap.keep" && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_NO_KEPT_COPY' && ok "rescue without a kept copy: nothing overwritten, UNSURE" || bad "no copy: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
wl_unit; run wl-install; dfset app 500; rm -rf "$W/med"; svc rescue; dfset app 100000
[ "$(h "$BTS")" = "$(mval BT_WRAPPER)" ] && [ ! -e "$P/ENABLED" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_low-space' && ok "rescue with /mnt/app below 2048 KB free: not copied, switched off, UNSURE" || bad "low space rescue: $(tail -2 "$W/med/WLCP_RESCUE_RESULT.txt")"
fresh_unit; mkdir -p "$P" "$U/wlcp"; touch "$P/ENABLED"; chmod 555 "$P"; rm -rf "$W/med"; svc rescue; chmod 755 "$P"
[ -e "$P/ENABLED" ] && [ ! -e "$P/BT_DISABLED" ] && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=UNSURE_SWITCH_OFF_FAILED' && ok "rescue when the switch files cannot be written: UNSURE_SWITCH_OFF_FAILED, nothing else changed" || bad "switch-failed: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
# a power cut right after the wrapper rename (no ENABLED yet): the rescue card puts the factory btstack back
wl_unit; cutrun '*btstack.wlcp-new\ *' wl-install; rc_is 99; rm -rf "$W/med"; svc rescue
cmp -s "$BTS" "$FAKEBT" && lastres WLCP_RESCUE_RESULT.txt | grep -q '^RESULT=OK' && ok "a cut install: the rescue card puts the factory btstack back, OK" || bad "cut rescue: $(tail -3 "$W/med/WLCP_RESCUE_RESULT.txt")"
# logs mode: the saved logs, the persist logs, the volatile logs, the marker list with the install record; read-only on the unit
wl_unit; run wl-install; mkdir -p "$RD" "$LG"; echo "[1] hook" > "$LG/bthook.log"; echo wl > "$LG/bt-wrapper.log"; echo w1 > "$LG/bt-wrapper.log.1"; echo g > "$LG/wlcp-guard.log"; echo o > "$LG/airplayd.log.old"
echo "old card" > "$RD/wlcpd.log"; run wl-logs-save; rc_is 0
echo glog > "$P/gem.log"
snapC=$(snapshot "$W/unit"); rm -rf "$W/med"; mkdir -p "$W/med"; echo precious > "$W/med/keep.txt"; svc logs
O="$W/med/WLCP_LOGS"
[ "$snapC" = "$(snapshot "$W/unit")" ] && ok "logs mode: read-only on the unit" || bad "logs mode changed the unit"
cmp -s "$U/wlcp/logs/bt-1.txt" "$O/app-bt-1.txt" && cmp -s "$P/gem.log" "$O/persist-gem.log.txt" && cmp -s "$LG/bthook.log" "$O/logs-bthook.log.txt" && cmp -s "$LG/airplayd.log.old" "$O/logs-airplayd.log.old.txt" \
    && cmp -s "$LG/bt-wrapper.log.1" "$O/logs-bt-wrapper.log.1.txt" && cmp -s "$LG/wlcp-guard.log" "$O/logs-wlcp-guard.log.txt" \
    && ok "logs mode: saved WL log, GEM log and every log of /mnt/ota/wlcp/logs (logs-<name>.txt, rotated copies too) copied, identical" || bad "copies: $(ls "$O")"
cmp -s "$RD/wlcpd.log" "$O/ram-wlcpd.log.txt" && ok "  ... a log an older card left in /ramdisk/wlcp: ram-<name>.txt" || bad "ramdisk leftover: $(ls "$O")"
grep -q "bthook.log" "$O/wlcp-markers.txt" && ok "  ... the marker list lists /mnt/ota/wlcp/logs" || bad "marker list without the logs folder"
grep -q "^version $VER" "$O/wlcp-markers.txt" && grep -q "ENABLED" "$O/wlcp-markers.txt" && ! ls "$O" | grep -q conf && ok "marker list with the install record (names only), no config copied" || bad "marker list"
grep -q '^RESULT=OK copied=[1-9]' "$O/WLCP_LOGS_RESULT.txt" && tail -1 "$O/WLCP_LOGS_RESULT.txt" | grep -q '=== WLCP LOGS end' && ok "result line before the end line" || bad "result: $(tail -3 "$O/WLCP_LOGS_RESULT.txt")"
svc logs; [ -f "$O/app-bt-1-2.txt" ] && [ "$(cat "$W/med/keep.txt")" = precious ] && ok "second run: existing files on the card are never overwritten (-2 names)" || bad "overwrite protection: $(ls "$O")"
fresh_unit; rm -rf "$W/med"; svc logs; grep -q '^RESULT=NO_LOGS' "$W/med/WLCP_LOGS/WLCP_LOGS_RESULT.txt" && ok "logs mode on a unit without logs: RESULT=NO_LOGS" || bad "no logs: $(tail -3 "$W/med/WLCP_LOGS/WLCP_LOGS_RESULT.txt")"
[ -z "$(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med" "$W/svc.out")" ] && ok "identity values in no output, log or saved file" || bad "identity value leaked: $(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med" "$W/svc.out")"
reap

if [ "$QUICK" = 1 ]; then
    reap
    [ -s "$W/noexec" ] && bad "wlcp.sh called a command the unit does not have" || ok "no run of wlcp.sh called printf, tr, cut or rmdir"
    echo "FAILED CHECKS: $FAILS"
    [ $FAILS -gt 255 ] && exit 255
    exit $FAILS
fi

# ------------------------------------------------------------------------------------------ telnet on Wi-Fi
section telnet "a second inetd on TCP 49152 with fakes: on, off, refusals, time limit, sessions, logs-clear"
FK="$W/fk"
tel_base() {   # a fresh unit with an ifconfig that shows the hotspot address
    fresh_unit; rm -rf "${FK:?}"; mkdir -p "$FK" "$W/unit/sbin" "$W/unit/usr/bin"
    printf '#!/bin/sh\necho "uap0: flags=8843<UP,BROADCAST,RUNNING> mtu 1500"; echo "        inet 10.173.189.1 netmask 0xffffff00"\n' > "$W/unit/sbin/ifconfig"; chmod 755 "$W/unit/sbin/ifconfig"
}
export WLCP_WT_TICK=0.02 WLCP_WT_WAIT=10 WLCP_WT_LIM_PROBE=150 WLCP_TEL_POLLS=40
export WLCP_TEL_TICK=2 WLCP_TEL_MINUTES=60       # the timer wakes every 2 s here and ends after 60 "minutes" of 3 ticks: no timer fires in the ordinary tests
TELLINE="49152 stream tcp nowait root /usr/sbin/telnetd in.telnetd"
tel_fakes() {
    tel_base; mkdir -p "$W/unit/usr/sbin" "$W/unit/etc"
    cat > "$W/unit/etc/inetd.conf" <<'FEOF'
# stock services
ftp     stream  tcp     nowait  root    /usr/sbin/ftpd          ftpd
telnet  stream  tcp     nowait  root    /usr/sbin/telnetd       in.telnetd
FEOF
    echo '#!/bin/sh' > "$W/unit/usr/sbin/telnetd"; chmod 755 "$W/unit/usr/sbin/telnetd"
    echo "100 usr/sbin/inetd /etc/inetd.conf" > "$FK/pidin.extra"
    cat > "$W/unit/usr/sbin/inetd" <<FEOF
#!/bin/sh
echo "\$*" >> "$FK/inetd.calls"
echo "\$\$ usr/sbin/inetd \$*" > "$FK/proc.\$\$"
[ -f "$FK/nolisten" ] || touch "$FK/listen"
trap 'rm -f "$FK/proc.\$\$" "$FK/listen"; exit 0' TERM
while :; do sleep 0.05; done
FEOF
    cat > "$W/unit/usr/bin/pidin" <<FEOF
#!/bin/sh
if [ "\$1" = family ]; then
    if [ -f "$FK/nofam" ]; then echo "     pid Name"; else echo "     pid     Ppid     Pgrp Name"; fi
    cat "$FK"/fam.* 2>/dev/null
    exit 0
fi
echo "     pid Arguments"
cat "$FK/pidin.extra" "$FK"/proc.* 2>/dev/null
exit 0
FEOF
    cat > "$W/unit/usr/bin/netstat" <<FEOF
#!/bin/sh
echo "Active Internet connections (including servers)"
echo "Proto Recv-Q Send-Q  Local Address          Foreign Address        State"
echo "tcp        0      0  *.23                   *.*                    LISTEN"
[ -f "$FK/listen" ] || [ -f "$FK/busytcp" ] && echo "tcp        0      0  *.49152                *.*                    LISTEN"
exit 0
FEOF
    cat > "$W/unit/sbin/pfctl" <<FEOF
#!/bin/sh
echo "\$*" >> "$FK/pfctl.calls"
FEOF
    chmod 755 "$W/unit/usr/sbin/inetd" "$W/unit/usr/bin/pidin" "$W/unit/usr/bin/netstat" "$W/unit/sbin/pfctl"
}
tel_reap() { for f in "$FK"/proc.*; do [ -f "$f" ] && kill "${f##*proc.}" 2>/dev/null; done; sleep 0.2; }
tel_fakes
base=$(snap_unit)
run telnet-wifi-on; rc_is 0
expect_out "RESULT=TELNET_WIFI_ON pid=" "on: result line"
[ "$(cat "$RD/inetd-wifi.conf")" = "$TELLINE" ] && ok "config: the stock telnet line with only the service field 49152" || bad "config: $(cat "$RD/inetd-wifi.conf" 2>&1)"
TP=$(cat "$RD/telnet-wifi.pid" 2>/dev/null)
[ -n "$TP" ] && [ -f "$FK/proc.$TP" ] && kill -0 "$TP" 2>/dev/null && ok "pid file holds the pid of the started inetd" || bad "pid file: '$TP'"
[ -e "$RD/telnet-wifi.on" ] && ok "marker written" || bad "marker missing"
[ "$(cat "$FK/inetd.calls")" = "$W/unit/ramdisk/wlcp/inetd-wifi.conf" ] && ok "inetd started once, with our config path as its only argument" || bad "inetd calls: $(cat "$FK/inetd.calls")"
expect_out "telnet 10.173.189.1 49152" "prints the uap0 address and the port"
expect_out "WARNING: .*root password gets a root shell" "prints the root shell warning"
expect_out "should close by itself 60 minutes after" "F9: the screen says that it closes by itself, and when"
expect_out "also end the sessions opened through it" "F9: and that off also ends the sessions"
[ "$(ls "$RD" | tr '\n' ' ')" = "inetd-wifi.conf telnet-wifi.on telnet-wifi.pid " ] && ok "only the three files in /ramdisk/wlcp" || bad "ramdisk: $(ls "$RD")"
[ "$base" = "$(snap_unit)" ] && ok "nothing written outside /ramdisk" || bad "on wrote outside /ramdisk"
[ ! -e "$FK/pfctl.calls" ] && ok "pfctl not called" || bad "pfctl called: $(cat "$FK/pfctl.calls")"
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_ALREADY_ON" "already on: refused"
[ "$(wc -l < "$FK/inetd.calls" | tr -d ' ')" = 1 ] && [ "$(cat "$RD/telnet-wifi.pid")" = "$TP" ] && ok "already on: nothing started, pid file unchanged" || bad "second start happened"
run verify; expect_out "Telnet on Wi-Fi (diagnostics, TCP 49152): ON, pid $TP" "verify shows it is on"
run wl-status; expect_out "Telnet on Wi-Fi (diagnostics, TCP 49152): ON" "WL status shows it is on"
# logs-clear leaves it alone
run logs-clear; rc_is 0
[ -e "$RD/inetd-wifi.conf" ] && [ -e "$RD/telnet-wifi.pid" ] && [ -e "$RD/telnet-wifi.on" ] && kill -0 "$TP" 2>/dev/null && expect_out "Telnet on Wi-Fi is on: its process and its files" "logs-clear: process and the three files left alone" || bad "logs-clear touched the telnet service"
# off
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (inetd pid $TP stopped" "off: result line"
kill -0 "$TP" 2>/dev/null && bad "inetd still running" || ok "off: the process is gone"
[ ! -e "$RD/inetd-wifi.conf" ] && [ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/telnet-wifi.on" ] && ok "off: config, pid and marker removed" || bad "files left: $(ls "$RD")"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_NOT_RUNNING" "off when nothing runs: safe"
run verify; expect_out "Telnet on Wi-Fi (diagnostics, TCP 49152): off" "verify shows it is off"
[ ! -e "$FK/pfctl.calls" ] && ok "pfctl never called (on, off, status)" || bad "pfctl called"
tel_reap
# ---- F9: time limit and sessions
# a one minute limit with 0.05 s ticks (3 ticks): the timer ends it by itself, nothing is left behind
tel_fakes; export WLCP_TEL_MINUTES=1 WLCP_TEL_TICK=0.3
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_ON pid=[0-9]* port=49152 minutes=1" "F9: on with a one minute limit"
TP=$(cat "$RD/telnet-wifi.pid" 2>/dev/null); wait_file "$RD/telnet-wifi.last" 60
kill -0 "$TP" 2>/dev/null && bad "F9: inetd still running after the limit" || ok "F9: the timer ended our inetd by itself"
[ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/inetd-wifi.conf" ] && grep -q "auto-off after 1 minutes: ok, inetd pid $TP stopped" "$RD/telnet-wifi.last" && ok "F9: files removed, the automatic stop is recorded" || bad "F9 files after the timer: $(ls "$RD" | tr '\n' ' ') $(cat "$RD/telnet-wifi.last" 2>/dev/null)"
run verify; expect_out "last automatic stop: auto-off after 1 minutes" "F9: verify names the automatic stop"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_NOT_RUNNING" "F9: off after the automatic stop: nothing to do"
tel_reap
# the timer of an instance that was switched off must not touch a NEWER instance (2 minutes of 0.3 s ticks = 1.8 s)
# (the newer instance has a long limit of its own, so that a slow machine cannot make ITS timer fire during the wait)
tel_fakes; export WLCP_TEL_MINUTES=2 WLCP_TEL_TICK=0.3
run telnet-wifi-on; rc_is 0; TP1=$(cat "$RD/telnet-wifi.pid"); run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE" "F9: off right after on"
export WLCP_TEL_MINUTES=60
run telnet-wifi-on; rc_is 0; TP2=$(cat "$RD/telnet-wifi.pid"); sleep 1.5
[ "$TP1" != "$TP2" ] && kill -0 "$TP2" 2>/dev/null && [ -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/telnet-wifi.last" ] && ok "F9: the old timer ended quietly, the newer instance is still on" || bad "F9 old timer touched the new instance"
run telnet-wifi-off; rc_is 0; tel_reap
export WLCP_TEL_MINUTES=60 WLCP_TEL_TICK=2
# sessions: children (and their children) of OUR inetd end with it; a process of another parent and the stock inetd's sessions stay
tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
sleep 60 & SES1=$!; sleep 60 & SES2=$!; sleep 60 & FSES=$!; disown $SES1 $SES2 $FSES 2>/dev/null
echo "$TP 1 1 inetd" > "$FK/fam.$TP"; echo "$SES1 $TP 1 telnetd" > "$FK/fam.$SES1"; echo "$SES2 $SES1 1 login" > "$FK/fam.$SES2"; echo "$FSES 100 1 telnetd" > "$FK/fam.$FSES"; echo "100 1 1 inetd" > "$FK/fam.100"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (inetd pid $TP stopped; 2 session process(es) of this instance ended" "F9: off ends our inetd and its two session processes"
sleep 0.3
kill -0 $SES1 2>/dev/null && bad "F9: session telnetd survived" || ok "F9: the session child (telnetd) is gone"
kill -0 $SES2 2>/dev/null && bad "F9: session grandchild survived" || ok "F9: the session grandchild (login) is gone"
kill -0 $FSES 2>/dev/null && ok "F9: a process whose parent is the stock inetd is left running" || bad "F9: a foreign session was killed"
kill $FSES $SES1 $SES2 2>/dev/null; rm -f "$FK"/fam.*
# the same through the timer
# (the fake session can only be created after the start, because its parent is the new inetd's pid: a 9 s limit, 3 ticks of 3 s, leaves room
# for that on a loaded machine; then the test waits for the timer's record instead of a fixed time)
tel_fakes; export WLCP_TEL_MINUTES=1 WLCP_TEL_TICK=3
run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
sleep 60 & SES1=$!; disown $SES1 2>/dev/null; echo "$SES1 $TP 1 telnetd" > "$FK/fam.$SES1"; wait_file "$RD/telnet-wifi.last" 90
kill -0 $SES1 2>/dev/null && { bad "F9: the timer left an open session running"; kill $SES1; } || ok "F9: the timer also ends the sessions of our instance"
grep -q "1 session process(es) of this instance ended" "$RD/telnet-wifi.last" && ok "F9: recorded" || bad "F9 timer record: $(cat "$RD/telnet-wifi.last" 2>/dev/null)"
rm -f "$FK"/fam.*; tel_reap; export WLCP_TEL_MINUTES=60 WLCP_TEL_TICK=2
# pidin family without a parent column: sessions cannot be identified, they are NOT touched
tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
sleep 60 & SES1=$!; disown $SES1 2>/dev/null; echo "$SES1 $TP telnetd" > "$FK/fam.$SES1"; touch "$FK/nofam"
run telnet-wifi-off; rc_is 0; expect_out "sessions could not be identified (pidin family shows no parent column): not touched" "F9: no parent column: said so on the result line"
kill -0 $SES1 2>/dev/null && ok "F9: the session was left alone" || bad "F9: a process was killed without being identified"
kill $SES1 2>/dev/null; rm -f "$FK"/fam.* "$FK/nofam"
# kill: not found on the node (127) -> through ksh -c; fails altogether -> TELNET_WIFI_OFF_FAILED and the files stay
killrun() {   # MODE ARGS...: wlcp.sh with a kill function that fails like a missing executable (127) or like a failing one (1) for every signal except 0
    local rcv=$1; shift
    awk -v rcv="$rcv" '{ print } /^unset LD_PRELOAD$/ && !d { print "kill() { case \"$1\" in -0) command kill \"$@\" ;; *) return " rcv " ;; esac; }"; d=1 }' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp-kill.sh"
    WLCP_TEST_ROOT="$W/unit" $SH "$W/sd/wlcp/wlcp-kill.sh" "$@" > "$W/out" 2>&1; echo $? > "$W/rc"
}
if command -v ksh >/dev/null 2>&1; then
    tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
    killrun 127 telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (inetd pid $TP stopped" "F9: kill not found on the node: the stop goes through ksh -c kill"
    kill -0 "$TP" 2>/dev/null && bad "F9: inetd survived the ksh -c kill" || ok "F9: inetd ended through the fallback"
else echo "  skip F9 kill fallback (no ksh on this host)"; fi
tel_fakes; run telnet-wifi-on; rc_is 0; TP=$(cat "$RD/telnet-wifi.pid")
killrun 1 telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_FAILED (pid $TP does not end; files kept)" "F9: kill fails altogether: TELNET_WIFI_OFF_FAILED"
[ -e "$RD/telnet-wifi.on" ] && [ -e "$RD/telnet-wifi.pid" ] && kill -0 "$TP" 2>/dev/null && ok "F9: the files stay and the process is still there (the button can be pressed again)" || bad "F9: state after a failed kill"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE" "F9: a later off with a working kill ends it"
tel_reap
# port busy by something else
tel_fakes; touch "$FK/busytcp"; base=$(snap_unit)
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_PORT_BUSY" "port busy: refused"
[ ! -e "$FK/inetd.calls" ] && [ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/inetd-wifi.conf" ] && [ "$base" = "$(snap_unit)" ] && ok "port busy: nothing started or written" || bad "port busy left traces"
# no stock telnet line
tel_fakes; echo "ftp stream tcp nowait root /usr/sbin/ftpd ftpd" > "$W/unit/etc/inetd.conf"; echo "# telnet stream tcp nowait root /usr/sbin/telnetd in.telnetd" >> "$W/unit/etc/inetd.conf"
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_NO_STOCK_TELNET_LINE" "no stock telnet line: refused"
[ ! -e "$FK/inetd.calls" ] && [ ! -e "$RD/inetd-wifi.conf" ] && [ ! -e "$RD/telnet-wifi.on" ] && ok "no telnet line: nothing started" || bad "traces"
rm -f "$W/unit/etc/inetd.conf"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_STOCK_TELNET_LINE" "no inetd.conf at all: refused"
# the telnet line is found through the config file the running stock inetd was started with
tel_fakes; rm -f "$W/unit/etc/inetd.conf"; mkdir -p "$W/unit/mnt/app/x"
echo "telnet stream tcp nowait root /usr/sbin/telnetd telnetd -x" > "$W/unit/mnt/app/x/own.conf"; echo "100 usr/sbin/inetd /mnt/app/x/own.conf" > "$FK/pidin.extra"
run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_ON" "stock inetd's own config file used"
[ "$(cat "$RD/inetd-wifi.conf")" = "49152 stream tcp nowait root /usr/sbin/telnetd telnetd -x" ] && ok "same binary and arguments as the stock line" || bad "conf: $(cat "$RD/inetd-wifi.conf")"
run telnet-wifi-off; tel_reap
# telnetd binary missing
tel_fakes; rm "$W/unit/usr/sbin/telnetd"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_TELNETD" "telnetd binary missing: refused"
[ ! -e "$FK/inetd.calls" ] && ok "telnetd missing: nothing started" || bad "started"
# inetd started but the port does not listen
tel_fakes; touch "$FK/nolisten"; run telnet-wifi-on; rc_is 0; expect_out "RESULT=TELNET_WIFI_NOT_LISTENING" "not listening: reported"
sleep 0.2; ls "$FK"/proc.* >/dev/null 2>&1 && bad "the inetd that did not listen was left running" || ok "not listening: what was started is stopped again"
[ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/inetd-wifi.conf" ] && ok "not listening: files removed" || bad "files left"
# off: a foreign pid in the file is never killed
tel_fakes; mkdir -p "$RD"; sleep 30 & LP=$!; disown $LP
echo "$TELLINE" > "$RD/inetd-wifi.conf"; echo "$LP" > "$RD/telnet-wifi.pid"; echo on > "$RD/telnet-wifi.on"
echo "$LP usr/bin/sleep 30" >> "$FK/pidin.extra"
run telnet-wifi-off; rc_is 0; expect_out "RESULT=TELNET_WIFI_OFF_DONE (no process was stopped" "foreign pid: nothing stopped"
kill -0 $LP 2>/dev/null && ok "foreign process (other name) left running" || bad "foreign process killed"
[ ! -e "$RD/telnet-wifi.pid" ] && [ ! -e "$RD/telnet-wifi.on" ] && [ ! -e "$RD/inetd-wifi.conf" ] && ok "foreign pid: our files removed anyway" || bad "files left"
echo "$LP" > "$RD/telnet-wifi.pid"; echo on > "$RD/telnet-wifi.on"; echo "$LP usr/sbin/inetd /etc/inetd.conf" > "$FK/pidin.extra"
run telnet-wifi-off; kill -0 $LP 2>/dev/null && ok "an inetd with another config (the stock one) is left running" || bad "stock inetd killed"
echo "not-a-number" > "$RD/telnet-wifi.pid"; echo on > "$RD/telnet-wifi.on"; run telnet-wifi-off; rc_is 0; expect_out "no usable pid" "garbage pid file: nothing killed"
kill $LP 2>/dev/null
# logs-clear without the marker: leftovers of ours go
tel_fakes; mkdir -p "$RD"; echo "$TELLINE" > "$RD/inetd-wifi.conf"; echo 123 > "$RD/telnet-wifi.pid"
run logs-clear; rc_is 0; [ ! -e "$RD/inetd-wifi.conf" ] && [ ! -e "$RD/telnet-wifi.pid" ] && ok "logs-clear without marker: leftover config and pid file removed" || bad "leftovers stay"
# no pidin / netstat / inetd: refused, nothing written
tel_fakes; rm "$W/unit/usr/bin/netstat"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_NETSTAT" "no netstat: refused"
tel_fakes; rm "$W/unit/usr/sbin/inetd"; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_INETD" "no inetd: refused"
tel_fakes; dfset ram 500; run telnet-wifi-on; expect_out "RESULT=TELNET_WIFI_NO_RAM_SPACE" "ramdisk short of space: refused"
tel_reap
unset WLCP_WT_WAIT WLCP_TEL_POLLS WLCP_TEL_TICK WLCP_TEL_MINUTES; export WLCP_WT_TICK=0.02 WLCP_WT_LIM_PROBE=150


# ---- fw helpers: a fake pfctl and the stock pf.conf of the unit (with its load anchor lines), helpers to read what is live
PF="$W/pf"
export WLCP_FW_WATCH_INT=0.1 WLCP_FW_WATCH_WAIT=250
# the watcher (fw-watch) runs as a background job of the test shell: a fast interval, and every one ends before the next fake unit
fww_reap() {
    local p; p=$(cat "$RD/fw-watch.pid" 2>/dev/null)
    [ -n "$p" ] && kill "$p" 2>/dev/null
    for p in $(cat "$W/fww.pids" 2>/dev/null); do kill "$p" 2>/dev/null; done; rm -f "$W/fww.pids"; sleep 0.1
}
fww_pid() { local p; p=$(cat "$RD/fw-watch.pid" 2>/dev/null); [ -n "$p" ] && echo "$p" >> "$W/fww.pids"; echo "$p"; }
fww_alive() { local p; p=$(fww_pid); [ -n "$p" ] && kill -0 "$p" 2>/dev/null; }
# wait_grep FILE TEXT [SECONDS]: wait for a line with TEXT (fixed string)
wait_grep() { local i=0 m=$(( ${3:-20} * 10 )); while ! grep -qF -- "$2" "$1" 2>/dev/null && [ $i -lt $m ]; do sleep 0.1; i=$((i + 1)); done; grep -qF -- "$2" "$1" 2>/dev/null; }
wait_gone() { local i=0 m=$(( ${2:-20} * 10 )); while [ -e "$1" ] && [ $i -lt $m ]; do sleep 0.1; i=$((i + 1)); done; [ ! -e "$1" ]; }
fw_fakes() {   # a unit with the stock pf.conf live; $PF/current names the loaded file
    fww_reap; fresh_unit; rm -rf "$PF"; mkdir -p "$PF" "$W/unit/etc"
    cat > "$W/unit/etc/pf.conf" <<'PEOF'
# stock filter (test copy)
wlan_if = "uap0"
ext_if = "ppp0"
table <blacklist> persist
scrub in all
nat on $ext_if from ($wlan_if:network) to any -> ($ext_if)
pass quick on mmx0 all allow-opts
block in quick on $wlan_if from <blacklist> to any
pass in quick on $wlan_if proto udp from any port = bootpc to any port = bootp keep state (if-bound) allow-opts
block in quick on $wlan_if inet from ! ($wlan_if:network) to any
pass in quick on $wlan_if proto tcp from any to ($wlan_if) port = 49152 keep state (if-bound) allow-opts
pass in quick on $wlan_if proto tcp from any to ($wlan_if) port { 7500, 7501 } allow-opts
anchor "EXLAP" in on $wlan_if proto tcp from any to ($wlan_if) port = 25010
block in quick on $wlan_if from any to ($wlan_if)
pass in quick on $wlan_if from ($wlan_if:network) to ($wlan_if:network) keep state (if-bound) allow-opts
pass out quick on $wlan_if all keep state (if-bound) allow-opts
block in quick on $ext_if all
pass in quick on en0 proto tcp from any to (en0) port = 23 allow-opts
anchor "dns_data" out on $ext_if from ($ext_if) to any
load anchor dns_data from "/etc/pf.data.default"
anchor "wlan_data" in on $wlan_if from ($wlan_if:network) to any
load anchor wlan_data from "/etc/pf.data.default"
anchor "mmi_data" out on $ext_if from ($ext_if) to any
load anchor mmi_data from "/etc/pf.data.default"
PEOF
    echo "block return-icmp (host-unr) quick all" > "$W/unit/etc/pf.data.default"
    echo "$W/unit/etc/pf.conf" > "$PF/current"
    cat > "$W/unit/mnt/app/armle/sbin/pfctl" <<FEOF
#!/bin/sh
# fake pfctl: -sr, -sn, -nvf FILE, -f FILE, -a wlan_data -sr, -t blacklist -T show. "Parsing": macros replaced, block -> block
# drop, port lists expanded, nat lines only for -sn; knob port-names prints some ports by name (like /etc/services)
echo "\$*" >> "$PF/calls"
parse() {   # FILE MODE(rules|nat)
    grep -q SYNTAX_ERROR "\$1" && { echo "pfctl: syntax error in \$1" >&2; return 1; }
    awk -v mode="\$2" -v names="\`[ -e "$PF/port-names" ] && echo 1\`" '/^[ \t]*#/ || /^[ \t]*\$/ || /^[ \t]*load anchor / { next }
         /^[A-Za-z_][A-Za-z_0-9]* = / { v = \$3; gsub(/"/, "", v); mac["\\\$" \$1] = v; next }
         /^table / { next }
         { for (k in mac) gsub("\\\\" k, mac[k]); sub(/^block in /, "block drop in "); sub(/return-icmp \(host-unr\)/, "return-icmp(host-unr, port-unr)")
           if ((mode == "nat") != (\$1 == "nat")) next
           if (match(\$0, /port \{ [^}]* \}/)) { pre = substr(\$0, 1, RSTART - 1); post = substr(\$0, RSTART + RLENGTH)
               lst = substr(\$0, RSTART + 7, RLENGTH - 9); n = split(lst, p, /, */)
               for (i = 1; i <= n; i++) out(pre "port = " p[i] post); next }
           out(\$0) }
         function out(s) { if (names) { sub(/port = 7001 /, "port = afs3-callback ", s); sub(/port = 5353 /, "port = mdns ", s); sub(/port = 23 /, "port = telnet ", s) } print s }' "\$1"
}
cur=\`cat "$PF/current"\`
case "\$1" in
-sr) parse "\$cur" rules ;;
-sn) parse "\$cur" nat; [ -e "$PF/nat-changed" ] && case "\`cat "$PF/current-src" 2>/dev/null\`" in */ramdisk/*) echo "nat on uap0 from any to any -> (ppp0)" ;; esac; true ;;
-nvf) case "\$2" in */ramdisk/*) [ -e "$PF/reject-new" ] && { echo "pfctl: rules rejected" >&2; exit 1; } ;; esac
      # like the unit (2026-11-22): macros, then the NAT/rdr rules, the filter rules, then the rules of each "load anchor" line
      # (its "Loading anchor" line on stderr); PF_MAINONLY=1 (test helpers): the main ruleset only
      echo 'wlan_if = "uap0"'; parse "\$2" nat || exit 1
      case "\$2" in */ramdisk/*) [ -e "$PF/nat-new" ] && echo "nat on uap0 from any to any -> (ppp0)" ;; esac
      if [ -e "$PF/truncate-new" ] && case "\$2" in */ramdisk/*) true ;; *) false ;; esac; then parse "\$2" rules | sed '\$d'
      else parse "\$2" rules || exit 1; fi
      [ -n "\$PF_MAINONLY" ] && exit 0
      awk '/^load anchor / { f = \$5; gsub(/"/, "", f); print \$3, f }' "\$2" | while read an af; do
          printf '\nLoading anchor %s from %s\n' "\$an" "\$af" >&2
          [ -e "$PF/anchor-extra" ] && echo "pass in quick on uap0 all"
          case "\$2" in */ramdisk/*) [ -e "$PF/anchor-extra-new" ] && echo "pass in quick on uap0 all" ;; esac
          parse "$W/unit\$af" rules || exit 1
      done || exit 1 ;;
-f) [ -e "$PF/fail-load-all" ] && { echo "pfctl: load failed" >&2; exit 1; }
    case "\$2" in */ramdisk/*) [ -e "$PF/fail-load" ] && { echo "pfctl: load failed" >&2; exit 1; }
                               [ -e "$PF/ignore-load" ] && exit 0 ;; esac
    parse "\$2" rules > /dev/null || exit 1
    cp "\$2" "$PF/loaded-\$\$" && echo "$PF/loaded-\$\$" > "$PF/current" && echo "\$2" > "$PF/current-src" ;;
-a) echo "block return-icmp (host-unr) quick all" ;;
-t) cat "$PF/blacklist" 2>/dev/null; true ;;
*) echo "fake pfctl: unexpected \$*" >&2; exit 2 ;;
esac
FEOF
    chmod 755 "$W/unit/mnt/app/armle/sbin/pfctl"
}
pf_loads() { grep -c '^-f ' "$PF/calls" 2>/dev/null || true; }
pf_live() { sh "$W/unit/mnt/app/armle/sbin/pfctl" -sr 2>/dev/null; }
pf_stock() { PF_MAINONLY=1 sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$W/unit/etc/pf.conf" 2>/dev/null | awk '$1 == "pass" || $1 == "block" || $1 == "anchor" || $1 == "scrub"'; }
# our block: TCP 5000 5001 6030 6031 7001 and UDP 5353 6020 7010 7070-7075 for IPv4 and IPv6 (port lists expanded) + 2 mDNS groups
NRULES=30
L5000="pass in quick on uap0 inet proto tcp from (uap0:network) to (uap0) port = 5000 allow-opts"
BLK="block drop in quick on uap0 from any to (uap0)"
fw_bases() {   # pf.mlan0.conf / pf.ecm0.conf: other uplinks (other filter lines); pf.ppp0.conf: the filter of pf.conf with other NAT rules
    sed -e 's/^ext_if = "ppp0"/ext_if = "mlan0"/' "$W/unit/etc/pf.conf" > "$W/unit/etc/pf.mlan0.conf"
    sed -e 's/^ext_if = "ppp0"/ext_if = "ecm0"/' "$W/unit/etc/pf.conf" > "$W/unit/etc/pf.ecm0.conf"
    awk '{ print } /^nat on / { print "nat on ecm0 from ($wlan_if:network) to any -> (ecm0)" }' "$W/unit/etc/pf.conf" > "$W/unit/etc/pf.ppp0.conf"
}
pf_nat() { sh "$W/unit/mnt/app/armle/sbin/pfctl" -sn 2>/dev/null; }
pf_reload() { echo "$1" > "$PF/current"; echo "$1" > "$PF/current-src"; }   # what the connectionmanager does: a base file loaded
pf_base_nat() { PF_MAINONLY=1 sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$1" 2>/dev/null | awk '$1 == "nat" || $1 == "rdr" || $1 == "binat"'; }
pf_base_rules() { PF_MAINONLY=1 sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$1" 2>/dev/null | awk '$1 == "pass" || $1 == "block" || $1 == "anchor" || $1 == "scrub"'; }
# live = BASE + $NRULES pass rules directly above the uap0 block line, nothing else
pf_is_open_on() {
    pf_base_rules "$1" > "$W/b.txt"; pf_live > "$W/l.txt"
    awk -v b="$BLK" -v k=$NRULES 'NR == FNR { s[++n] = $0; next } { l[++m] = $0 } END { i = 1; while (s[i] == l[i]) i++; if (s[i] != b) exit 1; for (j = i; j < i + k; j++) if (l[j] !~ /^pass in quick on uap0 /) exit 1; if (l[i + k] != b || m != n + k) exit 1; for (j = i; j <= n; j++) if (s[j] != l[j + k]) exit 1 }' "$W/b.txt" "$W/l.txt"
}

section rx "wlcp-guard: start order, empty preload, restart backoff, crash latch, stop file, kill switches, reset, mdnsd, pairing backup; the receiver end to end"
GR="$W/guard-run.sh"
wait_grep() { local i=0 m=$(( ${3:-20} * 10 )); while ! grep -qF -- "$2" "$1" 2>/dev/null && [ $i -lt $m ]; do sleep 0.1; i=$((i + 1)); done; grep -qF -- "$2" "$1" 2>/dev/null; }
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
    cp "$W/../fake-wlcpd" "$U/wlcp/bt/wlcpd"; cp "$W/../fake-rxd" "$U/wlcp/bt/airplayd"; cp "$W/../fake-rxd" "$U/wlcp/bt/wlcp-bonjour"
    chmod 755 "$U/wlcp/bt/wlcpd" "$U/wlcp/bt/airplayd" "$U/wlcp/bt/wlcp-bonjour"
    for f in wlcpd airplayd wlcp-bonjour; do echo "# test" > "$U/wlcp/bt/$f.conf"; done
}
g_run() {   # start the guard as the wrapper does: detached, with a preload in the environment that must not reach anything
    ( cd "$W" && ( LD_PRELOAD=/lib/launcher-test.so WLCP_BTHOOK=bridge exec $SH "$GR" ) </dev/null >/dev/null 2>&1 & )
}
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }
pidof_d() { cat "$RD/$1.pid" 2>/dev/null; }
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

# start: wlcpd first, then airplayd and wlcp-bonjour; records, state, hint; nobody gets the preload
g_unit; mkguard; g_run
wait_grep "$GLOG" "wlcp-bonjour started" 10 && wait_file "$RD/wlcp-bonjour.pid" 5 && wait_grep "$RD/wlcp-guard.state" "wlcp-bonjour pid=" 5
GP=$(gpid); WDP=$(pidof_d wlcpd); APP=$(pidof_d airplayd); BJP=$(pidof_d wlcp-bonjour)
alive "$GP" && alive "$WDP" && alive "$APP" && alive "$BJP" && [ "$(cat "$RD/wlcpd.started")" = "$WDP" ] && [ "$(cat "$RD/airplayd.started")" = "$APP" ] && [ "$(cat "$RD/wlcp-bonjour.started")" = "$BJP" ] \
    && ok "guard: wlcpd, airplayd and wlcp-bonjour run; <name>.started = the daemon's own pid file" || bad "guard start: $(cat "$GLOG")"
[ "$(grep -o 'wlcpd started\|airplayd started\|wlcp-bonjour started' "$GLOG" | tr '\n' ' ')" = "wlcpd started airplayd started wlcp-bonjour started " ] && ok "  ... in the order wlcpd, airplayd, wlcp-bonjour" || bad "start order: $(cat "$GLOG")"
grep -q "^pid=$WDP preload=\[\] preload_set=\[\] hook=\[\] conf=$RD/run/wlcpd.conf\$" "$WDREC/env" && grep -q "^child preload=\[\] preload_set=\[\]\$" "$WDREC/env" \
    && grep -q "^name=airplayd pid=$APP preload=\[\] preload_set=\[\] hook=\[\] conf=$RD/run/airplayd.conf\$" "$WDREC/env-airplayd" \
    && grep -q "^name=wlcp-bonjour pid=$BJP preload=\[\] preload_set=\[\] hook=\[\] conf=$RD/run/wlcp-bonjour.conf\$" "$WDREC/env-wlcp-bonjour" \
    && ok "guard started with LD_PRELOAD and WLCP_BTHOOK set: no daemon (nor a child of wlcpd) sees either" || bad "children environment: $(cat "$WDREC"/env*)"
wait_file "$W/mdnsd.env" 5; sleep 1.2
[ "$(cat "$W/mdnsd.env" 2>/dev/null)" = "iface=uap0 probe=0 preload=[]" ] && grep -q "mdnsd started for the hotspot (uap0; none was running, no dio_manager, receiver listening for" "$GLOG" && [ -d "$W/mdnsd-run" ] \
    && [ "$(grep -c 'mdnsd started' "$GLOG")" = 1 ] && ok "guard: mdnsd started once for the hotspot as the factory does (uap0, probe count 0, no preload); a live pid file means no second one" \
    || bad "mdnsd: $(cat "$W/mdnsd.env" 2>/dev/null) / $(grep mdnsd "$GLOG")"
[ "$(cat "$W/sysctl.w" 2>/dev/null)" = "kern.sbmax=1048576" ] && grep -q "kern.sbmax: 262144 raised to 1048576" "$GLOG" \
    && ok "guard: kern.sbmax below 1 MB is raised once at the start (airplayd's audio receive buffers)" || bad "sbmax: $(cat "$W/sysctl.w" 2>/dev/null) / $(grep sbmax "$GLOG")"
# mdnsd rules (car 2026-11-22): never next to dio_manager or another mdnsd; after a yield 3 rounds after dio_manager and every mdnsd are gone (or 3 rounds after listening when dio_manager was never seen), then wlcp-bonjour again
procs() { echo "$1" > "$W/procs.new" && mv -f "$W/procs.new" "$W/procs"; }
procs "4242 eso/bin/apps/dio_manager"; sleep 0.3; md_kill
wait_grep "$GLOG" "but dio_manager does (wired session or its end): not started now" 5; sleep 0.5
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 1 ] && [ "$(wc -l < "$W/mdnsd.env")" -eq 1 ] \
    && ok "guard: no mdnsd while dio_manager runs (one log line)" || bad "mdnsd next to dio_manager: $(grep mdnsd "$GLOG")"
procs "4242 eso/bin/apps/dio_manager
4243 usr/sbin/mdnsd"; sleep 0.2; procs "4243 usr/sbin/mdnsd"; sleep 0.6
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 1 ] && ok "guard: no second mdnsd while another process named mdnsd runs (no pid file)" || bad "mdnsd next to another: $(grep mdnsd "$GLOG")"
BJ0=$(pidof_d wlcp-bonjour); rm -f "$W/procs"
wait_grep "$GLOG" "wlcp-bonjour pid $BJ0 stopped (mdnsd started: register again in the new daemon)" 5 && wait_grep "$GLOG" "wlcp-bonjour started" 5
i=0; while { [ -z "$(pidof_d wlcp-bonjour)" ] || [ "$(pidof_d wlcp-bonjour)" = "$BJ0" ]; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
BJP=$(pidof_d wlcp-bonjour)
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 2 ] && ! alive "$BJ0" && alive "$BJP" && [ "$BJP" != "$BJ0" ] \
    && ok "  ... alone again: mdnsd started and wlcp-bonjour restarted to register in it" || bad "mdnsd + bonjour restart: $(grep -e mdnsd -e bonjour "$GLOG")"
echo yielded > "$WDREC/state-airplayd"; wait_grep "$GLOG" "receiver state yielded" 5; md_kill; sleep 0.4
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 2 ] && ok "guard: no mdnsd while airplayd has yielded to the cable" || bad "mdnsd while yielded: $(grep mdnsd "$GLOG")"
echo listening > "$WDREC/state-airplayd"; wait_grep "$GLOG" "listens (receiver state listening)" 5
i=0; while [ "$(grep -c 'mdnsd started for' "$GLOG")" != 3 ] && [ $i -lt 60 ]; do sleep 0.1; i=$((i + 1)); done
grep -q "mdnsd started for the hotspot (uap0; none was running, no dio_manager, receiver listening for [3-9] s)" "$GLOG" \
    && ok "  ... dio_manager never seen in the episode: MDNSD_QUIET (3) rounds after listening again (not at once)" || bad "mdnsd after the quiet time: $(grep mdnsd "$GLOG")"
BJ1=$(pidof_d wlcp-bonjour); wait_grep "$GLOG" "wlcp-bonjour pid $BJ1 stopped (mdnsd started" 5
i=0; while { [ -z "$(pidof_d wlcp-bonjour)" ] || [ "$(pidof_d wlcp-bonjour)" = "$BJ1" ]; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
# yield with dio_manager running: nothing while it runs (listening again meanwhile), nothing while the list is unknown, then 3 rounds after it is gone
procs "4242 eso/bin/apps/dio_manager"; md_kill; echo yielded > "$WDREC/state-airplayd"; sleep 0.6
echo listening > "$WDREC/state-airplayd"; sleep 1.2
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 3 ] && ok "mdnsd: after a yield, listening again but dio_manager still runs: no start (not after a fixed time)" || bad "mdnsd with dio_manager after the yield: $(grep mdnsd "$GLOG")"
echo fail > "$W/pidin-mode"; procs "4243 usr/sbin/mdnsd"; sleep 0.8
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 3 ] && ! grep -q "every mdnsd are gone after the cable" "$GLOG" && ok "  ... dio_manager gone but the process list unknown (pidin fails): no start" || bad "mdnsd with unknown list: $(grep mdnsd "$GLOG")"
rm -f "$W/pidin-mode"; sleep 0.8
[ "$(grep -c 'mdnsd started for' "$GLOG")" = 3 ] && ! grep -q "every mdnsd are gone after the cable" "$GLOG" && ok "  ... dio_manager gone, but its mdnsd still runs (no pid file): no start" || bad "mdnsd next to the factory one after the cable: $(grep mdnsd "$GLOG")"
rm -f "$W/procs"; i=0; while [ "$(grep -c 'mdnsd started for' "$GLOG")" != 4 ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
TG=$(sed -n 's/^\[t=\([0-9]*\)\] mdnsd: dio_manager and every mdnsd are gone after the cable.*/\1/p' "$GLOG" | tail -1); TS=$(sed -n 's/^\[t=\([0-9]*\)\] mdnsd started for the hotspot.*/\1/p' "$GLOG" | tail -1)
[ -n "$TG" ] && [ -n "$TS" ] && [ $((TS - TG)) -ge 3 ] && [ $((TS - TG)) -le 8 ] && ok "  ... the list shows no dio_manager and no mdnsd: mdnsd starts MDNSD_QUIET (3) rounds after that round (gone at t=$TG, started at t=$TS)" || bad "mdnsd after dio_manager went: gone t=$TG start t=$TS: $(grep mdnsd "$GLOG" | tail -3)"
BJ2=$(pidof_d wlcp-bonjour); wait_grep "$GLOG" "wlcp-bonjour pid $BJ2 stopped (mdnsd started" 5
i=0; while { [ -z "$(pidof_d wlcp-bonjour)" ] || [ "$(pidof_d wlcp-bonjour)" = "$BJ2" ]; } && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
rm -f "$WDREC/state-airplayd"; BJP=$(pidof_d wlcp-bonjour)
# pairing backup: a present identity gets its .bak copies while the receiver runs; a lost one comes back at the next guard start
mkdir -p "$P/pairing"; echo "11111111-2222-4333-8444-555555555555" > "$P/pairing/pi"; echo "seed-test" > "$P/pairing/ltsk"
wait_file "$P/pairing/ltsk.bak" 10; wait_file "$P/pairing/pi.bak" 5
[ "$(cat "$P/pairing/ltsk.bak" 2>/dev/null)" = "seed-test" ] && [ "$(cat "$P/pairing/pi.bak" 2>/dev/null)" = "11111111-2222-4333-8444-555555555555" ] \
    && [ ! -e "$P/pairing/ltsk.bak.new" ] && ls -l "$P/pairing/ltsk.bak" | grep -q '^-rw-------' && ls -l "$P/pairing/pi.bak" | grep -q '^-rw-r--r--' \
    && ok "guard: pairing identity copied to ltsk.bak (0600) and pi.bak (0644)" || bad "pairing backup: $(ls -l "$P/pairing" 2>&1)"
echo "peer-test" > "$P/pairing/peers"; wait_file "$P/pairing/peers.bak" 10
echo "seed-test-2" > "$P/pairing/ltsk"; i=0; while [ "$(cat "$P/pairing/ltsk.bak" 2>/dev/null)" != "seed-test-2" ] && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
[ "$(cat "$P/pairing/ltsk.bak")" = "seed-test-2" ] && [ "$(cat "$P/pairing/pi.bak")" = "11111111-2222-4333-8444-555555555555" ] && [ "$(cat "$P/pairing/peers.bak" 2>/dev/null)" = "peer-test" ] \
    && ok "  ... the copies follow a changed identity (ltsk.bak and pi.bak together), peers.bak written" || bad "pairing backup refresh: $(ls -l "$P/pairing" 2>&1)"
[ "$(cat "$RD/hmi-hint" 2>/dev/null)" = "hotspot=want" ] && [ ! -e "$RD/hmi/session" ] && grep -q "^guard=running pid=$GP" "$RD/wlcp-guard.state" && grep -q "^airplayd pid=$APP starts=1 latched=no missing=no\$" "$RD/wlcp-guard.state" \
    && ok "guard: hint file hotspot=want for airplayd (the guard never writes the HMI session file); state file" || bad "hint/state: $(cat "$RD/wlcp-guard.state")"
# a second guard is refused
$SH "$GR" </dev/null >/dev/null 2>&1; [ "$(gpid)" = "$GP" ] && grep -q "another guard runs (pid $GP)" "$GLOG" && ok "one instance: a second guard ends at once" || bad "second guard"
# restart: wlcpd killed -> started again after 1 round
kill -9 "$WDP"; wait_grep "$GLOG" "wlcpd pid $WDP ended" 5 && wait_grep "$RD/wlcp-guard.state" "wlcpd pid=" 5; sleep 0.3; WDP2=$(cat "$RD/wlcpd.started")
[ -n "$WDP2" ] && [ "$WDP2" != "$WDP" ] && alive "$WDP2" && grep -q "wlcpd pid $WDP ended (exit status [0-9]*, after [0-9]* s; 1 ends within 600 s): restart in 1 s" "$GLOG" && alive "$APP" && alive "$BJP" \
    && ok "a daemon that ends is started again (restart in 1 s), the others untouched" || bad "restart: $(tail -3 "$GLOG")"
# kill switch RECEIVER_DISABLED: airplayd and wlcp-bonjour stop, wlcpd stays; removed: they start again
touch "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "airplayd pid $APP stopped (RECEIVER_DISABLED)" 10; sleep 0.3
! alive "$APP" && ! alive "$BJP" && alive "$WDP2" && [ ! -e "$RD/hmi-hint" ] && [ ! -e "$RD/airplayd.pid" ] && grep -q "^receiver=disabled" "$RD/wlcp-guard.state" \
    && ok "RECEIVER_DISABLED: airplayd and wlcp-bonjour stopped, wlcpd runs, hint gone" || bad "receiver kill switch: $(tail -4 "$GLOG")"
sleep 0.5; [ -z "$(pidof_d airplayd)" ] && ok "  ... and they are not started again while it exists" || bad "restarted despite RECEIVER_DISABLED"
rm -f "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "RECEIVER_DISABLED is gone" 5 && wait_file "$RD/wlcp-bonjour.pid" 5; APP=$(pidof_d airplayd); BJP=$(pidof_d wlcp-bonjour)
alive "$APP" && alive "$BJP" && [ "$(cat "$RD/hmi-hint")" = "hotspot=want" ] && ok "  ... removed: both run again, hint back" || bad "after RECEIVER_DISABLED"
# stop file: everything stops, the guard ends and cleans up
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
! alive "$GP" && ! alive "$WDP2" && ! alive "$APP" && ! alive "$BJP" && [ ! -e "$RD/wlcp-guard.pid" ] && [ ! -e "$RD/wlcp-guard.stop" ] && [ ! -e "$RD/hmi-hint" ] \
    && grep -q "^guard=stopped" "$RD/wlcp-guard.state" && [ ! -e "$RD/wlcpd.started" ] && [ ! -e "$RD/airplayd.pid" ] \
    && ok "stop file: the three daemons stopped (SIGTERM), the guard ended, pid file, stop file and hint gone" || bad "stop file: $(tail -5 "$GLOG")"
# a lost identity (ltsk gone, pi damaged to empty) comes back from the .bak copies at the next guard start, before airplayd runs
rm -f "$P/pairing/ltsk" "$P/pairing/peers"; : > "$P/pairing/pi"; echo 2097152 > "$W/sbmax"; rm -f "$W/sysctl.w"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10
[ "$(cat "$P/pairing/ltsk" 2>/dev/null)" = "seed-test-2" ] && [ "$(cat "$P/pairing/pi" 2>/dev/null)" = "11111111-2222-4333-8444-555555555555" ] \
    && [ "$(cat "$P/pairing/peers" 2>/dev/null)" = "peer-test" ] && grep -q "pairing: ltsk or pi was missing, both restored from ltsk.bak and pi.bak" "$GLOG" \
    && [ "$(grep -n 'both restored from' "$GLOG" | tail -1 | cut -d: -f1)" -lt "$(grep -n 'airplayd started' "$GLOG" | tail -1 | cut -d: -f1)" ] \
    && ok "guard: lost ltsk, empty pi and lost peers restored as one set before airplayd starts" || bad "pairing restore: $(grep pairing "$GLOG")"
[ ! -e "$W/sysctl.w" ] && ok "  ... kern.sbmax already 2 MB: left as it is" || bad "sbmax written although high enough"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
# ENABLED gone (bt-remove deletes it first): the same
g_unit; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid)
rm -f "$P/ENABLED"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
! alive "$GP" && [ -z "$(cat "$WDREC/pids" | while read p; do kill -0 $p 2>/dev/null && echo $p; done)" ] && grep -q "guard stopping: no ENABLED marker" "$GLOG" \
    && ok "ENABLED deleted: the guard stops every daemon and ends" || bad "ENABLED: $(tail -3 "$GLOG")"
for k in BT_DISABLED AID; do
    g_unit; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid)
    case $k in BT_DISABLED) touch "$P/BT_DISABLED" ;; AID) mkdir -p "$W/unit/mnt/persist/pmcp"; touch "$W/unit/mnt/persist/pmcp/DISABLED" ;; esac
    wait_grep "$GLOG" "guard ended" 10; ! alive "$GP" && ok "kill switch $k: the guard stops everything and ends" || bad "kill switch $k"
    rm -rf "$W/unit/mnt/persist/pmcp"
done
# SIGTERM: the same; a daemon that ignores SIGTERM gets SIGKILL after STOPW rounds
g_unit; echo stubborn > "$WDREC/mode-airplayd"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd)
kill "$GP"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
! alive "$APP" && grep -q "airplayd pid $APP stopped (SIGTERM): SIGKILL after 8 s" "$GLOG" && grep -q "wlcp-bonjour pid [0-9]* stopped (SIGTERM): ended after SIGTERM" "$GLOG" \
    && [ ! -e "$RD/airplayd.pid" ] && ok "SIGTERM to the guard: daemons stopped; one that ignores SIGTERM gets SIGKILL, its stale pid file removed" || bad "stubborn: $(tail -5 "$GLOG")"
rm -f "$WDREC/mode-airplayd"
# backoff 1, 2, 4, 8 and the latch at the 5th end within the window; the other daemons stay
g_unit; echo fail > "$WDREC/mode-airplayd"; mkguard; g_run
wait_grep "$GLOG" "LATCHED: airplayd" 20; GP=$(gpid)
[ "$(grep -o 'airplayd pid [0-9]* ended .*: restart in [0-9]* s' "$GLOG" | sed 's/.*restart in //' | tr '\n' ' ')" = "1 s 2 s 4 s 8 s " ] && ok "backoff of a daemon that ends at once: 1, 2, 4, 8 s" || bad "backoff: $(grep airplayd "$GLOG")"
grep -q "LATCHED: airplayd ended 5 times within 600 s (the last one pid [0-9]*, exit status 3, after [0-9]* s): it is not started again until the button WL Reset Wireless CarPlay, the HMI reset request or the next boot" "$GLOG" \
    && ok "crash latch: 5 ends within 10 minutes -> airplayd stays stopped, one clear log line (exit status 3)" || bad "latch line: $(grep LATCH "$GLOG")"
sleep 1; [ "$(wc -l < "$WDREC/env-airplayd" | tr -d ' ')" = 5 ] && grep -q "^airplayd pid=none starts=5 latched=yes" "$RD/wlcp-guard.state" && alive "$(pidof_d wlcpd)" && alive "$(pidof_d wlcp-bonjour)" \
    && ok "  ... no 6th start; state latched=yes; wlcpd and wlcp-bonjour unaffected" || bad "after latch: $(wc -l < "$WDREC/env-airplayd") starts, $(cat "$RD/wlcp-guard.state")"
# reset through the request file (the HMI package's path): latch cleared, HMI session file deleted, all three new, answer file
rm -f "$WDREC/mode-airplayd"; mkdir -p "$RD/hmi"; echo "v=1" > "$RD/hmi/session"; WDP=$(pidof_d wlcpd); BJP=$(pidof_d wlcp-bonjour)
sleep 300 & SENT=$!     # stands in for btstack: never signalled
{ echo v=1; echo seq=4711; echo from=hmi; } > "$RD/reset.request.new"; mv "$RD/reset.request.new" "$RD/reset.request"
wait_grep "$GLOG" "reset done (seq 4711)" 10; wait_file "$RD/airplayd.pid" 5
[ "$(tr '\n' ' ' < "$RD/reset.result")" = "v=1 seq=4711 result=ok started=wlcpd,airplayd,wlcp-bonjour receiver=enabled " ] && [ ! -e "$RD/reset.request" ] && [ ! -e "$RD/hmi/session" ] \
    && ! alive "$WDP" && ! alive "$BJP" && alive "$(pidof_d wlcpd)" && alive "$(pidof_d airplayd)" && alive "$(pidof_d wlcp-bonjour)" && alive "$SENT" && alive "$GP" \
    && grep -q "^airplayd pid=[0-9]* starts=6 latched=no" "$RD/wlcp-guard.state" \
    && ok "reset request: the three daemons stopped and started again, latch cleared, HMI session deleted, answer file; nothing else signalled" || bad "reset: $(cat "$RD/reset.result" 2>/dev/null) $(tail -4 "$GLOG")"
grep -q "reset requested (from hmi, seq 4711)" "$GLOG" && ok "  ... logged with its origin" || bad "reset log"
kill $SENT 2>/dev/null
# a missing daemon: said once, the others run
g_reap; rm -f "$U/wlcp/bt/wlcp-bonjour" "$RD"/*.pid "$GLOG"; g_run; wait_grep "$GLOG" "airplayd started" 10; sleep 0.5
[ "$(nlines "$GLOG" 'wlcp-bonjour: not installed or not readable')" = 1 ] && grep -q "missing=yes" "$RD/wlcp-guard.state" && ok "a daemon file missing: logged once, the others run" || bad "missing daemon: $(cat "$GLOG")"
# backoff cap and its reset after a stable run (short constants)
g_reap; g_unit; echo fail > "$WDREC/mode-wlcp-bonjour"; mkguard -e "s#^BMAX=.*#BMAX=4#" -e "s#^LATCH_N=.*#LATCH_N=7#"; g_run
wait_grep "$GLOG" "LATCHED: wlcp-bonjour ended 7 times" 20
[ "$(grep -o 'wlcp-bonjour pid [0-9]* ended .*: restart in [0-9]* s' "$GLOG" | sed 's/.*restart in //' | tr '\n' ' ')" = "1 s 2 s 4 s 4 s 4 s 4 s " ] && ok "backoff capped at BMAX (60 s on the unit; 4 here)" || bad "backoff cap: $(grep bonjour "$GLOG")"
# log cap: the log becomes .1 at GCAP bytes, two files at most
g_reap; g_unit; echo fail > "$WDREC/mode-airplayd"; mkguard -e "s#^GCAP=.*#GCAP=600#" -e "s#^LATCH_N=.*#LATCH_N=40#" -e "s#^BMAX=.*#BMAX=1#"; g_run
wait_file "$GLOG.1" 20; sleep 1
[ -e "$GLOG.1" ] && [ "$(size_of "$GLOG")" -lt 1200 ] && [ "$(size_of "$GLOG.1")" -lt 1200 ] && [ "$(ls "$LG" | grep -c '^wlcp-guard.log')" = 2 ] && ok "guard log: rotated to wlcp-guard.log.1 at the cap, two files at most" || bad "log cap: $(ls -l "$LG")"
g_reap
# the guard's logs (2026-11-28): wlcp-guard.log in /mnt/ota/wlcp/logs, 32 KB then .1; only while log-space-ok exists, which the guard keeps
# by df at its start and every LSPACE_T rounds (1024 KB free; an unreadable df = no room)
grep -q '^LOGD=/mnt/ota/wlcp/logs$' "$R/unit/wlcp-guard.sh" && grep -q '^GL=$LOGD/wlcp-guard.log$' "$R/unit/wlcp-guard.sh" && grep -q '^GCAP=32768$' "$R/unit/wlcp-guard.sh" \
    && grep -q '^LOGOK=$R/log-space-ok$' "$R/unit/wlcp-guard.sh" && grep -q '^LFLOOR=1024$' "$R/unit/wlcp-guard.sh" && grep -q '^DFB=df$' "$R/unit/wlcp-guard.sh" \
    && ok "guard: its log in /mnt/ota/wlcp/logs (32 KB, then .1), the marker /ramdisk/wlcp/log-space-ok, floor 1024 KB, df" || bad "guard log settings"
g_unit; rm -rf "$LG"; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
[ -d "$LG" ] && [ -e "$RD/log-space-ok" ] && [ -s "$GLOG" ] && ok "guard with room: makes /mnt/ota/wlcp/logs, writes log-space-ok, logs" || bad "guard log-space-ok: $(ls "$RD")"
g_reap; g_unit; mkdir -p "$LG"; head -c 32768 /dev/zero > "$GLOG"; echo old > "$GLOG.1"; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
[ "$(size_of "$GLOG.1")" = 32768 ] && [ "$(size_of "$GLOG")" -lt 32768 ] && grep -q "wlcpd started" "$GLOG" && ok "guard log at 32 KB: becomes wlcp-guard.log.1 (the older copy replaced), new lines in a new wlcp-guard.log" || bad "guard 32 KB rotation: $(ls -l "$LG")"
g_reap; g_unit; dfset ota 1023; rm -rf "$LG"; touch "$RD/log-space-ok"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.5
alive "$(gpid)" && alive "$(pidof_d airplayd)" && [ ! -e "$RD/log-space-ok" ] && [ ! -e "$GLOG" ] \
    && ok "guard with 1023 KB free on /mnt/ota: log-space-ok removed, no guard log line; the daemons run" || bad "guard low room: $(ls "$RD" "$LG")"
g_reap; g_unit; dfset ota garbage; touch "$RD/log-space-ok"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.5
[ ! -e "$RD/log-space-ok" ] && [ ! -e "$GLOG" ] && ok "guard with an unreadable df: no room (log-space-ok removed, no line)" || bad "guard df garbage: $(ls "$RD")"
# the check every LSPACE_T rounds (5 here): room gone -> marker gone, lines stop; room back -> marker back
g_reap; g_unit; mkguard -e "s#^LSPACE_T=.*#LSPACE_T=5#"; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10 && wait_file "$RD/log-space-ok" 5
dfset ota 500; wait_gone "$RD/log-space-ok" 10 && w1=ok || w1=no; n1=$(size_of "$GLOG"); kill -9 "$(pidof_d airplayd)" 2>/dev/null; sleep 1.5; n2=$(size_of "$GLOG")
dfset ota 100000; wait_file "$RD/log-space-ok" 10 && w2=ok || w2=no
[ $w1 = ok ] && [ "$n1" = "$n2" ] && [ $w2 = ok ] && ok "guard: the free space looked at again every LSPACE_T rounds: log-space-ok goes and comes back, no line while it is gone" || bad "guard LSPACE_T: $w1 $n1 $n2 $w2"
g_reap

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
diff -r "$W/../idref" "$P/identity" >/dev/null && [ "$(perms "$P/identity/wlcpd.conf")$(perms "$P/identity/airplayd.conf")$(perms "$P/identity/wlcp-bonjour.conf")" = "600600600" ] \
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
g_unit; grep -v '^device_id' "$W/../idref/wlcp-bonjour.conf" > "$P/identity/wlcp-bonjour.conf"; echo "secret = $TADDR" >> "$P/identity/airplayd.conf"
mkguard; g_run; wait_grep "$GLOG" "is malformed" 10; sleep 1
[ -z "$(pidof_d wlcpd)" ] && [ -z "$(pidof_d airplayd)" ] && grep -q "is malformed (bad .*airplayd.conf:line6.*wlcp-bonjour.conf:device_id" "$GLOG" && [ "$(nlines "$GLOG" "is malformed")" = 1 ] && ! grep -q "$TADDR\|$TDEV" "$GLOG" \
    && ok "guard: a malformed identity (an unknown key, a missing device_id): nothing started, one line naming file and key, no value" || bad "malformed identity: $(tail -3 "$GLOG")"
g_reap
# the car check of the bridge library's address against an existing identity: same / reversed / different, once per guard start
for c in "02:00:00:00:00:01:same" "01:00:00:00:00:02:reversed" "02:00:00:00:00:99:different"; do
    g_unit; echo "${c%:*}" > "$P/bt-local-addr"; mkguard; g_run; wait_grep "$GLOG" "bt-local-addr vs identity bt_addr" 10; sleep 0.5
    [ "$(nlines "$GLOG" "bt-local-addr vs identity bt_addr: ${c##*:}\$")" = 1 ] && [ "$(nlines "$GLOG" "bt-local-addr vs identity")" = 1 ] && diff -r "$W/../idref" "$P/identity" >/dev/null \
        && ! grep -q "${c%:*}\|$TADDR" "$GLOG" && ok "guard: an existing identity, bt-local-addr ${c##*:}: one line '${c##*:}', identity kept, no value logged" || bad "address check ${c##*:}: $(grep 'vs identity' "$GLOG")"
    g_reap
done
mkifc() { if [ -n "$1" ]; then printf '#!/bin/sh\n[ "$1" = mlan0 ] || exit 1\necho "mlan0: flags=8843<UP,BROADCAST,RUNNING> mtu 1500"\necho "\taddress: %s"\n' "$1" > "$W/fake-ifconfig"; chmod 755 "$W/fake-ifconfig"; else rm -f "$W/fake-ifconfig"; fi; }
# bt_addr/bt_id are the unit's own address: a made-up one (earlier cards) is set to it once, only when bt-local-addr and the
# Wi-Fi chip (mlan0 - 1) agree (user decision 2026-12-11 23:55)
setbt() { sed -i.x -e "s/^bt_addr = .*/bt_addr = $1/" "$P/identity/wlcpd.conf"; sed -i.x -e "s/^bt_id = .*/bt_id = $1/" "$P/identity/airplayd.conf"; rm -f "$P/identity"/*.x; }
for v in "02:57:4C:43:50:01" "02:00:00:00:00:77"; do
    g_unit; echo "$TADDR" > "$P/bt-local-addr"; setbt "$v"; mkifc 02:00:00:00:00:02; mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10
    diff -r "$W/../idref" "$P/identity" >/dev/null && [ "$(nlines "$GLOG" "bt_addr and bt_id set to the unit's Bluetooth address")" = 1 ] && ! grep -q "$v\|$TADDR" "$GLOG" \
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
diff -r "$W/../idref" "$P/identity" >/dev/null && ! grep -q "set to the unit" "$GLOG" && ok "  ... an identity on the unit's address is left alone" || bad "real identity touched"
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
diff -r "$W/../idref" "$P/identity" >/dev/null && grep -q "identity: made from the Wi-Fi chip address (mlan0 - 1; no usable" "$GLOG" && ! grep -q "$TADDR\|02:00:00:00:00:02" "$GLOG" \
    && ok "guard: no bt-local-addr after CHIP_WAIT rounds -> identity/ made from mlan0 - 1 (same bytes), its own line, no value" || bad "chip fallback: $(grep identity "$GLOG" | tail -3)"
g_reap
# no fallback without a readable chip address: still waiting
mkifc ""; g_unit; rm -rf "$P/identity" "$P/bt-local-addr"; mkguard -e "s#^CHIP_WAIT=.*#CHIP_WAIT=5#"; g_run; wait_grep "$GLOG" "identity: none yet" 10; sleep 1.5
[ ! -e "$P/identity" ] && [ -z "$(pidof_d wlcpd)" ] && [ "$(nlines "$GLOG" "identity: none yet")" = 1 ] && ok "guard: no bt-local-addr and no chip address: still waiting, one line" || bad "no chip: $(tail -3 "$GLOG")"
g_reap; mkifc ""
# recovery: identity/ deleted, the next start makes it again from bt-local-addr
g_unit; echo "$TADDR" > "$P/bt-local-addr"; rm -rf "$P/identity"
mkguard; g_run; wait_grep "$GLOG" "wlcp-bonjour started" 10; diff -r "$W/../idref" "$P/identity" >/dev/null && ok "recovery: identity/ deleted -> the guard makes it again from bt-local-addr" || bad "recovery"
g_reap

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
  echo 'g_ctl; DNSMASQ_BIN=$d/dnsmasq; SDISF=$d/sdis.conf; DA_WAIT=4; DA_INT=1; DA_TERMW=2; DA_VERW=3; DA_WATCH=2; DA_REDO=2'
  echo 'while read cmd; do case $cmd in rx|off|mac) M=$cmd ;; sw) : > $DA_OFF ;; nosw) rm -f $DA_OFF ;; up) DQ_FACT=1 $d/dnsmasq ;; sdis) $d/sdis ;; stop) da_finish ;;'
  echo '  sdisq) echo "dhcp-host=02:00:00:00:00:77,SDIS1,10.173.189.100" > $SDISF ;; race) : > $d/race ;; late) T=1000 ;; later) DA_LATER=1 ;; rst) echo 99998 > $DAR ;;'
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
        da_reap; rm -rf "$d"; mkdir -p "$d/p" "$d/r" "$d/dq"
        { echo '#!/bin/sh'; echo 'd='"$d"; echo '[ "$*" = "-p dnsmasq arg" ] || exit 9'; echo 'echo "     pid Arguments"'
          echo 'for f in $d/dq/*; do [ -f "$f" ] || continue; p=${f##*/}; kill -0 $p 2>/dev/null && echo "$p $(cat $f)"; done'
          echo '[ -f $d/ghost ] && { cat $d/ghost; rm -f $d/ghost; }; exit 0'; } > "$d/pidin"
        { echo '#!/bin/sh'; echo 'd='"$d"
          echo 'if [ -z "$DQ_FACT" ]; then n=$(cat $d/startn 2>/dev/null || echo 0); n=$((n + 1)); echo $n > $d/startn'
          echo '  echo "start $n preload=[${LD_PRELOAD:-}] hook=[${WLCP_BTHOOK:-}] args=[$*]" >> $d/starts; [ -e $d/fail$n ] && exit 2'
          echo '  if grep -qx dhcp-authoritative $d/sdis.conf 2>/dev/null; then echo "conf $n auth" >> $d/starts; else echo "conf $n plain" >> $d/starts; fi; fi'
          echo 'if [ -n "$DQ_STUB" ]; then sh -c "trap \"\" TERM; exec sleep 300" </dev/null >/dev/null 2>&1 & else sleep 300 </dev/null >/dev/null 2>&1 & fi'
          echo 'echo "/eso/bin/apps/dnsmasq${DQ_ARGS:+ $DQ_ARGS}" > $d/dq/$!; exit 0'; } > "$d/dnsmasq"
        { echo '#!/bin/sh'; echo 'd='"$d"; echo 'echo "dhcp-host=02:00:00:00:00:77,SDIS1,10.173.189.100" > $d/sdis.conf'
          echo 'for f in $d/dq/*; do [ -f "$f" ] && kill ${f##*/} 2>/dev/null; done; sleep 0.2; DQ_FACT=1 $d/dnsmasq'; } > "$d/sdis"
        chmod +x "$d/pidin" "$d/dnsmasq" "$d/sdis"
        [ "$2" = none ] || printf '%s' "$2" > "$d/sdis.conf"
        echo "leases" > "$d/leases"
        [ "$1" = none ] || DQ_FACT=1 DQ_ARGS=$1 DQ_STUB=${DA_STUB:-} "$d/dnsmasq"
    fi
    for n in ${DA_FAIL:-}; do : > "$d/fail$n"; done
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
da_case "" "" up - - -
[ ! -e "$W/da/starts" ] && [ "$(da_live)" = 2 ] && grep -q "2 processes run: left untouched" "$W/da/out" && ok "dnsmasq authoritative: two dnsmasq processes -> untouched" || bad "two: $(cat "$W/da/out")"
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
# ---- the settings app (hmi/APP-DESIGN.md 3.3): G1 wireless=off, G2 the guard's status file, G3 hotspot_start, G4 BT_CLIENT_ON,
# the peers backup with an empty peers file; DEFAULT OFF first: without /mnt/persist/wlcp/settings nothing of it acts
setf() { echo "$1" > "$P/settings.new" && mv -f "$P/settings.new" "$P/settings"; }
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

# ---- the receiver end to end: WL install, a unit start through the installed wrapper and the real guard, status, reset button, logs,
# a factory start, WL install over a running install, uninstall, orphans, the rescue card
rx_unit() { g_reap; wl_unit; id_put; }
rwrun() { mkguard; BT_GUARD=$GR bt_run; }    # the installed wrapper with the guard replaced by a short-round copy
SVC2="$W/wlcp-service2.sh"; python3 -I "$R/test/service_script.py" "$SVC2" "$S1" "$SZ"
svc2() {   # MODE: the service card script against this fake unit, card in $W/med
    rm -rf "$W/svc2" "$W/med"; mkdir -p "$W/svc2/net/rcc/dev/shmem" "$W/med"; ln -s "$W/unit" "$W/svc2/net/mmx"
    WLCP_SERVICE_TEST_ROOT="$W/svc2" WLCP_SERVICE_TEST_SLEEP=0 WLCP_SERVICE_TEST_DF="$WLCP_TEST_DF" WLCP_SERVICE_TEST_SHA1="$WLCP_TEST_SHA1" $SH "$SVC2" $1 HW "$W/med" > "$W/svc.out" 2>&1
    if [ "$1" = rescue ]; then WLCP_SERVICE_TEST_ROOT="$W/svc2" WLCP_SERVICE_TEST_SHA1="$WLCP_TEST_SHA1" $SH "$SVC2" save-log "$W/med" >> "$W/svc.out" 2>&1; fi
}
rx_unit; run wl-install; rc_is 0
run wl-reset; rc_is 1; expect_out "RESET_GUARD_NOT_RUNNING" "reset button without a running guard: refused"
new_start; o=$(BT_FAKE_WAIT=1 WPRE=/lib/launcher-test.so rwrun)
[ "$o" = "args=btstack 1 preload=$LIBU:/lib/launcher-test.so hook=bridge wd=listening" ] && ok "unit start: the guard's wlcpd listens BEFORE btstack starts; btstack gets the bridge library" || bad "unit start: $o"
wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); WDP=$(pidof_d wlcpd); APP=$(pidof_d airplayd); BJP=$(pidof_d wlcp-bonjour)
grep -q "wlcp-bt: wlcp-guard started; wlcpd pid $WDP listens" "$LG/bt-wrapper.log" && alive "$GP" && alive "$APP" && alive "$BJP" && ok "  ... wrapper log: guard started, wlcpd pid $WDP listens; airplayd and wlcp-bonjour run" || bad "rx start: $(cat "$LG/bt-wrapper.log")"
grep -q "preload_set=\[set\]" "$WDREC"/env* && bad "a daemon saw LD_PRELOAD: $(grep 'set\]' "$WDREC"/env*)" || ok "  ... no daemon saw LD_PRELOAD (the launcher's preload neither)"
run wl-status; expect_out "wlcp-guard state (/ramdisk/wlcp/wlcp-guard.state):" "WL status: guard state"; expect_out "airplayd pid=$APP starts=1 latched=no" "  ... airplayd line"
expect_out "wlcpd: running (pid file $WDP" "  ... wlcpd running"
expect_out "  settings: no file (the defaults" "WL status: no settings file named as the defaults"
{ echo v=1; echo seq=3; echo wireless=on; } > "$P/settings"; { echo v=1; echo writer=wlcpd; echo hb=5; echo state=connected; echo "name=Secret%20Phone"; echo err=-; } > "$RD/status"
{ echo v=1; echo n=2; echo lhmi=1; echo lseq=1; echo p0.bt=AA:AA:AA:AA:AA:01; echo p0.peer=abcd; echo p1.bt=AA:AA:AA:AA:AA:02; echo p1.peer=-; } > "$P/phones"
run wl-status; expect_out "settings (/mnt/persist/wlcp/settings): v=1 seq=3 wireless=on" "WL status: the settings file listed"
expect_out "status (/ramdisk/wlcp/status): v=1 writer=wlcpd hb=5 state=connected err=-" "WL status: the status file listed"
expect_out "phones (/mnt/persist/wlcp/phones): 2 phone(s), 1 with a CarPlay pairing (addresses not shown)" "WL status: the phones map counted"
! grep -q "Secret\|AA:AA" "$W/out" && ok "  ... neither the phone's name nor an address on the screen" || bad "wl-status shows a name or address"
expect_out "    Phone ..:02: CP no  BT ?" "WL status phones view: no name, no pairing, no bt-trusted (BT ?)"
expect_out "    Phone ..:01: CP no  BT ?" "  ... a pairing airplayd does not store: CP no"
grep -q "No phones known yet" "$W/out" && bad "phones view: empty line with phones" || ok "  ... no empty-view line with phones"
mkdir -p "$P/pairing"
{ echo "abcd 0011"; echo "ef01 2233"; echo "9999 4455"; } > "$P/pairing/peers"
{ echo v=1; echo n=4; echo lhmi=1; echo lseq=1; echo p0.bt=AA:AA:AA:AA:AA:01; echo p0.peer=abcd; echo p0.miss=2; echo "p0.name=Jan%E2%80%99s%20iPhone";
  echo p1.bt=AA:AA:AA:AA:AA:02; echo p1.peer=-; echo p2.bt=AA:AA:AA:AA:AA:03; echo p2.peer=ef01; echo p2.del=1; echo "p2.name=Ewa%27s";
  echo p3.bt=AA:AA:AA:AA:AA:04; echo p3.peer=ef01; echo p3.miss=5; } > "$P/phones"
{ echo v=1; echo hmi=5; echo seq=2; echo complete=1; echo default=04-aa-aa-aa-aa-aa; echo n=2; echo t0=aa:aa:aa:aa:aa:01; echo t1=AA:AA:AA:AA:AA:04; } > "$RD/bt-trusted"
run wl-status
expect_out "^    Phone ..:04: CP yes  BT yes  default  forget 3/3\$" "WL status phones view: newest first; reversed default; misses capped at 3/3"
expect_out "^    Ewa.s: CP yes  BT no  forget now (deleted in the car)\$" "  ... a deleted phone, the name decoded"
expect_out "^    Phone ..:02: CP no  BT no\$" "  ... no name, no pairing, not in the list"
expect_out "^    Jan?s iPhone: CP yes  BT yes  forget 2/3\$" "  ... non-ASCII shown as one ?"
expect_out "^    Other CarPlay pairings: 1\$" "  ... pairings no phone names"
expect_out "^    CarPlay 3, Bluetooth 2\$" "  ... the summary"
o1=$(grep -n "Phone ..:04" "$W/out" | cut -d: -f1); o2=$(grep -n "Jan?s iPhone" "$W/out" | cut -d: -f1)
[ -n "$o1" ] && [ -n "$o2" ] && [ "$o1" -lt "$o2" ] && ok "  ... newest entry first" || bad "phones view order"
! grep -q "AA:AA\|abcd\|ef01\|9999" "$W/out" && ok "  ... no address and no pairing identifier on the screen" || bad "phones view shows an address or identifier"
{ echo v=1; echo hmi=5; echo seq=3; echo complete=0; echo n=1; echo t0=AA:AA:AA:AA:AA:01; } > "$RD/bt-trusted"
run wl-status; expect_out "^    Jan?s iPhone: CP yes  BT ?  forget 2/3\$" "  ... a partial list: BT ?"
expect_out "^    CarPlay 3, Bluetooth ?\$" "  ... the summary without a list"
rm -f "$P/phones"; run wl-status; expect_out "^    No phones known yet\$" "  ... no phones file: no phones"; expect_out "^    Other CarPlay pairings: 3\$" "  ... every pairing is other"
rm -rf "$P/pairing" "$RD/bt-trusted"
rm -f "$P/settings" "$RD/status" "$P/phones"
run wl-reset; rc_is 0; expect_out "WLCP_RESET_OK" "reset button: WLCP_RESET_OK"; expect_out "result=ok started=wlcpd,airplayd,wlcp-bonjour" "  ... the guard's answer"
sleep 0.3; ! alive "$APP" && alive "$(pidof_d airplayd)" && alive "$GP" && grep -q "reset requested (from gem" "$GLOG" && ok "  ... receiver, wlcpd and Bonjour restarted by the guard (from gem); the guard stays" || bad "reset effect"
kill -9 $(pidof_d airplayd); echo fail > "$WDREC/mode-airplayd"; wait_grep "$GLOG" "LATCHED: airplayd" 20; rm -f "$WDREC/mode-airplayd"; sleep 0.2
run wl-status; expect_out "LATCHED (5 ends within 10 minutes, not started again): airplayd" "WL status: the latched daemon named"
run wl-reset; rc_is 0; sleep 0.3; alive "$(pidof_d airplayd)" && ok "reset button clears the latch: airplayd runs again" || bad "latch not cleared"
echo "[5] INFO airplayd line" >> "$LG/airplayd.log"; echo "[6] old" > "$LG/airplayd.log.old"; echo "[7] INFO bonjour line" >> "$LG/wlcp-bonjour.log"
run wl-logs-save; rc_is 0; LGF=$(ls "$U/wlcp/logs"/bt-*.txt | tail -1)
grep -q "^=== airplayd.log" "$LGF" && grep -q "^=== wlcp-bonjour.log" "$LGF" && grep -q "^=== wlcp-guard.log" "$LGF" && grep -q "^=== wlcp-guard.state" "$LGF" && grep -q "^--- wlcp-guard.pid: $GP\$" "$LGF" \
    && ok "WL save logs: airplayd, wlcp-bonjour and guard logs, the guard state and pid" || bad "saved log"
svc2 logs; [ -s "$W/med/WLCP_LOGS/logs-airplayd.log.txt" ] && [ -s "$W/med/WLCP_LOGS/logs-airplayd.log.old.txt" ] && [ -s "$W/med/WLCP_LOGS/logs-wlcp-guard.log.txt" ] \
    && [ -s "$W/med/WLCP_LOGS/ram-wlcp-guard.state.txt" ] && ! ls "$W/med/WLCP_LOGS" | grep -q 'conf' && ok "service card, mode logs: receiver and guard logs collected, no config" || bad "logs card: $(ls "$W/med/WLCP_LOGS")"
run logs-clear; rc_is 0
[ ! -e "$LG/airplayd.log" ] && [ ! -e "$LG/airplayd.log.old" ] && [ ! -e "$GLOG" ] && [ -e "$RD/wlcp-guard.pid" ] && [ -e "$RD/log-space-ok" ] && [ -e "$RD/wlcp-guard.state" ] && [ -e "$RD/airplayd.started" ] && alive "$GP" \
    && ok "logs-clear: receiver and guard logs gone; pid, state, .started files, log-space-ok and the running guard stay" || bad "logs-clear: $(ls "$RD" "$LG" | tr '\n' ' ')"
# a later start of this boot after the hooked-start limit (factory): the stop file ends the guard and all three daemons, btstack is not held up
echo 3 > "$RD/bt-count"
APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd); o=$(rwrun); case "$o" in "args=btstack 1 preload= hook= wd="*) ok "start after the limit of the boot: factory btstack at once" ;; *) bad "start after the limit: $o" ;; esac
i=0; while alive "$GP" && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
! alive "$GP" && ! alive "$APP" && ! alive "$WDP" && ok "  ... the guard stopped airplayd, wlcp-bonjour and wlcpd and ended" || bad "guard after the factory start"
# WL install over a RUNNING install: ENABLED first, the guard ends with its daemons before any file changes
new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd)
run wl-install; rc_is 0; expect_out "wlcp-guard pid $GP ended" "WL install while WL runs: the guard ends first"; sleep 0.2
! alive "$GP" && ! alive "$APP" && ! alive "$WDP" && grep -q "guard ended" "$GLOG" && is_installed && [ ! -e "$RD/airplayd.started" ] \
    && ok "  ... guard and daemons gone before the files were replaced; installed again, ENABLED back" || bad "install over running: $(tail -3 "$GLOG")"
# uninstall with a running guard
new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd)
run wl-uninstall; rc_is 0; sleep 0.2
! alive "$GP" && ! alive "$APP" && [ ! -e "$BTD" ] && cmp -s "$BTS" "$FAKEBT" && [ ! -e "$RD/airplayd.started" ] && [ ! -e "$RD/hmi-hint" ] \
    && ok "uninstall with a running guard: ENABLED first, guard and daemons gone, bt/ gone, factory btstack back" || bad "uninstall with the receiver"
# a guard that disappeared (SIGKILL): its orphan watch ends the daemons by their two pid files; the uninstall then finds nothing left
rx_unit; run wl-install; new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd)
kill -9 "$GP"; wait_grep "$RD/wlcp-guard.state" "guard=gone pid=$GP" 10; sleep 0.2
! alive "$APP" && ! alive "$WDP" && grep -q "wlcp-guard pid $GP is gone without its own stop" "$GLOG" && [ ! -e "$RD/wlcp-guard.pid" ] && [ ! -e "$RD/hmi-hint" ] \
    && ok "guard killed (SIGKILL): the orphan watch ends airplayd, wlcp-bonjour and wlcpd by their pid files" || bad "orphan watch: $(tail -5 "$GLOG")"
run wl-uninstall; rc_is 0; [ ! -e "$BTD" ] && ok "  ... the uninstall afterwards: nothing left" || bad "uninstall after orphans"
# the rescue card: guard stop file, daemons signalled by their pid files, all receiver files deleted
rx_unit; run wl-install; new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); APP=$(pidof_d airplayd)
svc2 rescue; i=0; while alive "$GP" && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
! alive "$GP" && ! alive "$APP" && [ ! -e "$BTD/airplayd" ] && [ ! -e "$BTD/wlcp-guard.sh" ] && [ ! -e "$BTD/wlcpd" ] && cmp -s "$BTS" "$FAKEBT" && grep -q "^RESULT=OK" "$W/med/WLCP_RESCUE_RESULT.txt" \
    && ok "rescue: guard and daemons ended, receiver files deleted, factory btstack back, RESULT=OK" || bad "rescue with the receiver: $(tail -5 "$W/med/WLCP_RESCUE_RESULT.txt")"
[ -z "$(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med")" ] && ok "identity values in no output, log or saved file (receiver run)" || bad "identity value leaked: $(id_leak "$W/out" "$W/gem.log" "$RD" "$P" "$LG" "$U/wlcp/logs" "$W/med")"
g_reap
# ---- the gate of CarPlayStartSession: receiver-ready while airplayd listens (its log line after the start), gone when it ends
g_unit; mkguard; g_run; wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd)
grep -q "^v=1 mode=receiver airplayd=$APP\$" "$RD/receiver-ready" && grep -q "airplayd pid $APP listens (receiver state listening): receiver-ready created" "$GLOG" && grep -q "^receiver-ready=yes" "$RD/wlcp-guard.state" \
    && ok "gate: receiver-ready created once airplayd (pid $APP) says state=listening; state receiver-ready=yes" || bad "gate: $(tail -3 "$GLOG")"
# review A-R3: the gate follows the receiver state for the whole run: yielded (cable) closes it, listening opens it again
echo yielded > "$WDREC/state-airplayd"; wait_gone "$RD/receiver-ready" 5 && grep -q "airplayd pid $APP receiver state yielded: receiver-ready removed" "$GLOG" \
    && ok "  ... airplayd yields to the cable (state=yielded): receiver-ready removed" || bad "gate on yield: $(tail -3 "$GLOG")"
echo listening > "$WDREC/state-airplayd"; wait_file "$RD/receiver-ready" 5 && ok "  ... listening again: receiver-ready again" || bad "gate after the yield"
rm -f "$WDREC/state-airplayd"
echo 1 > "$WDREC/pid-airplayd"; wait_gone "$RD/receiver-ready" 5 \
    && ok "  ... a state file naming another pid: receiver-ready removed" || bad "gate with a foreign pid"
rm -f "$WDREC/pid-airplayd"; wait_file "$RD/receiver-ready" 5 || bad "gate back after the foreign pid"
kill -9 "$APP"; wait_gone "$RD/receiver-ready" 5 && ok "  ... airplayd ends: receiver-ready removed at once" || bad "gate after the end of airplayd"
wait_file "$RD/receiver-ready" 10 && [ "$(pidof_d airplayd)" != "$APP" ] && ok "  ... the restarted airplayd listens: receiver-ready again" || bad "gate after the restart"
touch "$P/RECEIVER_DISABLED"; wait_gone "$RD/receiver-ready" 5 && ok "  ... RECEIVER_DISABLED: receiver-ready removed" || bad "gate with RECEIVER_DISABLED"
rm -f "$P/RECEIVER_DISABLED"; wait_file "$RD/receiver-ready" 10 || bad "gate back"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; [ ! -e "$RD/receiver-ready" ] && ok "  ... the guard ends: receiver-ready removed" || bad "gate left after the guard"
g_unit; echo mute > "$WDREC/mode-airplayd"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10; sleep 1
[ ! -e "$RD/receiver-ready" ] && grep -q "^receiver-ready=no" "$RD/wlcp-guard.state" && ok "gate: an airplayd that never says it listens gets no receiver-ready" || bad "gate for a mute airplayd"
g_reap; rm -f "$WDREC/mode-airplayd"
# review A-R3: a hotspot that comes up long after the start (the old gate looked only in the first 60 rounds = 3 s here)
g_unit; echo late > "$WDREC/mode-airplayd"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10; sleep 4
[ ! -e "$RD/receiver-ready" ] && ok "gate: airplayd not listening yet after 4 s: no receiver-ready" || bad "late gate too early"
wait_file "$RD/receiver-ready" 15 && grep -q "receiver state listening): receiver-ready created" "$GLOG" \
    && ok "  ... it listens after 8 s (beyond the old 60 rounds): receiver-ready created then" || bad "late gate: $(tail -3 "$GLOG")"
g_reap; rm -f "$WDREC/mode-airplayd"
# review A-K2: hang watchdog. No heartbeat: SIGTERM after HB_FIRST rounds, counted as an end, restarted; latched like crashes
g_unit; echo hang > "$WDREC/mode-airplayd"; mkguard -e "s#^LATCH_N=.*#LATCH_N=2#" -e "s#^BMAX=.*#BMAX=1#"; g_run; wait_file "$RD/airplayd.pid" 10; APP=$(pidof_d airplayd)
wait_grep "$GLOG" "airplayd pid $APP: no heartbeat for" 15 && wait_grep "$GLOG" "airplayd pid $APP ended" 5 && ! alive "$APP" \
    && ok "hang watchdog: airplayd without a heartbeat gets SIGTERM and counts as an end" || bad "hang watchdog: $(tail -4 "$GLOG")"
wait_grep "$GLOG" "LATCHED: airplayd ended 2 times" 20 && grep -q "^airplayd pid=none starts=2 latched=yes" "$RD/wlcp-guard.state" && alive "$(pidof_d wlcpd)" \
    && ok "  ... the second hang latches airplayd like a crash; wlcpd untouched" || bad "hang latch: $(tail -4 "$GLOG"; cat "$RD/wlcp-guard.state")"
g_reap; echo hangstub > "$WDREC/mode-airplayd"; rm -f "$GLOG"; mkguard; g_run; wait_file "$RD/airplayd.pid" 10; APP=$(pidof_d airplayd)
wait_grep "$GLOG" "airplayd pid $APP: SIGKILL (it did not end after SIGTERM)" 20 && ! alive "$APP" && wait_grep "$GLOG" "airplayd pid $APP ended" 5 \
    && ok "  ... a hung airplayd that ignores SIGTERM gets SIGKILL after STOPW rounds" || bad "hangstub: $(tail -4 "$GLOG")"
g_reap; rm -f "$WDREC/mode-airplayd"; rm -f "$GLOG"
g_unit; mkguard; g_run; wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd); sleep 3
alive "$APP" && ! grep -q "no heartbeat" "$GLOG" && ok "hang watchdog: an airplayd with a moving heartbeat is left alone" || bad "watchdog false alarm: $(tail -3 "$GLOG")"
g_reap
# ---- hang review 2026-11-22: heartbeat of wlcpd and wlcp-bonjour (judged only once seen), stuck processes, pidin, reset file, mdnsd
# wlcp-bonjour without a heartbeat file (an older binary): never killed for it; wlcpd whose heartbeat stops: SIGTERM, counted, restarted
g_unit; echo hang > "$WDREC/mode-wlcp-bonjour"; echo late > "$WDREC/hb-wlcpd"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10
BJP=$(pidof_d wlcp-bonjour); WDP=$(pidof_d wlcpd)
wait_grep "$GLOG" "wlcpd pid $WDP: no heartbeat for" 15 && wait_grep "$GLOG" "wlcpd pid $WDP ended" 5 && ! alive "$WDP" \
    && ok "heartbeat: wlcpd whose wlcpd.hb stops moving gets SIGTERM and counts as an end (same rule as airplayd)" || bad "wlcpd heartbeat: $(tail -4 "$GLOG")"
sleep 1; alive "$BJP" && ! grep -q "wlcp-bonjour pid [0-9]*: no heartbeat" "$GLOG" \
    && ok "  ... wlcp-bonjour that never wrote wlcp-bonjour.hb (an older binary) is left alone after HB_FIRST" || bad "bonjour without hb killed: $(grep bonjour "$GLOG")"
g_reap; rm -f "$WDREC/hb-wlcpd"
g_unit; echo hanglate > "$WDREC/mode-wlcp-bonjour"; echo none > "$WDREC/hb-wlcpd"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10
BJP=$(pidof_d wlcp-bonjour); WDP=$(pidof_d wlcpd)
wait_grep "$GLOG" "wlcp-bonjour pid $BJP: no heartbeat for" 15 && wait_grep "$GLOG" "wlcp-bonjour pid $BJP ended" 5 && ! alive "$BJP" \
    && ok "heartbeat: wlcp-bonjour whose wlcp-bonjour.hb was seen and then stops: SIGTERM, counted as an end" || bad "bonjour heartbeat: $(tail -4 "$GLOG")"
alive "$WDP" && ! grep -q "wlcpd pid [0-9]*: no heartbeat" "$GLOG" && ok "  ... wlcpd without wlcpd.hb (an older binary) is left alone" || bad "wlcpd without hb killed"
g_reap; rm -f "$WDREC/hb-wlcpd" "$WDREC/mode-wlcp-bonjour"
# stuck: a daemon that survives SIGKILL (simulated: SIGKILL does nothing while $W/nokill9 exists) never blocks the guard
g_unit; echo hangstub > "$WDREC/mode-airplayd"; touch "$W/nokill9"; mkguard; gr_nokill9; g_run; wait_file "$RD/airplayd.pid" 10; APP=$(pidof_d airplayd); GP=$(gpid)
wait_grep "$GLOG" "airplayd pid $APP does not end, not even after SIGKILL" 20 && wait_grep "$RD/wlcp-guard.state" "stuck=$APP" 5 \
    && ok "stuck: a hung airplayd that survives SIGKILL is not waited for; state stuck=$APP" || bad "stuck airplayd: $(tail -4 "$GLOG")"
WDP=$(pidof_d wlcpd); kill -9 "$WDP"; wait_grep "$GLOG" "wlcpd pid $WDP ended" 5; sleep 0.5
alive "$(pidof_d wlcpd)" && [ "$(pidof_d wlcpd)" != "$WDP" ] && [ "$(grep -c 'airplayd started' "$GLOG")" = 1 ] && alive "$APP" \
    && ok "  ... the guard goes on (wlcpd restarted) and starts no second airplayd while the old pid lives" || bad "guard blocked or airplayd restarted: $(tail -4 "$GLOG")"
rm -f "$W/nokill9"; kill -9 "$APP"
wait_grep "$GLOG" "airplayd pid $APP (it did not end after SIGKILL) is gone now: airplayd may start again" 5 && wait_grep "$GLOG" "airplayd started" 5 \
    && i=0 && while [ "$(grep -c 'airplayd started' "$GLOG")" -lt 2 ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ "$(grep -c 'airplayd started' "$GLOG")" = 2 ] && ! grep -q "stuck=" "$RD/wlcp-guard.state" && ok "  ... once that pid is gone: reaped, airplayd starts again" || bad "after stuck: $(tail -4 "$GLOG")"
g_reap; rm -f "$WDREC/mode-airplayd"
g_unit; echo stubborn > "$WDREC/mode-wlcp-bonjour"; touch "$W/nokill9"; mkguard; gr_nokill9; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; BJP=$(pidof_d wlcp-bonjour); GP=$(gpid)
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15; sleep 0.2
! alive "$GP" && grep -q "wlcp-bonjour pid $BJP stopped (stop file): SIGKILL after 8 s, it does NOT end (not waited for" "$GLOG" && alive "$BJP" \
    && ok "stuck: a daemon that survives SIGKILL does not block the guard's end (logged, not waited for)" || bad "stuck at the end: $(tail -5 "$GLOG")"
rm -f "$W/nokill9"; kill -9 "$BJP" 2>/dev/null; g_reap; rm -f "$WDREC/mode-wlcp-bonjour"
# pidin: failure, no answer, a list without the guard, missing -> the process list is unknown: no mdnsd, one line each; then it answers
g_unit; echo fail > "$W/pidin-mode"; mkguard; g_run; wait_grep "$GLOG" "pidin failed (exit status 1): the process list is unknown, mdnsd is not started" 10; sleep 0.6
[ "$(nlines "$GLOG" 'pidin failed')" = 1 ] && ! grep -q "mdnsd started for" "$GLOG" && ok "pidin fails: no mdnsd (unknown is not none), one log line" || bad "pidin fail: $(grep -e pidin -e mdnsd "$GLOG")"
echo noself > "$W/pidin-mode"; wait_grep "$GLOG" "pidin's list does not show this guard" 5; sleep 0.4
! grep -q "mdnsd started for" "$GLOG" && ok "  ... a list without the guard's own pid: unknown, no mdnsd" || bad "pidin noself: $(grep mdnsd "$GLOG")"
echo hang > "$W/pidin-mode"; wait_grep "$GLOG" "gave no answer within 10 s: the process list is unknown" 10; sleep 0.3
! grep -q "mdnsd started for" "$GLOG" && ok "  ... a pidin that does not answer: SIGTERM after PIDIN_MAX rounds, unknown, no mdnsd" || bad "pidin hang: $(grep -e pidin -e mdnsd "$GLOG")"
rm -f "$W/pidin-mode"; wait_grep "$GLOG" "pidin answers again" 10 && wait_grep "$GLOG" "mdnsd started for the hotspot" 10 \
    && ok "  ... it answers again: logged, mdnsd started" || bad "pidin back: $(grep -e pidin -e mdnsd "$GLOG" | tail -3)"
g_reap
g_unit; mkguard -e "s#^PIDIN=.*#PIDIN=$W/no-pidin-here#"; g_run; wait_grep "$GLOG" "pidin not found" 10; sleep 0.5
[ "$(nlines "$GLOG" 'pidin not found')" = 1 ] && ! grep -q "mdnsd started for" "$GLOG" && ok "pidin missing: no mdnsd, one log line" || bad "pidin missing: $(grep -e pidin -e mdnsd "$GLOG")"
g_reap
# the mdnsd the guard started: recorded from its pid file; stopped at the guard's end only when no dio_manager runs
g_unit; mkguard; g_run; wait_grep "$GLOG" "is the one the guard started (its pid file)" 10; MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); GP=$(gpid)
grep -q "mdnsd pid $MDP is the one the guard started" "$GLOG" && ok "mdnsd: the guard records the pid of its own mdnsd ($MDP)" || bad "mdnsd record: $(grep mdnsd "$GLOG")"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15; sleep 0.2
grep -q "mdnsd pid $MDP (started by the guard) stopped (SIGTERM; no dio_manager runs)" "$GLOG" && ! alive "$MDP" && ! alive "$GP" \
    && ok "  ... the guard ends, no dio_manager: its mdnsd is stopped" || bad "mdnsd stop: $(grep mdnsd "$GLOG")"
g_unit; mkguard; g_run; wait_grep "$GLOG" "is the one the guard started (its pid file)" 10; MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null)
procs "4242 eso/bin/apps/dio_manager"; echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15
grep -q "mdnsd pid $MDP (started by the guard): dio_manager runs: left running" "$GLOG" && alive "$MDP" \
    && ok "  ... dio_manager runs at the guard's end: its mdnsd is left running" || bad "mdnsd with dio_manager: $(grep mdnsd "$GLOG")"
rm -f "$W/procs"; md_kill
g_unit; mkguard; g_run; wait_grep "$GLOG" "is the one the guard started (its pid file)" 10
# the foreign process first, then the guard's mdnsd goes and the pid file names the foreign one at once (the guard may start a new mdnsd
# only after a pidin round, which takes several rounds)
( sh -c 'echo $$ > "$1"; exec sleep 300' x "$W/other.pid" & ); sleep 0.3; OTHER=$(cat "$W/other.pid"); procs "$OTHER usr/sbin/mdnsd"
MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); kill "$MDP" 2>/dev/null; echo "$OTHER" > "$W/mdnsd-run/mdnsd.pid"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15
alive "$OTHER" && ! grep -q "(started by the guard) stopped" "$GLOG" && ok "  ... an mdnsd the guard did not start (another pid in the pid file) is never stopped" || bad "foreign mdnsd: $(grep mdnsd "$GLOG")"
kill "$OTHER" 2>/dev/null; rm -f "$W/procs" "$W/mdnsd-run/mdnsd.pid"
# ---- review 2026-11-22 (2): app-state (RAM copy for wlcpd), the policy file, both receiver-off reasons, mdnsd adoption needs the process list
g_unit; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; wait_file "$RD/app-state" 5; GP=$(gpid); sleep 0.2
[ "$(cat "$RD/app-state")" = "v=1
pid=$GP
wireless=on
receiver=on
settings=absent
sig=-" ] && [ ! -e "$RD/app-state.new" ] && ok "app-state: written at the first round, no settings file: wireless=on receiver=on settings=absent sig=-" || bad "app-state absent: $(cat "$RD/app-state" 2>&1)"
AI=$(ls -i "$RD/app-state"); AM=$(ls -l "$RD/app-state"); sleep 1.2
[ "$(ls -i "$RD/app-state")" = "$AI" ] && [ "$(ls -l "$RD/app-state")" = "$AM" ] && ok "  ... not rewritten while nothing changes (same inode and time over 20+ rounds)" || bad "app-state rewritten: $AI -> $(ls -i "$RD/app-state")"
setf "v=1
seq=4
wireless=off
auto_connect=on"
SZ=$(wc -c < "$P/settings" | awk '{ print $1 }'); wait_grep "$RD/app-state" "settings=ok" 5; sleep 0.2
[ "$(cat "$RD/app-state")" = "v=1
pid=$GP
wireless=off
receiver=on
settings=ok
sig=4/off/on/on/all/$SZ" ] && ok "  ... a settings file: wireless=off settings=ok sig=<seq>/<wireless>/<auto_connect>/<hotspot_start>/<phones>/<bytes>" || bad "app-state settings: $(cat "$RD/app-state" 2>&1) (size $SZ)"
setf "v=1
seq=5
wireless=off
auto_connect=on"
wait_grep "$RD/app-state" "sig=5/off/on/on/all/$SZ" 5 && ok "  ... only seq changed: sig changes (wlcpd re-reads), wireless the same" || bad "app-state seq: $(cat "$RD/app-state")"
touch "$P/RECEIVER_DISABLED"; wait_grep "$RD/app-state" "receiver=off" 5 && ok "  ... RECEIVER_DISABLED: receiver=off" || bad "app-state receiver off: $(cat "$RD/app-state")"
echo "x" > "$P/settings.new"; mv -f "$P/settings.new" "$P/settings"; wait_grep "$RD/app-state" "settings=bad" 5; sleep 0.2
grep -q "^wireless=on$" "$RD/app-state" && grep -q "^sig=-/on/-/on/all/" "$RD/app-state" && ok "  ... a damaged file: settings=bad, wireless=on (the defaults)" || bad "app-state bad: $(cat "$RD/app-state")"
rm -f "$P/settings" "$P/RECEIVER_DISABLED"; wait_grep "$RD/app-state" "settings=absent" 5; sleep 0.2
# M5: the policy file of wlcpd goes while wlcpd does not run (not while it runs)
echo "v=1" > "$RD/policy"; sleep 0.4; [ -e "$RD/policy" ] && ok "policy: stays while wlcpd runs" || bad "policy removed while wlcpd runs"
kill -9 "$(pidof_d wlcpd)"; wait_gone "$RD/policy" 5 && ok "policy: wlcpd ended -> $RD/policy removed (it must not outlive wlcpd)" || bad "policy stays after wlcpd ended"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 10; sleep 0.2
[ ! -e "$RD/app-state" ] && [ ! -e "$RD/app-state.new" ] && ok "app-state: removed when the guard ends" || bad "app-state after the end"
g_unit; mkguard; g_run; wait_file "$RD/app-state" 5; wait_file "$RD/wlcp-bonjour.pid" 10; GP=$(gpid); kill -9 "$GP"
wait_grep "$GLOG" "wlcp-guard pid $GP is gone without its own stop" 10; wait_gone "$RD/app-state" 5 && ok "  ... and when the orphan watch ends the daemons" || bad "app-state after the orphan watch"
g_reap
# M10: RECEIVER_DISABLED and settings wireless=off at once, either one going, then both
g_unit; touch "$P/RECEIVER_DISABLED"; setf "v=1
wireless=off"; mkguard; g_run; wait_grep "$GLOG" "kill switch RECEIVER_DISABLED and settings wireless=off: airplayd and wlcp-bonjour do not run" 10; sleep 0.3
grep -q "^receiver=disabled (RECEIVER_DISABLED and settings wireless=off)$" "$RD/wlcp-guard.state" && [ -z "$(pidof_d airplayd)" ] && grep -q "^receiver=off$" "$RD/app-state" && grep -q "^wireless=off$" "$RD/app-state" \
    && ok "both at once at the start: one reason line and the state file name both; app-state wireless=off receiver=off" || bad "both reasons: $(grep -e receiver -e kill "$RD/wlcp-guard.state" "$GLOG")"
rm -f "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "receiver stays off: the reason is now settings wireless=off (was: RECEIVER_DISABLED and settings wireless=off)" 5; sleep 0.3
grep -q "^receiver=disabled (settings wireless=off)$" "$RD/wlcp-guard.state" && [ -z "$(pidof_d airplayd)" ] && [ "$(nlines "$GLOG" 'airplayd started')" = 0 ] \
    && ok "  ... the marker goes while wireless=off stays: still off, one log line with the new reason, the state file follows" || bad "marker gone: $(tail -3 "$GLOG")"
touch "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "receiver stays off: the reason is now RECEIVER_DISABLED and settings wireless=off (was: settings wireless=off)" 5; sleep 0.3
grep -q "^receiver=disabled (RECEIVER_DISABLED and settings wireless=off)$" "$RD/wlcp-guard.state" && ok "  ... wireless=off while the marker comes back: the reason says both" || bad "marker back: $(tail -3 "$GLOG")"
rm -f "$P/RECEIVER_DISABLED"; i=0; while [ "$(nlines "$GLOG" 'the reason is now settings wireless=off')" != 2 ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done; sleep 0.2
setf "v=1
wireless=on"; wait_grep "$GLOG" "settings: Wireless CarPlay on again" 5 && wait_file "$RD/wlcp-bonjour.pid" 5
alive "$(pidof_d airplayd)" && grep -q "^receiver=enabled$" "$RD/wlcp-guard.state" && [ "$(nlines "$GLOG" 'receiver stays off')" = 3 ] && ok "  ... then wireless=on: the receiver starts again (the log names the settings)" || bad "on again: $(tail -4 "$GLOG")"
touch "$P/RECEIVER_DISABLED"; wait_grep "$GLOG" "kill switch RECEIVER_DISABLED: airplayd and wlcp-bonjour do not run" 5; sleep 0.2
setf "v=1
wireless=off"; wait_grep "$GLOG" "the reason is now RECEIVER_DISABLED and settings wireless=off (was: RECEIVER_DISABLED)" 5 && ok "  ... wireless=off added while the marker exists: one line, the reason says both" || bad "wireless=off added: $(tail -3 "$GLOG")"
rm -f "$P/settings"; wait_grep "$GLOG" "the reason is now RECEIVER_DISABLED (was: RECEIVER_DISABLED and settings wireless=off)" 5; rm -f "$P/RECEIVER_DISABLED"
wait_grep "$GLOG" "RECEIVER_DISABLED is gone: airplayd and wlcp-bonjour start again" 5 && ok "  ... the settings file gone: the marker alone; then the marker gone: 'RECEIVER_DISABLED is gone'" || bad "marker alone: $(tail -4 "$GLOG")"
g_reap
# mdnsd adoption: a pid file alone is not enough, the process list must show that pid as mdnsd
g_unit; echo nomd > "$W/pidin-mode"; mkguard; g_run; wait_grep "$GLOG" "mdnsd started for the hotspot" 10; sleep 1.5
MDP=$(cat "$W/mdnsd-run/mdnsd.pid" 2>/dev/null); GP=$(gpid)
! grep -q "is the one the guard started" "$GLOG" && alive "$MDP" && ok "mdnsd: a pid in the pid file that pidin does not show as mdnsd is not adopted" || bad "mdnsd adopted without pidin: $(grep mdnsd "$GLOG")"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 15; sleep 0.2
! grep -q "(started by the guard)" "$GLOG" && alive "$MDP" && ok "  ... so it is not stopped at the guard's end either" || bad "mdnsd stopped: $(grep mdnsd "$GLOG")"
md_kill; rm -f "$W/pidin-mode"; g_reap
# a reset request that cannot be removed (here a directory): handled once, no restart every round
g_unit; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; mkdir "$RD/reset.request"
wait_grep "$GLOG" "reset.request (seq 0) cannot be removed: handled this once" 10; sleep 1
[ "$(nlines "$GLOG" 'reset requested')" = 1 ] && [ "$(nlines "$GLOG" 'cannot be removed')" = 1 ] && [ "$(grep -c 'airplayd started' "$GLOG")" = 2 ] \
    && ok "reset.request that cannot be removed: one reset, one log line, no restart storm" || bad "reset storm: $(nlines "$GLOG" 'reset requested') resets"
find "$RD/reset.request" -depth -type d -empty -delete
{ echo v=1; echo seq=77; echo from=hmi; } > "$RD/reset.request.new"; mv "$RD/reset.request.new" "$RD/reset.request"
wait_grep "$GLOG" "reset done (seq 77)" 10 && [ ! -e "$RD/reset.request" ] && ok "  ... gone again: the next request works" || bad "reset after the stuck file"
g_reap
# card: the wait for the guard is announced with its limit; a guard that does not end keeps its stop file (it may still read it)
rx_unit; run wl-install; mkdir -p "$RD"; sleep 300 & FG=$!; echo $FG > "$RD/wlcp-guard.pid"
run wl-uninstall; rc_is 0; expect_out "waiting for wlcp-guard pid $FG to end: up to 20 s" "card: the wait for the guard is announced with its limit"
expect_out "wlcp-guard pid $FG did not end within 20 s (its stop file stays" "  ... a guard that does not end: said"
[ -e "$RD/wlcp-guard.stop" ] && ok "  ... its stop file stays for it" || bad "stop file removed under a live guard"
kill $FG 2>/dev/null
# ---- descriptors: the launcher's fd 7 (open in the shell that starts the guard) reaches no daemon
g_unit; mkguard; ( cd "$W" && ( LD_PRELOAD=/lib/launcher-test.so exec $SH "$GR" ) </dev/null >/dev/null 2>&1 7>"$W/leak7" & ); wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.2
[ "$(cat "$WDREC/fds-airplayd" 2>/dev/null)" = fd7=closed ] && [ "$(cat "$WDREC/fds-wlcp-bonjour" 2>/dev/null)" = fd7=closed ] \
    && ok "descriptors: a descriptor 7 open in the guard's launcher is closed in airplayd and wlcp-bonjour" || bad "fd hygiene: $(cat "$WDREC"/fds-* 2>/dev/null)"
grep -q '3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&- &' "$R/unit/btstack.wrapper.sh" && grep -q '^exec 3>&- 4>&- 5>&- 6>&- 7>&- 8>&- 9>&-$' "$R/unit/wlcp-guard.sh" \
    && ok "  ... the wrapper starts the guard with 3..9 closed, the guard closes them again" || bad "fd closing lines"
g_reap
# ---- the Mac test mode in the guard: mac-test + the overlay -> receiver off, wlcpd with -o, receiver-ready without airplayd
g_unit; echo "start_ip = 10.173.189.20" > "$U/wlcp/bt/wlcpd-mac.conf"; mkguard; g_run; wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd); WDP=$(pidof_d wlcpd)
echo "v=1 target=10.173.189.20:7100" > "$RD/mac-test"; wait_grep "$RD/wlcp-guard.state" "mode=mac" 10; wait_grep "$WDREC/env" "overlay=$U/wlcp/bt/wlcpd-mac.conf" 10; sleep 0.3
WDP2=$(pidof_d wlcpd)
! alive "$APP" && ! alive "$WDP" && alive "$WDP2" && [ -z "$(pidof_d airplayd)" ] && grep -q "^pid=$WDP2 .* conf=$RD/run/wlcpd.conf overlay=$U/wlcp/bt/wlcpd-mac.conf\$" "$WDREC/env" \
    && grep -q "^v=1 mode=mac\$" "$RD/receiver-ready" && [ ! -e "$RD/hmi-hint" ] && grep -q "Mac test mode (mac-test, until the next restart)" "$GLOG" \
    && ok "Mac test: airplayd and wlcp-bonjour stopped, wlcpd started again with -o wlcpd-mac.conf, receiver-ready (mode=mac) without airplayd" || bad "mac mode: $(tail -4 "$GLOG")"
kill -9 "$WDP2"; wait_grep "$GLOG" "wlcpd pid $WDP2 ended" 5; sleep 1.5; grep -q "^pid=$(pidof_d wlcpd) .*overlay=" "$WDREC/env" && [ -z "$(pidof_d airplayd)" ] && ok "  ... a restarted wlcpd keeps the overlay, the receiver stays off" || bad "mac restart"
g_reap
# ---- removed switches (2026-12-16): files of the old metadata and media switches left on the unit change nothing: wlcpd without -m,
# airplayd without overlays (picture, sound and mic come from its config)
g_unit; touch "$P/METADATA_TRIAL" "$P/VIDEO_ON" "$P/AUDIO_ON" "$P/MIC_ON" "$P/DISPLAY_ON"
for m in video audio mic display; do echo "# test" > "$U/wlcp/bt/airplayd-$m.conf"; done
mkguard; g_run; wait_file "$RD/wlcpd.pid" 10; wait_file "$RD/airplayd.pid" 10; wait_grep "$GLOG" "wlcp-bonjour started" 10
WDP=$(pidof_d wlcpd); APP=$(pidof_d airplayd)
grep -q "^pid=$WDP args=-c $RD/run/wlcpd.conf\$" "$WDREC/args" && grep -q "^pid=$APP args=-c $RD/run/airplayd.conf\$" "$WDREC/args-airplayd" \
    && ! grep -q -- " -o \| -m" "$WDREC/args" "$WDREC/args-airplayd" "$WDREC/args-wlcp-bonjour" && ! grep -q "media switch" "$GLOG" \
    && ok "old switch files left on the unit: wlcpd without -m, airplayd and wlcp-bonjour without overlays" || bad "old switches still read: $(cat "$WDREC/args" "$WDREC/args-airplayd")"
g_reap

# ------------------------------------------------------------------------------------------ fw
section fw "the automatic firewall bt/wlcp-fw.sh: under wlcp-guard, and the watcher alone (reloads, NAT, limits, kill switch, close, load anchors)"
export WLCP_TEST_SH="$SH"
fwauto() { sed -e "s#^WR=.*#WR='$W/unit'#" -e "s#^INT=.*#INT='0.1'#" -e "s#^DFB=.*#DFB='$W/fakebin/df'#" "$WD/payload/bt/wlcp-fw.sh" > "$W/fw-auto.sh"; }
fw_start() { fwauto; mkdir -p "$RD" "$LG"; [ -n "${FW_NOLOGOK:-}" ] || touch "$RD/log-space-ok"; ( cd "$W" && exec $SH "$W/fw-auto.sh" watch ) > /dev/null 2>&1 & echo "$!" >> "$W/fww.pids"; wait_file "$RD/fw-watch.pid" 10; }
fw_close() { ( cd "$W" && $SH "$W/fw-auto.sh" close ) > /dev/null 2>&1; }
g_files() { rm -rf "$WDREC"; mkdir -p "$WDREC" "$U/wlcp/bt" "$P" "$RD"; touch "$P/ENABLED"; id_put
    cp "$W/../fake-wlcpd" "$U/wlcp/bt/wlcpd"; cp "$W/../fake-rxd" "$U/wlcp/bt/airplayd"; cp "$W/../fake-rxd" "$U/wlcp/bt/wlcp-bonjour"
    chmod 755 "$U/wlcp/bt/wlcpd" "$U/wlcp/bt/airplayd" "$U/wlcp/bt/wlcp-bonjour"; for f in wlcpd airplayd wlcp-bonjour; do echo "# test" > "$U/wlcp/bt/$f.conf"; done; }
FWL="$LG/fw-watch.log"
# ---- under wlcp-guard: opened at the guard's start, re-applied after a reload, closed when the guard ends
g_reap; fw_fakes; fw_bases; g_files; fwauto; mkguard; g_run
wait_grep "$FWL" "guard start (wlcp-guard, auto firewall): our $NRULES rules applied above the uap0 block line of /etc/pf.conf" 15 && pf_is_open_on "$W/unit/etc/pf.conf" \
    && ok "auto firewall: at the guard's start our $NRULES rules go live on the base pf.conf (one apply, checked)" || bad "auto open: $(tail -3 "$FWL" 2>/dev/null)"
grep -q "auto firewall: wlcp-fw.sh pid" "$GLOG" && grep -q "^firewall=wlcp-fw.sh pid" "$RD/wlcp-guard.state" && [ -s "$RD/fw-watch.pid" ] && [ "$(cat "$RD/fw-watch.count")" = 1 ] \
    && grep -q "^-nvf $RD/fw-watch.tmp.new\$" "$PF/calls" && [ "$(pf_loads)" = 1 ] && ok "  ... the new file checked with -nvf before the one load; fw-watch.pid, count 1 of 20, guard log and state" || bad "auto open details: $(tr '\n' ' ' < "$PF/calls")"
( eval "$(sed -n '/^FW_TCP=/,/^pass in quick on uap0 inet6 proto udp from any to ff02::fb port = 5353 allow-opts"$/p' "$R/unit/wlcp-fw-defs.inc.sh")"; echo "$FW_RULES" ) > "$W/fw.rules.want"
[ "$(wc -l < "$W/fw.rules.want")" -eq 6 ] && cmp -s "$W/fw.rules.want" "$RD/fw-watch.rules" && ok "  ... fw-watch.rules = FW_RULES of unit/wlcp-fw-defs.inc.sh (6 lines)" || bad "fw-watch.rules"
run wl-status; expect_out "firewall watcher: pid file $(cat "$RD/fw-watch.pid"), applies in this boot: 1 of 20" "WL status: the watcher and its count"; expect_out "fw-watch.log, last line:" "  ... its last log line"
pf_reload "$W/unit/etc/pf.mlan0.conf"; wait_grep "$FWL" "re-apply 2 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.mlan0.conf" && ok "  ... a reload by the firmware: re-applied on the new base" || bad "auto re-apply"
echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 20
grep -q "close: /etc/pf.mlan0.conf loaded again and checked (CarPlay ports on the hotspot closed; NAT, anchor wlan_data and blacklist unchanged)" "$FWL" && [ "$(pf_live)" = "$(pf_base_rules "$W/unit/etc/pf.mlan0.conf")" ] \
    && [ ! -e "$RD/fw-watch.pid" ] && grep -q "hotspot firewall closed by wlcp-fw.sh close (exit status 0" "$GLOG" \
    && ok "auto firewall: the guard ends -> watcher stopped, the base loaded again and checked, no pid file" || bad "auto close: $(tail -3 "$FWL")"
g_reap; fw_fakes; g_files; fwauto; echo "10.173.189.66" > "$PF/blacklist"; mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10
wait_grep "$FWL" "the blacklist has 1 entries (a reload would empty it): not re-applied" 10 && [ "$(pf_loads)" = 0 ] && [ "$(pf_live)" = "$(pf_stock)" ] && alive "$(pidof_d airplayd)" \
    && ok "auto firewall refused (blacklist): logged once, nothing loaded, the receiver runs" || bad "auto refusal: $(cat "$FWL")"
rm -f "$PF/blacklist"; wait_grep "$FWL" "our $NRULES rules applied" 10 && ok "  ... once the refusal is gone the next round opens" || bad "auto after the refusal"
GP=$(gpid); kill -9 "$GP"; wait_grep "$FWL" "loaded again and checked" 15; sleep 0.5
[ "$(pf_live)" = "$(pf_stock)" ] && [ ! -e "$RD/fw-watch.pid" ] && ok "auto firewall: guard killed -> the firewall closed and checked, watcher gone" || bad "auto close after SIGKILL: $(tail -4 "$FWL")"
for k in AUTO_FW_DISABLED FW_WATCH_DISABLED none; do
    g_reap; fw_fakes; g_files; fwauto; case $k in none) rm -f "$W/fw-auto.sh" ;; *) echo off > "$P/$k" ;; esac
    mkguard; g_run; wait_file "$RD/wlcp-bonjour.pid" 10; sleep 0.5
    case $k in none) w="not on this card" ;; *) w=$k ;; esac
    grep -q "auto firewall: $w" "$GLOG" && ! grep -q '^-f ' "$PF/calls" 2>/dev/null && [ ! -e "$RD/fw-watch.pid" ] && ok "auto firewall with $k: not started, nothing loaded" || bad "auto fw $k: loads $(pf_loads)"
done
g_reap; fww_reap
# ---- hang review 2026-11-22: the guard never waits on a live watcher
# wlcp-fw.sh gone before the guard ends (uninstall, install, rescue card): close cannot run (127); the watcher closes by itself
g_reap; fw_fakes; fw_bases; g_files; fwauto; mkguard; g_run
wait_grep "$FWL" "our $NRULES rules applied above the uap0 block line" 15; WP=$(fww_pid); GP=$(gpid)
mv "$W/fw-auto.sh" "$W/fw-auto.sh.away"; echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 20; sleep 0.3
! alive "$GP" && ! alive "$WP" && grep -q "wlcp-fw.sh close could not run (exit status 127" "$GLOG" && grep -q "its own script $W/fw-auto.sh is gone" "$FWL" \
    && [ "$(pf_live)" = "$(pf_stock)" ] && [ ! -e "$RD/fw-watch.pid" ] \
    && ok "fw: script gone at the guard's end: close exits 127, the guard does not hang, the watcher closes the firewall and ends" || bad "fw script gone: $(tail -3 "$GLOG"; tail -3 "$FWL")"
mv "$W/fw-auto.sh.away" "$W/fw-auto.sh"
# a close that does not stop the watcher: the guard polls FWW_MAX rounds, then SIGTERM; it never waits on a live watcher
g_reap; fw_fakes; fw_bases; g_files; fwauto; mkguard; g_run
wait_grep "$FWL" "our $NRULES rules applied above the uap0 block line" 15; WP=$(fww_pid); GP=$(gpid)
mv "$W/fw-auto.sh" "$W/fw-auto.sh.real"; echo 'exit 0' > "$W/fw-auto.sh"; echo stop > "$RD/wlcp-guard.stop"; wait_grep "$GLOG" "guard ended" 20; sleep 0.3
! alive "$GP" && ! alive "$WP" && grep -q "wlcp-fw.sh pid $WP did not end within 15 s: ended by a signal" "$GLOG" \
    && ok "fw: a watcher that close did not stop: SIGTERM after 15 rounds, the guard ends" || bad "fw watcher kill: $(tail -3 "$GLOG")"
mv "$W/fw-auto.sh.real" "$W/fw-auto.sh"
# ENABLED gone: the watcher closes by itself at its next round
g_reap; fw_fakes; fw_bases; fwauto; mkdir -p "$RD" "$P" "$LG"; touch "$P/ENABLED" "$RD/log-space-ok"
( cd "$W" && exec $SH "$W/fw-auto.sh" watch $$ auto ) > /dev/null 2>&1 & echo "$!" >> "$W/fww.pids"
wait_grep "$FWL" "our $NRULES rules applied" 15; rm -f "$P/ENABLED"
wait_grep "$FWL" "ENABLED is gone (WL switched off): the watcher closes the firewall and ends" 10 && wait_gone "$RD/fw-watch.pid" 5 && [ "$(pf_live)" = "$(pf_stock)" ] \
    && ok "fw: a watcher under a guard whose ENABLED is gone closes the firewall and ends" || bad "fw ENABLED gone: $(tail -3 "$FWL")"
fww_reap
# ---- the watcher alone (what the guard starts), every rule of it
fw_fakes; fw_bases; fw_start
wait_grep "$FWL" "re-apply 1 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && ok "watcher: the stock rules -> our block above the uap0 block line of pf.conf" || bad "watch open: $(tail -3 "$FWL")"
NAT0=$(pf_nat); : > "$PF/calls"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "re-apply 2 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && [ "$(pf_nat)" = "$NAT0" ] && grep -q "^-nvf $RD/fw-watch.tmp.new$" "$PF/calls" && [ "$(pf_loads)" = 1 ] \
    && ok "a reload of pf.conf: checked with -nvf, loaded once, NAT unchanged" || bad "re-apply: $(tail -3 "$FWL")"
pf_reload "$W/unit/etc/pf.ppp0.conf"
wait_grep "$FWL" "re-apply 3 of 20" 15 && grep -q "/etc/pf.ppp0.conf was reloaded" "$FWL" && pf_is_open_on "$W/unit/etc/pf.ppp0.conf" && [ "$(pf_nat)" = "$(pf_base_nat "$W/unit/etc/pf.ppp0.conf")" ] \
    && ok "a reload of pf.ppp0.conf (same filter as pf.conf): the NAT rules pick it, its NAT stays" || bad "ppp0 re-apply: $(tail -3 "$FWL")"
: > "$PF/calls"; sed 's/port = 23 /port = 2323 /' "$W/unit/etc/pf.conf" > "$PF/other.conf"; pf_reload "$PF/other.conf"
wait_grep "$FWL" "(unknown): left alone" 10; sleep 0.6
[ "$(pf_loads)" = 0 ] && [ "$(grep -c '(unknown): left alone' "$FWL")" = 1 ] && fww_alive && ok "unknown live rules: left alone, one log line, the watcher keeps running" || bad "unknown: $(pf_loads) loads"
: > "$PF/calls"; touch "$PF/nat-new"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "the rebuilt file would change the NAT rules: not loaded" 10 && ! grep -q "^-f " "$PF/calls" && ok "a rebuilt file with other NAT rules: never loaded" || bad "nat-new"
rm -f "$PF/nat-new"; wait_grep "$FWL" "re-apply 4 of 20" 15 && ok "  ... re-applied once the file is right again" || bad "after nat-new"
: > "$PF/calls"; touch "$PF/nat-changed"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "pf.conf loaded again and checked" 15 && ok "the load changes NAT: the watcher loads the base again (checked)" || bad "nat-changed: $(tail -3 "$FWL")"
rm -f "$PF/nat-changed"; touch "$RD/fw-watch.stop"
wait_gone "$RD/fw-watch.pid" 10 && grep -q "stop file found: the watcher ends" "$FWL" && [ -z "$(ls "$RD" | grep '^fw-watch[.]tmp')" ] && ok "the stop file ends the watcher (pid file and temporary files gone)" || bad "stop file"
fww_reap; fw_fakes; fw_bases; cp "$W/unit/etc/pf.conf" "$W/unit/etc/pf.ecm0.conf"; fw_start
wait_grep "$FWL" "and the NAT rules match 2 of them (unknown): left alone" 10 && ! grep -q "^-f " "$PF/calls" && ok "two bases equal the live rules (filter and NAT): nothing loaded" || bad "ambiguous: $(tail -2 "$FWL")"
fww_reap; fw_fakes; mkdir -p "$RD"; echo 18 > "$RD/fw-watch.count"; touch "$PF/ignore-load"; fw_start
wait_grep "$FWL" "the limit of 20 re-applies in this boot is reached: the watcher ends" 20 && wait_gone "$RD/fw-watch.pid" 5 && [ "$(cat "$RD/fw-watch.count")" = 20 ] \
    && ok "the limit of 20 applies per boot: two more after 18, then the watcher ends" || bad "limit: $(cat "$RD/fw-watch.count"), $(tail -2 "$FWL")"
fww_reap; fw_fakes; fw_start; wait_grep "$FWL" "re-apply 1 of 20" 15; mkdir -p "$P"; touch "$P/FW_WATCH_DISABLED"
wait_gone "$RD/fw-watch.pid" 10 && grep -q "kill switch FW_WATCH_DISABLED found: the watcher ends" "$FWL" && ok "the kill switch FW_WATCH_DISABLED ends a running watcher" || bad "kill switch"
rm -f "$P/FW_WATCH_DISABLED"; fww_reap; fw_fakes; fw_start; WP=$(fww_pid); ( cd "$W" && $SH "$W/fw-auto.sh" watch ) > /dev/null 2>&1
[ "$(cat "$RD/fw-watch.pid")" = "$WP" ] && fww_alive && ok "one instance: a second watcher ends at once" || bad "second instance"
wait_grep "$FWL" "re-apply 1 of 20" 15; : > "$PF/calls"; fw_close
! kill -0 "$WP" 2>/dev/null && [ ! -e "$RD/fw-watch.pid" ] && [ "$(pf_live)" = "$(pf_stock)" ] && grep -q "loaded again and checked" "$FWL" && ok "close: the watcher stopped first, then the base loaded again and checked" || bad "close: $(tail -3 "$FWL")"
fw_close; [ "$(pf_loads)" = 1 ] && ok "  ... close again: nothing loaded" || bad "second close loaded"
# the log (in /mnt/ota/wlcp/logs, only while log-space-ok exists): capped at 4 KB (then .1); logs-clear takes them, leaves a running watcher's files
grep -q "^CAP='4096'$" "$WD/payload/bt/wlcp-fw.sh" && grep -q '^LOG=$WR/mnt/ota/wlcp/logs/fw-watch.log$' "$WD/payload/bt/wlcp-fw.sh" && grep -q '^LOGOK=$D/log-space-ok$' "$WD/payload/bt/wlcp-fw.sh" \
    && ok "wlcp-fw.sh: its log /mnt/ota/wlcp/logs/fw-watch.log, CAP 4096, the marker /ramdisk/wlcp/log-space-ok" || bad "fw log settings"
fww_reap; fw_fakes; rm -rf "$LG"; FW_NOLOGOK=1 fw_start; wait_file "$RD/fw-watch.count" 15; sleep 0.5
[ "$(cat "$RD/fw-watch.count" 2>/dev/null)" = 1 ] && pf_is_open_on "$W/unit/etc/pf.conf" && fww_alive && [ ! -e "$FWL" ] && [ ! -e "$RD/log-space-ok" ] && ok "watcher without log-space-ok (no room): it applies our rules and runs, not one log line" || bad "fw no room: $(ls "$RD" "$LG")"
fww_reap; fw_fakes; mkdir -p "$RD" "$LG"; awk 'BEGIN { for (i = 0; i < 200; i++) print "[x] filler line of the size cap test, about fifty bytes" }' > "$FWL"; fw_start; wait_grep "$FWL" "watcher started" 5
[ -s "$FWL.1" ] && [ "$(size_of "$FWL")" -lt 4096 ] && ok "fw-watch.log above 4 KB becomes fw-watch.log.1" || bad "log cap: $(ls -l "$LG")"
run logs-clear; rc_is 0; [ ! -e "$FWL.1" ] && [ -s "$RD/fw-watch.rules" ] && [ -s "$RD/fw-watch.pid" ] && fww_alive && expect_out "the firewall watcher runs (pid file): its files in /ramdisk/wlcp were left alone" "logs-clear with the watcher running: logs gone, its files stay" || bad "logs-clear running watcher"
fw_close; run logs-clear; [ -z "$(ls "$RD" | grep '^fw-watch' | grep -v '^fw-watch[.]count$')" ] && ok "logs-clear after close: every fw-watch file gone except fw-watch.count" || bad "logs-clear stopped: $(ls "$RD")"
fww_reap
# ---- the car case (MU1161, 2026-11-22): the stock pf.conf loads three anchors from /etc/pf.data.default; pfctl -nvf prints their rules after
# the main ruleset ("Loading anchor" on stderr), the running unit keeps them inside the anchors (-sr does not show them)
fw_fakes
sh "$W/unit/mnt/app/armle/sbin/pfctl" -nvf "$W/unit/etc/pf.conf" 2>/dev/null | grep -v '^$' | tail -3 > "$W/nvf.tail"; pf_live > "$W/live.txt"
[ "$(grep -c -x 'block return-icmp(host-unr, port-unr) quick all' "$W/nvf.tail")" = 3 ] && ! grep -q 'return-icmp' "$W/live.txt" && ok "car case fake: -nvf of pf.conf ends with the 3 anchor rules, -sr does not show them" || bad "car fake"
fw_start; wait_grep "$FWL" "re-apply 1 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && grep -q "^-nvf $W/unit/etc/pf.data.default$" "$PF/calls" && ! grep -q "(unknown)" "$FWL" \
    && ok "car case: pf.conf with load anchor lines: the anchor file read with -nvf, our block applied" || bad "car open: $(tail -3 "$FWL")"
: > "$PF/calls"; pf_reload "$W/unit/etc/pf.conf"; wait_grep "$FWL" "re-apply 2 of 20" 15 && pf_is_open_on "$W/unit/etc/pf.conf" && ok "car case: a reload of pf.conf -> re-applied" || bad "car re-apply"
touch "$PF/anchor-extra-new"; : > "$PF/calls"; pf_reload "$W/unit/etc/pf.conf"
wait_grep "$FWL" "the rules of the rebuilt file's load anchor lines are not those of its anchor files: not loaded" 10 && ! grep -q "^-f " "$PF/calls" && ok "a rebuilt file with unexpected anchor rules: not loaded" || bad "anchor-extra-new"
fww_reap; fw_fakes; touch "$PF/anchor-extra"; fw_start
wait_grep "$FWL" "base /etc/pf.conf: the rules of its load anchor lines are not those of its anchor files, not watched" 10
grep -q "base /etc/pf.conf: the rules of its load anchor lines are not those of its anchor files, not watched" "$FWL" && [ "$(pf_loads)" = 0 ] && ok "-nvf prints anchor rules that are not those of the anchor file: that base is not watched, nothing loaded" || bad "anchor-extra: $(tail -2 "$FWL")"
fww_reap
# static: the generated script in every shell, and the unit's rules (no printf/tr/cut/rmdir/head/tail/pidin, no nested quotes in backticks)
e=0; for sh in "bash --posix" ksh mksh; do command -v ${sh%% *} > /dev/null 2>&1 || continue; $sh -n "$W/fw-auto.sh" > /dev/null 2>&1 || { e=1; echo "     syntax: $sh"; }; done
[ $e = 0 ] && ok "wlcp-fw.sh: bash --posix -n, ksh -n, mksh -n" || bad "wlcp-fw.sh syntax"
grep -v '^[[:space:]]*#' "$WD/payload/bt/wlcp-fw.sh" | grep -Eq '(^|[ ;|&(`{])(printf|tr|cut|rmdir|head|tail|pidin)([ ;|&)`]|$)' && bad "wlcp-fw.sh calls printf, tr, cut, rmdir, head, tail or pidin" || ok "wlcp-fw.sh calls no printf, tr, cut, rmdir, head, tail, pidin"
! grep -q "/payload\|wlcp/wlcp.sh\|fs/sda0" "$WD/payload/bt/wlcp-fw.sh" && ok "wlcp-fw.sh names no path of the SD card" || bad "card path in wlcp-fw.sh"

# ---- the Mac test card end to end: button refusals, the mode through the guard
standins() {   # the unit has no printf, tr, cut, rmdir: stand-ins that fail like the unit, in the card's wlcp.sh
    awk '{print} /^unset LD_PRELOAD$/ && !d {
        print "printf() { echo \"printf: cannot execute\" >&2; return 1; }"; print "tr() { echo \"tr: cannot execute\" >&2; return 1; }"
        print "cut() { echo \"cut: cannot execute\" >&2; return 1; }"; print "rmdir() { echo \"rmdir: cannot execute\" >&2; return 1; }"; d=1}' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp.sh.t" && mv "$W/sd/wlcp/wlcp.sh.t" "$W/sd/wlcp/wlcp.sh"
}
rx_unit; run wl-mac-test; rc_is 1; expect_out "MAC_TEST_NOT_ON_THIS_CARD" "Mac test button on a card without --start-target: refused"
mac_unit() { g_reap; wl_unit; id_put; rm -rf "$W/sd/wlcp"; cp -R "$W/../wlcp-mac" "$W/sd/wlcp"; standins; }
mac_unit; run wl-mac-test; rc_is 1; expect_out "MAC_TEST_OVERLAY_NOT_INSTALLED" "Mac test button before WL install: refused"
run wl-install; rc_is 0; cmp -s "$BTD/wlcpd-mac.conf" "$W/sd/wlcp/payload/bt/wlcpd-mac.conf" && [ ! -e "$BTD/wlcp-fw.sh" ] && ok "Mac card: the overlay installed, no firewall script (--no-auto-fw)" || bad "mac install"
run wl-mac-test; rc_is 1; expect_out "MAC_TEST_GUARD_NOT_RUNNING" "Mac test button without a running guard: refused"
new_start; o=$(BT_FAKE_WAIT=1 rwrun); wait_file "$RD/receiver-ready" 10; APP=$(pidof_d airplayd)
run wl-mac-test; rc_is 0; expect_out "WLCP_MAC_TEST_OK target=10.173.189.20:7100" "Mac test button: OK, the target named"; sleep 0.3
! alive "$APP" && grep -q "overlay=$BTD/wlcpd-mac.conf" "$WDREC/env" && grep -q "^v=1 mode=mac" "$RD/receiver-ready" && ok "  ... the guard switched: airplayd off, wlcpd with the overlay, receiver-ready" || bad "mac via button: $(tail -3 "$GLOG")"
run wl-status; expect_out "Mac test mode ON" "WL status shows the Mac test mode"; expect_out "automatic firewall: not on this card" "  ... and no automatic firewall"
run wl-uninstall; rc_is 0; [ ! -e "$RD/mac-test" ] && [ ! -e "$RD/receiver-ready" ] && ok "uninstall: mac-test and receiver-ready gone" || bad "mac leftovers"
g_reap

# ------------------------------------------------------------------------------------------ rcc
section rcc "the script on RCC: no local awk (gawk of MMX through on -f mmx, MMX-view paths), no awk at all, df with a header"
# fake `on`: only "on -f mmx /mnt/app/armle/usr/bin/gawk ARGS" (and other commands, mapped the same way); logs the arguments as
# handed over, maps the MMX-view paths back into the fake unit (the real `on` runs gawk on MMX, where they are real paths)
cat > "$W/fakebin/on" <<'FEOF'
#!/bin/sh
[ "$1" = -f ] && [ "$2" = mmx ] || { echo "fake on: unexpected call: $*" >&2; exit 99; }
shift 2
if [ "$1" = /mnt/app/armle/usr/bin/gawk ]; then shift; echo "$*" >> "$WLCP_FAKE_ON_LOG"; set -- awk "$@"
else echo "$*" >> "$WLCP_FAKE_ON_LOG.cmd"; fi
n=$#
while [ $n -gt 0 ]; do
    a=$1; shift
    case "$a" in /mnt/*|/ramdisk/*|/dev/*|/etc/*) a="$WLCP_TEST_ROOT$a" ;; esac
    set -- "$@" "$a"; n=$((n - 1))
done
exec "$@"
FEOF
chmod 755 "$W/fakebin/on"
export WLCP_FAKE_ON_LOG="$W/on.calls"
rcc_script() { awk '{ print } /^unset LD_PRELOAD$/ && !d { print "awk() { echo \"awk: cannot execute\" >&2; return 127; }"; d=1 }' "$W/sd/wlcp/wlcp.sh" > "$W/sd/wlcp/wlcp.sh.t" && mv "$W/sd/wlcp/wlcp.sh.t" "$W/sd/wlcp/wlcp.sh"; }
runrcc() { grep -q '^awk() {' "$W/sd/wlcp/wlcp.sh" || rcc_script; WLCP_TEST_AWK_HOW=mmx WLCP_TEST_ON="$W/fakebin/on" run "$@"; }
wl_unit; rm -f "$W/on.calls"; runrcc verify; rc_is 0; expect_out "awk: mmx" "rcc: verify names the awk route"
runrcc wl-install; rc_is 0; expect_out "WL_INSTALL_OK" "rcc: WL install"; is_installed && ok "  ... installed" || bad "rcc install"
mkdir -p "$RD" "$LG"; echo "[10] INFO wlcpd starting, pid 1" > "$LG/wlcpd.log"; echo "[11] INFO listening on bridge port 57342" >> "$LG/wlcpd.log"; echo "[12] x" > "$LG/fw-watch.log"
runrcc wl-status; rc_is 0; expect_out "WLCP_STATUS_OK wl=on" "rcc: WL status"; expect_out "fw-watch.log, last line: \[12\] x" "  ... its awk lines work through on"
[ -s "$W/on.calls" ] && ! grep -q "$W/unit" "$W/on.calls" && grep -q ' /mnt/ota/wlcp/logs/' "$W/on.calls" && ok "rcc: every awk ran through on -f mmx with MMX-view paths ($(wc -l < "$W/on.calls" | tr -d ' ') calls)" || bad "rcc: on calls: $(head -3 "$W/on.calls" 2>/dev/null)"
printf 'prio_audio = 20\nduck_mode = off\n' > "$P/airplayd-tune.conf"; runrcc duck factory; rc_is 0
expect_out "RESULT=DUCK_factory effective=factory" "rcc: duck factory through on -f mmx"
[ "$(cat "$P/airplayd-tune.conf")" = "$(printf 'prio_audio = 20\nduck_mode = factory')" ] && [ ! -e "$P/airplayd-tune.conf.new" ] && grep -q ' /mnt/persist/wlcp/airplayd-tune.conf' "$W/on.calls" \
    && ok "  ... the overlay rewritten (other line kept), its awk read it in MMX view" || bad "rcc duck: $(cat "$P/airplayd-tune.conf")"
runrcc duck soft; rc_is 0; [ "$(cat "$P/airplayd-tune.conf")" = "prio_audio = 20" ] && ok "rcc: duck soft removes the line" || bad "rcc duck soft"
runrcc wl-uninstall; rc_is 0; cmp -s "$BTS" "$FAKEBT" && [ ! -e "$BTD" ] && ok "rcc: uninstall: factory file back, bt/ gone without rmdir" || bad "rcc uninstall"
cat > "$W/fakebin/on0" <<'FEOF'
#!/bin/sh
"$(dirname "$0")/on" "$@"
exit 0
FEOF
chmod 755 "$W/fakebin/on0"
wl_unit; rcc_script; base_s=$(snap_unit); WLCP_TEST_AWK_HOW=mmx WLCP_TEST_ON="$W/fakebin/on0" run wl-install; rc_is 1
expect_out "gawk probe failed (status 0)" "an on that loses the exit status: the probe fails"; expect_out "WLCP_FAIL=TOOL_MISSING_awk" "  ... refused"
[ "$(snap_unit)" = "$base_s" ] && ok "  ... the unit is unchanged" || bad "probe failure changed the unit"
grep -q 'WLCP_TEST_ROOT:-}" \] && \[ -n "${WLCP_TEST_AWK_HOW' "$W/sd/wlcp/wlcp.sh" && grep -q 'WLCP_TEST_ROOT:-}" \] && ONBIN=' "$W/sd/wlcp/wlcp.sh" \
    && ok "WLCP_TEST_AWK_HOW and WLCP_TEST_ON are honoured only under WLCP_TEST_ROOT" || bad "test knobs not gated"
wl_unit; base_s=$(snap_unit); WLCP_TEST_AWK_HOW=none run verify; rc_is 1; expect_out "WLCP_FAIL=TOOL_MISSING_awk" "no awk on any route: refused"
[ "$(snap_unit)" = "$base_s" ] && ok "  ... the unit is unchanged" || bad "no awk: the unit changed"
wl_unit; touch "$W/df/header"; run verify; expect_out "free on /mnt/persist: 100000 KB" "df with a header line: free space still read"
wl_unit; touch "$W/df/wrap"; run verify; expect_out "free on /mnt/persist: 100000 KB" "df row wrapped after a long device name: free space still read"
wl_unit; dfset persist 100; run wl-install; expect_out "LOW_SPACE_PERSIST_100_KB_FREE_NEED_512" "df without a header, 100 KB free: refused for space (the amount is known)"

# ---- the end
[ -s "$W/noexec" ] && { bad "wlcp.sh called a command the unit does not have ($(wc -l < "$W/noexec" | tr -d ' ') runs)"; sort -u "$W/noexec" | head -5 | sed 's/^/       | /'; } \
    || ok "no run of wlcp.sh called printf, tr, cut or rmdir"
echo "FAILED CHECKS: $FAILS"
[ $FAILS -gt 255 ] && exit 255
exit $FAILS
