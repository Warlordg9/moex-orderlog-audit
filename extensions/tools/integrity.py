"""Capture or compare repository paths, file modes and SHA-256, including .git."""
import argparse
import hashlib
import json
import os
import stat
from pathlib import Path


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def snapshot(root):
    entries = {}
    for path in sorted(root.rglob("*")):
        mode = stat.S_IMODE(path.lstat().st_mode)
        if path.is_symlink():
            value = ["link", os.readlink(path), mode]
        elif path.is_dir():
            value = ["dir", mode]
        elif path.is_file():
            value = ["file", digest(path), mode]
        else:
            raise ValueError(f"Unsupported path type: {path}")
        entries[path.relative_to(root).as_posix()] = value
    return entries


def compare(before, after, allowed_prefix=None):
    added = sorted(after.keys() - before.keys())
    unexpected = [
        name for name in added
        if allowed_prefix is None
        or (name != allowed_prefix and not name.startswith(allowed_prefix + "/"))
    ]
    return {
        "original_paths": len(before),
        "original_files": sum(entry[0] == "file" for entry in before.values()),
        "removed": sorted(before.keys() - after.keys()),
        "modified": sorted(name for name in before.keys() & after.keys()
                           if before[name] != after[name]),
        "added": added,
        "unexpected_additions": unexpected,
    }


def unchanged(result):
    return not any(result[k] for k in ("removed", "modified", "unexpected_additions"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("--before", type=Path)
    parser.add_argument("--allow-prefix")
    args = parser.parse_args()
    data = snapshot(args.root)
    if args.before:
        data = compare(json.loads(args.before.read_text()), data, args.allow_prefix)
    print(json.dumps(data, indent=2, sort_keys=True))
    if args.before and not unchanged(data):
        raise SystemExit(1)
