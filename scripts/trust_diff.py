#!/usr/bin/env python3
"""Compare the code signatures two packed kernels trust: trust_diff.py OLD NEW.

A kernel_2712.img carries a static trust cache. A binary whose cdhash is in the installed kernel but not in
its replacement (a plug-in installed since, for example) is refused after the swap. Run this first; it only
reads the two files, packed or gzip-compressed as they are staged on BOOT.
Exits 1 when NEW no longer trusts something OLD did, 2 when a file holds no trust cache.

From Jeff Geerling's Pectin fork (geerlingguy/pectin 23fb8e75, tests/trust_diff.py).
"""
from __future__ import annotations

import gzip
import re
import struct
import sys
from pathlib import Path

HEADER = struct.pack("<III", 1, 8, 2)  # one module, at offset 8, trust cache version 2
RECORD = 24  # cdhash[20], hash type, flags, constraint category, reserved


def trusted(image: bytes) -> set[str]:
    """The cdhashes of the largest well-formed trust cache in the image (empty if there is none)."""
    if image[:2] == b"\x1f\x8b":
        image = gzip.decompress(image)
    best: set[str] = set()
    for match in re.finditer(re.escape(HEADER), image):
        start = match.start() + 32  # module header: version, uuid[16], entry count
        if start > len(image):
            continue
        (count,) = struct.unpack_from("<I", image, start - 4)
        end = start + count * RECORD
        if count <= len(best) or end > len(image):
            continue
        records = [image[i : i + RECORD] for i in range(start, end, RECORD)]
        if records == sorted(set(records)):
            best = {record[:20].hex() for record in records}
    return best


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print("usage: trust_diff.py OLD NEW", file=sys.stderr)
        return 2
    sets = []
    for path in argv[1:]:
        sets.append(trusted(Path(path).read_bytes()))
        if not sets[-1]:
            print(f"{path}: no trust cache found", file=sys.stderr)
            return 2
    old, new = sets
    print(f"old {len(old):,} signatures, new {len(new):,}")
    for label, only in (("missing from new", old - new), ("only in new", new - old)):
        print(f"{label}: {len(only)}")
        for cdhash in sorted(only)[:20]:
            print(" ", cdhash)
    return 1 if old - new else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
