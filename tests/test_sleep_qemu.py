# SPDX-License-Identifier: MIT
"""EL2 sleep/wake tests: host unit tests of malum_sleep.h and 4-core QEMU virt tests of malum_el2.c."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
XLATE = source_tree.XLATE
AARCH64_CC = "aarch64-linux-gnu-gcc"
QEMU = "qemu-system-aarch64"

LINK_LD = """
ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *(.text.boot) *malum_el2*.o(.text* .rodata*) }
  .data : { *malum_el2*.o(.data*) }
  .bss (NOLOAD) : ALIGN(16) { __bss_start = .; *malum_el2*.o(.bss* COMMON) . = ALIGN(16); __bss_end = .; }
  . = 0x44000000;
  .payload : { *(.payload) *(.text* .rodata* .data*) }
  .payload_bss : { *(.bss*) *(.payload_bss) }
  . = 0x48280000;
  .boot_args : { *(.boot_args) }
  . = 0x48290000;
  .fake_hw : { *(.fake_hw) }
  . = 0x482a0000;
  .fake_dt : { *(.fake_dt) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
"""

AARCH64_CFLAGS = [
    "-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror",
    "-mcpu=cortex-a76", "-mgeneral-regs-only", "-mstrict-align", "-fno-pic", "-fno-stack-protector",
]

HOST_TEST_C = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "malum_sleep.h"

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t add_prop(uint8_t *buf, uint32_t pos, const char *name, const void *val,
                         uint32_t len, uint32_t flags) {
    memset(buf + pos, 0, 32);
    strncpy((char *)(buf + pos), name, 32);
    put_le32(buf + pos + 32, len | flags);
    pos += 36;
    if (len) memcpy(buf + pos, val, len);
    uint32_t padded = (len + 3u) & ~3u;
    if (padded > len) memset(buf + pos + len, 0, padded - len);
    return pos + padded;
}

static void test_kind_and_watchdog(void) {
    assert(sleep_choose_kind(0) == SLEEP_KIND_NONE);
    assert(sleep_choose_kind(1) == SLEEP_KIND_LIGHT);

    assert(!sleep_wdog_is_armed(0x00u));
    assert(!sleep_wdog_is_armed(0x10u));
    assert(sleep_wdog_is_armed(0x20u));
    assert(sleep_wdog_is_armed(0x5a000020u));
    assert(!sleep_wdog_is_armed(0x30u));
    assert(!sleep_wdog_is_armed(0xffffffffu));
}

static void test_spis_and_sgis(void) {
    uint32_t wake[SLEEP_SPI_WORDS];
    memset(wake, 0, sizeof(wake));
    assert(sleep_spi_set(wake, 0, 1) == -2);
    assert(sleep_spi_set(wake, 31, 1) == -2);
    assert(sleep_spi_set(wake, 512, 1) == -2);
    assert(sleep_spi_set(wake, 32, 1) == 0);
    assert(sleep_spi_set(wake, 276, 1) == 0);
    assert(sleep_spi_set(wake, 511, 1) == 0);

    uint32_t gicd[0x1000 / 4];
    memset(gicd, 0, sizeof(gicd));
    /* Word 0 (SGI/PPI) and non-wake SPI 40 must never wake. */
    gicd[SLEEP_GICD_ISPENDR + 0] = 0xffffffffu;
    gicd[SLEEP_GICD_ISPENDR + 40 / 32] = 1u << (40 % 32);
    assert(sleep_wake_spi(gicd, wake) == 0u);

    gicd[SLEEP_GICD_ISPENDR + 511 / 32] |= 1u << (511 % 32);
    assert(sleep_wake_spi(gicd, wake) == 511u);
    gicd[SLEEP_GICD_ISPENDR + 276 / 32] |= 1u << (276 % 32);
    assert(sleep_wake_spi(gicd, wake) == 276u);

    assert(sleep_spi_set(wake, 276, 0) == 0);
    assert(sleep_wake_spi(gicd, wake) == 511u);
    assert(sleep_spi_set(wake, 511, 0) == 0);
    assert(sleep_wake_spi(gicd, wake) == 0u);

    sleep_drop_sgis(gicd);
    for (uint32_t i = 0; i < 4u; ++i) {
        assert(gicd[SLEEP_GICD_CPENDSGIR + i] == 0xffffffffu);
    }
}

static void test_button(void) {
    assert(sleep_button_pressed(0u));
    assert(!sleep_button_pressed(SLEEP_GPIO_PWR_BIT));
    assert(!sleep_button_pressed(0xffffffffu));

    const uint64_t hz = 24000000ULL;
    const uint64_t ms = hz / 1000ULL;
    struct sleep_button b;
    sleep_button_init(&b);

    /* Held from before sleep: stays held for 500 ms -> never wakes. */
    for (uint64_t t = 0; t <= 500; t += 5) {
        assert(!sleep_button_step(&b, 1, t * ms, hz));
    }
    assert(!b.armed);

    /* Released for only 45 ms, then bounced pressed -> still not armed. */
    assert(!sleep_button_step(&b, 0, 505 * ms, hz));
    assert(!sleep_button_step(&b, 0, 550 * ms, hz));
    assert(!b.armed);
    assert(!sleep_button_step(&b, 1, 555 * ms, hz));
    assert(!b.armed);

    /* Continuous 50 ms release -> arms. */
    assert(!sleep_button_step(&b, 0, 560 * ms, hz));
    assert(!sleep_button_step(&b, 0, 609 * ms, hz));
    assert(!b.armed);
    assert(!sleep_button_step(&b, 0, 610 * ms, hz));
    assert(b.armed);

    /* Short 19 ms press glitch -> does not wake. */
    assert(!sleep_button_step(&b, 1, 620 * ms, hz));
    assert(!sleep_button_step(&b, 1, 639 * ms, hz));
    assert(!sleep_button_step(&b, 0, 640 * ms, hz));

    /* Real 20 ms press -> wakes on the 20 ms boundary. */
    assert(!sleep_button_step(&b, 1, 650 * ms, hz));
    assert(!sleep_button_step(&b, 1, 669 * ms, hz));
    assert(sleep_button_step(&b, 1, 670 * ms, hz) == 1);

    /* Edge cases: hz == 0 and backwards timestamp. */
    sleep_button_init(&b);
    assert(!sleep_button_step(&b, 0, 100 * ms, 0ULL));
    assert(!sleep_button_step(&b, 0, 100 * ms, hz));
    assert(!sleep_button_step(&b, 0, 50 * ms, hz));
    assert(!b.armed);
}

static void test_deadline_and_dt_addr(void) {
    assert(!sleep_deadline_reached(0ULL, 0ULL));
    assert(!sleep_deadline_reached(0ULL, 999ULL));
    assert(!sleep_deadline_reached(100ULL, 99ULL));
    assert(sleep_deadline_reached(100ULL, 100ULL));
    assert(sleep_deadline_reached(100ULL, 101ULL));

    uint64_t pa = 0;
    assert(sleep_dt_phys_addr(0xfffffe0007000000ULL, 0x43004000ULL, 0xfffffe000c280000ULL,
                              4096u, 0x40000000ULL, 0x400000000ULL, &pa));
    assert(pa == 0x48284000ULL);
    assert(!sleep_dt_phys_addr(0xfffffe0007000000ULL, 0x43004000ULL, 0xfffffe0006ffffffULL,
                               4096u, 0x40000000ULL, 0x400000000ULL, &pa));
    assert(!sleep_dt_phys_addr(0xfffffe0007000000ULL, 0x43004000ULL, 0xfffffe000c280000ULL,
                               4u, 0x40000000ULL, 0x400000000ULL, &pa));
    assert(!sleep_dt_phys_addr(0xfffffe0007000000ULL, 0x43004000ULL, 0xfffffe000c280000ULL,
                               (16u << 20) + 1u, 0x40000000ULL, 0x400000000ULL, &pa));
}

static void test_dt_rename(void) {
    uint8_t dt[512];
    memset(dt, 0, sizeof(dt));
    uint32_t pos = 0;
    /* Root: 1 prop, 2 children */
    put_le32(dt + pos, 1u);
    put_le32(dt + pos + 4, 2u);
    pos += 8;
    pos = add_prop(dt, pos, "name", "device-tree", 12, 0);
    /* Child 0: placeholder property */
    put_le32(dt + pos, 1u);
    put_le32(dt + pos + 4, 0u);
    pos += 8;
    uint32_t ph_val = 0x12345678u;
    pos = add_prop(dt, pos, "ph", &ph_val, 4, 0x80000000u);
    /* Child 1 (defaults): name + sleep-disabled */
    put_le32(dt + pos, 2u);
    put_le32(dt + pos + 4, 0u);
    pos += 8;
    pos = add_prop(dt, pos, "name", "defaults", 9, 0);
    uint32_t sd_off = pos;
    uint32_t zero = 0;
    pos = add_prop(dt, pos, "sleep-disabled", &zero, 4, 0);

    /* Truncated tree must fail WITHOUT modifying sleep-disabled. */
    uint8_t bad[512];
    memcpy(bad, dt, pos);
    assert(sleep_dt_rename_disabled(bad, pos - 4) == SLEEP_DT_NOT_FOUND);
    assert(memcmp(bad + sd_off, "sleep-disabled\0", 15) == 0);

    /* Valid tree: renames once, then reports already done. */
    assert(sleep_dt_rename_disabled(dt, pos) == SLEEP_DT_RENAMED);
    assert(memcmp(dt + sd_off, "sleep-disabled~\0", 16) == 0);
    for (uint32_t i = 15; i < 32; ++i) assert(dt[sd_off + i] == 0u);
    assert(sleep_dt_rename_disabled(dt, pos) == SLEEP_DT_ALREADY);

    /* Valid tree with no sleep-disabled property -> NOT_FOUND. */
    uint8_t empty[128];
    memset(empty, 0, sizeof(empty));
    put_le32(empty, 1u);
    put_le32(empty + 4, 0u);
    uint32_t epos = add_prop(empty, 8, "name", "device-tree", 12, 0);
    assert(sleep_dt_rename_disabled(empty, epos) == SLEEP_DT_NOT_FOUND);
}

int main(void) {
    test_kind_and_watchdog();
    test_spis_and_sgis();
    test_button();
    test_deadline_and_dt_addr();
    test_dt_rename();
    printf("sleep_host: PASS\n");
    return 0;
}
"""


class TestSleepHost(unittest.TestCase):
    def test_pure_logic(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            src = tmp / "sleep_host.c"
            exe = tmp / "sleep_host"
            src.write_text(HOST_TEST_C)
            subprocess.run(
                [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *XLATE.includes, str(src), "-o", str(exe)],
                check=True,
            )
            res = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
            self.assertIn("sleep_host: PASS", res.stdout)


@unittest.skipUnless(shutil.which(AARCH64_CC) and shutil.which(QEMU), f"needs {AARCH64_CC} and {QEMU}")
class TestEl2SleepQemu(unittest.TestCase):
    def boot(self, cmdline: str, expect_sleep: int) -> str:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            (tmp / "link.ld").write_text(LINK_LD)
            el2_defs = [
                "-DTARGET_PI5",
                "-DMALUM_UART_BASE=0x09000000ULL",
                "-DGICD_BASE=0x08000000ULL",
                "-DGICC_BASE=0x08010000ULL",
                "-DPANIC_NOTE_PA=0x400f0000ULL",
                "-DMALUM_PSCI_AFF_SHIFT=0",
                "-DKERNEL_ENTRY_PA=0x44000000ULL",
                "-DSLEEP_GPIO_DATA_PA=0x48290000ULL",
                "-DSLEEP_WDOG_RSTC_PA=0x48290004ULL",
                "-DSLEEP_WDOG_PA=0x48290008ULL",
            ]
            payload_defs = [f'-DCMDLINE="{cmdline}"', f"-DEXPECT_SLEEP={expect_sleep}",
                            f"-DEXPECT_REFUSE={int('malum_sleep=0' in cmdline)}"]
            jobs = [
                (XLATE / "malum_el2.c", el2_defs),
                (XLATE / "malum_el2.S", el2_defs),
                (TESTS / "sleep_qemu.c", payload_defs),
            ]
            objects = []
            for i, (src, defines) in enumerate(jobs):
                obj = str(tmp / (f"malum_el2_{i}.o" if i < 2 else "payload.o"))
                objects.append(obj)
                subprocess.run(
                    [AARCH64_CC, *AARCH64_CFLAGS, *defines, *XLATE.includes, "-c", str(src), "-o", obj],
                    check=True,
                )
            elf = tmp / "sleep_qemu.elf"
            subprocess.run(
                [
                    AARCH64_CC, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none",
                    "-Wl,--no-warn-rwx-segments", f"-Wl,-T,{tmp / 'link.ld'}", *objects, "-o", str(elf),
                ],
                check=True,
            )
            res = subprocess.run(
                [
                    QEMU, "-M", "virt,gic-version=2,virtualization=on",
                    "-cpu", "cortex-a76,cntfrq=24000000", "-smp", "4", "-m", "512",
                    "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
                    "-kernel", str(elf),
                ],
                stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120,
            )
            self.assertIn("sleep_qemu: PASS", res.stdout, res.stdout + res.stderr)
            return res.stdout

    def test_sleep_enabled(self) -> None:
        out = self.boot("serial=3 -v", 1)
        self.assertEqual(out.count("[EL2 sleep] suspend"), 2, out)
        self.assertIn("[EL2 sleep] woken: time", out)
        self.assertIn("[EL2 sleep] woken: interrupt 40", out)
        # el2_choose_irq_mode must run only once per core, never again on wake.
        self.assertEqual(out.count("[EL2 IRQ] cpu="), 4, out)

    def test_malum_sleep_0_refuses(self) -> None:
        out = self.boot("serial=3 malum_sleep=0 -v", 0)
        self.assertNotIn("[EL2 sleep]", out)

    def test_never_asked(self) -> None:
        out = self.boot("serial=3 -v", 0)
        self.assertNotIn("[EL2 sleep]", out)
        self.assertEqual(out.count("[EL2 IRQ] cpu="), 4, out)


if __name__ == "__main__":
    unittest.main()
