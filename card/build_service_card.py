#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the wlcp SERVICE card (a separate SD card with the M.I.B. autorun ARMED): mode rescue or mode logs. Host tool.

  python3 -I card/build_service_card.py OUT_DIR --mib MIB_TREE --mode rescue|logs

Why a card of its own: in the head unit's menu (GEM) the SD card is read-only on MU1161; it is writable only in the software
update mode that the M.I.B. autorun chain uses (Swdlautorun.txt -> software update -> finalScript.sh -> Launcher/stuff.sh ->
our script, as the AID project's rescue and log cards do). Output = the pinned M.I.B. 3.6.0 tree with
  - _Swdlautorun.txt renamed to Swdlautorun.txt (ARMED: the unit enters update mode by itself; M.I.B. disarms it after the run);
  - Launcher/stuff.sh: M.I.B.'s own lines unchanged, ours added (rescue: first, and the RAM log moved to the card last;
    logs: last, when M.I.B. has made the card writable); metainfo2.txt and finalScript.sh untouched;
  - wlcp-service/wlcp-service.sh, WLCP_SERVICE_README.txt, WLCP_SERVICE_MANIFEST.txt.
The menu file is the unchanged M.I.B. one: a service card has no wlcp menu. Keep it out of the car until needed.
"""
import argparse
import pathlib
import shutil
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import wlcp_card as C  # noqa: E402

# The M.I.B. (More Incredible Bash) 3.6.0 tool tree, third party, supplied by the user (unzipped MIB_V3.6.0.zip, the folder
# "M.I.B._More-Incredible-Bash-3.6.0"). Pinned by the files this project builds on. Only the SERVICE card uses it (its autorun
# chain makes the card writable in update mode); the GEM card holds no M.I.B. file (card/build_card.py).
MIB_ESD_REL = "esd/Launcher-sda0.esd"
MIB_ESD_SHA256 = "22739f7226f36d089e2e0485fe2b6874aba2ee6b7b57c807de7bc25c0fdc9121"
MIB_ESD_SIZE = 111474
MIB_STUFF_SHA256 = "bac7f77c6b267f438a57d1dca92550d9ead0e4ad5b4c8505e480b180e0096964"
MIB_FINAL_SHA1 = "ba391875e14a8794b683cc02556990fcb555fe08"

SCRIPT_DIR = "wlcp-service"
SCRIPT = SCRIPT_DIR + "/wlcp-service.sh"

HEAD = """# >>> wlcp service card: rescue first, without any redirect (see wlcp-service.sh)
if [ -f ${2}/wlcp-service/wlcp-service.sh ]; then
\t/bin/ksh ${2}/wlcp-service/wlcp-service.sh rescue ${1} ${2}
fi
# <<< wlcp
"""
TAIL_RESCUE = """
# >>> wlcp service card: the card is writable now (M.I.B. remounted it), move the RAM log there
if [ -f ${2}/wlcp-service/wlcp-service.sh ]; then
\t/bin/ksh ${2}/wlcp-service/wlcp-service.sh save-log ${2}
fi
# <<< wlcp
"""
TAIL_LOGS = """
# >>> wlcp service card: the card is writable now (M.I.B. remounted it), copy the logs of the unit to WLCP_LOGS/
if [ -f ${2}/wlcp-service/wlcp-service.sh ]; then
\t/bin/ksh ${2}/wlcp-service/wlcp-service.sh logs ${1} ${2}
fi
# <<< wlcp
"""

README = {
"rescue": """WLCP SERVICE CARD, MODE RESCUE - wireless CarPlay on the VW MHI2 head unit (MU1161) - build %(ver)s
=====================================================================================================

When: after wireless CarPlay (WL install) was installed and Bluetooth or the unit start misbehaves, and the menus cannot
be used. Keep this card OUT of the car until needed. It is a SEPARATE card (never the wlcp test card).

Insert it in slot SD1 and wait up to 60 s. The unit enters update mode by itself (answer Continue if asked; do NOT pull the
card while it updates). It then
  1. deletes /mnt/persist/wlcp/ENABLED and writes /mnt/persist/wlcp/BT_DISABLED (the wrapper does nothing from now on);
  2. if btstack is not the factory file and /mnt/app/wlcp/bt/real/btstack is exactly the factory file, puts it back with a
     temp file + rename and verifies it. Anything else is left as it is. It writes nothing else.
Result: WLCP_RESCUE_RESULT.txt on this card, last line RESULT=OK... (anything UNSURE: keep the file and ask for help).
The unit also re-installs M.I.B. 3.6.0 on the way, as when M.I.B. was installed. After each use M.I.B. disarms the card
(Swdlautorun.txt -> _Swdlautorun.txt); rename it back to Swdlautorun.txt to use the card again.
""",
"logs": """WLCP SERVICE CARD, MODE LOGS - wireless CarPlay on the VW MHI2 head unit (MU1161) - build %(ver)s
=================================================================================================

Copies the wlcp logs of the unit to the folder WLCP_LOGS on this card (the card is writable only in update mode):
/mnt/app/wlcp/logs/*, /mnt/persist/wlcp logs and the marker list, /ramdisk/wlcp logs if still there (update mode is another
boot: run "WL save logs" in the menu first). Read-only on the unit, never overwrites a file on the card, result last in
WLCP_LOGS/WLCP_LOGS_RESULT.txt. Insert in slot SD1, wait up to 60 s (answer Continue if asked). The card disarms itself after
the run (Swdlautorun.txt -> _Swdlautorun.txt).
""",
}


def check_mib_tree(mib):
    """The user's M.I.B. tree must be the pinned 3.6.0 one: refuse anything else."""
    mib = pathlib.Path(mib)
    if not mib.is_dir():
        C.die("M.I.B. tree not found: %s" % mib)
    esd = mib / MIB_ESD_REL
    if not esd.is_file():
        C.die("%s is not the M.I.B. 3.6.0 tree (no %s; give the folder that holds esd/, Launcher/, apps/)" % (mib, MIB_ESD_REL))
    C.read_pinned(esd, MIB_ESD_SHA256, MIB_ESD_SIZE, "M.I.B. menu file")
    if (mib / "Swdlautorun.txt").exists() or not (mib / "_Swdlautorun.txt").exists():
        C.die("M.I.B. tree autorun is not in the disarmed state (_Swdlautorun.txt)")
    stuff = mib / "Launcher/stuff.sh"
    if not stuff.is_file() or C.sha256(stuff.read_bytes()) != MIB_STUFF_SHA256:
        C.die("Launcher/stuff.sh is not the M.I.B. 3.6.0 file")
    fin = mib / "Launcher/final/finalScript.sh"
    if not fin.is_file() or C.sha1(fin.read_bytes()) != MIB_FINAL_SHA1:
        C.die("Launcher/final/finalScript.sh is not the M.I.B. 3.6.0 file")
    for n in ("wlcp", "wlcp-service", "pmcp", "pmcp-rescue", "WLCP_CARD_MANIFEST.txt"):
        if (mib / n).exists():
            C.die("the M.I.B. tree already contains %s" % n)


def copy_tree(src, dst):
    """Plain copy of the M.I.B. tree (files only, FAT-friendly: no AppleDouble, .DS_Store or other host litter)."""
    src, dst = pathlib.Path(src), pathlib.Path(dst)
    for p in sorted(src.rglob("*")):
        rel = p.relative_to(src)
        if p.name.startswith("._") or p.name == ".DS_Store":
            continue
        if p.is_dir():
            (dst / rel).mkdir(parents=True, exist_ok=True)
        elif p.is_file():
            (dst / rel).parent.mkdir(parents=True, exist_ok=True)
            (dst / rel).write_bytes(p.read_bytes())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--mib", required=True)
    ap.add_argument("--mode", required=True, choices=["rescue", "logs"])
    ap.add_argument("--test-build", action="store_true")
    ap.add_argument("--stock-sha1")
    ap.add_argument("--stock-size", type=int)
    a = ap.parse_args()
    out = pathlib.Path(a.out)
    if out.exists():
        sys.exit("output exists: %s" % out)
    check_mib_tree(a.mib)
    sha1, size = C.STOCK_BT_SHA1, C.STOCK_BT_SIZE
    if a.stock_sha1 or a.stock_size:
        if not a.test_build or not (a.stock_sha1 and a.stock_size):
            sys.exit("a different btstack pin is for --test-build only (both --stock-sha1 and --stock-size)")
        sha1, size = a.stock_sha1, a.stock_size
    script = C.service_script(sha1, size)
    version = "%s-service-%s-%s" % (C.BASE_VERSION, a.mode, C.stamp(a.test_build))
    print("build id", C.sha256((script + HEAD + TAIL_RESCUE + TAIL_LOGS).encode())[:8])
    out.mkdir(parents=True)
    try:
        copy_tree(a.mib, out)
        stuff = (out / "Launcher/stuff.sh").read_text()
        first, rest = stuff.split("\n", 1)
        assert first == "#!/bin/ksh"
        if a.mode == "rescue":
            new = first + "\n" + HEAD + rest + TAIL_RESCUE
        else:
            new = first + "\n" + rest + TAIL_LOGS
        (out / "Launcher/stuff.sh").write_bytes(new.encode("ascii"))
        (out / "_Swdlautorun.txt").rename(out / "Swdlautorun.txt")
        (out / SCRIPT_DIR).mkdir()
        (out / SCRIPT).write_text(script)
        (out / "WLCP_SERVICE_README.txt").write_text(README[a.mode] % {"ver": version})
        n = C.card_manifest(out, "WLCP_SERVICE_MANIFEST.txt", version)
    except BaseException:
        shutil.rmtree(out, ignore_errors=True)
        raise
    print(version, "files:", n)


if __name__ == "__main__":
    main()
