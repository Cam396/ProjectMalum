#!/usr/bin/env python3
"""Parse Project Malum Raspberry Pi 5 UART boot logs into a per-stage timeline.

Extracts firmware/TFTP timings, relocator/EL2/XNU milestones, malum-kext stage
timings and waits (SD benchmark, PCIe1/NVMe, V3D self-tests, Ethernet PHY
auto-negotiation), APFS mount / unclean-unmount counts, and userspace milestones
(launchd, libignition, loginwindow, WindowServer/IOMFB, AppleVPKeyStore).

Usage:
  python3 scripts/boot_timeline.py desk-uart-20261215-160508.log
  python3 scripts/boot_timeline.py --json desk-uart-20261215-160508.log
  python3 scripts/boot_timeline.py before.log after.log
"""

from __future__ import annotations

import argparse
import json
import re
from pathlib import Path
from typing import Any

RE_FW_LINE = re.compile(r"^\s*(\d+\.\d+)\s+(.*)$")
RE_TFTP_COMPLETE = re.compile(r"TFTP:\s*complete\s+(\d+)")
RE_PMAP_US = re.compile(r"pmap_startup\(\)\s+init/release time:\s*(\d+)\s+microsec")
RE_SD_ONLINE = re.compile(r"\[MALUM-SDHCI\]\s+ONLINE!.*mode=(\S+).*clk=(\d+)MHz.*bench=(\d+)MB/s")
RE_V3D_TFU = re.compile(r"\[MALUM-V3D\]\s+TFU.*1f=(\d+)us\s+8f=(\d+)us")
RE_V3D_CSD = re.compile(r"\[MALUM-V3D\]\s+CSD.*1d=(\d+)us\s+8d=(\d+)us")
RE_BOOT_TIMINGS = re.compile(r"\[MALUM-PI5\]\s+Boot timings \(ms\):\s*(.+)$")
RE_KV_INT = re.compile(r"([a-z_]+)=(\d+)")
RE_STAGE_HEADER = re.compile(r"\[MALUM-PI5\]\s+Stage\s+([0-9a-z]+):\s*(.+)$")
RE_VPKS_NOW = re.compile(r'"AppleVPKeyStore":.*\bnow:\s*(\d+)')
RE_IOMFB_WINDOW = re.compile(r"\[MALUM-IOMFB\]\s+(\d+)\s+swaps in\s+(\d+)\s+ms")
RE_MOUNT_COMPLETE = re.compile(r"mount-complete volume\s+(.+?),\s+requested by:")
RE_UPTIME_STAMP = re.compile(r"^(\d{2}):(\d{2}):(\d{2})\s+(start|end);")

KEXT_DONE = "BCM2712 hardware bring-up complete"
FIRMWARE_MAX_LINES = 249


def _hms_to_sec(h: int, m: int, s: int) -> int:
    return h * 3600 + m * 60 + s


def _first_line(lines: list[str], text: str) -> int | None:
    """Number (from 1) of the first line that contains text."""
    return next((n for n, line in enumerate(lines, 1) if text in line), None)


def _count(lines: list[str], text: str) -> int:
    return sum(text in line for line in lines)


def _parse_firmware(lines: list[str]) -> dict[str, Any]:
    """Times the Pi firmware prints in front of its lines, in seconds since power-on."""
    fw: dict[str, Any] = dict.fromkeys(
        (
            "first_s",
            "tftp_kernel_start_s",
            "tftp_kernel_end_s",
            "tftp_kernel_s",
            "tftp_kernel_bytes",
            "tftp_mbps",
            "stop_net_s",
            "last_s",
        )
    )
    in_kernel_tftp = False
    # Later lines can start with a decimal number too, so stop where the firmware must be done.
    for line in lines[:FIRMWARE_MAX_LINES]:
        m_fw = RE_FW_LINE.match(line)
        if m_fw and "[PI5-SILICON-M27]" not in line:
            t_s = float(m_fw.group(1))
            msg = m_fw.group(2)
            if fw["first_s"] is None:
                fw["first_s"] = t_s
            fw["last_s"] = t_s
            if "TFTP_GET:" in msg and "kernel_" in msg:
                fw["tftp_kernel_start_s"] = t_s
                in_kernel_tftp = True
            elif in_kernel_tftp:
                # Every file ends with the same "complete" line; only the one after the kernel's request counts.
                m_tc = RE_TFTP_COMPLETE.search(msg)
                if m_tc:
                    fw["tftp_kernel_end_s"] = t_s
                    fw["tftp_kernel_bytes"] = int(m_tc.group(1))
                    in_kernel_tftp = False
            if "Stopping network" in msg:
                fw["stop_net_s"] = t_s
        if KEXT_DONE in line:
            break

    if fw["tftp_kernel_start_s"] is not None and fw["tftp_kernel_end_s"] is not None:
        fw["tftp_kernel_s"] = round(fw["tftp_kernel_end_s"] - fw["tftp_kernel_start_s"], 2)
        if fw["tftp_kernel_s"] > 0 and fw["tftp_kernel_bytes"]:
            fw["tftp_mbps"] = round((fw["tftp_kernel_bytes"] / (1024 * 1024)) / fw["tftp_kernel_s"], 2)
    return fw


def _parse_kext(lines: list[str]) -> dict[str, Any]:
    """Stages, timings and hardware results that malum-kext logs."""
    stages: list[str] = []
    timings_ms: dict[str, int] = {}
    kext: dict[str, Any] = {
        "stages_seen": stages,
        "timings_ms": timings_ms,
        "sd_mode": None,
        "sd_clk_mhz": None,
        "sd_bench_mbps": None,
        "pcie1_no_link": _first_line(lines, "[PI5-PCIE] Link did not train") is not None,
        "v3d_tfu_us": None,
        "v3d_csd_us": None,
        "eth_autoneg_timeout": _first_line(lines, "[MALUM-ETH] PHY no link after auto-negotiation wait") is not None,
        "eth_link_up_line": _first_line(lines, "[MALUM-ETH] Link UP:"),
        "kext_done_line": _first_line(lines, KEXT_DONE),
    }
    for line in lines:
        if m := RE_STAGE_HEADER.search(line):
            stages.append(m.group(1))
        if m := RE_BOOT_TIMINGS.search(line):
            timings_ms.update((k, int(v)) for k, v in RE_KV_INT.findall(m.group(1)))
        if m := RE_SD_ONLINE.search(line):
            kext["sd_mode"] = m.group(1)
            kext["sd_clk_mhz"] = int(m.group(2))
            kext["sd_bench_mbps"] = int(m.group(3))
        if m := RE_V3D_TFU.search(line):
            kext["v3d_tfu_us"] = int(m.group(1)) + int(m.group(2))
        if m := RE_V3D_CSD.search(line):
            kext["v3d_csd_us"] = int(m.group(1)) + int(m.group(2))
    return kext


def _parse_userspace(lines: list[str]) -> dict[str, Any]:
    """Milestones after launchd starts. Most have no time of their own, so they are given as line numbers."""
    windows_ms: list[int] = []
    vpks_uptime_s: list[float] = []
    for line in lines:
        if m := RE_IOMFB_WINDOW.search(line):
            windows_ms.append(int(m.group(2)))
        if m := RE_VPKS_NOW.search(line):
            now = int(m.group(1))
            # AppleVPKeyStore prints "now" as microseconds of uptime (7e7 = 70 s), but also as Unix seconds
            # (about 1.79e9) and as small numbers right after boot. Only the first kind is a time since boot.
            if 1_000_000 <= now < 1_000_000_000:
                vpks_uptime_s.append(round(now / 1_000_000.0, 2))
    return {
        "launchd_line": _first_line(lines, "load_init_program: attempting to load /sbin/launchd"),
        "loginwindow_line": _first_line(lines, "loginwindow ("),
        "first_swap_line": _first_line(lines, "[MALUM-IOMFB] swap #0"),
        "vpks_first_uptime_s": vpks_uptime_s[0] if vpks_uptime_s else None,
        "vpks_last_uptime_s": vpks_uptime_s[-1] if vpks_uptime_s else None,
        "iomfb_window_count": len(windows_ms),
        "iomfb_active_s": round(sum(windows_ms) / 1000.0, 1),
        "amfi_lcv_count": _count(lines, "Launch Constraint Violation"),
        "vpks_fail_count": sum('"AppleVPKeyStore":' in line and "operation failed" in line for line in lines),
        "purge_lines": _count(lines, "purge_files_with_ino:"),
    }


def parse_uart_text(text: str, name: str = "<memory>") -> dict[str, Any]:
    """Parse raw UART log text into a structured per-stage timeline dictionary."""
    lines = text.replace("[RAVYN-", "[MALUM-").splitlines()  # tags in pre-rename logs
    pmap_us = next((int(m.group(1)) for line in lines if (m := RE_PMAP_US.search(line))), None)
    return {
        "log": name,
        "lines": len(lines),
        "firmware": _parse_firmware(lines),
        "kernel": {
            "pmap_startup_us": pmap_us,
        },
        "kext": _parse_kext(lines),
        "apfs": {
            "unclean_reloads": _count(lines, "reloading after unclean unmount"),
            "volumes_mounted": [m.group(1) for line in lines if (m := RE_MOUNT_COMPLETE.search(line))],
        },
        "userspace": _parse_userspace(lines),
        "bench": {},
    }


def attach_paired_bench_metadata(report: dict[str, Any], uart_path: Path) -> None:
    """Attach optional desk-result-<stamp>.json and m0_start/m1_end metadata if present."""
    m = re.match(r"^desk-uart-(.+)\.log$", uart_path.name)
    if not m:
        return
    stamp = m.group(1)
    parent = uart_path.parent
    bench: dict[str, Any] = {}

    res_path = parent / f"desk-result-{stamp}.json"
    if res_path.is_file():
        data = json.loads(res_path.read_text(encoding="utf-8"))
        bench["boot2_s"] = data.get("boot2_s")
        bench["finished"] = data.get("finished")
        bench["multi_image"] = data.get("multi_image")

    times: dict[str, int] = {}
    for label, suffix in (("start", "m0_start.txt"), ("end", "m1_end.txt")):
        p = parent / f"desk-{stamp}-{suffix}"
        if p.is_file():
            first_line = p.read_text(encoding="utf-8", errors="replace").strip().partition("\n")[0]
            mt = RE_UPTIME_STAMP.match(first_line)
            if mt:
                times[label] = _hms_to_sec(int(mt.group(1)), int(mt.group(2)), int(mt.group(3)))
                bench[f"hook_{label}_line"] = first_line
    if "start" in times and "end" in times:
        delta = times["end"] - times["start"]
        if delta < 0:
            delta += 86400
        bench["hook_duration_s"] = delta

    if bench:
        report["bench"] = bench


def format_report(report: dict[str, Any]) -> str:
    """Render a human-readable per-stage timeline summary."""
    fw = report["firmware"]
    kx = report["kext"]
    ap = report["apfs"]
    us = report["userspace"]
    bn = report.get("bench", {})

    out = [f"=== Boot Timeline: {report['log']} ({report['lines']} lines) ==="]
    if bn:
        out.append(
            f"  Bench:      image={bn.get('multi_image')} boot2_s={bn.get('boot2_s')} "
            f"hook_s={bn.get('hook_duration_s')} finished={bn.get('finished')}"
        )
    out.append(
        f"  Firmware:   first={fw['first_s']}s tftp_kernel={fw['tftp_kernel_s']}s "
        f"({fw['tftp_mbps']} MiB/s) stop_net={fw['stop_net_s']}s last={fw['last_s']}s"
    )
    out.append(f"  Early XNU:  pmap_startup={report['kernel']['pmap_startup_us']} us")
    if kx["timings_ms"]:
        parts = " ".join(f"{k}={v}ms" for k, v in kx["timings_ms"].items())
        out.append(f"  Kext (ms):  {parts}")
    out.append(
        f"  Kext hw:    stages={len(kx['stages_seen'])} sd={kx['sd_mode']}@{kx['sd_clk_mhz']}MHz "
        f"bench={kx['sd_bench_mbps']}MB/s pcie1_no_link={kx['pcie1_no_link']} "
        f"eth_autoneg_timeout={kx['eth_autoneg_timeout']}"
    )
    out.append(
        f"  APFS:       unclean_reloads={ap['unclean_reloads']} "
        f"mounted={len(ap['volumes_mounted'])} ({', '.join(ap['volumes_mounted'][:6])})"
    )
    out.append(
        f"  Userspace:  vpks_uptime={us['vpks_first_uptime_s']}s..{us['vpks_last_uptime_s']}s "
        f"iomfb_windows={us['iomfb_window_count']} ({us['iomfb_active_s']}s) "
        f"amfi_lcv={us['amfi_lcv_count']} vpks_fail={us['vpks_fail_count']}"
    )
    return "\n".join(out)


def format_comparison(before: dict[str, Any], after: dict[str, Any]) -> str:
    """Render a concise before-vs-after delta table."""
    lines = ["=== Comparison (after - before) ==="]

    def _add_delta(label: str, a: float | int | None, b: float | int | None, unit: str) -> None:
        if a is not None and b is not None:
            diff = round(b - a, 2)
            sign = "+" if diff > 0 else ""
            lines.append(f"  {label:<24s} {a}{unit} -> {b}{unit} ({sign}{diff}{unit})")

    _add_delta("firmware.last", before["firmware"]["last_s"], after["firmware"]["last_s"], "s")
    _add_delta(
        "kext.total",
        before["kext"]["timings_ms"].get("total"),
        after["kext"]["timings_ms"].get("total"),
        "ms",
    )
    _add_delta(
        "kext.eth",
        before["kext"]["timings_ms"].get("eth"),
        after["kext"]["timings_ms"].get("eth"),
        "ms",
    )
    _add_delta(
        "kext.sd",
        before["kext"]["timings_ms"].get("sd"),
        after["kext"]["timings_ms"].get("sd"),
        "ms",
    )
    _add_delta("apfs.unclean_reloads", before["apfs"]["unclean_reloads"], after["apfs"]["unclean_reloads"], "")
    _add_delta(
        "userspace.vpks_first",
        before["userspace"]["vpks_first_uptime_s"],
        after["userspace"]["vpks_first_uptime_s"],
        "s",
    )
    _add_delta(
        "bench.boot2_s",
        before.get("bench", {}).get("boot2_s"),
        after.get("bench", {}).get("boot2_s"),
        "s",
    )
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Parse Project Malum UART boot logs into a timeline.")
    parser.add_argument("logs", nargs="+", type=Path, help="One or more desk-uart-*.log files")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON output")
    args = parser.parse_args(argv)

    reports: list[dict[str, Any]] = []
    for path in args.logs:
        text = path.read_text(encoding="utf-8", errors="replace")
        rep = parse_uart_text(text, name=path.name)
        attach_paired_bench_metadata(rep, path)
        reports.append(rep)

    if args.as_json:
        payload: Any = reports[0] if len(reports) == 1 else reports
        print(json.dumps(payload, indent=2))
    else:
        for idx, rep in enumerate(reports):
            if idx:
                print()
            print(format_report(rep))
        if len(reports) == 2:
            print()
            print(format_comparison(reports[0], reports[1]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
