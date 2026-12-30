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

struct host_net_mem {
    uint64_t base_pa;
    uint8_t *bufs;
    uint32_t count;
};

static const volatile uint8_t *host_pa_to_ptr(uint64_t pa, void *ctx) {
    const struct host_net_mem *m = (const struct host_net_mem *)ctx;
    if (pa < m->base_pa) return NULL;
    const uint64_t off = pa - m->base_pa;
    if (off >= (uint64_t)m->count * SLEEP_NET_BUF_SIZE) return NULL;
    return m->bufs + off;
}

static void fill_magic_frame(uint8_t *dst, const uint8_t mac[6], int udp) {
    memset(dst, 0xff, 6);
    memset(dst + 6, 0x02, 6);
    if (!udp) {
        dst[12] = 0x08u;
        dst[13] = 0x42u;
        memset(dst + 14, 0xff, 6);
        for (uint32_t r = 0u; r < 16u; ++r) memcpy(dst + 20u + r * 6u, mac, 6);
    } else {
        dst[12] = 0x08u;
        dst[13] = 0x00u;
        memset(dst + 14, 0x45, 28);
        memset(dst + 42, 0xff, 6);
        for (uint32_t r = 0u; r < 16u; ++r) memcpy(dst + 48u + r * 6u, mac, 6);
    }
}

static void test_wake_net(void) {
    const uint64_t ram_start = 0x40000000ULL, ram_end = 0x400000000ULL;
    const uint64_t dma_mask  = 0x1000000000ULL;
    const uint8_t mac[6]     = {0x02u, 0x4du, 0x61u, 0x6cu, 0x75u, 0x6du};
    const uint8_t other[6]   = {0x02u, 0x4du, 0x61u, 0x6cu, 0x75u, 0x6eu};
    const uint8_t mcast[6]   = {0x01u, 0x00u, 0x5eu, 0x00u, 0x00u, 0x01u};
    const uint8_t zero[6]    = {0, 0, 0, 0, 0, 0};

    struct sleep_net_cfg cfg;
    sleep_net_init(&cfg);
    assert(!cfg.enabled);

    const uint64_t ring_pa = 0x48000000ULL;
    const uint64_t ok_cfg  = sleep_net_pack_cfg(16u, 2u);
    const uint64_t ok_mac  = sleep_net_pack_mac(mac);

    /* Reject malformed configs without enabling. */
    assert(sleep_net_set(&cfg, ring_pa + 4ULL, ok_cfg, ok_mac, dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ring_pa, 0ULL, ok_mac, dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ring_pa, sleep_net_pack_cfg(513u, 2u), ok_mac, dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ring_pa, ok_cfg | (1ULL << 18), ok_mac, dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ring_pa, ok_cfg, ok_mac | (1ULL << 48), dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ring_pa, ok_cfg, sleep_net_pack_mac(mcast), dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ring_pa, ok_cfg, sleep_net_pack_mac(zero), dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ram_start - 16ULL, ok_cfg, ok_mac, dma_mask, ram_start, ram_end) == -2);
    assert(sleep_net_set(&cfg, ram_end - 16ULL, ok_cfg, ok_mac, dma_mask, ram_start, ram_end) == -2);
    assert(!cfg.enabled);

    /* Valid arm + disarm. */
    assert(sleep_net_set(&cfg, ring_pa, ok_cfg, ok_mac, dma_mask, ram_start, ram_end) == 0);
    assert(cfg.enabled && cfg.ring_len == 16u && cfg.rbof == 2u && cfg.dma_mask == dma_mask);
    assert(memcmp(cfg.mac, mac, 6) == 0);
    assert(sleep_net_set(&cfg, 0ULL, 0ULL, 0ULL, 0ULL, ram_start, ram_end) == 0);
    assert(!cfg.enabled);

    /* Re-arm for ring-walk tests. */
    assert(sleep_net_set(&cfg, ring_pa, ok_cfg, ok_mac, dma_mask, ram_start, ram_end) == 0);
    uint32_t ring[16 * 4];
    uint32_t base_addr[16];
    uint32_t base_addrh[16];
    static uint8_t bufs[16 * SLEEP_NET_BUF_SIZE];
    memset(bufs, 0, sizeof(bufs));
    const uint64_t buf_base = 0x50000000ULL;
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint64_t dma = (buf_base + (uint64_t)i * SLEEP_NET_BUF_SIZE) | dma_mask;
        base_addr[i]       = ((uint32_t)dma & ~3u) | (i == 15u ? 2u : 0u);
        base_addrh[i]      = (uint32_t)(dma >> 32);
        ring[i * 4 + 0]    = base_addr[i];
        ring[i * 4 + 1]    = 0u;
        ring[i * 4 + 2]    = base_addrh[i];
        ring[i * 4 + 3]    = 0u;
    }
    struct host_net_mem mem = {buf_base, bufs, 16u};
    struct sleep_net_state st;
    sleep_net_state_init(&st);

    /* Empty ring does not wake and stays unsynced. */
    assert(sleep_net_poll_ring(&cfg, &st, ring, ram_start, ram_end, host_pa_to_ptr, &mem) == 0);
    assert(!st.synced);

    /* Wrapped initial run at slots 14, 15, 0, 1: EL2 must find start slot 14 itself. */
    /* Slot 14: magic packet for another MAC -> no wake, re-armed. */
    fill_magic_frame(bufs + 14 * SLEEP_NET_BUF_SIZE + 2u, other, 0);
    ring[14 * 4 + 1] = SLEEP_NET_RX_WHOLE | (14u + WOL_PACKET_BYTES);
    ring[14 * 4 + 0] |= SLEEP_NET_RX_USED;

    /* Slot 15 (wrap slot): fragmented (SOF without EOF) -> skipped and re-armed with WRAP kept. */
    fill_magic_frame(bufs + 15 * SLEEP_NET_BUF_SIZE + 2u, mac, 0);
    ring[15 * 4 + 1] = SLEEP_NET_RX_SOF | (14u + WOL_PACKET_BYTES);
    ring[15 * 4 + 0] |= SLEEP_NET_RX_USED;

    /* Slot 0: out-of-RAM buffer PA -> skipped without dereference and re-armed. */
    ring[0 * 4 + 0] = 0x1000u | SLEEP_NET_RX_USED;
    ring[0 * 4 + 1] = SLEEP_NET_RX_WHOLE | (14u + WOL_PACKET_BYTES);
    ring[0 * 4 + 2] = (uint32_t)(dma_mask >> 32);

    /* Slot 1: too short (115 bytes) -> skipped and re-armed. */
    ring[1 * 4 + 1] = SLEEP_NET_RX_WHOLE | (14u + WOL_PACKET_BYTES - 1u);
    ring[1 * 4 + 0] |= SLEEP_NET_RX_USED;

    assert(sleep_net_poll_ring(&cfg, &st, ring, ram_start, ram_end, host_pa_to_ptr, &mem) == 0);
    assert(st.synced && st.head == 2u);
    assert(ring[14 * 4 + 0] == base_addr[14] && ring[14 * 4 + 1] == 0u && ring[14 * 4 + 2] == base_addrh[14]);
    assert(ring[15 * 4 + 0] == base_addr[15] && (ring[15 * 4 + 0] & 2u) == 2u && ring[15 * 4 + 1] == 0u);
    assert((ring[0 * 4 + 0] & SLEEP_NET_RX_USED) == 0u && ring[0 * 4 + 1] == 0u);
    assert(ring[1 * 4 + 0] == base_addr[1] && ring[1 * 4 + 1] == 0u);

    /* Restore slot 0's valid buffer PA for the multi-wrap flood test. */
    ring[0 * 4 + 0] = base_addr[0];
    ring[0 * 4 + 2] = base_addrh[0];

    /* Feed 40 non-matching frames (> 2x ring size of 16) in varying batches, then a magic packet. */
    uint32_t mac_pos = 2u;
    const uint32_t batches[] = {1u, 3u, 7u, 16u, 5u, 8u};
    for (uint32_t b = 0u; b < sizeof(batches) / sizeof(batches[0]); ++b) {
        for (uint32_t k = 0u; k < batches[b]; ++k) {
            assert((ring[mac_pos * 4 + 0] & SLEEP_NET_RX_USED) == 0u);
            fill_magic_frame(bufs + mac_pos * SLEEP_NET_BUF_SIZE + 2u, other, (int)(k & 1u));
            ring[mac_pos * 4 + 1] = SLEEP_NET_RX_WHOLE | (42u + WOL_PACKET_BYTES);
            ring[mac_pos * 4 + 0] |= SLEEP_NET_RX_USED;
            mac_pos = (mac_pos + 1u) % 16u;
        }
        assert(sleep_net_poll_ring(&cfg, &st, ring, ram_start, ram_end, host_pa_to_ptr, &mem) == 0);
        assert(st.head == mac_pos);
        for (uint32_t i = 0u; i < 16u; ++i) {
            assert(ring[i * 4 + 0] == base_addr[i] && ring[i * 4 + 1] == 0u && ring[i * 4 + 2] == base_addrh[i]);
        }
    }

    /* Next frame is a UDP magic packet for our MAC -> wakes! */
    fill_magic_frame(bufs + mac_pos * SLEEP_NET_BUF_SIZE + 2u, mac, 1);
    ring[mac_pos * 4 + 1] = SLEEP_NET_RX_WHOLE | (42u + WOL_PACKET_BYTES);
    ring[mac_pos * 4 + 0] |= SLEEP_NET_RX_USED;
    assert(sleep_net_poll_ring(&cfg, &st, ring, ram_start, ram_end, host_pa_to_ptr, &mem) == 1);

    /* Full ring (all 16 slots USED=1) at initial sync: starts at 0, re-arms all 16, and stays unsynced
     * so a subsequent frame at a non-zero hardware RX pointer is still found. */
    sleep_net_state_init(&st);
    for (uint32_t i = 0u; i < 16u; ++i) {
        fill_magic_frame(bufs + i * SLEEP_NET_BUF_SIZE + 2u, other, 0);
        ring[i * 4 + 1] = SLEEP_NET_RX_WHOLE | (14u + WOL_PACKET_BYTES);
        ring[i * 4 + 0] = base_addr[i] | SLEEP_NET_RX_USED;
    }
    assert(sleep_net_poll_ring(&cfg, &st, ring, ram_start, ram_end, host_pa_to_ptr, &mem) == 0);
    assert(!st.synced && st.head == 0u);
    for (uint32_t i = 0u; i < 16u; ++i) {
        assert(ring[i * 4 + 0] == base_addr[i] && ring[i * 4 + 1] == 0u);
    }

    /* Hardware RX pointer was in the middle of the ring (slot 7): a magic packet there must wake. */
    fill_magic_frame(bufs + 7u * SLEEP_NET_BUF_SIZE + 2u, mac, 0);
    ring[7 * 4 + 1] = SLEEP_NET_RX_WHOLE | (14u + WOL_PACKET_BYTES);
    ring[7 * 4 + 0] = base_addr[7] | SLEEP_NET_RX_USED;
    assert(sleep_net_poll_ring(&cfg, &st, ring, ram_start, ram_end, host_pa_to_ptr, &mem) == 1);
    assert(st.synced && st.head == 7u);
}

int main(void) {
    test_kind_and_watchdog();
    test_spis_and_sgis();
    test_button();
    test_deadline_and_dt_addr();
    test_dt_rename();
    test_wake_net();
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

    def test_low_power(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "sleep_power_host"
            subprocess.run(
                [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", *XLATE.includes,
                 str(TESTS / "sleep_power_host.c"), "-o", str(exe)],
                check=True,
            )
            res = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertIn("sleep_power_host: PASS", res.stdout, res.stderr)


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
                "-DSLEEP_MBOX_PA=0x48290010ULL",
                "-DSLEEP_MBOX_BUF_PA=0x48290040ULL",
                "-DSLEEP_FAN_PWM_PA=0x48290140ULL",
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
        self.assertEqual(out.count("[EL2 sleep] suspend"), 6, out)
        self.assertIn("[EL2 sleep] woken: time", out)
        self.assertIn("[EL2 sleep] woken: interrupt 40", out)
        self.assertIn("[EL2 sleep] woken: network", out)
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
