#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""check_profiles.py REPO WORKDIR [BTSTACK]: wrong firmware profiles must be refused. Each case changes a copy of the MU1161 profile;
with the MU1161 btstack also addresses that only the binary can prove wrong. Ends with the number of refused cases."""
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys

R, W = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
BT = sys.argv[3] if len(sys.argv) > 3 else ""
if BT and hashlib.sha256(pathlib.Path(BT).read_bytes()).hexdigest() != json.loads((R / "firmware/MU1161/profile.json").read_text())["btstack"]["sha256"]:
    BT = ""         # the btstack of another profile
count = 0


def row(j, name):
    return next(r for k in ("base", "reg", "client", "page") for r in j[k] if r["name"] == name)


def run(args):
    r = subprocess.run([sys.executable, "-I", str(W / "bthook/gen_ids.py"), "--firmware", "MU1161"] + args, capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def case(what, change, want, args):
    global count
    f = W / "firmware/MU1161/btstack.json"
    j = json.loads((R / "firmware/MU1161/btstack.json").read_text())
    change(j)
    f.write_text(json.dumps(j))
    rc, out = run(args)
    assert rc != 0 and want in out and "Traceback" not in out, "%s: rc %d, %s" % (what, rc, out[-400:])
    count += 1


shutil.rmtree(W, ignore_errors=True)
shutil.copytree(R / "firmware", W / "firmware")
(W / "bthook").mkdir()
shutil.copy(R / "bthook/gen_ids.py", W / "bthook")
A = ["--set", "addrs"]
case("a called function missing", lambda j: j["base"].pop(2), "RF_SendData is missing", A)
case("a short window", lambda j: row(j, "SDP_Query").update(len=1), "SDP_Query is missing or its window", A)
case("an odd address", lambda j: row(j, "RF_SendData").update(addr="0x277211"), "is odd or outside", A)
case("an address outside", lambda j: row(j, "RF_SendData").update(addr="0x900000"), "is odd or outside", A)
case("one address twice", lambda j: row(j, "RF_SendData").update(addr="0x277a30"), "the same address", A)
case("an unknown key", lambda j: row(j, "RF_SendData").update(note="x"), "is not name, addr, len", A)
case("a bad thunk shift", lambda j: j.update(thunk_shift=["0x110000", "0xed14"]), "logCV thunk", A)
def swap(j):
    r = j["return"]
    r["RA_DID_OK"], r["RA_DID_OFF"] = r["RA_DID_OFF"], r["RA_DID_OK"]


case("another logCV call", lambda j: j["return"].update(RA_DID_OK="0x11ed34"), "RA_DID_OK is not", A)
case("two triggers swapped", swap, "RA_DID_OK is not", A)
case("one address for all triggers", lambda j: j["return"].update(dict.fromkeys(j["return"], "0x11ed14")), "RA_DID_FAIL is not", A)
if BT:
    B = ["--set", "base", "--btstack", BT]
    case("a function inside", lambda j: row(j, "RF_SendData").update(addr="0x277214"), "not the start of a function", B)
    case("another function", lambda j: row(j, "RF_SendData").update(addr="0x203ce4"), "not the instructions of", B)
    case("a moved window", lambda j: row(j, "SDP_Query link state check (rm+0x26 == 3)").update(addr="0x1d0d68"), "not the instructions of", B)
    case("the twin of a called function", lambda j: row(j, "SDP_RemoveRecord").update(addr="0x1e9918"), "more than once", B)
    case("the twin of another one", lambda j: row(j, "RF_FrameSize").update(addr="0x277008"), "more than once", B)
    case("a wrong bt", lambda j: j["data"].update(A_BT="0x2d5918"), "is not the symbol bt", B)
    case("a wrong channel", lambda j: j["data"].update(A_CHAN_BTSERV="0x2c3000"), "is not the symbol __tracing", B)
    case("a wrong registrar", lambda j: j["data"].update(A_REGISTRAR="0x2035c4"), "not the RFCOMM registrar", B)
    case("a wrong import stub", lambda j: row(j, "PLT stub Channel ctor").update(addr="0x116e44"), "does not call the Channel", B)
    ids = W / "firmware/MU1161/bthook_ids.h"
    ids.write_text("")
    case("an empty reference header", lambda j: None, "is damaged", B)
print("%d cases%s" % (count, "" if BT else " (without the MU1161 btstack)"))
