#!/usr/bin/env python3
"""Wrap a raw APFS container image (.dmg / NXSB) into a valid 512-byte-sector GPT disk image."""
import argparse, struct, uuid, zlib
from pathlib import Path

APFS_TYPE_GUID = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC").bytes_le
SECTOR = 512
PART_START_LBA = 40  # 20 KiB aligned (matches Apple's standard 8-sector / 4 KiB alignment)


def make_gpt(disk_lbas: int, part_start: int, part_end: int, part_name: str, disk_guid: bytes, part_guid: bytes):
    # Protective MBR (LBA 0)
    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack(
        "<BBBBBBBBII",
        0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF,
        1, min(disk_lbas - 1, 0xFFFFFFFF),
    )
    mbr[510:512] = b"\x55\xAA"

    # 128 GPT partition entries (128 bytes each = 16384 bytes = 32 LBAs)
    entries = bytearray(128 * 128)
    name_utf16 = part_name.encode("utf-16le")[:72].ljust(72, b"\x00")
    entries[0:128] = struct.pack("<16s16sQQQ72s", APFS_TYPE_GUID, part_guid, part_start, part_end, 0, name_utf16)
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    def build_hdr(my_lba: int, alt_lba: int, entries_lba: int) -> bytes:
        hdr = bytearray(SECTOR)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII", hdr, 0,
            b"EFI PART", 0x00010000, 92, 0, 0,
            my_lba, alt_lba, 34, disk_lbas - 34,
            disk_guid, entries_lba, 128, 128, entries_crc,
        )
        struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
        return bytes(hdr)

    primary = bytes(mbr) + build_hdr(1, disk_lbas - 1, 2) + bytes(entries)
    primary = primary.ljust(PART_START_LBA * SECTOR, b"\x00")
    backup = bytes(entries) + build_hdr(disk_lbas - 1, 1, disk_lbas - 33)
    return primary, backup


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input_apfs", type=Path)
    ap.add_argument("output_raw", type=Path)
    ap.add_argument("--name", default="Macintosh HD")
    args = ap.parse_args()

    with open(args.input_apfs, "rb") as fin:
        hdr = fin.read(64)
        if hdr[32:36] != b"NXSB":
            raise SystemExit(f"ERROR: {args.input_apfs} is not a raw APFS container (magic={hdr[32:36]!r})")
        apfs_size = args.input_apfs.stat().st_size
        padded_apfs = ((apfs_size + 4095) // 4096) * 4096
        part_lbas = padded_apfs // SECTOR
        part_end = PART_START_LBA + part_lbas - 1
        disk_lbas = part_end + 1 + 33

        primary, backup = make_gpt(disk_lbas, PART_START_LBA, part_end, args.name, uuid.uuid4().bytes_le, uuid.uuid4().bytes_le)

        fin.seek(0)
        with open(args.output_raw, "wb") as fout:
            fout.write(primary)
            buf = bytearray(16 * 1024 * 1024)
            rem = apfs_size
            while rem > 0:
                n = fin.readinto(buf)
                if not n:
                    break
                fout.write(memoryview(buf)[:n])
                rem -= n
            if padded_apfs > apfs_size:
                fout.write(b"\x00" * (padded_apfs - apfs_size))
            fout.write(backup)

    print(f"[GPT] Wrote {args.output_raw} ({args.output_raw.stat().st_size >> 20} MiB, {disk_lbas} LBAs, APFS LBA {PART_START_LBA}..{part_end})")


if __name__ == "__main__":
    main()
