#!/usr/bin/env python3
"""
pi5_tftp_server.py — Zero-dependency RFC 1350 + RFC 2348/2349/7440 TFTP Server
for Raspberry Pi 5 Native EEPROM Gigabit Network Boot (BOOT_ORDER=0xf12).

Supports:
  - RRQ (Read Request) with RFC 2348 blksize (up to 65464), tsize, timeout
  - RFC 7440 windowsize (fast multi-block streaming over Gigabit Ethernet!)
  - Multi-threaded per-transfer ephemeral UDP sockets (handles concurrent Pi 5 probes)
  - Optional Pi 5 serial-number prefix fallback (strips `<8-hex-serial>/` if present)
  - Clean request/transfer logging for autonomous bring-up verification
"""
import argparse
import os
import socket
import struct
import threading
import time
from pathlib import Path

OP_RRQ   = 1
OP_WRQ   = 2
OP_DATA  = 3
OP_ACK   = 4
OP_ERROR = 5
OP_OACK  = 6


def send_error(sock, addr, code, msg):
    pkt = struct.pack("!HH", OP_ERROR, code) + msg.encode("ascii", "replace") + b"\x00"
    sock.sendto(pkt, addr)


def resolve_file(root: Path, filename: str):
    clean = filename.lstrip("/\\").replace("\\", "/")
    while "//" in clean:
        clean = clean.replace("//", "/")
    # A colon makes a Windows drive path, which would replace root altogether.
    if ".." in clean.split("/") or ":" in clean:
        return None
    p = root / clean
    if p.is_file():
        return p
    # Fallback: strip Pi 5 serial prefix (e.g., "12345678/config.txt" -> "config.txt")
    parts = clean.split("/", 1)
    if len(parts) == 2:
        p2 = root / parts[1]
        if p2.is_file():
            return p2
    return None


def negotiate(opts: dict, fsize: int):
    """Limit the options the client asked for. Returns block size, window size and the options to confirm."""
    blksize = 512
    windowsize = 1
    confirm = {}
    if "blksize" in opts:
        blksize = confirm["blksize"] = max(512, min(65464, int(opts["blksize"])))
    if "tsize" in opts:
        confirm["tsize"] = fsize
    if "timeout" in opts:
        confirm["timeout"] = max(1, min(60, int(opts["timeout"])))
    if "windowsize" in opts:
        windowsize = confirm["windowsize"] = max(1, min(16, int(opts["windowsize"])))
    return blksize, windowsize, confirm


def send_oack(tsock, client_addr, filename: str, confirm: dict) -> bool:
    """Confirm the options (RFC 2347) and wait for the client's ACK of block 0."""
    oack = struct.pack("!H", OP_OACK)
    for k, v in confirm.items():
        oack += f"{k}\0{v}\0".encode("ascii")
    for _ in range(6):
        tsock.sendto(oack, client_addr)
        try:
            resp, raddr = tsock.recvfrom(512)
        except socket.timeout:
            continue
        if raddr == client_addr and len(resp) >= 4:
            rop, rblk = struct.unpack("!HH", resp[:4])
            if rop == OP_ACK and rblk == 0:
                return True
            if rop == OP_ERROR:
                return False
    print(f"[TFTP] {client_addr[0]} '{filename}' OACK timeout", flush=True)
    return False


def wait_for_ack(tsock, client_addr, first: int, end: int):
    """Wait for the ACK of blocks first..end-1.

    Returns the first block that still has to be sent: end, or less if the client went silent. None: it gave up.
    """
    while True:
        try:
            resp, raddr = tsock.recvfrom(512)
        except socket.timeout:
            return first
        if raddr != client_addr or len(resp) < 4:
            continue
        rop, rblk = struct.unpack("!HH", resp[:4])
        if rop == OP_ERROR:
            return None
        if rop == OP_ACK:
            # Block numbers are 16 bits and wrap, so look for the number inside this window only. An ACK in the
            # middle of the window means that the block after it was lost.
            for bi in range(first, end):
                if ((bi + 1) & 0xFFFF) == rblk:
                    first = bi + 1
                    break
            if first == end:
                return end


def send_blocks(tsock, client_addr, filename: str, data: bytes, blksize: int, windowsize: int) -> bool:
    # The client takes a short block as the end, so an exact multiple of blksize needs an empty one after it.
    total_blocks = (len(data) // blksize) + 1
    first = 0  # counts from 0; the number on the wire is (first + 1) & 0xFFFF
    while first < total_blocks:
        end = min(total_blocks, first + windowsize)
        for _ in range(8):
            for bi in range(first, end):
                chunk = data[bi * blksize : (bi + 1) * blksize]
                tsock.sendto(struct.pack("!HH", OP_DATA, (bi + 1) & 0xFFFF) + chunk, client_addr)
            first = wait_for_ack(tsock, client_addr, first, end)
            if first is None:
                print(f"[TFTP] {client_addr[0]} aborted '{filename}'", flush=True)
                return False
            if first == end:
                break
        else:
            print(f"[TFTP] {client_addr[0]} timeout on '{filename}' @ block {first}", flush=True)
            return False
    return True


def handle_rrq(root: Path, client_addr, filename: str, opts: dict):
    t0 = time.monotonic()
    path = resolve_file(root, filename)
    tsock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    tsock.bind(("0.0.0.0", 0))
    tsock.settimeout(float(opts.get("timeout", "3")))

    try:
        if path is None:
            print(f"[TFTP] {client_addr[0]} RRQ '{filename}' -> NOT FOUND", flush=True)
            send_error(tsock, client_addr, 1, f"File not found: {filename}")
            return

        data = path.read_bytes()
        fsize = len(data)
        blksize, windowsize, confirm = negotiate(opts, fsize)
        if "timeout" in confirm:
            tsock.settimeout(float(confirm["timeout"]))
        print(
            f"[TFTP] {client_addr[0]} RRQ '{filename}' -> {path.name} "
            f"({fsize:,} B, blksize={blksize}, win={windowsize})",
            flush=True,
        )
        if confirm and not send_oack(tsock, client_addr, filename, confirm):
            return
        if not send_blocks(tsock, client_addr, filename, data, blksize, windowsize):
            return

        dt = max(0.001, time.monotonic() - t0)
        mbps = (fsize / (1024 * 1024)) / dt
        print(f"[TFTP] DONE '{filename}' ({fsize:,} B in {dt:.3f}s, {mbps:.1f} MiB/s)", flush=True)
    finally:
        tsock.close()


def build_parser():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True, help="TFTP root directory")
    ap.add_argument("--bind", default=os.environ.get("PI5_TFTP_BIND", "0.0.0.0"), help="Bind IP address")
    ap.add_argument("--port", type=int, default=int(os.environ.get("PI5_TFTP_PORT", "69")), help="UDP port (default 69)")
    return ap


def main():
    args = build_parser().parse_args()

    root = Path(args.root).resolve()
    root.mkdir(parents=True, exist_ok=True)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((args.bind, args.port))
    print(f"[TFTP] Serving {root} on udp://{args.bind}:{args.port}", flush=True)

    while True:
        pkt, addr = sock.recvfrom(2048)
        if len(pkt) < 4:
            continue
        op = struct.unpack("!H", pkt[:2])[0]
        if op == OP_RRQ:
            parts = pkt[2:].split(b"\x00")
            if len(parts) < 2:
                continue
            fname = parts[0].decode("ascii", "replace")
            opts = {}
            idx = 2
            while idx + 1 < len(parts) and parts[idx]:
                k = parts[idx].decode("ascii", "replace").lower()
                v = parts[idx + 1].decode("ascii", "replace").lower()
                opts[k] = v
                idx += 2
            threading.Thread(
                target=handle_rrq, args=(root, addr, fname, opts), daemon=True
            ).start()
        else:
            send_error(sock, addr, 4, "Only RRQ supported")


if __name__ == "__main__":
    main()
