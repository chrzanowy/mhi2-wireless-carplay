# SPDX-License-Identifier: GPL-3.0-or-later
# title: the pinned prebuilt files and the factory btstack identity
# runs: once
# quick: yes
# the pins: every pinned file is the prebuilt one and in SHA256SUMS; ELF ARM; no AID names
for d in "$R/prebuilt" "$R"/firmware/MU*/prebuilt; do
    (cd "$d" && $H256 -c SHA256SUMS >/dev/null 2>&1) && ok "${d#"$R/"}/SHA256SUMS matches the files" || bad "hash list of ${d#"$R/"}"
done
# every firmware profile loads, and its address header is the one its btstack.json gives
for d in "$R"/firmware/MU*; do
    f=${d##*/}
    python3 -I "$R/bthook/gen_ids.py" --firmware "$f" --set addrs --check >/dev/null 2>&1 \
        && PYC -c 'import sys; sys.path.insert(0, sys.argv[1]); import fw_profile as F; p = F.load(sys.argv[2]); p.check_headers(); p.check_prebuilt()' "$R/firmware" "$f" \
        && ok "firmware profile $f: valid; headers and libraries belong to it" || bad "firmware profile $f"
done
PYC - "$R" <<'PYEOF' && ok "prebuilt bridge library, wlcpd, airplayd, wlcp-bonjour = the PINNED_* rows and SHA256SUMS; ELF ARM; the factory btstack pin" || bad "pinned prebuilt files"
import hashlib, pathlib, sys
R = pathlib.Path(sys.argv[1]); sys.path.insert(0, str(R / "card"))
import wlcp_card as C
dirs = (R / "prebuilt", C.FW.prebuilt)
sums = dict(l.split()[::-1] for q in dirs for l in (q / "SHA256SUMS").read_text().splitlines() if l.strip())
# malformed profiles are refused
import copy, fw_profile as F
for path, v in (("btstack.sha256", "0"), ("btstack.size", "1846500"), ("airplayd.main_width", "12x"), ("airplayd.alt_enable", "maybe"), ("hmi.identity", None), ("extra", 1)):
    raw = copy.deepcopy(C.FW.raw); *up, k = path.split("."); at = raw
    for u in up: at = at[u]
    at[k] = v
    try: F.check(raw, F.SCHEMA, "t")
    except SystemExit: continue
    raise AssertionError("accepted a bad " + path)
for n, h, s in (C.PINNED_BRIDGE_LIB, C.PINNED_WLCPD, C.PINNED_AIRPLAYD, C.PINNED_BONJOUR):
    d = next(q / n for q in dirs if (q / n).is_file()).read_bytes()
    assert hashlib.sha256(d).hexdigest() == h == sums[n] and len(d) == s, n
    et = b"\x03\x00" if n.endswith(".so") else b"\x02\x00"
    assert d[:4] == b"\x7fELF" and d[16:18] == et and d[18:20] == b"\x28\x00", n + ": ELF ARM"
    assert n in ("airplayd", "wlcpd") or b"pmcp" not in d.lower(), n   # airplayd links the bridge's producer library (its ring paths);
    # wlcpd writes the route-guidance mailbox the AID's rg reads (/ramdisk/pmcp-wl-rg, agreed with CP, V5-11); nothing else does
assert C.FW.name != "MU1161" or C.STOCK_BT_SHA256 == "77d99b88b924f1776ec78b14ef447cc01b03b894dd4b39f0f15c38dafbbfa708" and C.STOCK_BT_SIZE == 1846500
assert C.STOCK_BT_PATH == "/mnt/app/eso/bin/apps/btstack"
PYEOF
RB=${WLCP_BTSTACK:-}
if [ -f "$RB" ]; then
    PYC - "$R" "$RB" <<'PYEOF' && ok "the btstack identity of the profile (sha256, sha1, size) matches the research copy" || bad "the profile's btstack identity differs from $RB"
import hashlib, pathlib, sys
sys.path.insert(0, sys.argv[1] + "/card")
import wlcp_card as C
d = pathlib.Path(sys.argv[2]).read_bytes()
assert (hashlib.sha256(d).hexdigest(), hashlib.sha1(d).hexdigest(), len(d)) == (C.STOCK_BT_SHA256, C.STOCK_BT_SHA1, C.STOCK_BT_SIZE)
PYEOF
else echo "  skip the research btstack copy (WLCP_BTSTACK) is not set"; fi
# wrong profiles: refused on loading (btstack.json), by the headers, or by the btstack itself
if PYC "$R/test/check_profiles.py" "$R" "$W/profiles" "$RB" > "$W/prof.out" 2>&1; then ok "wrong profiles are refused: $(tail -1 "$W/prof.out")"; else bad "wrong profiles"; sed 's/^/     /' "$W/prof.out"; fi
part_end
