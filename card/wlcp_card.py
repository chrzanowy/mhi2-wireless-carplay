# SPDX-License-Identifier: GPL-3.0-or-later
"""Shared parts of the wlcp card tools: pins, the wlcp/ payload generator, the GEM menu file. Not run directly.

Everything the unit-side dispatcher (wlcp.sh) needs is generated here from card/wlcp.sh.in, unit/btstack.wrapper.sh and the
programs in prebuilt/ and the firmware profile. The GEM card holds no file of the M.I.B. tool tree (third party, never part of this repository): its menu
file is our own (esd_file). Only the service card still starts from the user's M.I.B. tree (card/build_service_card.py).
"""
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
PROJ = HERE.parent
sys.path.insert(0, str(PROJ / "firmware"))
import fw_profile  # noqa: E402

# the firmware this card or bundle is for (firmware/<NAME>/; WLCP_FIRMWARE, default MU1161)
FW = fw_profile.load()

# ---- pins ---------------------------------------------------------------------------------------------------------
# The factory Bluetooth stack of the firmware. Any other content is refused.
STOCK_BT_PATH = FW.bt_path
STOCK_BT_SHA256 = FW.bt_sha256
STOCK_BT_SHA1 = FW.bt_sha1      # the unit has only sha1sum (wlcp.sh maps sha256 -> sha1)
STOCK_BT_SIZE = FW.bt_size

# The bridge library of firmware/<NAME>/prebuilt/ (bthook/build.sh output, the register source built with -DWLCP_BTHOOK_BRIDGE, two byte-identical
# builds). Installed as /mnt/app/wlcp/bt/libwlcp_bthook_bridge.so; the wrapper preloads it with WLCP_BTHOOK=bridge. A card is built
# only from exactly this file, pinned in profile.json. (That prebuilt/ also keeps the libraries and probes of the earlier staged levels; no card carries them.)
PINNED_BRIDGE_LIB = FW.bridge_lib

# The daemon wlcpd (wlcpd/build.sh output, two byte-identical builds; NEEDED libsocket.so.3 + libc.so.3); a card is built only from
# exactly this file.
PINNED_WLCPD = ("wlcpd", "ca323bba18a24ef306374280d22296292cffcfb442b272a1f30cb3743d4d30aa", 172746)

# The daemons' configs on the card are neutral templates (card/templates/*.conf): every key the card needs, never the per-car
# identity (IDENTITY_KEYS) and never a secret (NEVER_IN_TEMPLATE). The identity lives only on the unit, in IDENTITY_DIR (made by
# wlcp-guard from the unit's Bluetooth address, or kept from an earlier WL install by WL install); wlcp-guard composes the configs
# the daemons read (/ramdisk/wlcp/run/NAME.conf = the installed template + the identity lines) at every start of a daemon.
# On the unit the WL install appends ONE line "uaputl_path = DIR/uaputl" to wlcpd's template for the first of these directories that
# holds an executable uaputl (the daemon takes the last value of a key); each composed file is pinned at build time, so the
# installed template is checked by hash too.
TEMPLATES = HERE / "templates"
IDENTITY_DIR = "/mnt/persist/wlcp/identity"
BT_LOCAL_ADDR = "/mnt/persist/wlcp/bt-local-addr"     # written by the bridge library: "XX:XX:XX:XX:XX:XX" LF (upper case)
IDENTITY_KEYS = {"wlcpd": ("name", "model", "manufacturer", "serial", "firmware", "hardware", "bt_addr", "start_device_id"),
                 "airplayd": ("name", "model", "manufacturer", "device_id", "bt_id"),
                 "wlcp-bonjour": ("name", "device_id", "host_name")}
# secrets that are never in a template either (wlcpd reads the hotspot's name and passphrase from uaputl on the unit)
NEVER_IN_TEMPLATE = {"wlcpd": ("wifi_ssid", "wifi_passphrase", "wifi_bssid"), "airplayd": (), "wlcp-bonjour": ()}
# the identity made on a fresh unit (identity_from_bt; wlcp-guard writes the same bytes)
IDENTITY_NAME = "MHI2 CarPlay"
IDENTITY_MODEL = "MHI2-WCP"
IDENTITY_MANUFACTURER = "mhi2-wireless-carplay"
IDENTITY_FIRMWARE = "1.0"
IDENTITY_HARDWARE = "MHI2"
UAPUTL_DIRS = ("/mnt/app/armle/sbin", "/sbin", "/usr/sbin", "/bin", "/usr/bin")
WLCPD_CONF_MAX = 16384           # the card's own cap for the config it composes; wlcpd reads up to 32768 (CONF_MAX_BYTES in
                                 # wlcpd/wlcp_conf.c, raised for the commented example), so this keeps a wide margin
WLCPD_CONF_LINE_MAX = 297        # its line buffer is 300 bytes with the newline
# keys the wrapper and the card rely on: the config may only repeat their defaults
WLCPD_FIXED = {"log_path": "/mnt/ota/wlcp/logs/wlcpd.log", "pid_path": "/ramdisk/wlcp/wlcpd.pid", "bridge_addr": "127.0.0.1",
               "bridge_port": "57342", "receiver_gate": "/ramdisk/wlcp/receiver-ready", "bt_phone_path": "/ramdisk/wlcp/bt-phone",
               # the settings app (wlcpd/wlcp_app.h): the files the guard, airplayd and the HMI package use, airplayd's ctl_port
               "app_persist_dir": "/mnt/persist/wlcp", "app_ram_dir": "/ramdisk/wlcp", "app_ctl_port": "57344"}

# The own receiver: airplayd (airplayd/build.sh) and wlcp-bonjour (bonjour/build.sh), each two byte-identical QNX builds; a card is
# built only from exactly these files. The supervisor unit/wlcp-guard.sh starts them (and wlcpd) at every unit start with WL on.
# The OEM icon travels inside airplayd's /info answer (ctrl_conn.c BODY_CAP 16384 bytes; the rest of /info is about 5.3 KB): an
# 18.8 KB icon made /info fail ("not built (no space)") and the phone left every session (car visit 2026-12-11). 8 KB leaves ~3 KB.
OEM_ICON_MAX = 8192
PINNED_AIRPLAYD = ("airplayd", "265fc8bbe07afa624dc32a4656ab039d7b16016da117801d54b401b163eff286", 909077)
PINNED_BONJOUR = ("wlcp-bonjour", "336cfc4cb2a1b1074e9b786b2b71b57ada8042d48f31a24653b974cf4b92f5eb", 46693)
# Their configs on the card: airplayd's template, wlcp-bonjour's made from it. The card appends these lines to each (both daemons
# take the last value of a key); a template may only repeat them. The pairing identity lives in /mnt/persist/wlcp/pairing (written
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
                 # picture, sound and mic always on (user decision 2026-12-16: no media switches any more)
                 ("video_backend", "nvss"), ("audio_sink", "nvaudio"), ("mic_source", "nvaudio"))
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
IDENTITY_MAX = 2048             # room left in every composed config for the identity lines (wlcp-guard refuses a larger identity)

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


def template_refuse(label, n, key):
    """Dies when KEY (line N of LABEL's template) is an identity key or a secret: those never come from a card."""
    if key in IDENTITY_KEYS[label]:
        die("%s template: line %d sets %s, a key of the per-car identity (made on the unit, never on a card)" % (label, n, key))
    if key in NEVER_IN_TEMPLATE[label]:
        die("%s template: line %d sets %s, a secret (never on a card)" % (label, n, key))


def wlcpd_conf_bytes(path):
    """wlcpd's template, checked the way wlcpd reads it, ending in a newline. Error texts name line numbers and key names
    only: no value of the file is ever printed."""
    p = pathlib.Path(path)
    if not p.is_file():
        die("wlcpd template not found: %s" % p.name)
    data = p.read_bytes()
    if not data.endswith(b"\n"):
        data += b"\n"
    if b"\0" in data:
        die("wlcpd template: contains a NUL byte")
    longest = max(len("uaputl_path = %s/uaputl\n" % d) for d in UAPUTL_DIRS)
    if len(data) + longest + IDENTITY_MAX > WLCPD_CONF_MAX:
        die("wlcpd template: too large (wlcpd reads at most %d bytes, the unit adds the uaputl line and the identity)" % WLCPD_CONF_MAX)
    for n, raw in enumerate(data.split(b"\n")[:-1], 1):
        if len(raw) > WLCPD_CONF_LINE_MAX:
            die("wlcpd template: line %d is too long for wlcpd" % n)
        line = raw.strip(b" \t\r")
        if not line or line.startswith(b"#"):
            continue
        if b"=" not in line:
            die("wlcpd template: line %d has no '='" % n)
        key, val = line.split(b"=", 1)
        key = key.strip(b" \t").decode("ascii", "replace")
        val = val.strip(b" \t\r")
        if len(val) >= 2 and val[:1] == b'"' and val[-1:] == b'"':
            val = val[1:-1]
        template_refuse("wlcpd", n, key)
        if key in WLCPD_FIXED and val.decode("ascii", "replace") != WLCPD_FIXED[key]:
            die("wlcpd template: line %d sets %s to another value than %s (the card relies on that one)" % (n, key, WLCPD_FIXED[key]))
    return data


def conf_keys(example):
    """Every key that EXAMPLE (a daemon's *.conf.example in this repository) names, commented out or not."""
    import re
    return set(m.group(1) for m in re.finditer(r"^#?([a-z][a-z0-9_.]*) =( |$)", (PROJ / example).read_text(), re.M))


def rx_conf_lines(path, label, values=None):
    """The template of a receiver daemon as [(line number, key, raw value text, value)] after the checks both daemons apply;
    error texts name line numbers and keys only, never a value. VALUES: what replaces each @@key@@ (the firmware profile's)."""
    p = pathlib.Path(path)
    if not p.is_file():
        die("%s template not found: %s" % (label, p.name))
    data = p.read_bytes()
    for k, v in (values or {}).items():
        data = data.replace(("@@%s@@" % k).encode("ascii"), v.encode("ascii"))
    if b"@@" in data:
        die("%s template: a placeholder without a value in the firmware profile" % label)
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
        template_refuse(label, n, key)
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
    """key -> value of the FIRST default line ("key = value" or "#key = value") of EXAMPLE (later ones are alternative profiles)."""
    import re
    d = {}
    for m in re.finditer(r"^#?([a-z][a-z0-9_]*) = (.*)$", (PROJ / example).read_text(), re.M):
        d.setdefault(m.group(1), m.group(2).strip())
    return d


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


def rx_confs(airplayd_tpl):
    """(airplayd.conf, wlcp-bonjour.conf) as installed: airplayd's template + the card's lines, and wlcp-bonjour's made from it:
    port = listen_port, TXT features and srcvers equal to what airplayd puts in /info. Neither holds a name or device_id: those
    come from the unit's identity (IDENTITY_DIR), which wlcp-guard adds at every start."""
    adata, alines = rx_conf_lines(airplayd_tpl, "airplayd", FW.airplayd)
    if len(adata) + len(card_tail(AIRPLAYD_CARD)) + IDENTITY_MAX > RX_CONF_MAX:
        die("airplayd template: too large (at most %d bytes with the card's lines and the identity)" % RX_CONF_MAX)
    a = rx_check(alines, "airplayd", conf_keys("airplayd/airplayd.conf.example") | {"hmi_hint_path"}, AIRPLAYD_CARD)
    rx_fw_check(a)
    port = a.get("listen_port", "5000")
    feat = a.get("features", "0x6144540380")
    try:
        f = int(feat, 0)
    except ValueError:
        die("airplayd template: features is not a number")
    txt_features = "0x%08X,0x%X" % (f & 0xFFFFFFFF, f >> 32)
    srcvers = a.get("source_version", "950.7.1")
    bfixed = BONJOUR_CARD + (("port", port), ("txt.features", txt_features), ("txt.srcvers", srcvers))
    bdata = (b"# wlcp-bonjour config made by the card builder from the airplayd template; name and device_id come from the unit's\n"
             b"# identity (" + IDENTITY_DIR.encode("ascii") + b"/wlcp-bonjour.conf), which wlcp-guard adds at every start\n")
    return adata + card_tail(AIRPLAYD_CARD), bdata + card_tail(bfixed)


def mac_text(octets):
    return ":".join("%02X" % o for o in octets)


def identity_from_bt(addr):
    """The identity of a fresh unit, from its Bluetooth address ("XX:XX:XX:XX:XX:XX", upper-case hex): {daemon: bytes of
    IDENTITY_DIR/<daemon>.conf}. device_id = start_device_id is a locally administered unicast MAC derived from the address (first
    octet: the two low bits 10, the other five octets XOR 0x5A): stable and unique per car without randomness on the unit.
    bt_addr = bt_id is the address itself (user decision 2026-12-11 23:55).
    The reference of what wlcp-guard writes (the host tests compare the bytes)."""
    if not re.fullmatch(r"[0-9A-F]{2}(:[0-9A-F]{2}){5}", addr) or addr in ("00:00:00:00:00:00", "FF:FF:FF:FF:FF:FF"):
        raise ValueError("not a Bluetooth address")
    o = [int(x, 16) for x in addr.split(":")]
    dev = mac_text([(o[0] & 0xFC) | 0x02] + [x ^ 0x5A for x in o[1:]])
    bt = addr
    common = [("name", IDENTITY_NAME), ("model", IDENTITY_MODEL), ("manufacturer", IDENTITY_MANUFACTURER)]
    w = common + [("serial", "WL" + addr.replace(":", "")), ("firmware", IDENTITY_FIRMWARE), ("hardware", IDENTITY_HARDWARE),
                  ("bt_addr", bt), ("start_device_id", dev)]
    a = common + [("device_id", dev), ("bt_id", bt)]
    b = [("name", IDENTITY_NAME), ("device_id", dev)]
    return dict((n, "".join("%s = %s\n" % kv for kv in kvs).encode("ascii")) for n, kvs in (("wlcpd", w), ("airplayd", a), ("wlcp-bonjour", b)))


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
    """The in-session iAP2 link (wlcpd session_port, airplayd iap2_session / iap2_session_port; both in the templates): when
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
    """bt/wlcpd-mac.conf for --start-target IP:PORT; wlcpd's template (bytes) must carry what CarPlayStartSession needs besides."""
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
    for raw in wlcpd_conf.split(b"\n"):
        line = raw.strip(b" \t\r")
        if line and not line.startswith(b"#") and b"=" in line:
            keys.add(line.split(b"=", 1)[0].strip(b" \t").decode("ascii", "replace"))
    if not ({"start_public_key", "start_public_key_file"} & keys) or "start_source_version" not in keys:
        die("--start-target: the wlcpd template must set start_public_key (or start_public_key_file) and start_source_version "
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
            ("bt-prio", "BT_PRIO_OFF", "wl names the phone of the last wireless session to the Bluetooth stack as the device to reconnect first; OFF: not named, and a device the stack reports as named is cleared once (read every half second)"),
            ("client-wifi", "CLIENT_PAUSE_DISABLED", "the radio's Wi-Fi client is switched off (wpa_cli disconnect) while WL runs, again when it comes back, and on again when WL stops if WL saw it active (else at the next restart); OFF: left alone (such a client gets wpa_cli reconnect); read every round by wlcp-guard"),
            ("bt-client", "BT_CLIENT_ON", "the bridge library opens the iAP2 channel to the phone itself (exists = ON); read at the next start of btstack"),
            ("bt-page", "BT_PAGE_ON", "after a lost wireless session the bridge library calls the phone once over Bluetooth, so CarPlay comes back by itself (exists = ON, off by default until tested in a car; needs bt-client); read at every lost session"),
            ("dnsmasq-auth", "DNSMASQ_AUTH_OFF", "the factory hotspot dnsmasq made authoritative (dhcp-authoritative) early in each unit start by wlcp-guard (on by default since 2026-12-23); OFF: dnsmasq left as the factory starts it, from the next restart of the unit"))
INVERTED = ("bt-client", "bt-page")
# the switch files a NEW install creates, and the ones every install over an earlier one creates when absent (owner, visit 3).
# dnsmasq-auth is on by default since 2026-12-23: no install creates DNSMASQ_AUTH_OFF, see OLD_DEFAULT_FILES
# BT_RELEASE_ON has no button since 2026-12-17 (always on: every install creates it; the bridge library still reads the file)
DEFAULT_ON_FRESH = ("BT_CLIENT_ON", "BT_RELEASE_ON")
DEFAULT_ON_UPDATE = ("BT_CLIENT_ON", "BT_RELEASE_ON")
# switch files that installs of 2026-12-20 to 2026-12-23 created by themselves (content "set"): every install deletes such a file;
# one written by the switch since then (content "hand") is the owner's choice and stays
OLD_DEFAULT_FILES = ("DNSMASQ_AUTH_OFF",)
# files of switches removed on 2026-12-16 (picture, sound, mic, display and the metadata trial are no switches any more: picture,
# sound and mic always on, display context and metadata trial never); every WL install deletes them from /mnt/persist/wlcp
OBSOLETE_SWITCH_FILES = ("VIDEO_ON", "AUDIO_ON", "MIC_ON", "DISPLAY_ON", "METADATA_TRIAL", "MEDIA_DEFAULTS_2")


# ---- the flag list (contract "FLAGS 1", agreed with the CP and AA projects 2026-12-20) -------------------------------------------
# bt/FLAGS, installed as /mnt/app/wlcp/bt/FLAGS: every switch file and every kept file of /mnt/persist/wlcp, the safe settings of
# the installed daemon configs and the feature tokens. CP's read-only GEM view "Flags and settings" and CP's settings page read it.
# ASCII, LF, one record per line, fields split by "|" (never inside a field); a reader ignores records it does not know.
#   pkg|wl|VERSION   feature|TOKEN   dir|DIR   flag|NAME|FILE|kill or enable|on or off (state after a fresh install)|SHORT TEXT
#   known|FILE (a trailing * = every file whose name starts so)   conf|CONF FILE|KEY|DEFAULT (the daemon's value when KEY is absent)
FLAGS_REL = "bt/FLAGS"
FLAGS_UNIT_PATH = "/mnt/app/wlcp/bt/FLAGS"
PERSIST_DIR = "/mnt/persist/wlcp"
# short texts (<= 40 characters, ASCII) of the GEM switches; the reader does not show them for now
SWITCH_SHORT = {"receiver": "own receiver (airplayd, wlcp-bonjour)", "auto-fw": "automatic hotspot firewall",
                "fw-watch": "firewall watcher", "mdnsd": "mdnsd for the hotspot", "hmi": "HMI package wl",
                "bt-delete": "immediate Bluetooth delete path", "bt-prio": "session phone reconnects first",
                "client-wifi": "radio Wi-Fi client off while WL runs", "bt-client": "car opens iAP2 to the phone", "bt-page": "car calls the phone after a loss",
                "dnsmasq-auth": "DHCP answers at once after restart"}
# Switch files without a GEM button (name, file, sense, short text). BT_RELEASE_ON is listed here as a flag, not as a known file
# (decision 2026-12-20): it still switches the bridge library's Bluetooth release, only the button is gone; every install creates
# it (DEFAULT_ON_FRESH), so the reader shows "on" and would show an unexpected "off" when the file went missing.
# ENABLED is the master switch that the install writes last; BT_DISABLED is the rescue card's kill switch.
FLAGS_NO_BUTTON = (("enabled", "ENABLED", "enable", "WL as a whole (written by WL install)"),
                   ("bt-disabled", "BT_DISABLED", "kill", "WL wrapper (rescue card switch)"),
                   ("bt-release", "BT_RELEASE_ON", "enable", "bridge releases Bluetooth (no button)"),
                   ("hmi-app", "HMI_APP_DISABLED", "kill", "settings entry of the HMI package"),
                   ("bt-trace", "BT_TRACE_OFF", "kill", "Bluetooth reconnect trace in hmi.log"),
                   ("hfp-drop", "HFP_DROP_ON", "enable", "drop phone HFP during a session"),
                   ("si-seed", "SI_SEED_OFF", "kill", "consent list seed of the phone"),
                   ("rg-sample", "RG_SAMPLE_ON", "enable", "route guidance diagnostic sample"),
                   ("wldrv-trial", "WLDRV_TRIAL", "enable", "one trial start of the rx3 Wi-Fi driver"))
# the files that a NEW install leaves in /mnt/persist/wlcp besides DEFAULT_ON_FRESH (for the default state of the flags)
FRESH_EXTRA_FILES = ("ENABLED",)
# every other file WL keeps in /mnt/persist/wlcp (a trailing * = a family: rotations, .new / .tmp / .lock of an atomic write)
FLAGS_KNOWN = ("settings*",            # the settings app (wlcpd, the HMI package): settings, settings.new, settings.lock
               "phones*",              # the phone list (wlcpd, airplayd, the HMI package)
               "forget.pending*",      # forget requests (wlcpd, airplayd): forget.pending, .work, .new
               "bt-last-phone*",       # the last iAP2 phone (bridge library)
               "bt-local-addr*",       # the unit's Bluetooth address (bridge library, read by wlcp-guard)
               "identity*",            # the per-car identity directory (wlcp-guard; identity.new while it is made)
               "pairing*",             # airplayd's pairing directory
               "airplayd-tune.conf*",  # airplayd's optional tuning overlay (tune_path)
               "telnet-minutes",       # optional time limit of telnet on Wi-Fi (wlcp.sh)
               "second-screen.conf*",  # the second screen (airplayd), written by the project that shows it
               "ext-disabled.path",    # the path of another installer's switch file (written by that installer)
               "gem.log*",             # output of the GEM buttons (wlcp.sh), gem.log and gem.log.1
               "probe.log*",           # probe logs, deleted by logs-clear
               "wifi-test.*")          # Wi-Fi test log and counter, deleted by logs-clear
# safe, behaviour-relevant keys of the installed configs: (config, key, the daemon's default when the key is absent). Never an
# address, MAC, key, SSID, passphrase, serial, identity or secret (test: FLAGS_CONF_DENY). The test checks each key and default
# against the daemon's sources (airplayd/src/ap_conf.c, wlcpd/wlcp_conf.c and the commented defaults of the *.conf.example).
# duck_mode is listed ONCE, from airplayd's tuning overlay (the file the GEM buttons "WL ducking: ..." edit; wlcp.sh duck): the
# installed airplayd.conf never sets it (test), so the overlay's value, or "soft" when the line or the file is absent, is the mode
# airplayd takes at its next start (duck_relay = no in airplayd.conf still means off).
TUNE_PATH = PERSIST_DIR + "/airplayd-tune.conf"
# the second screen's file (airplayd/IPC.md "Second screen"): written and removed by the project that shows it, never by this one
SECOND_PATH = PERSIST_DIR + "/second-screen.conf"
FLAGS_CONF = ((TUNE_PATH, "duck_mode", "soft"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "duck_soft_level", "25"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "duck_soft_max_ms", "20000"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "duck_relay", "yes"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "video_backend", "nvss"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "audio_sink", "none"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "mic_source", "none"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "iap2_session", "no"),
              (SECOND_PATH, "alt_enable", "no"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "feature_view_areas", "no"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "hid_knob", "yes"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "keepalive_low_power", "yes"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "setup_gone_miss", "0"),
              ("/mnt/app/wlcp/bt/airplayd.conf", "log_level", "2"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "wifi_source", "config"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "send_start_session", "no"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "session_port", "0"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "ident_route_guidance", "no"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "ident_dup_params", "yes"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "link_detect", "yes"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "language", "en"),
              ("/mnt/app/wlcp/bt/wlcpd.conf", "log_level", "info"))
FLAGS_CONF_DENY = re.compile(r"addr|mac|key|ssid|pass|serial|identity|psk|secret|token", re.I)
# feature tokens: listed only when this tree's code has the feature. FEATURE_MARKERS names the code marker of each known token; the
# test requires: token in FEATURES exactly when its marker is in the source.
FEATURE_MARKERS = {"soft-duck": ("airplayd/src/ap_conf.c", "duck_mode")}
FEATURES = ("soft-duck",)
FLAGS_SHORT_MAX = 40


def flag_rows():
    """[(name, file name, sense, default state)] of every flag: the GEM switches, then the switch files without a button."""
    fresh = set(DEFAULT_ON_FRESH) | set(FRESH_EXTRA_FILES)
    rows = [(n, f, "enable" if n in INVERTED else "kill", SWITCH_SHORT[n]) for n, f, _ in SWITCHES] + list(FLAGS_NO_BUTTON)
    return [(n, f, s, "on" if (f in fresh) == (s == "enable") else "off", t) for n, f, s, t in rows]


def flags_file(version):
    """bt/FLAGS (contract FLAGS 1) for VERSION: ASCII, LF, every field without "|" or a line break."""
    recs = [("pkg", "wl", version)] + [("feature", t) for t in FEATURES] + [("dir", PERSIST_DIR)]
    recs += [("flag", n, PERSIST_DIR + "/" + f, s, d, t) for n, f, s, d, t in flag_rows()]
    recs += [("known", PERSIST_DIR + "/" + k) for k in FLAGS_KNOWN]
    recs += [("conf", p, k, d) for p, k, d in FLAGS_CONF]
    for r in recs:
        for x in r:
            if "|" in x or "\n" in x or "\r" in x:
                die("flag list: a field holds | or a line break: %r" % (r,))
        if r[0] == "flag" and len(r[5]) > FLAGS_SHORT_MAX:
            die("flag list: short text of %s is longer than %d characters" % (r[1], FLAGS_SHORT_MAX))
    text = "FLAGS 1\n" + "".join("|".join(r) + "\n" for r in recs)
    text.encode("ascii")
    return text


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
    m += [("duck-" + mode, "duck " + mode, label) for mode, label in DUCK_BUTTONS]
    return m


# the ducking mode of airplayd (user decision 2026-12-21): one button per mode, "wlcp.sh duck MODE" edits the line duck_mode of
# the tuning overlay (TUNE_PATH); airplayd reads it at its next start (WL Reset Wireless CarPlay or the next unit restart)
DUCK_BUTTONS = (("soft", "WL ducking: soft - lower music under prompts (default; from the next WL Reset or restart)"),
                ("factory", "WL ducking: factory - v2.2.2, music pauses (from the next WL Reset or restart)"),
                ("off", "WL ducking: off - no ducking (from the next WL Reset or restart)"))


MENU_NOTES = ("Wireless CarPlay: one install button (from zero or over any earlier WL install), status, reset, logs, switches, ducking mode, telnet over Wi-Fi, uninstall.",
              "Nothing is written to this card. Logs stay on the unit: WL save logs; the service card (mode logs) copies them.",
              "Photograph each result. Black screen or no Bluetooth: the rescue card (service card, mode rescue).")
MENU_SCRIPT_DIR = "/net/mmx/fs/sda0/wlcp/menu/"
WLCP_REL = "wlcp/"   # relative to the card root: the CP installer prefixes the medium (sda0, sdb0, usb0_0)
WL_SCREEN_JSON_REL = "menu/wl-screen.json"   # inside wlcp/; read by the joint experimental card (interface v1 agreed with the CP project)


def wl_screen_json(version, entries):
    """menu/wl-screen.json (interface v1): version line, notes and the buttons exactly as esd_file renders them. ASCII, LF,
    fixed key order, stable output."""
    d = {"v": 1, "screen": "WL", "version": version, "notes": list(MENU_NOTES),
         "buttons": [{"id": n, "script": MENU_SCRIPT_DIR + n + ".sh", "rel": WLCP_REL + "menu/" + n + ".sh", "label": l}
                     for n, _, l in entries]}
    text = json.dumps(d, ensure_ascii=True, separators=(",", ":")) + "\n"
    text.encode("ascii")
    return text


WL_PACKAGE_JSON_REL = "package.json"   # inside wlcp/; the WL package descriptor read by the CP installer (interface v1)
CARD_MANIFEST_NAME = "WLCP_CARD_MANIFEST.txt"


def wl_package_json(version, build_id):
    """package.json (interface v1 with the CP installer): how to install/uninstall the whole WL package through wlcp.sh and how
    to read its result line. The commands are relative to the card root (run with SHELL); the CP installer adds the medium. VERSION and BUILD_ID are the values wlcp.sh prints in WL_INSTALL_OK. ASCII, LF, fixed key order."""
    d = {"v": 1, "id": "wl", "provider": "WL", "version": version, "build": build_id, "kind": "delegated",
         "label": "Wireless CarPlay (whole WL package)",
         "shell": "/bin/ksh", "command": WLCP_REL + "wlcp.sh wl-install",
         "result_ok_prefix": "WL_INSTALL_OK ", "result_fail_prefix": "WLCP_FAIL=",
         "uninstall_command": WLCP_REL + "wlcp.sh wl-uninstall",
         "uninstall_ok_prefix": "WLCP_UNINSTALL_OK",
         "manifest": CARD_MANIFEST_NAME, "restart": "unit", "exit_status_authoritative": True,
         "pairs_with": {"id": "wl-jar", "note": "install the wl JAR from the same bundle for features spanning both (e.g. ducking)"}}
    text = json.dumps(d, ensure_ascii=True, separators=(",", ":")) + "\n"
    text.encode("ascii")
    return text


def esd_file(version, entries):
    """The whole menu file esd/Launcher-sda0.esd (ASCII, CRLF): one screen =>M.I.B.<= under GEM main with the version line, the
    notes and every button, flat."""
    def kv(text):
        return ['keyValue', '    value   String sys 0x00000000 0', '    label   "%s"' % text, '    poll    0', '']
    def sc(name, label):
        return ['script', '    value   sys 1 0x0100 "%s%s.sh"' % (MENU_SCRIPT_DIR, name), '    label   "%s"' % label, '']
    out = ['#' * 91, '#',
           '# GEM main -> %s: wireless CarPlay tests (VW MHI2 %s), on the SD card only.' % (MENU_SCREEN, FW.name),
           '# The screen name and its place under GEM main are those of M.I.B. - More Incredible Bash (MIBonk & MIB-Wiki, GPL):',
           '# the unit shows this file through the link engdefs/z_Launcher-sda0.esd that M.I.B. made when it first ran there.',
           '# This file is our own; none of M.I.B.\'s screens or files are on this card.',
           '#', '#' * 91, MENU_SCREEN_LINE, '']
    out += kv(version)
    for note in MENU_NOTES:
        out += kv(note)
    for n, _, l in entries:
        out += sc(n, l)
    text = "\r\n".join(out) + "\r\n"
    text.encode("ascii")
    return text


# ---- the wlcp/ folder -----------------------------------------------------------------------------------------------
def generate(out, stock=None, test_build=False, libdir=None, wlcpd_tpl=None, wlcpd_bin=None, airplayd_tpl=None,
             airplayd_bin=None, bonjour_bin=None, bridge_lib=None, auto_fw=True, start_target=None):
    """Write the wlcp/ folder into OUT (must not exist): wlcp.sh, bin/selftest.bin, payload/bt/*, menu/*.sh.
    Returns (version, menu entries). The daemons' configs come from the templates of card/templates (no identity, nothing
    private: the identity is made on the unit). STOCK, TEST_BUILD, WLCPD_TPL, AIRPLAYD_TPL (other templates), WLCPD_BIN,
    AIRPLAYD_BIN, BONJOUR_BIN, BRIDGE_LIB: tests only.
    AUTO_FW (default on): bt/wlcp-fw.sh, the firewall that wlcp-guard opens. START_TARGET "IP:PORT": bt/wlcpd-mac.conf and the
    button "WL Mac test"."""
    out = pathlib.Path(out)
    if out.exists():
        die("output exists: %s" % out)
    libdirs = [pathlib.Path(libdir)] if libdir else [PROJ / "prebuilt", FW.prebuilt]
    if stock is not None and not test_build:
        die("a different btstack pin is for test builds only")
    if (wlcpd_bin is not None or airplayd_bin is not None or bonjour_bin is not None or bridge_lib is not None
            or wlcpd_tpl is not None or airplayd_tpl is not None) and not test_build:
        die("other daemon, library or template files are for test builds only")
    wlcpd_tpl = TEMPLATES / "wlcpd.conf" if wlcpd_tpl is None else wlcpd_tpl
    airplayd_tpl = TEMPLATES / "airplayd.conf" if airplayd_tpl is None else airplayd_tpl
    if not test_build:
        o = out.resolve()
        if o == PROJ or PROJ in o.parents:
            die("the output must lie outside the repository (a build output, never committed)")
    st_sha1, st_sha256, st_size = (STOCK_BT_SHA1, STOCK_BT_SHA256, STOCK_BT_SIZE) if stock is None else stock

    def pinned(pin, other, what):
        name, psha, psize = pin
        data = pathlib.Path(other).read_bytes() if other is not None else next((d / name for d in libdirs if (d / name).is_file()), libdirs[0] / name).read_bytes()
        if other is None and (sha256(data) != psha or len(data) != psize):
            die("prebuilt %s is not the pinned %s (rebuild it and update the pin on purpose)" % (name, what))
        return data

    wrapper = (PROJ / "unit/btstack.wrapper.sh").read_bytes()
    lib = pinned(PINNED_BRIDGE_LIB, bridge_lib, "bridge library")
    if bridge_lib is None:
        FW.check_headers()
        FW.check_library(lib, PINNED_BRIDGE_LIB[0])
    conf = wlcpd_conf_bytes(wlcpd_tpl)
    wd = pinned(PINNED_WLCPD, wlcpd_bin, "daemon")
    aconf, bconf = rx_confs(airplayd_tpl)
    session_check(conf, aconf)
    ap = pinned(PINNED_AIRPLAYD, airplayd_bin, "airplayd")
    bj = pinned(PINNED_BONJOUR, bonjour_bin, "wlcp-bonjour")
    guard = (PROJ / "unit/wlcp-guard.sh").read_bytes()
    # manifest rows: key, sha256, size, path under payload/ (bt/NAME is installed as /mnt/app/wlcp/bt/NAME; BT_WRAPPER becomes btstack)
    items = [("BT_WRAPPER", "bt/btstack.wrapper.sh", wrapper), ("BT_HOOK", "bt/" + PINNED_BRIDGE_LIB[0], lib),
             ("WLCPD", "bt/wlcpd", wd), ("WLCPD_CONF", "bt/wlcpd.conf", conf),
             ("RX_GUARD", "bt/wlcp-guard.sh", guard), ("AIRPLAYD", "bt/airplayd", ap), ("AIRPLAYD_CONF", "bt/airplayd.conf", aconf),
             ("BONJOUR", "bt/wlcp-bonjour", bj), ("BONJOUR_CONF", "bt/wlcp-bonjour.conf", bconf)]
    items.append(("WLDRV", "bt/wlcp-wldrv.sh", (PROJ / "unit/wlcp-wldrv.sh").read_bytes()))
    # the CarPlay OEM icon (user choice 2026-12-09: the car with Wi-Fi arcs; tools/icon/oem_icon.swift draws it)
    icon = (HERE / "assets/oem-icon.png").read_bytes()
    if icon[:8] != b"\x89PNG\r\n\x1a\n" or len(icon) > OEM_ICON_MAX:
        die("card/assets/oem-icon.png: a PNG of at most %d bytes expected (airplayd puts it into the /info answer, 16 KB in all)" % OEM_ICON_MAX)
    items.append(("OEM_ICON", "bt/oem-icon.png", icon))
    if auto_fw:
        items.append(("RX_FW", "bt/wlcp-fw.sh", fw_script()))
    if start_target is not None:
        items.append(("MAC_CONF", "bt/wlcpd-mac.conf", start_target_overlay(start_target, conf)))
    version = BASE_VERSION + "-" + stamp(test_build) + ("-test" if test_build else "")
    # the flag list (contract FLAGS 1): installed as /mnt/app/wlcp/bt/FLAGS like every other bt/ row, verified the same way
    items.append(("FLAGS", FLAGS_REL, flags_file(version).encode("ascii")))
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
    gtext = guard.decode("ascii")
    m = re.search(r"^ID_AWK='[^']*'$", gtext, re.M)
    if not m or gtext.count("\nID_AWK=") != 1:
        die("unit/wlcp-guard.sh: the identity check ID_AWK='...' must be there exactly once")
    sw = "\n".join("%s %s %s" % (n, f, "on" if n in INVERTED else "off") for n, f, _ in SWITCHES)
    menu_text = esd_file("@@", entries) + "".join(n + a + l for n, a, l in entries)
    build_id = sha256((manifest + uaptext + tpl + sw + menu_text + MENU_SCRIPT).encode())[:8]
    subs = {"@@WLCP_VERSION@@": version, "@@WLCP_BUILD@@": build_id, "@@MANIFEST@@": manifest, "@@SELFTEST_SHA@@": sha256(selftest),
            "@@SELFTEST_SIZE@@": str(len(selftest)), "@@HASHMAP@@": hashmap,
            "@@STOCK_BT_SHA@@": st_sha256, "@@STOCK_BT_SIZE@@": str(st_size), "@@WLCPD_UAP@@": uaptext,
            "@@SWITCHES@@": sw, "@@DEFAULT_ON_FRESH@@": " ".join(DEFAULT_ON_FRESH), "@@DEFAULT_ON_UPDATE@@": " ".join(DEFAULT_ON_UPDATE),
            "@@OBSOLETE_SWITCH_FILES@@": " ".join(OBSOLETE_SWITCH_FILES), "@@OLD_DEFAULT_FILES@@": " ".join(OLD_DEFAULT_FILES),
            "@@ID_AWK@@": m.group(0), "@@FIRMWARE@@": FW.name}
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
    (out / WL_SCREEN_JSON_REL).write_bytes(wl_screen_json(version, entries).encode("ascii"))
    (out / WL_PACKAGE_JSON_REL).write_bytes(wl_package_json(version, build_id).encode("ascii"))
    return version, entries


def service_script(sha1_hex=None, size=None):
    """card/service/wlcp-service.sh with the factory btstack pin filled in (tests pass their own fake pin)."""
    text = (HERE / "service/wlcp-service.sh").read_text()
    text = text.replace("@@FACTORY_SIZE@@", str(STOCK_BT_SIZE if size is None else size))
    text = text.replace("@@FACTORY_SHA1@@", STOCK_BT_SHA1 if sha1_hex is None else sha1_hex)
    if "@@" in text:
        die("placeholder left in wlcp-service.sh")
    return text
