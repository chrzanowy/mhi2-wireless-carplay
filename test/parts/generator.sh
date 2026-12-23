# SPDX-License-Identifier: GPL-3.0-or-later
# title: the test build: version, GEM menu, payload, flag list bt/FLAGS
# runs: once
# quick: yes
use build; build_inputs "$W"   # its own build, not the shared one: the generator is what is tested here
WD=$W/wlcp
PYC "$R/card/gen_wlcp.py" "$WD" "${FK_ARGS[@]}" > "$W/gen.out" 2>&1 \
    && ok "test build of wlcp/ generated ($(cat "$W/gen.out"))" || { bad "generator failed"; cat "$W/gen.out"; exit 255; }
# a second build of the same inputs: the same version (the version is a hash of everything on the card)
PYC "$R/card/gen_wlcp.py" "$W/wlcp-again" "${FK_ARGS[@]}" > "$W/gen2.out" 2>&1 && [ "$(cat "$W/gen2.out")" = "$(cat "$W/gen.out")" ] \
    && ok "the same inputs give the same version" || bad "version not reproducible: $(cat "$W/gen2.out")"
V0=$(sed -n 's/^WLCP_VERSION="\(.*\)"$/\1/p' "$WD/wlcp.sh")
echo "$V0" | grep -Eq '^wlcp-20[0-9]{10}-test$' && ok "a test build is named by date: $V0 (wlcp-YYYYMMDDHHMM-test)" || bad "test build version: '$V0'"
# the Mac test card (--start-target): the wlcpd template carries the key file and version CarPlayStartSession needs
PYC "$R/card/gen_wlcp.py" "$W/wlcp-mac" --test-build --stock-sha1 "$S1" --stock-sha256 "$S256" --stock-size "$SZ" --wlcpd-bin "$W/fake-wlcpd" \
    --airplayd-bin "$W/fake-rxd" --bonjour-bin "$W/fake-rxd" --bridge-lib "$W/fake-lib" --start-target 10.173.189.20:7100 --no-auto-fw > "$W/gen-mac.out" 2>&1 \
    && ok "test build of wlcp/ with the Mac test (--start-target, --no-auto-fw) generated" || { bad "generator with the Mac test failed"; cat "$W/gen-mac.out"; }
# the GEM menu: exactly these buttons, these labels (the GEM texts the car steps quote)
PYC - "$R" "$WD" "$W/wlcp-mac" <<'PYEOF' && ok "GEM: exactly the 24 buttons of the WL card (3 ducking modes among them) (and WL Mac test on the Mac card, no switch auto-fw there), exact labels and arguments" || bad "GEM buttons"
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
      ("client-wifi", "CLIENT_PAUSE_DISABLED"), ("bt-client", "BT_CLIENT_ON"), ("bt-page", "BT_PAGE_ON"), ("dnsmasq-auth", "DNSMASQ_AUTH_OFF")]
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
assert got == dict((n, (a, l)) for n, a, l in want) and len(want) == 25, sorted(set(got) ^ set(n for n, _, _ in want))
gm = menu(mac)
assert set(gm) == set(got) - {"sw-auto-fw"} | {"wl-mac-test"}, sorted(gm)
assert gm["wl-mac-test"] == ("wl-mac-test", "WL Mac test: send the phone to the Mac (IP:PORT from the card) until the next restart; receiver off meanwhile")
for n, (a, l) in got.items():
    assert l.isascii() and '"' not in l, n
for gone in ("wifi-test", "wl-diag", "bt-on", "bt-confirm", "bt-retry", "fw-status", "fw-open", "fw-close", "wifi-shape", "nvss", "display-restore", "textprobe", "bt-remove", "bt-status", "bt-log-save"):
    assert not [n for n in got if n.startswith(gone)], gone
PYEOF
# the payload: the wrapper of unit/, the guard, the firewall script, the configs = templates + card lines
PYC - "$R" "$W" <<'PYEOF' && ok "payload: wrapper = unit/btstack.wrapper.sh, guard, bridge library and daemons as given, configs = templates + card lines (no identity; picture, sound and mic always on), no media overlays, firewall script = fw definitions + watcher body; manifest rows in order" || bad "payload"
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
at = (R / "card/templates/airplayd.conf").read_text()
for k, v in C.FW.airplayd.items():
    assert at.count("%s = @@%s@@\n" % (k, k)) == 1, k
    at = at.replace("@@%s@@" % k, v)
assert "@@" not in at and ac.startswith(at)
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
                "WLDRV", "OEM_ICON", "RX_FW", "FLAGS"], keys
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
assert 'DEFAULT_ON_FRESH="BT_CLIENT_ON BT_RELEASE_ON"' in t and 'DEFAULT_ON_UPDATE="BT_CLIENT_ON BT_RELEASE_ON"' in t and 'OLD_DEFAULT_FILES="DNSMASQ_AUTH_OFF"' in t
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
assert "MAC_CONF" in mk and "RX_FW" not in mk and mk[-1] == "FLAGS", mk
ov = (W / "wlcp-mac/payload/bt/wlcpd-mac.conf").read_text()
assert [l.split(" = ")[0] for l in ov.splitlines() if l and not l.startswith("#")] == ["send_start_session", "start_ip", "start_port"]
assert "start_ip = 10.173.189.20\n" in ov and "start_port = 7100\n" in ov
PYEOF
# the flag list bt/FLAGS (contract FLAGS 1 with the CP and AA projects): syntax, switches, known files, safe conf keys, features
PYC - "$R" "$W" <<'PYEOF' && ok "flag list bt/FLAGS: header FLAGS 1, ASCII/LF records, every switch with its sense and fresh default, known files with one trailing * at most, conf keys and defaults as in the daemons' sources, no secret-like key, features backed by code" || bad "flag list"
import pathlib, re, sys
R, W = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]); sys.path.insert(0, str(R / "card"))
import wlcp_card as C
raw = (W / "wlcp/payload/bt/FLAGS").read_bytes()
ver = re.search(r'(?m)^WLCP_VERSION="(.*)"$', (W / "wlcp/wlcp.sh").read_text()).group(1)
assert raw == C.flags_file(ver).encode("ascii") and raw.isascii() and b"\r" not in raw and raw.endswith(b"\n") and b"\n\n" not in raw
lines = raw.decode().split("\n")[:-1]
assert lines[0] == "FLAGS 1" and lines[1] == "pkg|wl|" + ver, lines[:2]
NF = {"pkg": 3, "feature": 2, "dir": 2, "flag": 6, "known": 2, "conf": 4}
recs = [l.split("|") for l in lines[1:]]
for r in recs:
    assert r[0] in NF and len(r) == NF[r[0]] and all(x and x == x.strip() for x in r[1:] if not (r[0] == "flag" and x is r[5])), r
assert [r[0] for r in recs].count("pkg") == 1 and [r[1] for r in recs if r[0] == "dir"] == ["/mnt/persist/wlcp"]
flags = dict((r[1], r[2:]) for r in recs if r[0] == "flag")
assert len(flags) == len([r for r in recs if r[0] == "flag"])
fresh = set(C.DEFAULT_ON_FRESH) | {"ENABLED"}
for n, f, _ in C.SWITCHES:
    sense = "enable" if n in C.INVERTED else "kill"
    want = "on" if (f in fresh) == (sense == "enable") else "off"
    assert flags[n][:3] == ["/mnt/persist/wlcp/" + f, sense, want], (n, flags[n])
assert flags["dnsmasq-auth"][1:3] == ["kill", "on"] and flags["bt-client"][1:3] == ["enable", "on"] and flags["bt-page"][1:3] == ["enable", "off"] and flags["bt-release"][1:3] == ["enable", "on"]
files = [v[0] for v in flags.values()]
assert len(set(files)) == len(files)
for v in flags.values():
    assert v[1] in ("kill", "enable") and v[2] in ("on", "off") and len(v[3]) <= 40 and v[3].isascii()
for f in C.DEFAULT_ON_FRESH:
    assert "/mnt/persist/wlcp/" + f in files, f
# every switch file without a button is read by the unit-side code (C, Java, shell)
src = "".join(p.read_text(errors="replace") for d in ("common", "bthook", "wlcpd", "airplayd/src", "hmi/src", "unit", "card") for p in (R / d).rglob("*")
              if p.is_file() and p.suffix in (".c", ".h", ".java", ".sh", ".in"))
for n, f, _, _ in C.FLAGS_NO_BUTTON:
    assert re.search(r"[\"/ ]%s[\"\s;)]" % re.escape(f), src), f
known = [r[1] for r in recs if r[0] == "known"]
for k in known:
    assert k.startswith("/mnt/persist/wlcp/") and "/" not in k[len("/mnt/persist/wlcp/"):], k
    body = k[:-1] if k.endswith("*") else k
    assert not re.search(r"[*?\[\]]", body), k
    assert not [f for f in files if f.startswith(body)], k   # a known file never hides a flag
for want in ("settings*", "phones*", "gem.log*", "identity*", "pairing*", "forget.pending*", "bt-last-phone*", "bt-local-addr*"):
    assert "/mnt/persist/wlcp/" + want in known, want
assert not set(known) & set(files) and not [k for k in known if k.rstrip("*").rsplit("/", 1)[1] in C.OBSOLETE_SWITCH_FILES]
# conf keys: safe, known to the daemon, default as in its sources
confs = [r[1:] for r in recs if r[0] == "conf"]
assert confs and len(set((p, k) for p, k, _ in confs)) == len(confs)
inst = {"/mnt/app/wlcp/bt/airplayd.conf": "airplayd", "/mnt/app/wlcp/bt/wlcpd.conf": "wlcpd", C.TUNE_PATH: "airplayd", C.SECOND_PATH: "airplayd"}
apc = (R / "airplayd/src/ap_conf.c").read_text(); wdc = (R / "wlcpd/wlcp_conf.c").read_text()
dfl = {"airplayd": C.conf_defaults("airplayd/airplayd.conf.example"), "wlcpd": C.conf_defaults("wlcpd/wlcpd.conf.example")}
body = apc[apc.index("void ap_conf_defaults("):]
body = body[:body.index("\n}\n")]
# duck_mode: one record, from airplayd's tuning overlay (the file wlcp.sh duck edits), a key airplayd takes there; the installed
# airplayd.conf sets neither duck_mode nor tune_path (else the overlay's default would not be the mode in force)
assert C.TUNE_PATH == "/mnt/persist/wlcp/airplayd-tune.conf" and "/mnt/persist/wlcp/airplayd-tune.conf*" in known
assert [(p, k) for p, k, _ in confs if k == "duck_mode"] == [(C.TUNE_PATH, "duck_mode")]
assert '"%s"' % C.TUNE_PATH in apc and re.search(r'strcpy\(c->tune_path, "%s"\)' % re.escape(C.TUNE_PATH), apc)
tk = apc[apc.index("TUNE_KEYS[] = {"):]; tk = tk[:tk.index("NULL}")]
for p, k, _ in confs:
    if p == C.TUNE_PATH:
        assert '"%s"' % k in tk, k
# the second screen: one record, from the other project's file; the installed airplayd.conf neither switches it on nor moves the file
assert C.SECOND_PATH + "*" in known and [(p, k) for p, k, _ in confs if k.startswith(("alt_", "cluster_"))] == [(C.SECOND_PATH, "alt_enable")]
assert re.search(r'strcpy\(c->second_screen_path, "%s"\)' % re.escape(C.SECOND_PATH), apc)
tpl = (R / "card/templates/airplayd.conf").read_text() + (W / "wlcp/payload/bt/airplayd.conf").read_text()
assert not re.search(r"(?m)^[ \t]*(duck_mode|tune_path|second_screen_path|alt_\w+|cluster_\w+)[ \t]*=", tpl)
for p, k, d in confs:
    assert p in inst, p
    assert not C.FLAGS_CONF_DENY.search(k), k
    assert not re.search(r"(?i)addr|mac|key|ssid|pass|serial|identity|psk|secret|token", k), k
    assert k not in C.IDENTITY_KEYS[inst[p]] and k not in C.NEVER_IN_TEMPLATE[inst[p]], k
    if inst[p] == "airplayd":
        m = re.search(r'\{"%s", D?[SUB]\((\w+(?:, [a-z]\w*)?)' % re.escape(k), apc)   # DB(alt, enable) = c->alt.enable
        assert m, k
        fld = re.escape(m.group(1).replace(", ", "."))
        # the first assignment in ap_conf_defaults (the QNX branch comes first), chained ones too; none = 0 (memset)
        v = re.search(r'(?:c->\w+ = )*c->%s = (?:c->\w+ = )*([0-9]+);|strcpy\(c->%s, "([^"]*)"\)' % (fld, fld), body)
        src_d = "0" if not v else v.group(1) if v.group(1) is not None else v.group(2)
        if ("B(%s)" % m.group(1)) in apc:
            src_d = "yes" if src_d == "1" else "no"
        assert d == src_d, (k, d, src_d)
    else:
        assert re.search(r'"%s"' % re.escape(k), wdc), k
        assert k in dfl["wlcpd"] and dfl["wlcpd"][k] == d, (k, d, dfl["wlcpd"].get(k))   # the example's first default line
        wsrc = {"wifi_source": ("wifi_from_uaputl", "config"), "send_start_session": ("start_enabled", "no"),
                "session_port": ("session_port", "0"), "ident_route_guidance": ("ident_route_guidance", "no"),
                "ident_dup_params": ("ident_dup_params", "yes"), "link_detect": ("link_detect", "yes")}
        if k in wsrc:
            wbody = wdc[wdc.index("void wlcp_conf_defaults("):]; wbody = wbody[:wbody.index("\n}\n")]
            m = re.search(r"c->%s = ([0-9]+);" % wsrc[k][0], wbody)
            sv = m.group(1) if m else "0"
            if k in ("wifi_source",):
                sv = "config" if sv == "0" else "uaputl"
            elif k != "session_port":
                sv = "yes" if sv == "1" else "no"
            assert sv == d, (k, d, sv)
    if k in dfl[inst[p]]:
        assert dfl[inst[p]][k] == d, (k, d, dfl[inst[p]][k])
assert dict(((p, k), d) for p, k, d in confs)[("/mnt/app/wlcp/bt/wlcpd.conf", "language")] == re.search(r'strcpy\(c->lang, "([^"]*)"\)', wdc).group(1)
assert "c->log_level = WL_INFO;" in wdc and ("/mnt/app/wlcp/bt/wlcpd.conf", "log_level", "info") in C.FLAGS_CONF
# the deny pattern itself catches what it must
for bad in ("bt_addr", "device_id_MAC", "start_public_key", "wifi_ssid", "wifi_passphrase", "serial", "Identity", "psk", "client_secret", "token"):
    assert C.FLAGS_CONF_DENY.search(bad), bad
# features: listed exactly when their code marker is in this tree
feats = [r[1] for r in recs if r[0] == "feature"]
assert feats == list(C.FEATURES) and "wl-flags" not in feats and "soft-duck" in feats
for t, (f, marker) in C.FEATURE_MARKERS.items():
    assert (t in feats) == (marker in (R / f).read_text()), t
assert set(feats) <= set(C.FEATURE_MARKERS)
PYEOF
part_end
