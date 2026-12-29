# SPDX-License-Identifier: MIT
"""Fetch the arch10.8 CSF image from linux-firmware (LICENCE.mali-csffw-vpu)."""
import argparse
import hashlib
import tempfile
import urllib.request
from pathlib import Path

URL = "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/arm/mali/arch10.8/mali_csffw.bin"
SHA256 = "a27847ea11f8efb3136340c3ba8aab413ae25145eeb4a7f64ff5edd829a2405b"
SIZE = 0x45000


def verify(blob: bytes) -> None:
    if len(blob) != SIZE or hashlib.sha256(blob).hexdigest() != SHA256:
        raise ValueError("unexpected arch10.8 mali_csffw.bin size or SHA-256")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=Path("build/downloads/mali_csffw.bin"))
    dest = parser.parse_args().out
    with urllib.request.urlopen(URL, timeout=30) as response:
        blob = response.read(SIZE + 1)
    verify(blob)
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        path = Path(tmp) / dest.name
        path.write_bytes(blob)
        path.replace(dest)
    print(f"{SHA256}  {dest}")


if __name__ == "__main__":
    main()
