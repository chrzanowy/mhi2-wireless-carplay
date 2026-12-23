# SPDX-License-Identifier: GPL-3.0-or-later
"""Firmware profiles: everything that differs between head unit firmwares, one directory per firmware (README.md here).

  python3 -I firmware/fw_profile.py NAME KEY      prints one value for a shell script, e.g. MU1161 hmi.identity (a list: one per line)

load(NAME) reads and checks firmware/NAME/profile.json and btstack.json and dies on anything missing, unknown or malformed.
"""
import json
import os
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
DEFAULT = "MU1161"
BRIDGE_LIB = "libwlcp_bthook_bridge.so"
SHA256, SHA1, NUM = r"[0-9a-f]{64}", r"[0-9a-f]{40}", r"[1-9][0-9]*"
# every key of profile.json and the form of its value (int: a positive number)
SCHEMA = {"format": 1, "name": r"MU[0-9]+", "mu": r"[0-9]+", "train": r"[A-Z0-9_]+",
          "btstack": {"path": r"/[A-Za-z0-9/_.-]+", "sha256": SHA256, "sha1": SHA1, "size": int},
          "bridge_lib": {"sha256": SHA256, "size": int},
          "hmi": {"api": r"[a-z]+(-[a-z]+)*", "lsd_jar_sha256": [SHA256], "hsm_target_sha256": SHA256, "identity": r"[0-9a-f]{16}"},
          "airplayd": {"main_width": NUM, "main_height": NUM, "main_width_mm": NUM, "main_height_mm": NUM}}
DATA = ("A_REGISTRAR", "A_SLOTS", "A_CHAN_BTSERV", "A_BT")
RETURNS = ("RA_DID_OK", "RA_DID_FAIL", "RA_DID_OFF")
WINDOW_MAX = 48          # bt_func.b in bthook/wlcp_bthook.c
# the functions the library calls: C name -> (set, name in the profile's table)
CALLED = (("A_RF_REGISTER", "base", "RF_RegisterServerChannel"), ("A_RF_DEREGISTER", "base", "RF_DeregisterServerChannel"),
          ("A_RF_SEND", "base", "RF_SendData"), ("A_RF_RESPOND", "base", "RF_RespondChannel"),
          ("A_RF_CLOSE", "base", "RF_CloseChannel"), ("A_SDP_ADD", "base", "SDP_AddRecord"),
          ("A_SDP_REMOVE", "base", "SDP_RemoveRecord"), ("A_RF_FRAMESIZE", "reg", "RF_FrameSize"),
          ("A_RF_ADVCREDIT", "reg", "RF_AdvanceCredit"), ("A_SDP_QUERY", "client", "SDP_Query"),
          ("A_SDP_PARSE", "client", "SDP_ParseAttributes"), ("A_RF_OPENCLIENT", "client", "RF_OpenClientChannel"),
          ("A_CM_REGISTER", "page", "CMGR_RegisterHandler"), ("A_CM_CREATE", "page", "CMGR_CreateDataLink"),
          ("A_CM_REMOVE", "page", "CMGR_RemoveDataLink"), ("A_CM_DEREGISTER", "page", "CMGR_DeregisterHandler"),
          ("A_OS_LOCK", "page", "OS_LockStack"), ("A_OS_UNLOCK", "page", "OS_UnlockStack"))
CALLED_LEN = 32
# where a trigger's return address lies: (start of the name of its window in the set reg, distance from the window's start). Any other
# call of logCV would start the library at another moment.
RETURN_AT = {"RA_DID_OK": ("trigger 1 ", 0x28), "RA_DID_FAIL": ("trigger 2 ", 0x2c), "RA_DID_OFF": ("trigger 3 call", 0x1c)}
IMAGE = range(0x100000, 0x600000)      # where a btstack is loaded
HEADERS = {"addrs": "bthook_addrs.h", "base": "bthook_ids.h", "reg": "bthook_ids_reg.h", "text": "bthook_text.h",
           "client": "bthook_ids_client.h", "page": "bthook_ids_page.h"}


def die(msg):
    sys.exit("firmware profile: " + msg)


def check(value, form, where):
    if isinstance(form, dict):
        if not isinstance(value, dict) or set(value) != set(form):
            die("%s: expected exactly the keys %s" % (where, ", ".join(sorted(form))))
        for k in form:
            check(value[k], form[k], where + "." + k)
    elif isinstance(form, list):
        if not isinstance(value, list) or not value:
            die("%s: expected a list" % where)
        for v in value:
            check(v, form[0], where)
    elif form is int:
        if type(value) is not int or value <= 0:
            die("%s: expected a positive number" % where)
    elif isinstance(form, int):
        if value != form:
            die("%s: expected %d" % (where, form))
    elif not isinstance(value, str) or not re.fullmatch(form, value):
        die("%s: malformed value %r" % (where, value))


def address(text, where):
    if not isinstance(text, str) or not re.fullmatch(r"0x[0-9a-f]+", text):
        die("%s: malformed address %r" % (where, text))
    v = int(text, 16)
    if v % 4 or v not in IMAGE:
        die("%s: address %s is odd or outside the image" % (where, text))
    return v


def arm_immediate(v):
    """An ARM data processing immediate: 8 bits rotated right by an even number (the logCV thunk's sub / cmp / add)."""
    return any(((v << r) | (v >> (32 - r))) & 0xffffffff < 256 for r in range(0, 32, 2))


class Profile:
    def __init__(self, name):
        if not re.fullmatch(r"MU[0-9]+", name) or not (HERE / name / "profile.json").is_file():
            die("unknown firmware %r (there are: %s)" % (name, ", ".join(names())))
        self.dir = HERE / name
        self.raw = json.loads((self.dir / "profile.json").read_text())
        check(self.raw, SCHEMA, name)
        if self.raw["name"] != name or name != "MU" + self.raw["mu"]:
            die("%s: name and mu must be the directory's" % name)
        bt = self.raw["btstack"]
        self.name, self.mu, self.train = name, self.raw["mu"], self.raw["train"]
        self.bt_path, self.bt_sha256, self.bt_sha1, self.bt_size = bt["path"], bt["sha256"], bt["sha1"], bt["size"]
        self.bridge_lib = (BRIDGE_LIB, self.raw["bridge_lib"]["sha256"], self.raw["bridge_lib"]["size"])
        self.airplayd = self.raw["airplayd"]
        self.prebuilt = self.dir / "prebuilt"
        self._addresses(json.loads((self.dir / "btstack.json").read_text()))

    def _addresses(self, j):
        w = self.name + ".btstack"
        if set(j) != {"data", "return", "thunk_shift", "base", "reg", "client", "page"}:
            die(w + ": wrong set of keys")
        if set(j["data"]) != set(DATA) or set(j["return"]) != set(RETURNS) or len(j["thunk_shift"]) != 2:
            die(w + ": data, return or thunk_shift incomplete")
        self.data = [(k, address(j["data"][k], w)) for k in DATA]
        self.returns = [(k, address(j["return"][k], w)) for k in RETURNS]
        self.shift = [int(v, 16) if isinstance(v, str) and re.fullmatch(r"0x[0-9a-f]+", v) else 0 for v in j["thunk_shift"]]
        for v in self.shift + [r - sum(self.shift) for _, r in self.returns]:
            if v <= 0 or not arm_immediate(v):      # 0 is refused: the thunk stores the shifted lr as "seen"
                die("%s: 0x%x cannot be a constant of the logCV thunk (choose another thunk_shift)" % (w, v))
        self._tables = {}
        for which in ("base", "reg", "client", "page"):
            if any(set(r) != {"name", "addr", "len"} for r in j[which]):
                die("%s.%s: a row is not name, addr, len" % (w, which))
            rows = [(r["name"], address(r["addr"], w + "." + r["name"]), r["len"]) for r in j[which]]
            if not rows or any(type(n) is not int or not 0 < n <= WINDOW_MAX for _, _, n in rows) or len({r[0] for r in rows}) != len(rows):
                die("%s.%s: bad length or a name used twice" % (w, which))
            self._tables[which] = rows
        called = []
        for c, which, name in CALLED:
            row = [r for r in self._tables[which] if r[0] == name]
            if len(row) != 1 or row[0][2] != CALLED_LEN:
                die("%s.%s: the called function %s is missing or its window is not %d bytes" % (w, which, name, CALLED_LEN))
            called.append((c, row[0][1]))
        if len({a for _, a in called}) != len(called):
            die(w + ": two called functions have the same address")
        self.called = called
        for k, ra in self.returns:
            start, dist = RETURN_AT[k]
            at = [a for n, a, _ in self._tables["reg"] if n.startswith(start)]
            if len(at) != 1 or ra != at[0] + dist:
                die("%s: %s is not 0x%x behind the window \"%s\"" % (w, k, dist, start.strip()))
        if self.name != DEFAULT:        # every profile checks the same windows as the reference
            ref = load(DEFAULT)
            for which, rows in self._tables.items():
                if window_names(rows) != window_names(ref.table(which)):
                    die("%s.%s: not the same windows (name, length, order) as %s" % (w, which, DEFAULT))

    def table(self, which):
        """[(name, address, length)] of the set base, reg, client or page."""
        return self._tables[which]

    def header_rows(self, which):
        """[(name, address, length, bytes)] of the generated header of the set base, reg, client or page."""
        out = []
        for m in re.finditer(r'^\{ 0x([0-9a-f]+)u, "(.*)", (\d+), \{ (.*) \} \},$', (self.dir / HEADERS[which]).read_text(), re.M):
            out.append((m.group(2), int(m.group(1), 16), int(m.group(3)), bytes(int(x, 16) for x in m.group(4).split(","))))
        return out

    def check_headers(self):
        """The generated headers belong to this profile (no btstack needed): made from its btstack, with its windows."""
        for which, name in HEADERS.items():
            text = (self.dir / name).read_text()
            if "from the %s btstack (sha256 %s)" % (self.name, self.bt_sha256) not in text:
                die("%s/%s was made from another btstack" % (self.name, name))
            if which in self._tables and ([r[:3] for r in self.header_rows(which)] != self._tables[which]
                                          or any(len(r[3]) != r[2] for r in self.header_rows(which))):
                die("%s/%s does not have the windows of btstack.json (run bthook/gen_ids.py)" % (self.name, name))

    def text_hash(self):
        """The hash of the btstack's first segment, as the libraries compare it."""
        return int(re.search(r"WLCP_TEXT_FNV64 0x([0-9a-f]{16})ull", (self.dir / HEADERS["text"]).read_text()).group(1), 16)

    def check_library(self, data, what):
        """DATA (a built library of bthook/) was built for this firmware: it holds the text hash as one 64-bit constant, and the
        addresses of the profile's base set (every library compares them)."""
        if self.text_hash().to_bytes(8, "little") not in data:
            die("%s was not built for %s" % (what, self.name))
        sets = ("base", "reg", "client", "page") if what.endswith("_bridge.so") else ("base",)
        for which in sets:
            for name, va, _size in self._tables[which]:
                if va.to_bytes(4, "little") not in data:
                    die("%s was built with another address of %s: build it again" % (what, name))

    def check_prebuilt(self):
        """The libraries of prebuilt/ and the listing of their logCV thunk were built from this profile."""
        for p in sorted(self.prebuilt.glob("*.so")):
            self.check_library(p.read_bytes(), p.name)
        dis = (self.prebuilt / "logcv_thunk.dis").read_text()
        sub = [int(x, 0) for x in re.findall(r"\tsub\s+lr, lr, #(\d+)", dis)]
        cmp = [int(x, 0) for x in re.findall(r"\tcmp\s+lr, #(\d+)", dis)]
        if sub != self.shift or cmp != [v - sum(self.shift) for _, v in self.returns]:
            die("%s/prebuilt was built with other trigger addresses: build it again" % self.name)


def window_names(rows):
    """(name, length) of the rows; addresses inside a name differ between firmwares."""
    return [(re.sub(r"0x[0-9a-f]{6}", "ADDR", n), size) for n, _, size in rows]


def names():
    return sorted(p.parent.name for p in HERE.glob("MU*/profile.json"))


def load(name=None):
    """The profile NAME, else of the environment's WLCP_FIRMWARE, else DEFAULT."""
    return Profile(name or os.environ.get("WLCP_FIRMWARE") or DEFAULT)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        die("usage: fw_profile.py NAME KEY")
    v = load(sys.argv[1]).raw
    for part in sys.argv[2].split("."):
        if not isinstance(v, dict) or part not in v:
            die("no key " + sys.argv[2])
        v = v[part]
    if isinstance(v, dict):
        die("%s is not a single value" % sys.argv[2])
    print("\n".join(v) if isinstance(v, list) else v)
