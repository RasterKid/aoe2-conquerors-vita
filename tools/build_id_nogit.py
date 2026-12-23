#!/usr/bin/env python3
# tools/build_id_nogit.py -- the 12-hex build_id commit for a tree with no .git.
#
# WHY: build_id's shape is not negotiable. The API (tools/crash/d2vcrash/api.py
# BUILD_ID), the console parser (cli.py:BUILD_ID, issue.py, autopsy.py) and
# src/crashreport/build_id.h:valid_build_id() all enforce
#     ^<VERSION>+[0-9a-f]{12}(-dirty)?$
# so "nogit"/"unknown"/a timestamp are NOT options: a build that cannot name a
# commit must still produce a conforming id.
#
# WHAT: the same 12 lowercase hex digits -- but a CONTENT FINGERPRINT of the
# sources and of the tooling that drives the build, not a commit hash. Same
# string for the same tree, different string when any compiled source or build
# script differs, which is exactly what build_id is FOR (attributing a crash
# report to the code that ran).
#
# WHO CALLS IT (keep the two in sync):
#   * tools/build_rt_boot_vpk.sh, when `git rev-parse` found no repository
#     (the -DD2CR_BUILD_ID_STR define);
#   * tools/crash/d2vcrash/cli.py:local_build_id(), on the same failure, so a
#     console report and `builds register` name the same build.
#
# Scope: exactly the inputs the VPK build consumes -- src/, tools/ and
# third_party/ -- for source extensions only (a build-* directory, an .o/.a/
# .elf/VPK artifact or a __pycache__ never changes the code), plus every
# CMakeLists.txt. Symlinks are skipped: their CONTENT is what matters, and a
# copy of the tree may hold a plain file where the original had a link.
#
# Deliberately no mtime, no absolute path, no host name: the id must not change
# when the same tree sits in another directory, and touching a file without
# changing it must not rename the build.
#
# COST, measured on this project's WSL (DrvFs) mount: ~5s for 878 files
# (4.7 MiB), of which ~1.3s is the walk. Both halves are deliberately shaped
# around that: os.scandir's cached entry type avoids two stat() calls per file
# (that alone was 7s), and the reads are parallel because the mount's latency
# per open() dominates the 4.7 MiB of content. Reading only src/ + tools/
# would be faster, but then an edit inside the vendored third_party/ tree
# would silently keep the previous id -- the one thing a build id must never do.
import hashlib
import os
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DIRS = ("src", "tools", "third_party")
EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc",
        ".s", ".S", ".py", ".sh"}
SKIP_DIRS = {"__pycache__", ".git", "build", "node_modules"}
WORKERS = 8


def sources():
    """Every build input, as absolute paths (order irrelevant: sorted later)."""
    out = []
    for top in DIRS:
        stack = [os.path.join(ROOT, top)]
        while stack:
            directory = stack.pop()
            try:
                entries = os.scandir(directory)
            except OSError:
                continue
            with entries:
                for entry in entries:
                    try:
                        is_dir = entry.is_dir(follow_symlinks=False)
                    except OSError:
                        continue
                    if is_dir:
                        if entry.name in SKIP_DIRS or entry.name.startswith("build-"):
                            continue
                        stack.append(entry.path)
                        continue
                    if os.path.splitext(entry.name)[1] not in EXTS \
                            and entry.name != "CMakeLists.txt":
                        continue
                    if entry.is_file(follow_symlinks=False):
                        out.append(entry.path)
    return out


def digest(path):
    """One line of the manifest: the file's sha1, then its repo-relative path."""
    sha = hashlib.sha1()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            sha.update(chunk)
    rel = os.path.relpath(path, ROOT).replace(os.sep, "/")
    return "%s %s\n" % (sha.hexdigest(), rel)


def fingerprint():
    with ThreadPoolExecutor(WORKERS) as pool:
        lines = list(pool.map(digest, sources()))
    lines.sort()   # byte order, independent of the walk and the pool's order
    return hashlib.sha1("".join(lines).encode("ascii")).hexdigest()[:12]


def main():
    ident = fingerprint()
    if len(ident) != 12 or any(ch not in "0123456789abcdef" for ch in ident):
        sys.exit("build_id_nogit: empreinte invalide %r" % ident)
    sys.stdout.write(ident + "\n")


if __name__ == "__main__":
    main()
