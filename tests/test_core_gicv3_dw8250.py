#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Deterministic host tests for generic core/kernel DW-8250 UART, 16-bit MPIDR, and GICv3 NS hooks."""
from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "core/kernel"))

import inject_el1_shim as inj  # noqa: E402


def _make_synthetic_kc() -> bytearray:
    """Create a minimal synthetic buffer covering every inject_el1_shim.py patch VA."""
    max_va = max(
        inj.PE_VA + 16,
        inj.IAR_VA + 32,
        inj.EOIR_VA + 16,
        inj.IRQ_VA + 16,
        inj.INIT_DIST_VA + 16,
        inj.INIT_CPU_VA + 16,
        inj.HOOK_VA + inj.HOOK_SLOTS * 4,
        inj.SLEH_FIQ_RTCPOP_VA + len(inj.SLEH_FIQ_RTCPOP_ORIG) * 4,
        inj.LOW_RESET_MPIDR_VA + len(inj.LOW_RESET_MPIDR_ORIG) * 4,
        max(va + len(orig) * 4 for va, orig, _ in inj.PL011_UART_HOOKS),
        inj.SHIM_VA + inj.SHIM_REGION,
    )
    kc = bytearray(inj.off(max_va) + 64)
    inj.wr32(kc, inj.PE_VA, inj.PE_ORIG)
    inj.wr32(kc, inj.IAR_VA, inj.IAR_ORIG)
    inj.wr32(kc, inj.EOIR_VA, inj.EOIR_ORIG)
    inj.wr32(kc, inj.IRQ_VA, inj.IRQ_ORIG)
    for i, w in enumerate(inj.SLEH_FIQ_RTCPOP_ORIG):
        inj.wr32(kc, inj.SLEH_FIQ_RTCPOP_VA + i * 4, w)
    for va, orig, _ in inj.PL011_UART_HOOKS:
        for i, w in enumerate(orig):
            inj.wr32(kc, va + i * 4, w)
    for i, w in enumerate(inj.LOW_RESET_MPIDR_ORIG):
        inj.wr32(kc, inj.LOW_RESET_MPIDR_VA + i * 4, w)
    return kc


class CoreGicv3Dw8250Tests(unittest.TestCase):
    def test_gicv3_ns_dispatch_host_c_debug_and_release(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"gicv3_ns_{tag}"
                subprocess.run(
                    [
                        "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                        f"-I{ROOT / 'core/kernel'}",
                        str(ROOT / "tests/gicv3_ns_host_test.c"),
                        "-o", str(exe),
                    ],
                    check=True,
                )
                subprocess.run([str(exe)], check=True)

    def test_compile_shim_exports_opt_in_symbols_and_install_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            shim, syms = inj.compile_shim(Path(td))
        for sym in (
            "malum_gicv2_pe_fiq_init",
            "malum_gicv2_sleh_irq_hook",
            "malum_gicv3_ns_pe_fiq_init",
            "malum_gicv3_ns_sleh_irq_hook",
            "malum_dw8250_init",
            "malum_dw8250_tr0",
            "malum_dw8250_td0",
            "malum_dw8250_rr0",
            "malum_dw8250_rd0",
        ):
            self.assertIn(sym, syms)
            self.assertGreaterEqual(syms[sym], inj.SHIM_VA)
            self.assertLess(syms[sym], inj.SHIM_VA + inj.SHIM_REGION)

        # Default install (gicv3_ns=False) routes pe_fiq_init and sleh_irq to the untouched GICv2 path.
        kc_v2 = _make_synthetic_kc()
        inj.check_fresh(kc_v2)
        inj.install(kc_v2, shim, syms, gicv3_ns=False)
        tramp = (inj.SHIM_VA + len(shim) + 63) & ~63
        self.assertEqual(inj.branch_target(tramp, inj.rd32(kc_v2, tramp)), syms["malum_gicv2_pe_fiq_init"])
        irq_t = tramp + 3 * inj.TRAMP_STRIDE
        self.assertEqual(inj.branch_target(irq_t, inj.rd32(kc_v2, irq_t)), syms["malum_gicv2_sleh_irq_hook"])

        # Opt-in --gicv3-ns routes pe_fiq_init and sleh_irq to the Non-Secure GICv3 hooks.
        kc_v3 = _make_synthetic_kc()
        inj.install(kc_v3, shim, syms, gicv3_ns=True)
        self.assertEqual(inj.branch_target(tramp, inj.rd32(kc_v3, tramp)), syms["malum_gicv3_ns_pe_fiq_init"])
        self.assertEqual(inj.branch_target(irq_t, inj.rd32(kc_v3, irq_t)), syms["malum_gicv3_ns_sleh_irq_hook"])

    def test_dw8250_uart_hooks_apply_reinject_restore_and_reject(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            _, syms = inj.compile_shim(Path(td))
        kc = _make_synthetic_kc()

        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="pl011"), 0)
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250"), 5)
        for va, _, sym in inj.PL011_UART_HOOKS:
            self.assertEqual(inj.branch_target(va, inj.rd32(kc, va)), syms[sym])

        # Idempotent reinject succeeds; fresh inject on already-patched sites is rejected.
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250", allow_already_patched=True), 5)
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250", allow_already_patched=False)

        # Restoring pl011 restores all 5 original instructions.
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="pl011", allow_already_patched=True), 0)
        for va, orig, _ in inj.PL011_UART_HOOKS:
            got = struct.unpack_from(f"<{len(orig)}I", kc, inj.off(va))
            self.assertEqual(got, orig)

        # Corrupted site fails loudly without modifying other sites.
        inj.wr32(kc, inj.PL011_UART_HOOKS[2][0] + 4, 0xD503201F)
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250")
        self.assertEqual(inj.rd32(kc, inj.PL011_UART_HOOKS[0][0]), inj.PL011_UART_HOOKS[0][1][0])

    def test_low_reset_mpidr_mask_apply_restore_and_reject(self) -> None:
        kc = _make_synthetic_kc()
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False))
        self.assertTrue(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True))
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 4), inj.LOW_RESET_MPIDR_16BIT_INSN)
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False, allow_already_patched=True))
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 4), inj.LOW_RESET_MPIDR_ORIG[1])

        inj.wr32(kc, inj.LOW_RESET_MPIDR_VA, 0xD503201F)
        with self.assertRaises(RuntimeError):
            inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True)


if __name__ == "__main__":
    unittest.main()
