#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the WL bundle for the joint installer of the companion project (CP): one uncompressed tar, format 1. Host tool.

  python3 -I card/build_bundle.py OUT_DIR --jar PATH/pmcp-wl.jar [--allow-dirty] [--skip-tests]

Writes OUT_DIR/wl-bundle-YYYYMMDDHHMM.tar (OUT_DIR outside this repository; the file must not exist) and prints its sha256 and size,
which CP pins. Members (regular files only, paths of letters, digits, ".", "_", "-", "/"):
  MANIFEST            "wl-bundle 1", "version YYYYMMDDHHMM", "commit <40 hex>", then "file <sha256> <size> <path>" per member
  wlcp/...            the wlcp/ tree of card/wlcp_card.generate (wlcp.sh, payload/, bin/selftest.bin; without menu/, the WL card's GEM buttons): the same tree as on the
                      WL GEM card; CP puts it under pmcp/payload/wlcp/ and runs wlcp.sh from there (it finds its files from $0)
  jar/pmcp-wl.jar     the WL HMI hook (built elsewhere; checked: built for the same firmware)
  NOTICE/...          NOTICE, LICENSE, the LGPL text of airplayd/src/timing.c, the licences of the bundled libraries, the source commit
Nothing private is in it: the daemons' configs are the templates of card/templates; the per-car identity is made on the unit.
The version is the stamp of card/wlcp_card.stamp (WLCP_STAMP, else the time of the last commit, Polish time); it names the jar too.
The tar is deterministic: sorted members, mtime = the version time, uid/gid 0, no user or group names, mode 0755 for scripts and
programs (as installed), else 0644; ustar. A tree with uncommitted changes is refused unless --allow-dirty (then the commit line
names HEAD, which is not exactly the content: for development only). Before anything is built the QUICK host tests run (as for
build_card.py); --skip-tests leaves them out.
"""
import argparse
import datetime
import hashlib
import io
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import wlcp_card as C  # noqa: E402

PATH_RE = re.compile(r"^[A-Za-z0-9._-]+(/[A-Za-z0-9._-]+)*$")
NOTICE_FILES = (("NOTICE", "NOTICE/NOTICE"), ("LICENSE", "NOTICE/LICENSE"), ("airplayd/LICENSES/LGPL-2.1.txt", "NOTICE/LGPL-2.1.txt"),
                ("pairing/vendor/libsodium-LICENSE", "NOTICE/libsodium-LICENSE"), ("audio/vendor/opus-COPYING", "NOTICE/opus-COPYING"),
                ("audio/vendor/faad2-COPYING", "NOTICE/faad2-COPYING"))
DAEMONS = ("wlcpd", "airplayd", "wlcp-bonjour")


def die(msg):
    sys.exit("build_bundle: " + msg)


def git(*args):
    return subprocess.run(["git", "-C", str(C.PROJ)] + list(args), capture_output=True, text=True, check=True).stdout.strip()


def executable(path, data):
    return path.endswith(".sh") or (data[:4] == b"\x7fELF" and not path.endswith(".so"))


def version_time(version):
    """The version stamp (Polish local time) as a POSIX time for the tar members."""
    dt = datetime.datetime.strptime(version, "%Y%m%d%H%M")
    try:
        from zoneinfo import ZoneInfo
        return int(dt.replace(tzinfo=ZoneInfo("Europe/Warsaw")).timestamp())
    except Exception:
        return int(dt.replace(tzinfo=datetime.timezone.utc).timestamp())


def identity_lines(files):
    """Paths of members (all but the jar and the programs) that hold a line setting an identity key (none may: the identity is
    made on the unit)."""
    keys = sorted(set(k for ks in C.IDENTITY_KEYS.values() for k in ks))
    rx = re.compile(r"(?m)^[ \t]*(%s)[ \t]*=" % "|".join(re.escape(k) for k in keys))
    return sorted(p for p, d in files.items() if not p.startswith("jar/") and d[:4] != b"\x7fELF" and rx.search(d.decode("latin-1")))


def make_tar(version, commit, files):
    lines = ["wl-bundle 1", "version " + version, "commit " + commit]
    for path in sorted(files):
        lines.append("file %s %d %s" % (hashlib.sha256(files[path]).hexdigest(), len(files[path]), path))
    mtime = version_time(version)
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w:", format=tarfile.USTAR_FORMAT) as tar:
        for path, data in [("MANIFEST", ("\n".join(lines) + "\n").encode("ascii"))] + sorted(files.items()):
            if not PATH_RE.match(path) or any(p in (".", "..") for p in path.split("/")):
                die("bad member path: %r" % path)
            info = tarfile.TarInfo(path)
            info.size = len(data)
            info.mtime = mtime
            info.mode = 0o755 if executable(path, data) else 0o644
            info.uid = info.gid = 0
            info.uname = info.gname = ""
            tar.addfile(info, io.BytesIO(data))
    return out.getvalue()


def build(out_dir, jar, allow_dirty=False):
    """Writes the bundle into OUT_DIR; returns (path, sha256, size, version, commit)."""
    out_dir = pathlib.Path(out_dir).resolve()
    if out_dir == C.PROJ or C.PROJ in out_dir.parents:
        die("OUT_DIR must lie outside the repository (a build output, never committed)")
    jar_data = pathlib.Path(jar).read_bytes()
    if jar_data[:4] != b"PK\x03\x04":
        die("--jar is not a zip file (PK\\x03\\x04): %s" % jar)
    try:
        with zipfile.ZipFile(io.BytesIO(jar_data)) as z:
            made = z.read("META-INF/MANIFEST.MF").decode("ascii", "replace").splitlines()
    except (KeyError, zipfile.BadZipFile):
        die("--jar has no manifest: %s" % jar)
    if "Created-By: %s wlcp HMI package wl" % C.FW.name not in made:       # it replaces a class of exactly one firmware
        die("--jar was not built for %s (hmi/build.sh): %s" % (C.FW.name, jar))
    try:
        commit = git("rev-parse", "HEAD")
        dirty = git("status", "--porcelain")
    except (OSError, subprocess.CalledProcessError):
        die("no git work tree (the bundle names the source commit)")
    if not re.match(r"^[0-9a-f]{40}$", commit):
        die("HEAD is not a 40-hex commit: %r" % commit)
    if dirty and not allow_dirty:
        die("uncommitted changes: commit first (or --allow-dirty for a development bundle)")
    version = C.stamp(test_build=bool(dirty))
    out_dir.mkdir(parents=True, exist_ok=True)
    dest = out_dir / ("wl-bundle-%s.tar" % version)
    if dest.exists():
        die("exists: %s" % dest)
    files = {}
    old = os.environ.get("WLCP_STAMP")
    os.environ["WLCP_STAMP"] = version      # the tree's version = the bundle's
    tmp = pathlib.Path(tempfile.mkdtemp(prefix=".wl-bundle-", dir=str(out_dir)))
    try:
        C.generate(tmp / "wlcp")
        for p in sorted((tmp / "wlcp").rglob("*")):
            if p.is_symlink() or (not p.is_file() and not p.is_dir()):
                die("not a regular file in the tree: %s" % p.name)
            rel = p.relative_to(tmp / "wlcp").as_posix()
            if rel == "menu" or rel.startswith("menu/"):
                continue                    # the WL card's GEM buttons: the joint card has its own menu (CP, 2026-12-09)
            if p.is_file():
                files["wlcp/" + rel] = p.read_bytes()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
        if old is None:
            os.environ.pop("WLCP_STAMP", None)
        else:
            os.environ["WLCP_STAMP"] = old
    files["jar/pmcp-wl.jar"] = jar_data
    for src, dst in NOTICE_FILES:
        files[dst] = (C.PROJ / src).read_bytes()
    files["NOTICE/WL-SOURCE.txt"] = ("mhi2-wireless-carplay (wireless CarPlay for the VW MHI2), GPL-3.0-or-later with the LIVI attribution of NOTICE.\n"
                                     "This bundle (version %s) was built from source commit %s%s.\n"
                                     % (version, commit, " (with uncommitted changes: a development bundle)" if dirty else "")).encode("ascii")
    for need in ("wlcp/wlcp.sh", "wlcp/bin/selftest.bin"):
        if need not in files:
            die("the tree lacks " + need)
    bad = identity_lines(files)
    if bad:
        die("a member sets an identity key: " + ", ".join(bad))
    data = make_tar(version, commit, files)
    dest.write_bytes(data)
    return dest, hashlib.sha256(data).hexdigest(), len(data), version, commit


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--jar", required=True, help="the built pmcp-wl.jar (the WL HMI hook)")
    ap.add_argument("--allow-dirty", action="store_true", help="build from a tree with uncommitted changes (development only)")
    ap.add_argument("--skip-tests", action="store_true", help="do not run the quick host tests first")
    a = ap.parse_args()
    if not a.skip_tests:
        import build_card
        build_card.quick_tests()
    dest, sha, size, version, commit = build(a.out, a.jar, a.allow_dirty)
    print("bundle  %s" % dest)
    print("version %s commit %s" % (version, commit))
    print("sha256  %s" % sha)
    print("size    %d" % size)


if __name__ == "__main__":
    main()
