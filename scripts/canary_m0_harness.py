#!/usr/bin/env python3
"""Milestone M0 GPU canary verification harness for Project Malum.

Subcommands:
  validate-pin          Validate MESA_CANARY_SHA, ordered patch series, and docs pin sync.
  check-compile-budget  Compare before/after shader compile times and check stall/regression gates.
  check-screenshots     Verify pixel-identical before/after PPM (P3/P6) captures.
  check-gate            Evaluate a Milestone M0 gate manifest and emit a NOT-DONE-first report.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
PATCH_NAME_RE = re.compile(r"^(\d{4})-[A-Za-z0-9._-]+\.patch$")
CONFLICT_MARKER_RE = re.compile(r"^(<{7}|={7}|>{7})( |$)", re.MULTILINE)


@dataclass(frozen=True)
class PinValidationResult:
    ok: bool
    pin: str
    patch_count: int
    patches: list[str]
    errors: list[str]


@dataclass(frozen=True)
class CompileBudgetResult:
    ok: bool
    before_total_ms: float
    after_total_ms: float
    delta_ms: float
    speedup: float | None
    max_after_shader: str
    max_after_ms: float
    regressions: list[dict[str, float | str]]
    errors: list[str]


@dataclass(frozen=True)
class ScreenshotDiffResult:
    ok: bool
    identical: bool
    width: int
    height: int
    total_pixels: int
    differing_pixels: int
    max_channel_diff: int
    rmse: float
    before_sha256: str
    after_sha256: str
    errors: list[str]


@dataclass(frozen=True)
class GateEvaluationResult:
    status: str  # PASS | INCOMPLETE | FAIL
    mesa_sha: str
    not_done: list[dict[str, str]]
    completed: list[dict[str, str]]
    failures: list[dict[str, str]]


def validate_sha40(value: str) -> bool:
    return bool(SHA40_RE.match(value.strip()))


def validate_pin_tree(repo_root: Path) -> PinValidationResult:
    errors: list[str] = []
    pin_path = repo_root / "malum-metal" / "drm-xnu" / "MESA_CANARY_SHA"
    patches_dir = repo_root / "malum-metal" / "drm-xnu" / "mesa-patches"
    doc_paths = (
        repo_root / "docs" / "MESA_BUMP.md",
        repo_root / "docs" / "MESA_CANARY.md",
    )

    pin = ""
    if not pin_path.is_file():
        errors.append(f"missing pin file: {pin_path.relative_to(repo_root).as_posix()}")
    else:
        pin = pin_path.read_text(encoding="utf-8").strip()
        if not validate_sha40(pin):
            errors.append(f"invalid Mesa pin (must be 40 lowercase hex chars): {pin!r}")

    patches: list[str] = []
    if not patches_dir.is_dir():
        errors.append(f"missing patches directory: {patches_dir.relative_to(repo_root).as_posix()}")
    else:
        patch_files = sorted(p for p in patches_dir.iterdir() if p.is_file() and p.suffix == ".patch")
        if not patch_files:
            errors.append("no *.patch files found in mesa-patches directory")
        expected_num = 1
        for pf in patch_files:
            patches.append(pf.name)
            m = PATCH_NAME_RE.match(pf.name)
            if not m:
                errors.append(f"patch filename does not match NNNN-name.patch: {pf.name}")
            else:
                num = int(m.group(1))
                if num != expected_num:
                    errors.append(
                        f"patch numbering gap or out-of-order: expected {expected_num:04d}, got {pf.name}"
                    )
                expected_num = num + 1

            raw = pf.read_text(encoding="utf-8", errors="replace")
            if not raw.strip():
                errors.append(f"empty patch file: {pf.name}")
                continue
            if "--- " not in raw or "+++ " not in raw or "@@ " not in raw:
                errors.append(f"patch is not a valid unified diff: {pf.name}")
            if CONFLICT_MARKER_RE.search(raw):
                errors.append(f"conflict marker detected inside patch: {pf.name}")

    if pin and validate_sha40(pin):
        for dp in doc_paths:
            rel = dp.relative_to(repo_root).as_posix()
            if not dp.is_file():
                errors.append(f"missing required Mesa doc: {rel}")
            else:
                content = dp.read_text(encoding="utf-8", errors="replace")
                if pin not in content:
                    errors.append(f"pinned SHA {pin} not referenced in {rel}")

    return PinValidationResult(
        ok=not errors,
        pin=pin,
        patch_count=len(patches),
        patches=patches,
        errors=errors,
    )


def _normalize_shader_map(data: object, label: str) -> tuple[dict[str, float], list[str]]:
    errors: list[str] = []
    if not isinstance(data, dict):
        return {}, [f"{label}: expected JSON object mapping shader names to milliseconds"]
    shaders_obj = data.get("shaders", data)
    if not isinstance(shaders_obj, dict) or not shaders_obj:
        return {}, [f"{label}: expected non-empty shader timing map"]

    out: dict[str, float] = {}
    for k, v in shaders_obj.items():
        if not str(k).strip():
            errors.append(f"{label}: invalid empty shader key")
            continue
        if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) or v < 0:
            errors.append(f"{label}: shader {k!r} has invalid timing value {v!r}")
            continue
        out[k] = float(v)
    return out, errors


def evaluate_compile_budget(
    before_data: object,
    after_data: object,
    *,
    max_stall_ms: float | None = None,
    max_regression_pct: float = 5.0,
) -> CompileBudgetResult:
    before_map, before_err = _normalize_shader_map(before_data, "before")
    after_map, after_err = _normalize_shader_map(after_data, "after")
    errors = before_err + after_err

    if errors:
        return CompileBudgetResult(
            ok=False,
            before_total_ms=0.0,
            after_total_ms=0.0,
            delta_ms=0.0,
            speedup=None,
            max_after_shader="",
            max_after_ms=0.0,
            regressions=[],
            errors=errors,
        )

    before_total = sum(before_map.values())
    after_total = sum(after_map.values())
    delta = after_total - before_total
    speedup = (before_total / after_total) if after_total > 0 else None

    max_shader, max_ms = max(after_map.items(), key=lambda kv: kv[1])
    regressions: list[dict[str, float | str]] = []

    missing_in_after = sorted(set(before_map) - set(after_map))
    if missing_in_after:
        errors.append(f"shaders missing in after measurement: {', '.join(missing_in_after)}")

    extra_in_after = sorted(set(after_map) - set(before_map))
    if extra_in_after:
        errors.append(f"unexpected extra shaders in after measurement: {', '.join(extra_in_after)}")

    for name in sorted(set(before_map) & set(after_map)):
        b_ms = before_map[name]
        a_ms = after_map[name]
        if b_ms == 0.0:
            if a_ms > 0.0:
                regressions.append({"shader": name, "before_ms": b_ms, "after_ms": a_ms, "pct_change": float("inf")})
            continue
        pct = ((a_ms - b_ms) / b_ms) * 100.0
        if pct > max_regression_pct:
            regressions.append(
                {
                    "shader": name,
                    "before_ms": round(b_ms, 3),
                    "after_ms": round(a_ms, 3),
                    "pct_change": round(pct, 2),
                }
            )

    if regressions:
        errors.append(
            f"{len(regressions)} shader(s) exceeded max regression threshold ({max_regression_pct:.1f}%)"
        )

    if max_stall_ms is not None and max_ms > max_stall_ms:
        errors.append(
            f"shader {max_shader!r} compile time {max_ms:.2f} ms exceeds stall threshold {max_stall_ms:.2f} ms"
        )

    return CompileBudgetResult(
        ok=not errors,
        before_total_ms=round(before_total, 3),
        after_total_ms=round(after_total, 3),
        delta_ms=round(delta, 3),
        speedup=round(speedup, 3) if speedup is not None else None,
        max_after_shader=max_shader,
        max_after_ms=round(max_ms, 3),
        regressions=regressions,
        errors=errors,
    )


def _read_ppm(path: Path) -> tuple[int, int, bytes]:
    raw = path.read_bytes()
    idx = 0
    n = len(raw)

    def next_token() -> bytes:
        nonlocal idx
        while idx < n:
            b = raw[idx]
            if b in b" \t\r\n":
                idx += 1
            elif b == ord("#"):
                while idx < n and raw[idx] != ord("\n"):
                    idx += 1
            else:
                break
        start = idx
        while idx < n and raw[idx] not in b" \t\r\n#":
            idx += 1
        if start == idx:
            raise ValueError(f"{path.name}: unexpected EOF in PPM header")
        return raw[start:idx]

    magic = next_token()
    if magic not in (b"P6", b"P3"):
        raise ValueError(f"{path.name}: unsupported PPM magic {magic!r} (expected P6 or P3)")
    width = int(next_token())
    height = int(next_token())
    maxval = int(next_token())
    if width <= 0 or height <= 0:
        raise ValueError(f"{path.name}: invalid dimensions {width}x{height}")
    if maxval != 255:
        raise ValueError(f"{path.name}: unsupported maxval {maxval} (expected 255)")

    expected_bytes = width * height * 3
    if magic == b"P6":
        if idx >= n or raw[idx] not in b" \t\r\n":
            raise ValueError(f"{path.name}: missing single whitespace after maxval in P6 PPM")
        idx += 1
        pixels = raw[idx:]
        if len(pixels) != expected_bytes:
            raise ValueError(
                f"{path.name}: P6 pixel payload length {len(pixels)} != expected {expected_bytes}"
            )
        return width, height, pixels

    vals = [int(next_token()) for _ in range(expected_bytes)]
    if any(v < 0 or v > 255 for v in vals):
        raise ValueError(f"{path.name}: P3 channel value outside 0..255")
    return width, height, bytes(vals)


def compare_ppm_screenshots(before_path: Path, after_path: Path) -> ScreenshotDiffResult:
    errors: list[str] = []
    try:
        bw, bh, bpixels = _read_ppm(before_path)
        aw, ah, apixels = _read_ppm(after_path)
    except (OSError, ValueError) as exc:
        return ScreenshotDiffResult(
            ok=False,
            identical=False,
            width=0,
            height=0,
            total_pixels=0,
            differing_pixels=0,
            max_channel_diff=0,
            rmse=0.0,
            before_sha256="",
            after_sha256="",
            errors=[str(exc)],
        )

    before_sha = hashlib.sha256(bpixels).hexdigest()
    after_sha = hashlib.sha256(apixels).hexdigest()

    if (bw, bh) != (aw, ah):
        errors.append(f"screenshot dimensions differ: before={bw}x{bh}, after={aw}x{ah}")
        return ScreenshotDiffResult(
            ok=False,
            identical=False,
            width=bw,
            height=bh,
            total_pixels=bw * bh,
            differing_pixels=0,
            max_channel_diff=0,
            rmse=0.0,
            before_sha256=before_sha,
            after_sha256=after_sha,
            errors=errors,
        )

    total_pixels = bw * bh
    if bpixels == apixels:
        return ScreenshotDiffResult(
            ok=True,
            identical=True,
            width=bw,
            height=bh,
            total_pixels=total_pixels,
            differing_pixels=0,
            max_channel_diff=0,
            rmse=0.0,
            before_sha256=before_sha,
            after_sha256=after_sha,
            errors=[],
        )

    differing_pixels = 0
    max_diff = 0
    sq_sum = 0
    for off in range(0, len(bpixels), 3):
        dr = abs(bpixels[off] - apixels[off])
        dg = abs(bpixels[off + 1] - apixels[off + 1])
        db = abs(bpixels[off + 2] - apixels[off + 2])
        if dr or dg or db:
            differing_pixels += 1
            m = max(dr, dg, db)
            if m > max_diff:
                max_diff = m
            sq_sum += dr * dr + dg * dg + db * db

    rmse = math.sqrt(sq_sum / len(bpixels))
    errors.append(
        f"screenshots are not pixel-identical: {differing_pixels}/{total_pixels} pixels differ (max_diff={max_diff})"
    )
    return ScreenshotDiffResult(
        ok=False,
        identical=False,
        width=bw,
        height=bh,
        total_pixels=total_pixels,
        differing_pixels=differing_pixels,
        max_channel_diff=max_diff,
        rmse=round(rmse, 6),
        before_sha256=before_sha,
        after_sha256=after_sha,
        errors=errors,
    )


M0_GATE_ITEMS = (
    ("mesa_build_passed", "Mesa canary arm64 macOS cross-build"),
    ("gallium_tri_passed", "gallium_tri pass on Pi 5"),
    ("gpu_test_passed", "gpu_test pass on Pi 5"),
    ("desktop_pixel_identical", "Desktop screenshot pixel-identical to baseline"),
    ("compile_time_reported", "Before/after shader compile time measured"),
)


def read_pinned_sha(repo_root: Path) -> str:
    pin_path = repo_root / "malum-metal" / "drm-xnu" / "MESA_CANARY_SHA"
    return pin_path.read_text(encoding="utf-8").strip()


def evaluate_m0_gate(
    manifest: dict[str, object],
    *,
    expected_sha: str | None = None,
) -> GateEvaluationResult:
    mesa_sha = str(manifest.get("mesa_sha", "")).strip()
    not_done: list[dict[str, str]] = []
    completed: list[dict[str, str]] = []
    failures: list[dict[str, str]] = []

    if not validate_sha40(mesa_sha):
        failures.append({"item": "mesa_sha", "detail": f"invalid or floating Mesa SHA: {mesa_sha!r}"})
    elif expected_sha is not None:
        exp = expected_sha.strip()
        if not validate_sha40(exp):
            failures.append({"item": "expected_sha", "detail": f"invalid expected Mesa pin: {exp!r}"})
        elif mesa_sha != exp:
            failures.append(
                {
                    "item": "mesa_sha",
                    "detail": f"manifest mesa_sha {mesa_sha} does not match pinned MESA_CANARY_SHA {exp}",
                }
            )

    for key, label in M0_GATE_ITEMS:
        val = manifest.get(key)
        if val is True:
            completed.append({"item": key, "label": label, "detail": "PASS"})
        elif val is False:
            failures.append({"item": key, "detail": f"{label} FAILED"})
        else:
            reason = str(manifest.get(f"{key}_reason", "not run yet"))
            not_done.append({"item": key, "label": label, "reason": reason})

    if failures:
        status = "FAIL"
    elif not_done:
        status = "INCOMPLETE"
    else:
        status = "PASS"

    return GateEvaluationResult(
        status=status,
        mesa_sha=mesa_sha,
        not_done=not_done,
        completed=completed,
        failures=failures,
    )


def format_gate_markdown(result: GateEvaluationResult) -> str:
    lines = [
        f"# Milestone M0 Gate Report (`{result.status}`)",
        "",
        f"- **Mesa Canary SHA**: `{result.mesa_sha or '<unset>'}`",
        "",
        "## NOT DONE",
        "",
        "| Item | Gate | Reason |",
        "|---|---|---|",
    ]
    if result.not_done:
        for row in result.not_done:
            lines.append(f"| `{row['item']}` | {row['label']} | {row['reason']} |")
    else:
        lines.append("| *(none)* | All M0 gates executed | — |")

    if result.failures:
        lines.extend(["", "## FAILURES", "", "| Item | Detail |", "|---|---|"])
        for row in result.failures:
            lines.append(f"| `{row['item']}` | {row['detail']} |")

    lines.extend(["", "## COMPLETED", "", "| Item | Gate | Result |", "|---|---|---|"])
    if result.completed:
        for row in result.completed:
            lines.append(f"| `{row['item']}` | {row['label']} | {row['detail']} |")
    else:
        lines.append("| *(none)* | — | — |")

    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Milestone M0 GPU canary verification harness")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_pin = sub.add_parser("validate-pin", help="Validate MESA_CANARY_SHA, patches, and docs")
    p_pin.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parent.parent)
    p_pin.add_argument("--json", action="store_true")

    p_cmp = sub.add_parser("check-compile-budget", help="Compare before/after shader compile timings")
    p_cmp.add_argument("--before", type=Path, required=True)
    p_cmp.add_argument("--after", type=Path, required=True)
    p_cmp.add_argument("--max-stall-ms", type=float, default=None)
    p_cmp.add_argument("--max-regression-pct", type=float, default=5.0)
    p_cmp.add_argument("--json", action="store_true")

    p_scr = sub.add_parser("check-screenshots", help="Compare before/after PPM screenshots")
    p_scr.add_argument("--before", type=Path, required=True)
    p_scr.add_argument("--after", type=Path, required=True)
    p_scr.add_argument("--json", action="store_true")

    p_gate = sub.add_parser("check-gate", help="Evaluate M0 gate manifest")
    p_gate.add_argument("--manifest", type=Path, required=True)
    p_gate.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parent.parent)
    p_gate.add_argument("--expected-sha", type=str, default=None)
    p_gate.add_argument("--json", action="store_true")

    args = parser.parse_args(argv)

    if args.cmd == "validate-pin":
        res = validate_pin_tree(args.repo_root.resolve())
        if args.json:
            print(json.dumps(asdict(res), indent=2))
        else:
            if res.ok:
                print(f"[M0-PIN] PASS pin={res.pin} patches={res.patch_count}")
            else:
                for err in res.errors:
                    print(f"[M0-PIN] ERROR: {err}", file=sys.stderr)
        return 0 if res.ok else 1

    if args.cmd == "check-compile-budget":
        before = json.loads(args.before.read_text(encoding="utf-8"))
        after = json.loads(args.after.read_text(encoding="utf-8"))
        res = evaluate_compile_budget(
            before,
            after,
            max_stall_ms=args.max_stall_ms,
            max_regression_pct=args.max_regression_pct,
        )
        if args.json:
            print(json.dumps(asdict(res), indent=2))
        else:
            print(
                f"[M0-COMPILE] {'PASS' if res.ok else 'FAIL'} "
                f"before={res.before_total_ms}ms after={res.after_total_ms}ms "
                f"speedup={res.speedup}x max={res.max_after_shader}:{res.max_after_ms}ms"
            )
            for err in res.errors:
                print(f"  - {err}", file=sys.stderr)
        return 0 if res.ok else 1

    if args.cmd == "check-screenshots":
        res = compare_ppm_screenshots(args.before, args.after)
        if args.json:
            print(json.dumps(asdict(res), indent=2))
        else:
            print(
                f"[M0-SCREENSHOT] {'PASS' if res.ok else 'FAIL'} "
                f"{res.width}x{res.height} diff_px={res.differing_pixels} max_diff={res.max_channel_diff}"
            )
            for err in res.errors:
                print(f"  - {err}", file=sys.stderr)
        return 0 if res.ok else 1

    if args.cmd == "check-gate":
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
        expected_sha = args.expected_sha
        if expected_sha is None:
            try:
                expected_sha = read_pinned_sha(args.repo_root.resolve())
            except OSError as exc:
                print(f"[M0-GATE] ERROR: failed to read MESA_CANARY_SHA: {exc}", file=sys.stderr)
                return 1
        res = evaluate_m0_gate(manifest, expected_sha=expected_sha)
        if args.json:
            print(json.dumps(asdict(res), indent=2))
        else:
            print(format_gate_markdown(res), end="")
        return 0 if res.status == "PASS" else 1

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
