#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Move an existing wlcp GEM card (for example one that still holds the full M.I.B. tree) to a newly built card tree. Host tool.

  python3 -I card/write_card.py TREE CARD ARCHIVE_DIR [--write]

TREE: a card tree from card/build_card.py (it must pass card/verify_card.py). CARD: the mounted card's root folder. ARCHIVE_DIR: a
folder outside both that does not exist yet (or is empty); every file the write overwrites or removes is copied there first,
under its path on the card, the old manifest included.
Without --write this is a dry run: it checks everything and prints the plan, and changes nothing anywhere.

Refused unless the card is a wlcp GEM card (WLCP_CARD_MANIFEST.txt with a wlcp version and wlcp/wlcp.sh of that version) and its
files match that manifest exactly (the checks of verify_card.py: nothing missing, changed, extra or host litter).
The write touches only files listed in the card's manifest or in TREE's; it never touches backup/ (M.I.B.'s backups of the unit)
or wlcp-private/ (the user's private files, never in a manifest), whatever a manifest says. In this order:
  1. archive every file to be overwritten or removed, and the old manifest (each copy read back and compared);
  2. write the new or changed files of TREE's manifest: temp file in the same folder, fsync, rename;
  3. delete the files of the old manifest that TREE's does not list;
  4. remove a folder of a deleted file only when it then holds nothing but ._* / .DS_Store host litter (archived first), going up
     no further than the card root (the root itself is never removed);
  5. write TREE's manifest last (temp file, fsync, rename);
  6. run the checks of verify_card.py on the card.
Never run it against a path you have not checked to be the card (it refuses a root without a wlcp manifest).
"""
import argparse
import hashlib
import os
import pathlib
import shutil
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import verify_card as V  # noqa: E402

MANIFEST = "WLCP_CARD_MANIFEST.txt"


class Refused(Exception):
    pass


def sha256_file(p):
    return hashlib.sha256(pathlib.Path(p).read_bytes()).hexdigest()


def safe_rel(rel):
    parts = rel.split("/")
    return bool(rel) and not rel.startswith("/") and "\\" not in rel and all(x not in ("", ".", "..") for x in parts)


def inside(child, parent):
    child, parent = pathlib.Path(child).resolve(), pathlib.Path(parent).resolve()
    return child == parent or parent in child.parents


def fsync_dir(d):
    try:
        fd = os.open(str(d), os.O_RDONLY)
    except OSError:
        return
    try:
        os.fsync(fd)
    except OSError:
        pass                                    # some file systems refuse fsync on a folder; the file itself was synced
    finally:
        os.close(fd)


def write_atomic(dst, data):
    """DST gets DATA: a temp file beside it, fsync, rename, folder synced."""
    dst = pathlib.Path(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.parent / (dst.name + ".wlcp-tmp")
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, dst)
    fsync_dir(dst.parent)


def archive_copy(card, rel, archive):
    src, dst = pathlib.Path(card) / rel, pathlib.Path(archive) / rel
    data = src.read_bytes()
    dst.parent.mkdir(parents=True, exist_ok=True)
    with open(dst, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    if dst.read_bytes() != data:
        raise Refused("archive copy differs from the card file: %s" % rel)


def prune_dirs(card, start_dirs, gone=frozenset(), dry=True, archive=None):
    """Folders to remove, deepest first: starting at each of START_DIRS (folders of deleted files) and walking up, a folder goes when
    it holds nothing but ._* / .DS_Store files (and folders that go). Never the card root, never anything outside it, never backup/ or
    wlcp-private/. GONE: relative paths (files and folders) treated as already deleted (dry run). With DRY false the litter is
    archived into ARCHIVE and deleted and the folder removed. Returns the relative folder paths removed (or to be removed)."""
    root = pathlib.Path(card).resolve()
    gone = set(gone)
    removed = []
    todo = sorted({pathlib.Path(d).resolve() for d in start_dirs}, key=lambda p: (-len(p.parts), str(p)))
    seen = set()
    while todo:
        d = todo.pop(0)
        if d in seen:
            continue
        seen.add(d)
        if d == root or root not in d.parents:          # the bound: never the root, never above or beside it
            continue
        rel = d.relative_to(root).as_posix()
        if V.is_kept(rel) or not d.is_dir() or d.is_symlink():
            continue
        names = []
        ok = True
        for e in sorted(os.listdir(d)):
            erel = rel + "/" + e
            if erel in gone:
                continue
            p = d / e
            if p.is_file() and not p.is_symlink() and V.is_litter(erel):
                names.append(e)
            else:
                ok = False
                break
        if not ok:
            continue
        if not dry:
            for e in names:
                archive_copy(root, rel + "/" + e, archive)
                (d / e).unlink()
            d.rmdir()
            fsync_dir(d.parent)
        gone.add(rel)
        gone.update(rel + "/" + e for e in names)
        removed.append(rel)
        todo.append(d.parent)
        todo.sort(key=lambda p: (-len(p.parts), str(p)))
    return removed


def plan(tree, card, archive):
    """Every check before a write; returns the plan as a dict. Raises Refused."""
    tree, card, archive = pathlib.Path(tree), pathlib.Path(card), pathlib.Path(archive)
    if not card.is_dir():
        raise Refused("card folder not found: %s" % card)
    if not tree.is_dir():
        raise Refused("tree folder not found: %s" % tree)
    for a, b, what in ((tree, card, "the tree and the card overlap"), (card, tree, "the tree and the card overlap"),
                       (archive, card, "the archive lies inside the card"), (archive, tree, "the archive lies inside the tree"),
                       (card, archive, "the card lies inside the archive"), (tree, archive, "the tree lies inside the archive")):
        if inside(a, b):
            raise Refused(what)
    if archive.exists() and (not archive.is_dir() or any(archive.iterdir())):
        raise Refused("the archive folder exists and is not empty: %s" % archive)
    # the new tree: a complete, verified build
    tkind, tver, _, tbad, _, _ = V.check(tree)
    if tkind != "gem" or tbad:
        raise Refused("the tree does not pass verify_card.py: " + "; ".join(tbad[:5] or ["not a GEM card tree"]))
    # the card: a WL GEM card whose files match its own manifest exactly
    ckind, mname, cver, centries = V.read_manifest(card)
    if ckind != "gem":
        raise Refused("not a wlcp GEM card (no %s%s)" % (MANIFEST, "; it is a service card" if ckind == "service" else ""))
    wl = V.wl_card_problems(card, cver)
    if wl:
        raise Refused("not a WL card: " + "; ".join(wl))
    for dirpath, dirnames, filenames in os.walk(card):
        if os.path.samefile(dirpath, card):
            dirnames[:] = [d for d in dirnames if d not in V.VOLUME_META_DIRS]     # macOS's own: never ours, never walked
        for n in dirnames + filenames:
            if os.path.islink(os.path.join(dirpath, n)):
                raise Refused("symbolic link on the card: %s" % os.path.relpath(os.path.join(dirpath, n), card))
    cbad, _, _ = V.manifest_problems(card, mname, centries)
    if cbad:
        raise Refused("the card does not match its own manifest (%d problem(s)): %s" % (len(cbad), "; ".join(cbad[:8])))
    _, _, _, tentries = V.read_manifest(tree)
    old = dict((rel, (h, int(s))) for h, s, rel in centries)
    new = dict((rel, (h, int(s))) for h, s, rel in tentries)
    for rel in list(old) + list(new):
        if not safe_rel(rel) or rel == MANIFEST:
            raise Refused("unsafe path in a manifest: %r" % rel)
    bad_new = sorted(r for r in new if V.is_kept(r))
    if bad_new:
        raise Refused("the tree's manifest lists files in backup/ or wlcp-private/: " + ", ".join(bad_new[:5]))
    kept_listed = sorted(r for r in old if V.is_kept(r))
    write, same = [], []
    for rel, (h, s) in sorted(new.items()):
        p = card / rel
        for parent in pathlib.PurePosixPath(rel).parents:
            q = card / parent.as_posix()
            if str(parent) != "." and q.exists() and not q.is_dir():
                raise Refused("a folder of %s is a file on the card" % rel)
        if p.is_dir():
            raise Refused("%s is a folder on the card" % rel)
        if p.is_file() and sha256_file(p) == h and p.stat().st_size == s:
            same.append(rel)
        else:
            write.append(rel)
    replace = [r for r in write if (card / r).is_file()]
    remove = sorted(r for r in old if r not in new and not V.is_kept(r))
    gone = set(remove)
    dirs = prune_dirs(card, {(card / r).parent for r in remove}, gone=gone, dry=True)
    unlisted_kept = sorted(r for r in V.files_on(card) if V.is_kept(r) and not V.is_volume_meta(r) and r not in old)
    # wlcp-private/ files of the tree are never copied: say when the card's differ (or are missing)
    private_notes = []
    for r in sorted(r for r in V.files_on(tree) if r.startswith(V.PRIVATE + "/")):
        if not (card / r).is_file():
            private_notes.append("not on the card (copy it by hand if wanted): " + r)
        elif sha256_file(card / r) != sha256_file(tree / r):
            private_notes.append("differs from the tree's (the card's stays): " + r)
    return dict(tree=tree, card=card, archive=archive, old_version=cver, new_version=tver, write=write, replace=replace, same=same,
                remove=remove, dirs=dirs, kept_listed=kept_listed, kept_unlisted=unlisted_kept, new=new, private_notes=private_notes)


def show(p):
    w = sys.stdout.write
    w("card %s: %s -> %s\n" % (p["card"], p["old_version"], p["new_version"]))
    w("  write %d file(s) (%d new, %d overwritten), %d unchanged, delete %d file(s), remove %d folder(s)\n"
      % (len(p["write"]), len(p["write"]) - len(p["replace"]), len(p["replace"]), len(p["same"]), len(p["remove"]), len(p["dirs"])))
    w("  archive %d file(s) + the old manifest to %s\n" % (len(p["replace"]) + len(p["remove"]), p["archive"]))
    for rel in p["write"]:
        w("  %-9s %s\n" % ("overwrite" if rel in p["replace"] else "new", rel))
    for rel in p["remove"]:
        w("  delete    %s\n" % rel)
    for rel in p["dirs"]:
        w("  rmdir     %s/\n" % rel)
    for rel in p["kept_listed"] + p["kept_unlisted"]:
        w("  keep      %s\n" % rel)
    w("  manifest  %s (last)\n" % MANIFEST)
    for n in p["private_notes"]:
        w("  note: wlcp-private file %s\n" % n)


def do_write(p):
    card, archive, tree = p["card"], p["archive"], p["tree"]
    archive.mkdir(parents=True, exist_ok=True)
    for rel in p["replace"] + p["remove"] + [MANIFEST]:
        archive_copy(card, rel, archive)
    print("archived %d file(s) to %s" % (len(p["replace"]) + len(p["remove"]) + 1, archive))
    for rel in p["write"]:
        data = (tree / rel).read_bytes()
        h, s = p["new"][rel]
        if hashlib.sha256(data).hexdigest() != h or len(data) != s:
            raise Refused("tree file changed since the check: %s" % rel)
        write_atomic(card / rel, data)
    for rel in p["remove"]:
        (card / rel).unlink()
        fsync_dir((card / rel).parent)
    dirs = prune_dirs(card, {(card / r).parent for r in p["remove"]}, dry=False, archive=archive)
    write_atomic(card / MANIFEST, (tree / MANIFEST).read_bytes())
    print("wrote %d, deleted %d, removed %d folder(s), manifest written" % (len(p["write"]), len(p["remove"]), len(dirs)))


def main(argv=None):
    ap = argparse.ArgumentParser(description="move a wlcp GEM card to a new card tree (dry run without --write)")
    ap.add_argument("tree")
    ap.add_argument("card")
    ap.add_argument("archive")
    ap.add_argument("--write", action="store_true", help="change the card (default: dry run)")
    a = ap.parse_args(argv)
    try:
        p = plan(a.tree, a.card, a.archive)
    except Refused as e:
        print("REFUSED: %s" % e)
        return 2
    show(p)
    if not a.write:
        print("DRY RUN: nothing changed (add --write to write the card)")
        return 0
    try:
        do_write(p)
    except (Refused, OSError) as e:
        print("FAIL during the write: %s\nthe card is half written: every overwritten or removed file and the old manifest are in %s"
              % (e, p["archive"]))
        return 1
    kind, version, n, bad, nprivate, nbackup = V.check(p["card"])
    if bad:
        print("FAIL the written card does not verify (%d problem(s)):" % len(bad))
        for b in bad:
            print("  " + b)
        return 1
    print("OK gem card %s: %d files verified%s%s" % (version, n, ", %d private file(s) checked against .sha1" % nprivate if nprivate else "",
                                                     ", %d file(s) in backup/ left alone" % nbackup if nbackup else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
