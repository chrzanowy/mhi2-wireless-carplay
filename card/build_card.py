#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Assemble the slim wlcp GEM card tree: our own menu file + wlcp/ + README + manifest, no M.I.B. file. Host tool.

  python3 -I card/build_card.py OUT_DIR --wlcpd-conf PRIVATE --airplayd-conf PRIVATE [--bonjour-conf PRIVATE]
                                [--no-auto-fw] [--start-target IP:PORT] [--skip-tests]

Output (nothing else):
  - esd/Launcher-sda0.esd: our own menu file (wlcp_card.esd_file): ONE screen "=>M.I.B.<=" under GEM main with the version line,
    the notes and every button. GEM reads only this file from the card, through the link engdefs/z_Launcher-sda0.esd that
    M.I.B. - More Incredible Bash (MIBonk & MIB-Wiki, GPL) made on the unit the first time it ran there. So the menu shows only on a
    unit where M.I.B. has run once; no M.I.B. file is read or copied by this builder;
  - wlcp/ (wlcp.sh, payload/, bin/selftest.bin, menu/*.sh);
  - WLCP_README.txt;
  - WLCP_CARD_MANIFEST.txt (sha256, size, path of every file on the card; card/verify_card.py checks a written card with it,
    card/write_card.py moves an existing card to a new tree).
The card carries everything of wireless CarPlay (wrapper, bridge library, wlcpd, airplayd, wlcp-bonjour, wlcp-guard and, by default,
the automatic firewall bt/wlcp-fw.sh) with the user's private configs (wlcp-bonjour's is made from airplayd's when not given), so
OUT_DIR must lie outside this repository and the card stays private. --start-target IP:PORT adds the Mac test (bt/wlcpd-mac.conf and
the button "WL Mac test").
Before anything is built the QUICK host tests run (bash test/test_wlcp.sh --quick: one shell, the static checks and the install,
wrapper and uninstall core); a failure stops the build. --skip-tests leaves them out (only right after a full run). The FULL set:
bash test/test_wlcp.sh (ksh and mksh in parallel, every section).
Nothing runs by itself: the card has no autorun file. This is a separate physical card from any other project's cards.
"""
import argparse
import pathlib
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import wlcp_card as C  # noqa: E402

README = """WLCP CARD - wireless CarPlay for the VW MHI2 head unit, firmware MU1161 - build %(ver)s
=================================================================================================

This card holds only the wlcp menu (esd/Launcher-sda0.esd) and wlcp/. Nothing starts by itself (no autorun file).
It is a SEPARATE card: never keep another project's menus or files on it, and do not expect another project's menu entries
while it is in the slot.

  Card in slot SD1. Hold MENU ~10 s -> =>M.I.B.<=
  The first line must show: %(ver)s

The menu shows only on a unit where M.I.B. - More Incredible Bash (MIBonk & MIB-Wiki, GPL) has run once: M.I.B. then made the
link engdefs/z_Launcher-sda0.esd on the unit, through which GEM reads this card's menu file. None of M.I.B.'s screens or files
are on this card; the screen only keeps M.I.B.'s name and place. No =>M.I.B.<= entry in GEM: M.I.B. never ran on this unit.

Nothing is ever written to this card from the menu (it is read-only in GEM). Photograph each result.
Build and verify the service card (mode rescue) before the first WL install.
This card carries the private configs given at build time: keep it private.
"""


def quick_tests():
    """The quick host tests; exits when they fail."""
    print("quick host tests (bash test/test_wlcp.sh --quick) ...", flush=True)
    r = subprocess.run(["bash", str(C.PROJ / "test/test_wlcp.sh"), "--quick"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    lines = r.stdout.strip().splitlines()
    last = lines[-1] if lines else "no output"
    if r.returncode != 0:
        sys.stdout.write("".join(l + "\n" for l in lines if "FAIL" in l))
        sys.exit("build_card: the quick host tests failed (%s): no card was built" % last)
    print("quick host tests:", last)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--wlcpd-conf", required=True, help="the private wlcpd config (never part of this repository)")
    ap.add_argument("--airplayd-conf", required=True, help="the private airplayd config (never part of this repository)")
    ap.add_argument("--bonjour-conf", help="the private wlcp-bonjour config (default: made from the airplayd config)")
    ap.add_argument("--no-auto-fw", dest="auto_fw", action="store_false", default=True, help="no automatic firewall (bt/wlcp-fw.sh left out)")
    ap.add_argument("--start-target", metavar="IP:PORT", help="Mac test: the GEM button 'WL Mac test' makes wlcpd send the phone to IP:PORT")
    ap.add_argument("--skip-tests", action="store_true", help="do not run the quick host tests first")
    a = ap.parse_args()
    out = pathlib.Path(a.out)
    if out.exists():
        sys.exit("output exists: %s" % out)
    if not a.skip_tests:
        quick_tests()
    out.mkdir(parents=True)
    try:
        version, entries = C.generate(out / "wlcp", wlcpd_conf=a.wlcpd_conf, airplayd_conf=a.airplayd_conf, bonjour_conf=a.bonjour_conf,
                                     auto_fw=a.auto_fw, start_target=a.start_target)
        (out / C.MENU_ESD_REL).parent.mkdir()
        (out / C.MENU_ESD_REL).write_bytes(C.esd_file(version, entries).encode("ascii"))
        (out / "WLCP_README.txt").write_text(README % {"ver": version})
        n = C.card_manifest(out, "WLCP_CARD_MANIFEST.txt", version)
    except SystemExit:
        shutil.rmtree(out, ignore_errors=True)
        raise
    print(version, "files:", n)


if __name__ == "__main__":
    main()
