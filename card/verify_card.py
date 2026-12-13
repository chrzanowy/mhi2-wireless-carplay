#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify a built or written wlcp card against its manifest. Exit status 0 only when everything matches.

  python3 -I card/verify_card.py CARD_DIR

Reads WLCP_CARD_MANIFEST.txt (GEM card) or WLCP_SERVICE_MANIFEST.txt (service card): every listed file must exist with the
listed sha256 and size, nothing else may be on the card (host litter such as ._* AppleDouble files or .DS_Store counts as
extra: delete it, remount and verify again before ejecting).
GEM card: the menu file esd/Launcher-sda0.esd is our own one (ASCII, CRLF line ends, exactly one screen, "=>M.I.B.<=" under
GEM main, every button path a file on the card, every wlcp/menu script a button), no autorun file, wlcp/wlcp.sh of the manifest's
version. Service card: the menu file is the unchanged M.I.B. one and the autorun is armed.
Kept, never checked against the manifest (card/write_card.py never touches them either):
  - wlcp-private/<dir>/<file> with a <file>.sha1 beside it (shasum format): private test files of the user's own card, never built
    from this repository; each is checked against its .sha1 and listed separately;
  - backup/: M.I.B.'s backup folder (a card that once held the M.I.B. tree may keep the unit's backups there); files there that
    the manifest does not list are counted, not read;
  - what macOS keeps at the root of any volume it mounts (user 2026-12-12): the folders .Spotlight-V100 (the Spotlight index,
    also its off switch from "mdutil -i off"), .fseventsd, .Trashes, .TemporaryItems, .DocumentRevisions-V100 and the file
    .metadata_never_index (put it on the card to keep Spotlight off it). Never ours, never read by the unit, never touched.
    ._* AppleDouble files and .DS_Store elsewhere stay host litter (written with our own files: delete them).
"""
import hashlib
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import wlcp_card as C  # noqa: E402

PRIVATE = "wlcp-private"
BACKUP = "backup"
KEPT = (PRIVATE, BACKUP)
VOLUME_META_DIRS = (".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems", ".DocumentRevisions-V100")
VOLUME_META_FILES = (".metadata_never_index",)
MANIFESTS = (("WLCP_CARD_MANIFEST.txt", "gem"), ("WLCP_SERVICE_MANIFEST.txt", "service"))


def is_litter(rel):
    name = pathlib.PurePosixPath(rel).name
    return name.startswith("._") or name == ".DS_Store"


def is_volume_meta(rel):
    """macOS's own folders and files at the volume root (see the docstring): left alone, not counted."""
    parts = rel.split("/", 1)
    return (len(parts) == 2 and parts[0] in VOLUME_META_DIRS) or rel in VOLUME_META_FILES


def is_kept(rel):
    return rel.split("/", 1)[0] in KEPT or is_volume_meta(rel)


def read_manifest(root):
    """(kind, manifest name, version, [(sha256, size, path)]); kind None when the card has no wlcp manifest."""
    root = pathlib.Path(root)
    for name, kind in MANIFESTS:
        if (root / name).is_file():
            lines = (root / name).read_text().splitlines()
            entries = [tuple(l.split(None, 2)) for l in lines[1:] if l.strip()]
            return kind, name, (lines[0] if lines else ""), entries
    return None, None, None, []


def files_on(root):
    """Relative posix paths of every file under ROOT."""
    root = pathlib.Path(root)
    return {p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()}


def manifest_problems(root, mname, entries):
    """The checks of every card: listed files present and equal, nothing extra, no host litter.
    Returns (problems, private files checked, unlisted files in backup/)."""
    root = pathlib.Path(root)
    bad = []
    listed = set()
    for h, size, rel in entries:
        listed.add(rel)
        p = root / rel
        if not p.is_file():
            bad.append("missing: " + rel)
            continue
        data = p.read_bytes()
        if hashlib.sha256(data).hexdigest() != h or len(data) != int(size):
            bad.append("differs: " + rel)
    present = files_on(root) - {mname}
    kept = {r for r in present - listed if is_kept(r)}
    present -= kept
    nprivate = 0
    for rel in sorted(r for r in kept if r.startswith(PRIVATE + "/") and r.endswith(".sha1")):
        target = root / rel[:-5]
        want = (root / rel).read_text().split()
        if not target.is_file() or not want or hashlib.sha1(target.read_bytes()).hexdigest() != want[0]:
            bad.append("private file differs from its .sha1: " + rel[:-5])
        else:
            nprivate += 1
    for rel in sorted(present - listed):
        bad.append("extra file: " + rel)
    for rel in sorted(listed | present):
        if is_litter(rel):
            bad.append("host litter: " + rel)
    nbackup = len([r for r in kept if r.startswith(BACKUP + "/")])
    return bad, nprivate, nbackup


def gem_menu_problems(root, version):
    """Our own menu file: ASCII, CRLF only, exactly one screen (=>M.I.B.<= under GEM main), the version line, every button path a
    file on the card and every wlcp/menu script a button."""
    root = pathlib.Path(root)
    esd = root / C.MENU_ESD_REL
    if not esd.is_file():
        return ["no " + C.MENU_ESD_REL]
    raw = esd.read_bytes()
    bad = []
    if not raw.isascii():
        bad.append("menu file: not ASCII")
    if not raw.endswith(b"\r\n") or raw.count(b"\n") != raw.count(b"\r\n") or raw.count(b"\r") != raw.count(b"\r\n"):
        bad.append("menu file: not CRLF line ends throughout")
    lines = raw.decode("ascii", "replace").split("\r\n")
    screens = [l for l in lines if l.startswith("screen")]
    if screens != [C.MENU_SCREEN_LINE]:
        bad.append("menu file: not exactly one screen line '%s'" % C.MENU_SCREEN_LINE)
    if '    label   "%s"' % version not in lines:
        bad.append("menu file: no version line " + version)
    paths = []
    for l in lines:
        if l.startswith("    value   sys 1 0x0100 "):
            m = C.MENU_SCRIPT_RE.match(l)
            if not m:
                bad.append("menu file: button outside /net/mmx/fs/sda0/: " + l.strip())
                continue
            paths.append(m.group(1))
    if lines.count("script") != len(paths) or not paths:
        bad.append("menu file: %d script entries, %d button paths" % (lines.count("script"), len(paths)))
    for rel in paths:
        if ".." in rel.split("/") or not (root / rel).is_file():
            bad.append("menu file: button file not on the card: " + rel)
    for p in sorted((root / "wlcp/menu").glob("*.sh")):
        rel = p.relative_to(root).as_posix()
        if rel not in paths:
            bad.append("menu script without a button: " + rel)
    return bad


def service_menu_problems(root):
    import build_service_card as S
    esd = pathlib.Path(root) / S.MIB_ESD_REL
    if not esd.is_file():
        return ["no " + S.MIB_ESD_REL]
    if C.sha256(esd.read_bytes()) != S.MIB_ESD_SHA256:
        return ["service card: menu file is not the unchanged M.I.B. one"]
    return []


def wl_card_problems(root, version):
    """What makes a GEM card a WL card at all: its version name and wlcp/wlcp.sh of that version."""
    root = pathlib.Path(root)
    bad = []
    if not re.match(r"^wlcp-[0-9A-Za-z-]+$", version or "") or "-service-" in version:
        bad.append("manifest version is not a wlcp GEM card version: %r" % version)
    sh = root / "wlcp/wlcp.sh"
    if not sh.is_file() or b"@@" in sh.read_bytes() or (version or "\0").encode() not in sh.read_bytes():
        bad.append("wlcp/wlcp.sh missing, has placeholders or another version")
    return bad


def check(root):
    """Every check of this tool: (kind, version, number of listed files, problems, private files checked, unlisted backup files)."""
    root = pathlib.Path(root)
    kind, mname, version, entries = read_manifest(root)
    if kind is None:
        return None, None, 0, ["no WLCP_CARD_MANIFEST.txt / WLCP_SERVICE_MANIFEST.txt in %s" % root], 0, 0
    bad, nprivate, nbackup = manifest_problems(root, mname, entries)
    armed = (root / "Swdlautorun.txt").exists()
    if kind == "gem":
        bad += gem_menu_problems(root, version)
        if armed:
            bad.append("GEM card must not hold an armed autorun (Swdlautorun.txt)")
        bad += wl_card_problems(root, version)
    else:
        bad += service_menu_problems(root)
        if not armed or (root / "_Swdlautorun.txt").exists():
            bad.append("service card must have the autorun armed (Swdlautorun.txt)")
    return kind, version, len(entries), bad, nprivate, nbackup


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: verify_card.py CARD_DIR")
    root = pathlib.Path(sys.argv[1])
    kind, version, n, bad, nprivate, nbackup = check(root)
    if kind is None:
        sys.exit("FAIL: " + bad[0])
    if bad:
        print("FAIL %s (%s): %d problem(s)" % (root, version, len(bad)))
        for b in bad:
            print("  " + b)
        sys.exit(1)
    print("OK %s card %s: %d files verified%s%s" % (kind, version, n,
                                                 ", %d private file(s) checked against .sha1" % nprivate if nprivate else "",
                                                 ", %d file(s) in backup/ left alone" % nbackup if nbackup else ""))


if __name__ == "__main__":
    main()
