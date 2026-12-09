# SPDX-License-Identifier: GPL-3.0-or-later
"""Shared parts of the wlcp card tools: pins, the wlcp/ payload generator, the GEM menu file. Not run directly.

Everything the unit-side dispatcher (wlcp.sh) needs is generated here from card/wlcp.sh.in, unit/btstack.wrapper.sh and the
libraries in prebuilt/. The GEM card holds no file of the M.I.B. tool tree (third party, never part of this repository): its menu
file is our own (esd_file). Only the service card still starts from the user's M.I.B. tree (card/build_service_card.py).
"""
import hashlib
import os
import pathlib
import re
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
PROJ = HERE.parent

# ---- pins ---------------------------------------------------------------------------------------------------------
# The factory Bluetooth stack of firmware MU1161: /mnt/app/eso/bin/apps/btstack. Any other content is refused.
STOCK_BT_PATH = "/mnt/app/eso/bin/apps/btstack"
STOCK_BT_SHA256 = "77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708"
STOCK_BT_SHA1 = "871072f44ad793a2110bb50cd41e001723b46d0e"   # the unit has only sha1sum (wlcp.sh maps sha256 -> sha1)
STOCK_BT_SIZE = 1846500

# The bridge library of prebuilt/ (bthook/build.sh output, the register source built with -DWLCP_BTHOOK_BRIDGE, two byte-identical
# builds). Installed as /mnt/app/wlcp/bt/libwlcp_bthook_bridge.so; the wrapper preloads it with WLCP_BTHOOK=bridge. A card is built
# only from exactly this file. (prebuilt/ also keeps the libraries and probes of the earlier staged levels; no card carries them.)
PINNED_BRIDGE_LIB = ("libwlcp_bthook_bridge.so", "97a996dd18b2a992ca9131dc829fbc6961b131a5af73f6d31c9e5a69060bb5be", 58698)

# The daemon wlcpd (wlcpd/build.sh output, two byte-identical builds; NEEDED libsocket.so.3 + libc.so.3); a card is built only from
# exactly this file.
PINNED_WLCPD = ("wlcpd", "f41c7acb662f44f1bb10e6479e5713b71e33d2cd2ff1c1d04b4374c9e3d9fb8f", 162647)

# wlcpd's config is the user's private file (never in this repository): the builder takes it only from an explicit path. On the unit
# the WL install appends ONE line "uaputl_path = DIR/uaputl" for the first of these directories that holds an executable uaputl (the
# daemon takes the last value of a key); each composed file is pinned at build time, so the installed config is checked by hash too.
UAPUTL_DIRS = ("/mnt/app/armle/sbin", "/sbin", "/usr/sbin", "/bin", "/usr/bin")
WLCPD_CONF_MAX = 16384           # wlcpd refuses a larger config (CONF_MAX_BYTES in wlcpd/wlcp_conf.c)
WLCPD_CONF_LINE_MAX = 297        # its line buffer is 300 bytes with the newline
# keys the wrapper and the card rely on: the config may only repeat their defaults
WLCPD_FIXED = {"log_path": "/mnt/ota/wlcp/logs/wlcpd.log", "pid_path": "/ramdisk/wlcp/wlcpd.pid", "bridge_addr": "127.0.0.1",
               "bridge_port": "57342", "receiver_gate": "/ramdisk/wlcp/receiver-ready", "bt_phone_path": "/ramdisk/wlcp/bt-phone",
               # the settings app (wlcpd/wlcp_app.h): the files the guard, airplayd and the HMI package use, airplayd's ctl_port
               "app_persist_dir": "/mnt/persist/wlcp", "app_ram_dir": "/ramdisk/wlcp", "app_ctl_port": "57344"}

# The own receiver: airplayd (airplayd/build.sh) and wlcp-bonjour (bonjour/build.sh), each two byte-identical QNX builds; a card is
# built only from exactly these files. The supervisor unit/wlcp-guard.sh starts them (and wlcpd) at every unit start with WL on.
PINNED_AIRPLAYD = ("airplayd", "b76aa51cf31798346ce5d603871cf13f41d2c9ae68ce4c2422a8a053820de6bf", 889725)
PINNED_BONJOUR = ("wlcp-bonjour", "336cfc4cb2a1b1074e9b786b2b71b57ada8042d48f31a24653b974cf4b92f5eb", 46693)
# Their configs are the user's private files (never in this repository). The card appends these lines to each (both daemons take
# the last value of a key); a private config may only repeat them. The pairing identity lives in /mnt/persist/wlcp/pairing (written
# by airplayd at run time; /mnt/app is not assumed writable outside a card action); logs, pid files and the HMI files in /ramdisk.
# Logs (user decision 2026-11-28): /mnt/ota/wlcp/logs, all WL logs together at most 512 KB (wlcpd 2x64, airplayd 2x64, its
# stats 2x16, wlcp-bonjour 32, bthook 2x32, guard 2x32, hmi 2x24, wrapper 2x4, fw-watch 2x4), nothing written below 1024 KB free.
AIRPLAYD_CARD = (("log_path", "/mnt/ota/wlcp/logs/airplayd.log"), ("log_cap_kb", "64"), ("log_floor_kb", "1024"),
                 ("stats_log_path", "/mnt/ota/wlcp/logs/airplayd-stats.log"), ("stats_log_kb", "16"),
                 ("pid_path", "/ramdisk/wlcp/airplayd.pid"),
                 ("oem_icon_label", "WL"), ("oem_icon_file", "/mnt/app/wlcp/bt/oem-icon.png"),
                 ("pi_file", "/mnt/persist/wlcp/pairing/pi"), ("pk_file", "/mnt/persist/wlcp/pairing/pk.hex"),
                 ("ltsk_file", "/mnt/persist/wlcp/pairing/ltsk"), ("peers_file", "/mnt/persist/wlcp/pairing/peers"),
                 ("hmi_session_path", "/ramdisk/wlcp/hmi/session"), ("hmi_request_path", "/ramdisk/wlcp/hmi/request"),
                 ("hmi_hint_path", "/ramdisk/wlcp/hmi-hint"),
                 # media off in the base config: only the media switches (overlays bt/airplayd-<name>.conf) turn them on
                 ("video_backend", "none"), ("audio_sink", "none"), ("mic_source", "none"))
BONJOUR_CARD = (("log_path", "/mnt/ota/wlcp/logs/wlcp-bonjour.log"), ("pid_path", "/ramdisk/wlcp/wlcp-bonjour.pid"),
                ("log_cap_kb", "32"), ("pi_file", "/mnt/persist/wlcp/pairing/pi"), ("pk_file", "/mnt/persist/wlcp/pairing/pk.hex"))
# keys whose value would turn a test feature on: refused in a card config
RX_REFUSED = {"test_hooks": ("no",), "auth_signer": ("mfi", "none"), "cluster_create_ring": ("no",), "allow_ephemeral_ports": ("no",)}
# airplayd's sockets that the phone starts (airplayd/IPC.md "Ports"): each must be a port the hotspot firewall of wlcp.sh opens
# (FW_TCP / FW_UDP in unit/wlcp-fw-defs.inc.sh, the one list the watcher loads); audio_port_base takes 6 ports (3 streams x data, control)
AIRPLAYD_FW_TCP = ("listen_port", "event_port", "screen_port", "alt_screen_port", "data_port")
AIRPLAYD_FW_UDP = ("keepalive_port", "timing_port", "audio_port_base")
AIRPLAYD_AUDIO_PORTS = 6
# The firewall watcher (card option auto_fw, on by default): bt/wlcp-fw.sh = the fw definitions block of unit/wlcp-fw-defs.inc.sh +
# unit/wlcp-fw-watch.inc.sh. wlcp-guard runs it at its start.
FW_DEFS = PROJ / "unit/wlcp-fw-defs.inc.sh"
FW_DEFS_BEGIN = "# >>> fw definitions"
FW_DEFS_END = "# <<< fw definitions"
# The Mac test (card option start_target IP:PORT, needs the receiver): bt/wlcpd-mac.conf, an overlay wlcpd reads after its config
# (wlcpd -o) while the GEM button "WL Mac test" has switched the mode on (until the next restart). Only these keys.
MAC_KEYS = ("send_start_session", "start_ip", "start_port")
RX_CONF_MAX = 16384             # far below what either daemon reads; the card's lines are added
RX_CONF_LINE_MAX = 500          # both read lines of at most 511 bytes

BASE_VERSION = "wlcp"
STAMP_RE = re.compile(r"^20[0-9]{10}$")


def stamp(test_build=False):
    """The version stamp YYYYMMDDHHMM (Polish local time; user decision 2026-11-28: versions by date, not by hash):
    WLCP_STAMP when set, else the time of the repository's last commit, so two builds of one commit are byte-identical.
    A real build from a tree with uncommitted changes needs WLCP_STAMP (the commit time would name other content)."""
    env = os.environ.get("WLCP_STAMP", "")
    if env:
        if not STAMP_RE.match(env):
            die("WLCP_STAMP must be YYYYMMDDHHMM: %r" % env)
        return env
    git = ["git", "-C", str(PROJ)]
    try:
        ct = int(subprocess.run(git + ["log", "-1", "--format=%ct"], capture_output=True, text=True, check=True).stdout.strip())
        dirty = subprocess.run(git + ["status", "--porcelain"], capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, ValueError, subprocess.CalledProcessError):
        if test_build:
            return "200001010000"
        die("no git commit time for the version stamp: set WLCP_STAMP=YYYYMMDDHHMM")
    if dirty and not test_build:
        die("uncommitted changes: commit first or set WLCP_STAMP=YYYYMMDDHHMM")
    try:
        from zoneinfo import ZoneInfo
        import datetime
        return datetime.datetime.fromtimestamp(ct, ZoneInfo("Europe/Warsaw")).strftime("%Y%m%d%H%M")
    except Exception:
        return time.strftime("%Y%m%d%H%M", time.localtime(ct))


# The GEM menu file of the card: the ONLY menu file GEM reads from the SD card. GEM finds it through the link
# engdefs/z_Launcher-sda0.esd on the unit, which M.I.B. - More Incredible Bash (MIBonk & MIB-Wiki, GPL) made the first time it ran
# on that unit; so the card's menu shows only on a unit where M.I.B. has run once. Our own file: no M.I.B. file is on the card.
MENU_ESD_REL = "esd/Launcher-sda0.esd"
MENU_SCREEN = "=>M.I.B.<="              # M.I.B.'s screen name and place under GEM main, kept so the link above finds our buttons
MENU_SCREEN_LINE = "screen   %s main" % MENU_SCREEN
MENU_SCRIPT_RE = re.compile(r'^    value   sys 1 0x0100 "/net/mmx/fs/sda0/([^"]+)"$')


def sha256(b):
    return hashlib.sha256(b).hexdigest()


def sha1(b):
    return hashlib.sha1(b).hexdigest()


def die(msg):
    sys.exit("build_card: " + msg)


def read_pinned(path, want_sha, want_size, label):
    data = pathlib.Path(path).read_bytes()
    if sha256(data) != want_sha or len(data) != want_size:
        die("%s is not the pinned file (%s)" % (label, path))
    return data


def wlcpd_conf_bytes(path):
    """The private wlcpd config, checked the way wlcpd reads it, ending in a newline. Error texts name line numbers and key names
    only: no value of the file is ever printed."""
    p = pathlib.Path(path)
    if not p.is_file():
        die("wlcpd config not found (give the path of the private file with --wlcpd-conf)")
    data = p.read_bytes()
    if not data.endswith(b"\n"):
        data += b"\n"
    if b"\0" in data:
        die("wlcpd config: contains a NUL byte")
    longest = max(len("uaputl_path = %s/uaputl\n" % d) for d in UAPUTL_DIRS)
    if len(data) + longest > WLCPD_CONF_MAX:
        die("wlcpd config: too large (wlcpd reads at most %d bytes, the unit adds one line)" % WLCPD_CONF_MAX)
    for n, raw in enumerate(data.split(b"\n")[:-1], 1):
        if len(raw) > WLCPD_CONF_LINE_MAX:
            die("wlcpd config: line %d is too long for wlcpd" % n)
        line = raw.strip(b" \t\r")
        if not line or line.startswith(b"#"):
            continue
        if b"=" not in line:
            die("wlcpd config: line %d has no '='" % n)
        key, val = line.split(b"=", 1)
        key = key.strip(b" \t").decode("ascii", "replace")
        val = val.strip(b" \t\r")
        if len(val) >= 2 and val[:1] == b'"' and val[-1:] == b'"':
            val = val[1:-1]
        if key in WLCPD_FIXED and val.decode("ascii", "replace") != WLCPD_FIXED[key]:
            die("wlcpd config: line %d sets %s to another value than %s (the card relies on that one)" % (n, key, WLCPD_FIXED[key]))
    return data


def conf_keys(example):
    """Every key that EXAMPLE (a daemon's *.conf.example in this repository) names, commented out or not."""
    import re
    return set(m.group(1) for m in re.finditer(r"^#?([a-z][a-z0-9_.]*) =( |$)", (PROJ / example).read_text(), re.M))


def rx_conf_lines(path, label):
    """The private config of a receiver daemon as [(line number, key, raw value text, value)] after the checks both daemons apply;
    error texts name line numbers and keys only, never a value."""
    p = pathlib.Path(path)
    if not p.is_file():
        die("%s config not found (give the path of the private file)" % label)
    data = p.read_bytes()
    if b"\0" in data:
        die("%s config: contains a NUL byte" % label)
    if len(data) > RX_CONF_MAX:
        die("%s config: too large (at most %d bytes)" % (label, RX_CONF_MAX))
    out = []
    for n, raw in enumerate(data.split(b"\n"), 1):
        if len(raw) > RX_CONF_LINE_MAX:
            die("%s config: line %d is too long" % (label, n))
        line = raw.strip(b" \t\r")
        if not line or line.startswith(b"#"):
            continue
        if b"=" not in line:
            die("%s config: line %d has no '='" % (label, n))
        key, val = line.split(b"=", 1)
        key = key.strip(b" \t").decode("ascii", "replace")
        text = val.strip(b" \t\r")
        val = text[1:-1] if len(text) >= 2 and text[:1] == b'"' and text[-1:] == b'"' else text
        out.append((n, key, text, val.decode("utf-8", "replace")))
    return data if data.endswith(b"\n") or not data else data + b"\n", out


def rx_check(lines, label, known, fixed, prefixes=()):
    """Unknown keys, card keys moved elsewhere and test features are refused; returns {key: last value}."""
    last = {}
    fixed = dict(fixed)
    for n, key, _, val in lines:
        if key not in known and not key.startswith(prefixes):
            die("%s config: line %d: unknown key %s" % (label, n, key))
        if key in fixed and val != fixed[key]:
            die("%s config: line %d sets %s to another value than %s (the card relies on that one)" % (label, n, key, fixed[key]))
        if key in RX_REFUSED and val not in RX_REFUSED[key]:
            die("%s config: line %d: %s is a test setting, not for a card" % (label, n, key))
        last[key] = val
    return last


def fw_ports(template=None):
    """(TCP, UDP) port sets of the hotspot firewall: FW_TCP and FW_UDP of unit/wlcp-fw-defs.inc.sh, from which FW_RULES is made."""
    import re
    text = (template or FW_DEFS).read_text()
    out = []
    for name in ("FW_TCP", "FW_UDP"):
        m = re.findall(r"^%s='([0-9, ]+)'$" % name, text, re.M)
        if len(m) != 1:
            die("wlcp-fw-defs.inc.sh: %s must be set exactly once to a list of port numbers" % name)
        ports = [int(x) for x in m[0].split(",")]
        if not ports or any(not 0 < x < 65536 for x in ports) or len(set(ports)) != len(ports):
            die("wlcp-fw-defs.inc.sh: %s holds a bad or repeated port" % name)
        out.append(set(ports))
    return out[0], out[1]


def conf_defaults(example):
    """key -> value of the commented default lines ("#key = value") of EXAMPLE."""
    import re
    return dict((m.group(1), m.group(2).strip()) for m in re.finditer(r"^#([a-z][a-z0-9_]*) = (.*)$", (PROJ / example).read_text(), re.M))


def rx_fw_check(a, template=None):
    """Refuses an airplayd config (A = {key: last value}) whose phone-facing ports are not all opened by the hotspot firewall."""
    tcp, udp = fw_ports(template)
    if 5353 not in udp:
        die("wlcp-fw-defs.inc.sh: FW_UDP lacks 5353 (mDNS of wlcp-bonjour)")
    d = conf_defaults("airplayd/airplayd.conf.example")
    for keys, allowed, proto in ((AIRPLAYD_FW_TCP, tcp, "TCP"), (AIRPLAYD_FW_UDP, udp, "UDP")):
        for k in keys:
            v = a.get(k, d.get(k))
            try:
                n = int(v, 0)
            except (TypeError, ValueError):
                die("airplayd config: %s is not a port number" % k)
            want = range(n, n + AIRPLAYD_AUDIO_PORTS) if k == "audio_port_base" else (n,)
            if n == 0 or any(x not in allowed for x in want):
                die("airplayd config: %s is not a %s port the hotspot firewall opens (FW_%s of wlcp-fw-defs.inc.sh: %s); 0 (any free port) is "
                    "never allowed on a card" % (k, proto, proto, ", ".join(str(x) for x in sorted(allowed))))


def card_tail(fixed):
    return ("# ---- added by the card builder: paths the guard, the card and the HMI package rely on (the last value of a key counts)\n"
            + "".join("%s = %s\n" % kv for kv in fixed)).encode("ascii")


def rx_confs(airplayd_conf, bonjour_conf=None):
    """(airplayd.conf, wlcp-bonjour.conf) as installed: each private file + the card's lines. Without a bonjour config one is made
    from airplayd's: name, device_id, port = listen_port, TXT features and srcvers equal to what airplayd puts in /info."""
    adata, alines = rx_conf_lines(airplayd_conf, "airplayd")
    a = rx_check(alines, "airplayd", conf_keys("airplayd/airplayd.conf.example") | {"hmi_hint_path"}, AIRPLAYD_CARD)
    rx_fw_check(a)
    for k in ("name", "device_id"):
        if not a.get(k):
            die("airplayd config: %s is not set (wlcp-bonjour must advertise the same value)" % k)
    raw = dict((k, t) for _, k, t, _ in alines)
    port = a.get("listen_port", "5000")
    feat = a.get("features", "0x6144540380")
    try:
        f = int(feat, 0)
    except ValueError:
        die("airplayd config: features is not a number")
    txt_features = "0x%08X,0x%X" % (f & 0xFFFFFFFF, f >> 32)
    srcvers = a.get("source_version", "950.7.1")
    bfixed = BONJOUR_CARD + (("port", port), ("txt.features", txt_features), ("txt.srcvers", srcvers))
    if bonjour_conf is None:
        bdata = ("# made by the card builder from the private airplayd config (no wlcp-bonjour config was given)\n"
                 "name = %s\ndevice_id = %s\n" % (raw["name"].decode("utf-8"), raw["device_id"].decode("utf-8"))).encode("utf-8")
    else:
        bdata, blines = rx_conf_lines(bonjour_conf, "wlcp-bonjour")
        b = rx_check(blines, "wlcp-bonjour", conf_keys("bonjour/wlcp-bonjour.conf.example"), bfixed, ("txt.", "header."))
        for k in ("name", "device_id"):
            if b.get(k) != a[k]:
                die("wlcp-bonjour config: %s differs from the airplayd config or is not set (the phone matches them)" % k)
    return adata + card_tail(AIRPLAYD_CARD), bdata + card_tail(bfixed)


def fww_body():
    """unit/wlcp-fw-watch.inc.sh without its SPDX line: the body of the firewall watcher."""
    return "".join(l for l in (PROJ / "unit/wlcp-fw-watch.inc.sh").read_text().splitlines(True) if not l.startswith("# SPDX"))


def fw_script(template=None):
    """bt/wlcp-fw.sh: the standalone firewall watcher / closer that wlcp-guard runs on the MMX node (nothing from the SD card)."""
    text = (template or FW_DEFS).read_text()
    if text.count(FW_DEFS_BEGIN) != 1 or text.count(FW_DEFS_END) != 1:
        die("wlcp-fw-defs.inc.sh: the fw definitions block must be there exactly once")
    defs = text[text.index(FW_DEFS_BEGIN):text.index(FW_DEFS_END) + len(FW_DEFS_END)] + "\n"
    head = ("#!/bin/ksh\n# SPDX-License-Identifier: GPL-3.0-or-later\n"
            "# wlcp-fw.sh: hotspot firewall for wireless CarPlay (generated by card/wlcp_card.py from unit/wlcp-fw-defs.inc.sh and\n"
            "# unit/wlcp-fw-watch.inc.sh). Started by wlcp-guard: \"wlcp-fw.sh watch GUARD_PID auto\" (the checked open, then the watcher)\n"
            "# and \"wlcp-fw.sh close\" when the guard ends. RAM files only (/ramdisk/wlcp/fw-watch.*).\n")
    params = ("WR=''\nPFCTL=''\nCANDS=''\nCANDLIST=$FW_CANDS\nINT='3'\nMAX='20'\nCAP='4096'\nFLOOR='1024'\nDFB='df'\n"
              "BLK=$FW_BLOCK\nRE=$FW_RE\nSEL=$FW_SEL\nNATSEL=$FW_NATSEL\nSHAPE=$FW_SHAPE\nINS=$FW_INS\nRULESTEXT=$FW_RULES\n")
    if "@@" in defs + fww_body():
        die("the firewall sources hold a placeholder")
    return (head + defs + params + fww_body()).encode("ascii")


def conf_last(data):
    """{key: last value} of a daemon config (bytes), comments and blank lines skipped, quotes taken off."""
    out = {}
    for raw in data.split(b"\n"):
        line = raw.strip(b" \t\r")
        if not line or line.startswith(b"#") or b"=" not in line:
            continue
        k, v = line.split(b"=", 1)
        v = v.strip(b" \t\r")
        if len(v) >= 2 and v[:1] == b'"' and v[-1:] == b'"':
            v = v[1:-1]
        out[k.strip(b" \t").decode("ascii", "replace")] = v.decode("utf-8", "replace")
    return out


YES = ("yes", "1", "true", "on")


def session_check(wconf, aconf):
    """The in-session iAP2 link (wlcpd session_port, airplayd iap2_session / iap2_session_port; both in the private configs): when
    airplayd's is on, wlcpd must listen on exactly that port, and never on the bridge port. Texts name keys only, never values."""
    w, a = conf_last(wconf), conf_last(aconf)
    try:
        sp = int(w.get("session_port", "0"), 0)
    except ValueError:
        die("wlcpd config: session_port is not a number")
    if sp and str(sp) == WLCPD_FIXED["bridge_port"]:
        die("wlcpd config: session_port equals bridge_port")
    if a.get("iap2_session", "no") in YES:
        try:
            ap = int(a.get("iap2_session_port", "57343"), 0)
        except ValueError:
            die("airplayd config: iap2_session_port is not a number")
        if sp != ap:
            die("airplayd config: iap2_session is on, but wlcpd's session_port is not airplayd's iap2_session_port (both must name the same port)")


def start_target_overlay(target, wlcpd_conf):
    """bt/wlcpd-mac.conf for --start-target IP:PORT; the private wlcpd config must carry what CarPlayStartSession needs besides."""
    import ipaddress
    if not isinstance(target, str) or target.count(":") != 1:
        die("--start-target must be IPv4:PORT (the Mac's address on the car's hotspot and the port of its test receiver)")
    ip, port = target.split(":")
    try:
        a = ipaddress.IPv4Address(ip)
        n = int(port, 10)
    except ValueError:
        die("--start-target must be IPv4:PORT")
    if not a.is_private or a.is_loopback or a.is_link_local or a.is_multicast or a.is_unspecified or ip.endswith(".255") or not 0 < n < 65536:
        die("--start-target: not a usable hotspot client address and port")
    keys = set()
    for raw in pathlib.Path(wlcpd_conf).read_bytes().split(b"\n"):
        line = raw.strip(b" \t\r")
        if line and not line.startswith(b"#") and b"=" in line:
            keys.add(line.split(b"=", 1)[0].strip(b" \t").decode("ascii", "replace"))
    if not ({"start_public_key", "start_public_key_file"} & keys) or "start_source_version" not in keys:
        die("--start-target: the wlcpd config must set start_public_key (or start_public_key_file) and start_source_version "
            "(those of the test receiver), CarPlayStartSession needs them")
    return ("# Mac test overlay (card option --start-target): wlcpd -o reads it after wlcpd.conf while the Mac test mode is on\n"
            "send_start_session = yes\nstart_ip = %s\nstart_port = %d\n" % (ip, n)).encode("ascii")


def card_manifest(root, name, version):
    """Write NAME (sha256, size, path of every file but itself) and return the number of files."""
    root = pathlib.Path(root)
    lines = ["%s  %8d  %s" % (sha256(p.read_bytes()), p.stat().st_size, p.relative_to(root).as_posix())
             for p in sorted(root.rglob("*")) if p.is_file() and p.name != name]
    (root / name).write_text(version + "\n" + "\n".join(lines) + "\n")
    return len(lines)


# ---- the GEM menu --------------------------------------------------------------------------------------------------
MENU_SCRIPT = """#!/bin/ksh
# wlcp GEM button: %(label)s (generated by card/gen_wlcp.py)
if [ -f /net/rcc/dev/shmem/backup.mib ] || [ -f /net/rcc/dev/shmem/reboot.mib ] || [ -f /net/rcc/dev/shmem/flash.mib ]; then
    echo "M.I.B. is busy with another task, try again later."
    exit 0
fi
trap '' 2
echo "wlcp: %(label)s"
echo "Do not press Back and do not remove the SD card until WLCP_..._OK or WLCP_FAIL or RESULT= is shown."
/bin/ksh /net/mmx/fs/sda0/wlcp/wlcp.sh %(args)s
trap 2
exit 0
"""


INSTALL_LABEL = "WL install: everything in place, from zero or over any earlier WL install (keeps switches, pairing, logs)"
RESET_LABEL = "WL Reset Wireless CarPlay (restarts receiver, wlcpd, Bonjour and the HMI session; Bluetooth stays)"
UNINSTALL_LABEL = "WL uninstall: factory Bluetooth stack back (verified); switches, pairing and logs stay"


# (button name, file in /mnt/persist/wlcp, GEM text). Most are kill switches (file exists = that part is OFF); see INVERTED.
SWITCHES = (("receiver", "RECEIVER_DISABLED", "the own receiver (airplayd, wlcp-bonjour); read every second by wlcp-guard"),
            ("auto-fw", "AUTO_FW_DISABLED", "the automatic firewall; read at the next start of wlcp-guard"),
            ("fw-watch", "FW_WATCH_DISABLED", "the firewall watcher; read every round by the watcher"),
            ("mdnsd", "MDNSD_DISABLED", "mdnsd for the hotspot, started by wlcp-guard; read every round by wlcp-guard"),
            ("hmi", "HMI_DISABLED", "the HMI package wl; read at the next HMI start"),
            ("bt-delete", "BT_DELETE_WATCH_OFF", "emergency stop of the immediate Bluetooth delete path: wl's delete watch, bt-trusted and its reads (read every poll, off until the next HMI start); wlcpd takes no bt-deleted and holds its deletion marks and forget all; airplayd holds a forget.pending all=1; the slow miss-count path is not stopped"),
            ("metadata", "METADATA_TRIAL", "the metadata trial of wlcpd (exists = ON, default off); read by wlcp-guard at every start of wlcpd"),
            ("video", "VIDEO_ON", "picture of the own receiver through NVIDIA (exists = ON); read at every start of airplayd"),
            ("audio", "AUDIO_ON", "sound of the own receiver through libnvaudio (exists = ON, default off); read at every start of airplayd"),
            ("mic", "MIC_ON", "microphone of the own receiver for calls and Siri (exists = ON, default off); read at every start of airplayd"),
            ("display", "DISPLAY_ON", "airplayd switches the display to the CarPlay context itself while a session shows video (exists = ON, default off; until the HMI package does it); read at every start of airplayd"),
            ("bt-client", "BT_CLIENT_ON", "the bridge library opens the iAP2 channel to the phone itself (exists = ON); read at the next start of btstack"),
            ("bt-release", "BT_RELEASE_ON", "the bridge library drops the phone's Bluetooth iAP2 channel when the phone asks (disableBluetooth) (exists = ON); read at every request"),
            ("wired-probe", "WIRED_PROBE_OFF", "airplayd's loopback probe of the control port for the factory receiver (exists = OFF; the cable is then seen only by its device checks); read at every start of airplayd"))
INVERTED = ("metadata", "video", "audio", "mic", "display", "bt-client", "bt-release")
# the switches a NEW install turns on, and the ones every install over an earlier one turns on when absent (owner, visit 3)
DEFAULT_ON_FRESH = ("VIDEO_ON", "BT_CLIENT_ON", "BT_RELEASE_ON")
DEFAULT_ON_UPDATE = ("BT_CLIENT_ON", "BT_RELEASE_ON")
# the overlays of the media switches: wlcp-guard passes "-o bt/airplayd-<name>.conf" to airplayd for each switch that is ON
MEDIA_OVERLAYS = (("MEDIA_VIDEO", "video", "video_backend = nvss\n"), ("MEDIA_AUDIO", "audio", "audio_sink = nvaudio\n"),
                  ("MEDIA_MIC", "mic", "mic_source = nvaudio\n"), ("MEDIA_DISPLAY", "display", "video_dmdt = yes\n"))


def menu_entries(auto_fw=True, mac=False):
    """(file name, wlcp.sh arguments, GEM label), ASCII only. AUTO_FW: the card carries bt/wlcp-fw.sh (then the switch auto-fw);
    MAC: the card carries the Mac test overlay (then the button WL Mac test)."""
    m = [("verify", "verify", "Check card and unit (read-only)"),
         ("wl-install", "wl-install", INSTALL_LABEL),
         ("wl-status", "wl-status", "WL status (read-only): install, Bluetooth wrapper, daemons, switches, last log lines"),
         ("wl-reset", "wl-reset", RESET_LABEL)]
    if mac:
        m.append(("wl-mac-test", "wl-mac-test", "WL Mac test: send the phone to the Mac (IP:PORT from the card) until the next restart; receiver off meanwhile"))
    m += [("wl-logs-save", "wl-logs-save", "WL save logs: keep this start's WL logs on the unit (at most 5 files)"),
          ("logs-clear", "logs-clear", "Delete all WL logs and temporary files on the unit"),
          ("telnet-wifi-on", "telnet-wifi-on", "Telnet on Wi-Fi, closes by itself after 60 minutes (diagnostics; port 49152)"),
          ("telnet-wifi-off", "telnet-wifi-off", "Telnet on Wi-Fi off (also ends its open sessions)"),
          ("wldrv-trial", "wldrv-trial", "WL Wi-Fi driver rx3: one trial start (copies the driver from this card; the next restart loads it before Bluetooth, once)"),
          ("wldrv-stock", "wldrv-stock", "WL Wi-Fi driver: stock (deletes the trial switch and the driver file)"),
          ("wl-uninstall", "wl-uninstall", UNINSTALL_LABEL)]
    for name, f, what in SWITCHES:
        if name == "auto-fw" and not auto_fw:
            continue
        m.append(("sw-" + name, "switch " + name, "WL switch %s on/off (toggles /mnt/persist/wlcp/%s; shows every switch)" % (name, f)))
    return m


def esd_file(version, entries):
    """The whole menu file esd/Launcher-sda0.esd (ASCII, CRLF): one screen =>M.I.B.<= under GEM main with the version line, the
    notes and every button, flat."""
    def kv(text):
        return ['keyValue', '    value   String sys 0x00000000 0', '    label   "%s"' % text, '    poll    0', '']
    def sc(name, label):
        return ['script', '    value   sys 1 0x0100 "/net/mmx/fs/sda0/wlcp/menu/%s.sh"' % name, '    label   "%s"' % label, '']
    out = ['#' * 91, '#',
           '# GEM main -> %s: wireless CarPlay tests (VW MHI2 MU1161), on the SD card only.' % MENU_SCREEN,
           '# The screen name and its place under GEM main are those of M.I.B. - More Incredible Bash (MIBonk & MIB-Wiki, GPL):',
           '# the unit shows this file through the link engdefs/z_Launcher-sda0.esd that M.I.B. made when it first ran there.',
           '# This file is our own; none of M.I.B.\'s screens or files are on this card.',
           '#', '#' * 91, MENU_SCREEN_LINE, '']
    out += kv(version)
    out += kv("Wireless CarPlay: one install button (from zero or over any earlier WL install), status, reset, logs, switches, telnet over Wi-Fi, uninstall.")
    out += kv("Nothing is written to this card. Logs stay on the unit: WL save logs; the service card (mode logs) copies them.")
    out += kv("Photograph each result. Black screen or no Bluetooth: the rescue card (service card, mode rescue).")
    for n, _, l in entries:
        out += sc(n, l)
    text = "\r\n".join(out) + "\r\n"
    text.encode("ascii")
    return text


# ---- the wlcp/ folder -----------------------------------------------------------------------------------------------
def generate(out, stock=None, test_build=False, libdir=None, wlcpd_conf=None, wlcpd_bin=None, airplayd_conf=None,
             bonjour_conf=None, airplayd_bin=None, bonjour_bin=None, bridge_lib=None, auto_fw=True, start_target=None):
    """Write the wlcp/ folder into OUT (must not exist): wlcp.sh, bin/selftest.bin, payload/bt/*, menu/*.sh.
    Returns (version, menu entries). WLCPD_CONF, AIRPLAYD_CONF: the private configs (paths; required). BONJOUR_CONF: the private
    wlcp-bonjour config (else made from airplayd's). STOCK, TEST_BUILD, WLCPD_BIN, AIRPLAYD_BIN, BONJOUR_BIN, BRIDGE_LIB: tests only.
    AUTO_FW (default on): bt/wlcp-fw.sh, the firewall that wlcp-guard opens. START_TARGET "IP:PORT": bt/wlcpd-mac.conf and the
    button "WL Mac test"."""
    out = pathlib.Path(out)
    if out.exists():
        die("output exists: %s" % out)
    libdir = pathlib.Path(libdir) if libdir else PROJ / "prebuilt"
    if stock is not None and not test_build:
        die("a different btstack pin is for test builds only")
    if (wlcpd_bin is not None or airplayd_bin is not None or bonjour_bin is not None or bridge_lib is not None) and not test_build:
        die("other daemon or library files are for test builds only")
    if wlcpd_conf is None or airplayd_conf is None:
        die("a WL card needs both private configs: --wlcpd-conf and --airplayd-conf")
    if bonjour_conf is not None and airplayd_conf is None:
        die("a wlcp-bonjour config without --airplayd-conf has no use")
    if not test_build:
        o = out.resolve()
        if o == PROJ or PROJ in o.parents:
            die("the output must lie outside the repository (the configs are private)")
    st_sha1, st_sha256, st_size = (STOCK_BT_SHA1, STOCK_BT_SHA256, STOCK_BT_SIZE) if stock is None else stock

    def pinned(pin, other, what):
        name, psha, psize = pin
        data = pathlib.Path(other).read_bytes() if other is not None else (libdir / name).read_bytes()
        if other is None and (sha256(data) != psha or len(data) != psize):
            die("prebuilt/%s is not the pinned %s (rebuild it and update the pin on purpose)" % (name, what))
        return data

    wrapper = (PROJ / "unit/btstack.wrapper.sh").read_bytes()
    lib = pinned(PINNED_BRIDGE_LIB, bridge_lib, "bridge library")
    conf = wlcpd_conf_bytes(wlcpd_conf)
    wd = pinned(PINNED_WLCPD, wlcpd_bin, "daemon")
    aconf, bconf = rx_confs(airplayd_conf, bonjour_conf)
    session_check(conf, aconf)
    ap = pinned(PINNED_AIRPLAYD, airplayd_bin, "airplayd")
    bj = pinned(PINNED_BONJOUR, bonjour_bin, "wlcp-bonjour")
    guard = (PROJ / "unit/wlcp-guard.sh").read_bytes()
    # manifest rows: key, sha256, size, path under payload/ (bt/NAME is installed as /mnt/app/wlcp/bt/NAME; BT_WRAPPER becomes btstack)
    items = [("BT_WRAPPER", "bt/btstack.wrapper.sh", wrapper), ("BT_HOOK", "bt/" + PINNED_BRIDGE_LIB[0], lib),
             ("WLCPD", "bt/wlcpd", wd), ("WLCPD_CONF", "bt/wlcpd.conf", conf),
             ("RX_GUARD", "bt/wlcp-guard.sh", guard), ("AIRPLAYD", "bt/airplayd", ap), ("AIRPLAYD_CONF", "bt/airplayd.conf", aconf),
             ("BONJOUR", "bt/wlcp-bonjour", bj), ("BONJOUR_CONF", "bt/wlcp-bonjour.conf", bconf)]
    for key, sw, line in MEDIA_OVERLAYS:
        items.append((key, "bt/airplayd-%s.conf" % sw, ("# media switch %s (wlcp.sh switch %s): loaded by airplayd after airplayd.conf when "
                                                       "the switch is ON\n%s" % (sw, sw, line)).encode("ascii")))
    items.append(("WLDRV", "bt/wlcp-wldrv.sh", (PROJ / "unit/wlcp-wldrv.sh").read_bytes()))
    # the CarPlay OEM icon (user choice 2026-12-09: the car with Wi-Fi arcs; tools/icon/oem_icon.swift draws it)
    icon = (HERE / "assets/oem-icon.png").read_bytes()
    if icon[:8] != b"\x89PNG\r\n\x1a\n" or len(icon) > 65536:
        die("card/assets/oem-icon.png: a PNG of at most 64 KB expected (airplayd reads at most that)")
    items.append(("OEM_ICON", "bt/oem-icon.png", icon))
    if auto_fw:
        items.append(("RX_FW", "bt/wlcp-fw.sh", fw_script()))
    if start_target is not None:
        items.append(("MAC_CONF", "bt/wlcpd-mac.conf", start_target_overlay(start_target, wlcpd_conf)))
    rows = [(k, sha256(d), len(d), rel) for k, rel, d in items]
    files = dict((rel, d) for _, rel, d in items)
    uap_rows = []
    for d in UAPUTL_DIRS:
        composed = conf + ("uaputl_path = %s/uaputl\n" % d).encode("ascii")
        uap_rows.append((d, sha256(composed), len(composed), sha1(composed)))
    selftest = bytes(range(256)) * 3 + b"\n\n\0\r\nend-without-newline"
    pairs = {sha256(selftest): sha1(selftest), st_sha256: st_sha1}
    for _, h, _, s1 in uap_rows:
        pairs[h] = s1
    for _, h, _, rel in rows:
        pairs[h] = sha1(files[rel])
    manifest = "\n".join("%s %s %d %s" % (k, h, s, p) for k, h, s, p in rows)
    hashmap = "\n".join("%s %s" % kv for kv in sorted(pairs.items()))
    entries = menu_entries(auto_fw=bool(auto_fw), mac=start_target is not None)
    uaptext = "\n".join("%s %s %d" % (d, h, n) for d, h, n, _ in uap_rows)
    tpl = (HERE / "wlcp.sh.in").read_text()
    sw = "\n".join("%s %s %s" % (n, f, "on" if n in INVERTED else "off") for n, f, _ in SWITCHES)
    menu_text = esd_file("@@", entries) + "".join(n + a + l for n, a, l in entries)
    build_id = sha256((manifest + uaptext + tpl + sw + menu_text + MENU_SCRIPT).encode())[:8]
    version = BASE_VERSION + "-" + stamp(test_build) + ("-test" if test_build else "")
    subs = {"@@WLCP_VERSION@@": version, "@@WLCP_BUILD@@": build_id, "@@MANIFEST@@": manifest, "@@SELFTEST_SHA@@": sha256(selftest),
            "@@SELFTEST_SIZE@@": str(len(selftest)), "@@HASHMAP@@": hashmap,
            "@@STOCK_BT_SHA@@": st_sha256, "@@STOCK_BT_SIZE@@": str(st_size), "@@WLCPD_UAP@@": uaptext,
            "@@SWITCHES@@": sw, "@@DEFAULT_ON_FRESH@@": " ".join(DEFAULT_ON_FRESH), "@@DEFAULT_ON_UPDATE@@": " ".join(DEFAULT_ON_UPDATE)}
    for k, v in subs.items():
        if k not in tpl:
            die("template lacks " + k)
        tpl = tpl.replace(k, v)
    if "@@" in tpl:
        die("unreplaced placeholder in wlcp.sh")
    (out / "bin").mkdir(parents=True)
    (out / "menu").mkdir()
    (out / "bin/selftest.bin").write_bytes(selftest)
    (out / "wlcp.sh").write_text(tpl)
    for rel, data in files.items():
        (out / "payload" / rel).parent.mkdir(parents=True, exist_ok=True)
        (out / "payload" / rel).write_bytes(data)
    for n, a, l in entries:
        (out / "menu" / (n + ".sh")).write_text(MENU_SCRIPT % dict(label=l, args=a))
    return version, entries


def service_script(sha1_hex=None, size=None):
    """card/service/wlcp-service.sh with the factory btstack pin filled in (tests pass their own fake pin)."""
    text = (HERE / "service/wlcp-service.sh").read_text()
    text = text.replace("@@FACTORY_SIZE@@", str(STOCK_BT_SIZE if size is None else size))
    text = text.replace("@@FACTORY_SHA1@@", STOCK_BT_SHA1 if sha1_hex is None else sha1_hex)
    if "@@" in text:
        die("placeholder left in wlcp-service.sh")
    return text
