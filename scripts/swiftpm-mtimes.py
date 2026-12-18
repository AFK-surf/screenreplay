#!/usr/bin/env python3
"""Keep SwiftPM's incremental build valid across a fresh checkout.

actions/checkout gives every source the checkout time as its mtime, newer than the .build products restored from the
cache, so SwiftPM recompiles every target even when no byte changed. `record` stores each source's SHA-256 and mtime
beside the cached build; `restore` puts back the recorded mtime only on files whose bytes are identical to what was
recorded, so a changed or new file keeps its fresh mtime and is still rebuilt.

  swiftpm-mtimes.py record  <mac_dir> <manifest>
  swiftpm-mtimes.py restore <mac_dir> <manifest>
"""

import hashlib
import json
import os
import sys

TOP_FILES = ("Package.swift", "Package.resolved")
TREES = ("Sources", "Tests", "vendor")
SKIP_DIRS = {".build", ".swiftpm", ".git"}


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _regular(path):
    return os.path.isfile(path) and not os.path.islink(path)


def sources(mac_dir):
    """Relative POSIX paths of the package's source files: regular files only, no symlinks, nothing under .build."""
    out = []
    for name in TOP_FILES:
        if _regular(os.path.join(mac_dir, name)):
            out.append(name)
    for tree in TREES:
        top = os.path.join(mac_dir, tree)
        if not os.path.isdir(top) or os.path.islink(top):
            continue
        for root, dirs, files in os.walk(top):
            dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS and not os.path.islink(os.path.join(root, d)))
            for name in sorted(files):
                full = os.path.join(root, name)
                if _regular(full):
                    out.append(os.path.relpath(full, mac_dir).replace(os.sep, "/"))
    return out


def _inside(mac_dir, rel):
    """The file `rel` names, or None when it is absolute, escapes mac_dir, goes through .build or a symlink."""
    if not isinstance(rel, str) or not rel or rel.startswith("/") or "\\" in rel:
        return None
    parts = rel.split("/")
    if any(p in ("", ".", "..") for p in parts) or parts[0] in SKIP_DIRS:
        return None
    if parts[0] not in TREES and rel not in TOP_FILES:
        return None
    root = os.path.realpath(mac_dir)
    full = os.path.join(root, *parts)
    if os.path.realpath(full) != full or not _regular(full):
        return None
    return full


def record(mac_dir, manifest):
    entries = {}
    for rel in sources(mac_dir):
        full = os.path.join(mac_dir, *rel.split("/"))
        entries[rel] = {"sha256": _sha256(full), "mtime_ns": os.stat(full).st_mtime_ns}
    os.makedirs(os.path.dirname(os.path.abspath(manifest)), exist_ok=True)
    tmp = manifest + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump({"version": 1, "files": entries}, f, sort_keys=True)
    os.replace(tmp, manifest)
    print(f"swiftpm-mtimes: recorded {len(entries)} files")
    return 0


def restore(mac_dir, manifest):
    try:
        with open(manifest, encoding="utf-8") as f:
            data = json.load(f)
        files = data["files"]
        if not isinstance(files, dict):
            raise ValueError("files is not an object")
    except FileNotFoundError:
        print("swiftpm-mtimes: no manifest, nothing restored")
        return 0
    except (OSError, ValueError, KeyError, TypeError) as e:
        print(f"swiftpm-mtimes: unreadable manifest ({e}), nothing restored")
        return 0
    current = sources(mac_dir)
    restored = 0
    for rel in current:
        entry = files.get(rel)
        full = _inside(mac_dir, rel)
        if full is None or not isinstance(entry, dict):
            continue
        mtime_ns, sha = entry.get("mtime_ns"), entry.get("sha256")
        if not isinstance(mtime_ns, int) or isinstance(mtime_ns, bool) or mtime_ns < 0 or not isinstance(sha, str):
            continue
        st = os.stat(full)
        if _sha256(full) != sha:
            continue
        if st.st_mtime_ns > mtime_ns:
            os.utime(full, ns=(st.st_atime_ns, mtime_ns))
        restored += 1
    total = len(current)
    print(f"swiftpm-mtimes: restored {restored}/{total} unchanged files ({total - restored} changed/new)")
    return 0


def main(argv):
    if len(argv) != 4 or argv[1] not in ("record", "restore"):
        print("usage: swiftpm-mtimes.py record|restore <mac_dir> <manifest>", file=sys.stderr)
        return 2
    return (record if argv[1] == "record" else restore)(argv[2], argv[3])


if __name__ == "__main__":
    sys.exit(main(sys.argv))
