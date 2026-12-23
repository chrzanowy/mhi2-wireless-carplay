# SPDX-License-Identifier: GPL-3.0-or-later
# title: the WL bundle for the joint installer (card/build_bundle.py)
# runs: once
# quick: yes
# the WL bundle for the joint installer (card/build_bundle.py), checked with the companion project's loader (wl_bundle.load), which
# is imported by path and never copied here (WL_BUNDLE_PY; default: the companion project's checkout next to this repository)
mkjar() { PYC - "$1" "$2" <<'PYEOF'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z:
    z.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\nCreated-By: %s wlcp HMI package wl\n\n" % sys.argv[2])
PYEOF
}
mkjar "$W/dummy.jar" "$(PYC -c 'import sys; sys.path.insert(0, sys.argv[1]); import fw_profile; print(fw_profile.load().name)' "$R/firmware")"
mkjar "$W/foreign.jar" MU9999
PYC "$R/card/build_bundle.py" "$W/bundle-foreign" --jar "$W/foreign.jar" --allow-dirty --skip-tests 2>&1 | grep -q "was not built for" && ok "bundle: a JAR of another firmware is refused" || bad "foreign JAR accepted"
if PYC "$R/card/build_bundle.py" "$W/bundle" --jar "$W/dummy.jar" --allow-dirty --skip-tests > "$W/bb.out" 2>&1 \
    && PYC "$R/card/build_bundle.py" "$W/bundle2" --jar "$W/dummy.jar" --allow-dirty --skip-tests > "$W/bb2.out" 2>&1; then
    ok "build_bundle.py: $(grep '^sha256\|^size' "$W/bb.out" | tr -s ' ' | tr '\n' ' ')"
else bad "build_bundle.py"; cat "$W/bb.out" "$W/bb2.out"; fi
WLB=${WL_BUNDLE_PY:-$R/../../work/most-fixes/installer/wl_bundle.py}
if [ -f "$WLB" ]; then
    PYC - "$R" "$W" "$WLB" <<'PYEOF' && ok "bundle: the companion loader accepts it (pin, MANIFEST, members); wlcp/ = the generated tree, jar, NOTICE files; byte-identical twice; modes, owners, mtime; no identity line in any member" || bad "bundle check"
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
    assert f["wlcp/payload/bt/" + n] == ((C.FW.prebuilt if n.endswith(".so") else R / "prebuilt") / n).read_bytes(), n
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
printf 'not a zip\n' > "$W/bad.jar"
PYC "$R/card/build_bundle.py" "$W/bundle3" --jar "$W/bad.jar" --allow-dirty --skip-tests > "$W/bb3.out" 2>&1 && bad "bundle with a jar that is no zip accepted" \
    || { grep -q "not a zip file" "$W/bb3.out" && [ -z "$(ls "$W/bundle3" 2>/dev/null)" ] && ok "build_bundle.py refuses a jar that is no zip file (nothing written)" || bad "bad jar: $(cat "$W/bb3.out")"; }
PYC "$R/card/build_bundle.py" "$R/card/never-bundle" --jar "$W/dummy.jar" --allow-dirty --skip-tests > /dev/null 2>&1 && bad "bundle into the repository" \
    || { [ ! -e "$R/card/never-bundle" ] && ok "build_bundle.py refuses an output inside the repository" || { bad "bundle output in the repository"; rm -rf "$R/card/never-bundle"; }; }
if [ -n "$(git -C "$R" status --porcelain 2>/dev/null)" ]; then
    PYC "$R/card/build_bundle.py" "$W/bundle4" --jar "$W/dummy.jar" --skip-tests > "$W/bb4.out" 2>&1 && bad "bundle from a dirty tree without --allow-dirty" \
        || { grep -q "uncommitted changes" "$W/bb4.out" && ok "build_bundle.py refuses a tree with uncommitted changes without --allow-dirty" || bad "dirty: $(cat "$W/bb4.out")"; }
else echo "  skip the dirty-tree refusal of build_bundle.py: the tree is clean"; fi
part_end
