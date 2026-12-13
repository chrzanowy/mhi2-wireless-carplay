#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host tests of card/write_card.py on fake card folders (never a mounted card): an old full-tree WL card with its manifest, M.I.B.
look-alike files, backup/ and wlcp-private/, moved to a slim tree. Run: python3 -I test/test_write_card.py"""
import contextlib
import hashlib
import io
import os
import pathlib
import shutil
import sys
import tempfile
import unittest

R = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(R / "card"))
import wlcp_card as C  # noqa: E402
import verify_card as V  # noqa: E402
import write_card as W  # noqa: E402

OLD = "wlcp-202611292008"
NEW = "wlcp-202611300900"


def put(root, rel, data):
    p = pathlib.Path(root) / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(data if isinstance(data, bytes) else data.encode())


def snapshot(root):
    root = pathlib.Path(root)
    return {p.relative_to(root).as_posix(): (p.read_bytes() if p.is_file() else None) for p in root.rglob("*")}


def make_tree(root):
    """A slim card tree as card/build_card.py makes it (fake wlcp.sh, two buttons)."""
    entries = [("verify", "verify", "Check card and unit (read-only)"), ("wl-status", "wl-status", "WL status")]
    put(root, "wlcp/wlcp.sh", 'WLCP_VERSION="%s"\n' % NEW)
    put(root, "wlcp/payload/bt/wlcpd", b"new daemon")
    put(root, "wlcp/payload/bt/same.conf", b"unchanged\n")
    for n, a, l in entries:
        put(root, "wlcp/menu/%s.sh" % n, C.MENU_SCRIPT % dict(label=l, args=a))
    put(root, C.MENU_ESD_REL, C.esd_file(NEW, entries).encode("ascii"))
    put(root, "WLCP_README.txt", "readme " + NEW)
    C.card_manifest(root, "WLCP_CARD_MANIFEST.txt", NEW)


def make_old_card(root):
    """An old WL card that holds a full M.I.B.-like tree plus wlcp/, its manifest, then backup/ and wlcp-private/ files after it."""
    put(root, "wlcp/wlcp.sh", 'WLCP_VERSION="%s"\n' % OLD)
    put(root, "wlcp/payload/bt/wlcpd", b"old daemon")
    put(root, "wlcp/payload/bt/same.conf", b"unchanged\n")
    put(root, "wlcp/menu/verify.sh", "old verify")
    put(root, "wlcp/menu/wl-gone.sh", "a button that is gone")
    put(root, C.MENU_ESD_REL, b"the M.I.B. menu + our old screen\r\n")
    put(root, "esd/other-mib-screen.esd", b"mib\r\n")
    put(root, "apps/deep/er/tool.bin", b"\x7fELF")
    put(root, "apps/top.sh", "mib")
    put(root, "Launcher/stuff.sh", "#!/bin/ksh\n")
    put(root, "Launcher/final/finalScript.sh", "#!/bin/ksh\n")
    put(root, "_Swdlautorun.txt", "")
    put(root, "M.I.B. - More Incredible Bash - Mibsolution Wiki.url", "[InternetShortcut]\n")
    put(root, "backup/Backups are stored here", "")
    put(root, "WLCP_README.txt", "old readme")
    C.card_manifest(root, "WLCP_CARD_MANIFEST.txt", OLD)
    # after the manifest: the unit's backups and the private driver (never in a manifest)
    put(root, "backup/logs/unit-backup.tar", b"unit backup")
    drv = b"private driver"
    put(root, "wlcp-private/wldrv/drv.so", drv)
    put(root, "wlcp-private/wldrv/drv.so.sha1", "%s  drv.so\n" % hashlib.sha1(drv).hexdigest())


def run(*argv):
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        rc = W.main([str(a) for a in argv])
    return rc, buf.getvalue()


class WriteCardTest(unittest.TestCase):
    def setUp(self):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="wlcp-wc."))
        self.tree, self.outer = self.tmp / "tree", self.tmp / "outer"
        self.card, self.arch = self.outer / "card", self.tmp / "archive"
        make_tree(self.tree)
        make_old_card(self.card)
        put(self.outer, "._card", b"host litter next to the card")   # above the card root: must never be touched

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_tree_and_old_card_verify(self):
        self.assertEqual(V.check(self.tree)[3], [])
        bad, nprivate, nbackup = V.manifest_problems(self.card, "WLCP_CARD_MANIFEST.txt", V.read_manifest(self.card)[3])
        self.assertEqual((bad, nprivate, nbackup), ([], 1, 1))

    def test_refused_mismatch(self):
        before = snapshot(self.outer)
        for change in (lambda: put(self.card, "apps/top.sh", "changed"), lambda: put(self.card, "mod/extra.txt", "x"),
                       lambda: put(self.card, "apps/._top.sh", "litter"), lambda: (self.card / "apps/top.sh").unlink()):
            shutil.rmtree(self.outer)
            make_old_card(self.card)
            put(self.outer, "._card", b"host litter next to the card")
            change()
            before = snapshot(self.outer)
            rc, out = run(self.tree, self.card, self.arch, "--write")
            self.assertEqual(rc, 2, out)
            self.assertIn("REFUSED: the card does not match its own manifest", out)
            self.assertEqual(snapshot(self.outer), before)
            self.assertFalse(self.arch.exists())

    def test_refused_not_wl_card(self):
        m = self.card / "WLCP_CARD_MANIFEST.txt"
        m.rename(self.card / "WLCP_SERVICE_MANIFEST.txt")
        rc, out = run(self.tree, self.card, self.arch, "--write")
        self.assertEqual(rc, 2)
        self.assertIn("service card", out)
        (self.card / "WLCP_SERVICE_MANIFEST.txt").unlink()
        rc, out = run(self.tree, self.card, self.arch)
        self.assertEqual(rc, 2)
        self.assertIn("not a wlcp GEM card", out)
        rc, out = run(self.tree, self.outer, self.arch)          # the folder above the card is no card
        self.assertEqual(rc, 2)
        make_old_card(self.card)
        put(self.card, "wlcp/wlcp.sh", 'WLCP_VERSION="other"\n')
        C.card_manifest(self.card, "WLCP_CARD_MANIFEST.txt", "pmcp-0.9.0")
        rc, out = run(self.tree, self.card, self.arch)
        self.assertEqual(rc, 2)
        self.assertIn("not a WL card", out)

    def test_refused_archive_and_tree(self):
        rc, out = run(self.tree, self.card, self.card / "arch")
        self.assertIn("archive lies inside the card", out)
        put(self.arch, "earlier", "x")
        rc, out = run(self.tree, self.card, self.arch)
        self.assertIn("not empty", out)
        shutil.rmtree(self.arch)
        put(self.tree, "wlcp/wlcp.sh", "changed")
        rc, out = run(self.tree, self.card, self.arch)
        self.assertEqual(rc, 2)
        self.assertIn("tree does not pass verify_card.py", out)

    def test_dry_run(self):
        before = snapshot(self.tmp)
        rc, out = run(self.tree, self.card, self.arch)
        self.assertEqual(rc, 0, out)
        self.assertEqual(snapshot(self.tmp), before)
        self.assertFalse(self.arch.exists())
        self.assertIn("DRY RUN", out)
        for line in ("overwrite wlcp/wlcp.sh", "new       wlcp/menu/wl-status.sh", "delete    apps/deep/er/tool.bin",
                     "delete    _Swdlautorun.txt", "rmdir     apps/deep/er/", "rmdir     apps/deep/", "rmdir     apps/",
                     "rmdir     Launcher/final/", "rmdir     Launcher/", "keep      backup/Backups are stored here",
                     "keep      backup/logs/unit-backup.tar", "keep      wlcp-private/wldrv/drv.so", "manifest  WLCP_CARD_MANIFEST.txt (last)"):
            self.assertIn(line, out)
        self.assertNotIn("same.conf", out)
        self.assertNotIn("rmdir     esd/", out)                   # the new menu file stays there
        self.assertNotIn("rmdir     wlcp", out)

    def test_write(self):
        old_files = snapshot(self.card)
        old_manifest = (self.card / "WLCP_CARD_MANIFEST.txt").read_bytes()
        rc, out = run(self.tree, self.card, self.arch, "--write")
        self.assertEqual(rc, 0, out)
        self.assertIn("OK gem card %s" % NEW, out)
        self.assertIn("1 private file(s) checked against .sha1", out)
        self.assertEqual(V.check(self.card)[3], [])
        # exactly the tree's files + the kept ones
        want = {r for r in snapshot(self.tree) if (self.tree / r).is_file()}
        kept = {"backup/Backups are stored here", "backup/logs/unit-backup.tar", "wlcp-private/wldrv/drv.so", "wlcp-private/wldrv/drv.so.sha1"}
        self.assertEqual(V.files_on(self.card), want | kept)
        for r in want:
            self.assertEqual((self.card / r).read_bytes(), (self.tree / r).read_bytes(), r)
        # backup/ and wlcp-private/ untouched
        for r in kept:
            self.assertEqual((self.card / r).read_bytes(), old_files[r], r)
        # M.I.B. files removed and archived, with every overwritten file and the old manifest
        for r in ("apps/deep/er/tool.bin", "apps/top.sh", "Launcher/stuff.sh", "Launcher/final/finalScript.sh", "_Swdlautorun.txt",
                  "esd/other-mib-screen.esd", "M.I.B. - More Incredible Bash - Mibsolution Wiki.url", "wlcp/menu/wl-gone.sh",
                  "wlcp/wlcp.sh", C.MENU_ESD_REL, "wlcp/payload/bt/wlcpd", "WLCP_README.txt"):
            self.assertFalse((self.card / r).exists() and (self.card / r).read_bytes() == old_files[r], r)
            self.assertEqual((self.arch / r).read_bytes(), old_files[r], r)
        self.assertEqual((self.arch / "WLCP_CARD_MANIFEST.txt").read_bytes(), old_manifest)
        self.assertFalse((self.arch / "wlcp/payload/bt/same.conf").exists())     # unchanged: neither written nor archived
        self.assertFalse(list(self.arch.rglob("backup*")) or list(self.arch.rglob("wlcp-private*")))
        # empty folders gone, nothing above the card touched, no temp file left
        for d in ("apps", "Launcher"):
            self.assertFalse((self.card / d).exists(), d)
        self.assertTrue((self.card / "esd").is_dir())
        self.assertEqual((self.outer / "._card").read_bytes(), b"host litter next to the card")
        self.assertFalse([p for p in self.card.rglob("*.wlcp-tmp")])
        # a second run sees an up-to-date card: nothing to write or delete
        shutil.rmtree(self.arch)
        rc, out = run(self.tree, self.card, self.arch)
        self.assertEqual(rc, 0, out)
        self.assertIn("write 0 file(s) (0 new, 0 overwritten)", out)
        self.assertIn("delete 0 file(s), remove 0 folder(s)", out)

    def test_macos_volume_meta(self):
        # what macOS writes at the volume root (Spotlight index and its off switch, file events, trash) is neither extra nor
        # touched; ._* next to our files stays host litter; a look-alike below the root is extra
        meta = {".Spotlight-V100/VolumeConfiguration.plist": b"off", ".Spotlight-V100/Store-V2/x/.store.db": b"db",
                ".fseventsd/fseventsd-uuid": b"u", ".Trashes/501/gone.txt": b"t", ".metadata_never_index": b""}
        for r, d in meta.items():
            put(self.card, r, d)
        bad, _, nbackup = V.manifest_problems(self.card, "WLCP_CARD_MANIFEST.txt", V.read_manifest(self.card)[3])
        self.assertEqual((bad, nbackup), ([], 1))
        rc, out = run(self.tree, self.card, self.arch, "--write")
        self.assertEqual(rc, 0, out)
        self.assertNotIn(".Spotlight", out)
        for r, d in meta.items():
            self.assertEqual((self.card / r).read_bytes(), d, r)
        self.assertFalse(list(self.arch.rglob(".Spotlight*")) or list(self.arch.rglob(".fseventsd")))
        self.assertEqual(V.check(self.card)[3], [])
        put(self.card, "wlcp/.Spotlight-V100/x", b"not at the root")
        put(self.card, "._WLCP_README.txt", b"litter")
        bad, _, _ = V.manifest_problems(self.card, "WLCP_CARD_MANIFEST.txt", V.read_manifest(self.card)[3])
        self.assertIn("extra file: wlcp/.Spotlight-V100/x", bad)
        self.assertIn("host litter: ._WLCP_README.txt", bad)

    def test_prune_litter_and_bound(self):
        # a folder that holds only host litter after the deletes goes (litter archived); one with another file stays
        put(self.tmp / "c", "a/b/._x", b"litter")
        put(self.tmp / "c", "a/.DS_Store", b"ds")
        put(self.tmp / "c", "k/._y", b"litter")
        put(self.tmp / "c", "k/real.txt", b"real")
        put(self.tmp / "c", "backup/._z", b"litter in backup")
        put(self.tmp / "c", "._root", b"litter at the root")
        c, arch = self.tmp / "c", self.tmp / "arch2"
        dry = W.prune_dirs(c, [c / "a/b", c / "k", c / "backup", c], dry=True)
        self.assertEqual(dry, ["a/b", "a"])
        self.assertTrue((c / "a/b/._x").exists())
        done = W.prune_dirs(c, [c / "a/b", c / "k", c / "backup", c], dry=False, archive=arch)
        self.assertEqual(done, ["a/b", "a"])
        self.assertFalse((c / "a").exists())
        self.assertEqual((arch / "a/b/._x").read_bytes(), b"litter")
        self.assertTrue((c / "k/._y").exists() and (c / "backup/._z").exists() and (c / "._root").exists())
        # the bound: the root holds only litter now, yet neither it nor anything above it is removed
        shutil.rmtree(c / "k")
        shutil.rmtree(c / "backup")
        put(self.tmp / "c", "x/._only", b"litter")
        done = W.prune_dirs(c, [c / "x"], dry=False, archive=arch)
        self.assertEqual(done, ["x"])
        self.assertTrue(c.is_dir() and (c / "._root").exists() and self.tmp.is_dir())
        # start folders outside the root are ignored
        put(self.tmp, "side/._s", b"litter")
        self.assertEqual(W.prune_dirs(c, [self.tmp / "side", self.tmp], dry=False, archive=arch), [])
        self.assertTrue((self.tmp / "side/._s").exists())


if __name__ == "__main__":
    unittest.main(verbosity=1)
