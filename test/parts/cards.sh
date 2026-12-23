# SPDX-License-Identifier: GPL-3.0-or-later
# title: the GEM card builder, verify_card.py, write_card.py and the service card builder
# runs: once
# quick: yes
# the GEM card builder: the slim tree (our own menu file + wlcp/ + README + manifest, no M.I.B. file), verify_card.py, write_card.py
BC=(--skip-tests)
if WLCP_STAMP=202601010000 PYC "$R/card/build_card.py" "$W/card" "${BC[@]}" > "$W/bc.out" 2>&1; then ok "build_card.py, no M.I.B. tree: $(cat "$W/bc.out")"
else bad "build_card.py"; cat "$W/bc.out"; fi
PYC "$R/card/verify_card.py" "$W/card" > "$W/vc.out" 2>&1 && ok "verify_card.py on the built card: $(cat "$W/vc.out")" || { bad "verify_card.py"; cat "$W/vc.out"; }
PYC - "$W/card" <<'PYEOF' && ok "card tree: only esd/Launcher-sda0.esd, wlcp/, WLCP_README.txt, the manifest; menu file ASCII + CRLF, ONE screen '=>M.I.B.<= main', version line, all 25 buttons, every button path in the tree, wl-screen.json + package.json, no AID names" || bad "card tree / menu file"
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
assert len(j["buttons"]) == lines.count("script") == 25 and all(list(b) == ["id", "script", "rel", "label"] for b in j["buttons"])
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
assert len(paths) == lines.count("script") == len(btn) == 25, (len(paths), btn)
for rel in paths: assert (card / rel).is_file(), rel
assert sorted(pathlib.PurePosixPath(r).stem for r in paths) == btn
labels = [l for l in lines if l.startswith("    label ")]
assert labels[4:] == ['    label   "%s"' % re.search(r'^echo "wlcp: (.*)"$', (card / r).read_text(), re.M).group(1) for r in paths]
readme = (card / "WLCP_README.txt").read_text()
assert "Hold MENU ~10 s -> =>M.I.B.<=" in readme and "has run once" in readme and "wl_diagnostics" not in readme
assert "pmcp" not in raw.decode().lower()
assert not [p for p in card.rglob("*") if p.name.upper().startswith("PMCP") or "pmcp" in p.parts]
PYEOF
cp -R "$W/card" "$W/card2"; echo x >> "$W/card2/wlcp/wlcp.sh"
PYC "$R/card/verify_card.py" "$W/card2" >/dev/null 2>&1 && bad "verify_card.py passed a changed wlcp.sh" || ok "verify_card.py fails on a changed file"
cp -R "$W/card" "$W/card3"; echo junk > "$W/card3/._wlcp"; PYC "$R/card/verify_card.py" "$W/card3" >/dev/null 2>&1 && bad "AppleDouble file accepted" || ok "verify_card.py fails on an AppleDouble file"
cp -R "$W/card" "$W/card4"; PYC - "$W/card4" <<'PYEOF'
import pathlib, sys
card = pathlib.Path(sys.argv[1])
e = card / "esd/Launcher-sda0.esd"; e.write_bytes(e.read_bytes().replace(b"/wlcp/menu/verify.sh", b"/wlcp/menu/verifx.sh"))
PYEOF
PYC - "$R" "$W/card4" <<'PYEOF' > /dev/null 2>&1 && ok "verify_card.py: a menu button whose file is not on the card fails" || bad "verify_card.py passed a dangling menu button"
import pathlib, sys
sys.path.insert(0, sys.argv[1] + "/card"); import verify_card as V
bad = V.gem_menu_problems(pathlib.Path(sys.argv[2]), V.read_manifest(sys.argv[2])[2])
assert any("not on the card" in b for b in bad) and any("without a button" in b for b in bad), bad
PYEOF
cp -R "$W/card" "$W/card5"; PYC - "$W/card5" <<'PYEOF'
import pathlib, sys
e = pathlib.Path(sys.argv[1]) / "esd/Launcher-sda0.esd"; e.write_bytes(e.read_bytes().replace(b"\r\n", b"\n", 3))
PYEOF
PYC - "$R" "$W/card5" <<'PYEOF' > /dev/null 2>&1 && ok "verify_card.py: a menu file with LF line ends fails" || bad "verify_card.py passed LF line ends"
import pathlib, sys
sys.path.insert(0, sys.argv[1] + "/card"); import verify_card as V
assert any("CRLF" in b for b in V.gem_menu_problems(pathlib.Path(sys.argv[2]), V.read_manifest(sys.argv[2])[2]))
PYEOF
PYC "$R/card/build_card.py" "$W/cardbad2" --wlcpd-conf "$BUILD/wlcpd-old.conf" --skip-tests >/dev/null 2>&1 && bad "build_card.py still takes a private config" || ok "build_card.py takes no private config any more"
[ ! -e "$W/cardbad2" ] && ok "refused build leaves no output" || bad "output left"
WLCP_STAMP=202601010000 PYC "$R/card/build_card.py" "$R/card/never-card" --skip-tests >/dev/null 2>&1 && bad "build_card.py built into the repository" || ok "build_card.py refuses an output inside the repository"
[ ! -e "$R/card/never-card" ] && ok "  ... and leaves nothing there" || { bad "output left in the repository"; rm -rf "$R/card/never-card"; }
PYC "$R/card/build_card.py" "$W/cardbad3" --mib /nonexistent "${BC[@]}" >/dev/null 2>&1 && bad "build_card.py still takes --mib" || ok "build_card.py has no --mib option any more"
! grep -n 'MIB_\|check_mib_tree\|copy_tree' "$R/card/build_card.py" "$R/card/wlcp_card.py" "$R/card/write_card.py" && ok "the GEM card tools read no M.I.B. pin or tree" || bad "M.I.B. pin left in the GEM card tools"
PYC "$R/test/test_write_card.py" > "$W/wc.out" 2>&1 && ok "write_card.py on fake cards: $(tail -3 "$W/wc.out" | head -1)" || { bad "write_card.py tests"; tail -30 "$W/wc.out"; }
# the service cards (they still need the user's M.I.B. tree: the autorun chain)
MIBT=${WLCP_MIB:-}
if [ -n "$MIBT" ] && [ -f "$MIBT/esd/Launcher-sda0.esd" ]; then
    for m in rescue logs; do
        WLCP_STAMP=202601010000 PYC "$R/card/build_service_card.py" "$W/svc-$m" --mib "$MIBT" --mode $m >/dev/null 2>&1 && PYC "$R/card/verify_card.py" "$W/svc-$m" >/dev/null 2>&1 \
            && [ -f "$W/svc-$m/Swdlautorun.txt" ] && [ ! -e "$W/svc-$m/_Swdlautorun.txt" ] && ok "service card $m: built, verified, autorun armed" || bad "service card $m"
    done
else
    echo "  skip service card builder tests: no M.I.B. tree (set WLCP_MIB=<unzipped M.I.B. 3.6.0 folder>)"
fi
part_end
