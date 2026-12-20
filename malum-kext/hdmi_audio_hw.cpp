// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* BCM2712 HDMI audio hardware side: DVP clock gate, MAI, ACR, InfoFrame packet RAM, DMA40
 * channel, IEC 60958 sample ring, sink/link state machine, and the five public interface
 * functions (spec sections 3-12, 14, 15). Pure computations live in hdmi_audio_calc.hpp. */

#include <stddef.h>
#include <stdint.h>

#include "hdmi_audio_bcm2712.hpp"
#include "hdmi_audio_calc.hpp"
#include "hdmi_audio_internal.hpp"
#include "firmware_fdt.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::hdmi_audio {

namespace {

/* ------------------------------------------------------------------ */
/* File-scope driver state. All POD; nothing is heap-allocated here.    */
/* ------------------------------------------------------------------ */

struct boot_sink {
    uint32_t state; /* atomic sink state word (spec 12.3) */
    uint32_t port;
    uint32_t hvs;
    uint32_t rate_mask;
    uint8_t edid[kBootEdidMax];
    uint32_t edid_len;
    char monitor[kMonitorNameMax];
};

boot_sink g_sink = {};

struct mmio_blocks {
    MmioRegion dvp;    /* spec 4.1: DVP clock & reset */
    MmioRegion hd;     /* spec 4.1: HD / MAI shared block */
    MmioRegion hdmi;   /* spec 4.1: HDMI core */
    MmioRegion phy;    /* spec 5.5: HDMI TX PHY */
    MmioRegion rm;     /* spec 5.6: rate manager */
    MmioRegion packet; /* spec 5.4: packet RAM */
    MmioRegion dma;    /* spec 5.7: DMA40 controller */
};

mmio_blocks g_mmio = {};
platform::UncachedDmaRegion g_ring = {};

struct hw_state {
    bool prepared = false;
    bool dma_stuck = false;
    bool owned = false; /* MAI + DMA ownership while a stream runs */
    uint32_t port = 0;
    uint32_t hvs = 0x53;
    uint32_t dreq = 0;
    uint32_t cs_flags = 0;
    const char *compatible = nullptr;
    uint64_t fifo_phys = 0;
    uint64_t ring_phys = 0;
    uint64_t cb_phys = 0;
    /* Stream-start snapshots (spec 11.3, 12.3): live values are compared against these on
     * every start checkpoint and watchdog tick. */
    uint32_t snap_state = 0;
    uint32_t snap_rm_offset = 0;
    uint32_t snap_vcodiv = 0;
    bool snap_dvp_ungated = false; /* the driver itself opened the DVP audio clock gate */
    bool snap_infoframe_taken = false;
    bool snap_infoframe_was_enabled = false;
    uint32_t saved_infoframe_words[kPacketSlotWords] = {};
    uint32_t stream_rate = 0;
    uint8_t stream_fs_code = 0;
};

hw_state g_hw = {};

bool mem_equal(const uint8_t *a, const uint8_t *b, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

/* Spec 5.3/9.1: DMA40 channel 10 register access via the controller mapping. */
uint32_t dma_rd(uint32_t off) noexcept {
    return g_mmio.dma.rd32(kDmaChannel10Offset + off);
}
void dma_wr(uint32_t off, uint32_t val) noexcept {
    g_mmio.dma.wr32(kDmaChannel10Offset + off, val);
}

/* Spec 4.1/5.2: every HDMI_MAI_* access goes through the active port's MAI window.
 * calc::mai_reg_addr returns the full physical address (block base + window offset + the
 * register's 5.2 offset); the hd MmioRegion is mapped at the block base, so the region
 * offset is the address minus the block base. */
uint32_t mai_rd(uint32_t reg) noexcept {
    return g_mmio.hd.rd32(static_cast<uint32_t>(calc::mai_reg_addr(g_hw.port, reg) - kHdMaiBase));
}
void mai_wr(uint32_t reg, uint32_t val) noexcept {
    g_mmio.hd.wr32(static_cast<uint32_t>(calc::mai_reg_addr(g_hw.port, reg) - kHdMaiBase), val);
}

/* Spec 9.2: a DMA40 channel is idle iff CB == 0 and (CS & (ACTIVE|TRANSACTIONS|ERR)) == 0. */
bool dma_idle() noexcept {
    const uint32_t cb = dma_rd(kDmaCb);
    const uint32_t cs = dma_rd(kDmaCs);
    return cb == 0u && (cs & (kDmaCsActive | kDmaCsTransactions | kDmaCsErr)) == 0u;
}

/* Spec 12.2 condition 1: sink state word says ready and not invalidated. */
bool sink_ready_now() noexcept {
    const uint32_t s = __atomic_load_n(&g_sink.state, __ATOMIC_ACQUIRE);
    return (s & kSinkReady) != 0u && (s & kSinkInvalidated) == 0u;
}

/* Spec 12.2 condition 2: the HDMI data-island scheduler is actively running. */
bool hdmi_active() noexcept {
    return g_mmio.hdmi.valid() && (g_mmio.hdmi.rd32(kHdmiSchedulerControl) & kHdmiSchedulerHdmiActive) != 0u;
}

/* Spec 11.3: live clock-change detection against the stream-start snapshot. */
bool clocks_unchanged() noexcept {
    return g_mmio.rm.rd32(kRmOffset) == g_hw.snap_rm_offset &&
           g_mmio.phy.rd32(kPhyVcoClkDiv) == g_hw.snap_vcodiv;
}

bool link_and_clock_unchanged(uint32_t state_at_start) noexcept {
    return __atomic_load_n(&g_sink.state, __ATOMIC_ACQUIRE) == state_at_start && clocks_unchanged();
}

/* Spec 8.3: bounded poll for HDMI_RAM_PACKET_STATUS bit 4 to read 0 (slot parked). */
bool wait_slot_parked() noexcept {
    for (uint32_t i = 0; i < kPacketSlotPollIterations; ++i) {
        if ((g_mmio.hdmi.rd32(kHdmiRamPacketStatus) & kAudioInfoFrameSlotBit) == 0u) return true;
        kpi_IOSleep(1u);
    }
    return false;
}

/* Spec 8.3: bounded poll for HDMI_RAM_PACKET_STATUS bit 4 to read 1 (slot transmitting). */
bool wait_slot_active() noexcept {
    for (uint32_t i = 0; i < kPacketSlotPollIterations; ++i) {
        if ((g_mmio.hdmi.rd32(kHdmiRamPacketStatus) & kAudioInfoFrameSlotBit) != 0u) return true;
        kpi_IOSleep(1u);
    }
    return false;
}

/* Write the 9 saved firmware words back into packet RAM slot 4 and re-arm the slot when
 * firmware had it enabled (spec 8.4 restore, steps 2-4). Returns false when parking timed
 * out (caller logs and aborts the restore). */
bool infoframe_restore() noexcept {
    g_mmio.hdmi.wr32(kHdmiRamPacketConfig, g_mmio.hdmi.rd32(kHdmiRamPacketConfig) & ~kAudioInfoFrameSlotBit);
    if (!wait_slot_parked()) return false;
    auto *slot =
        reinterpret_cast<volatile uint32_t *>(g_mmio.packet.raw() + kAudioInfoFrameSlot * kPacketSlotStride);
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        slot[w] = g_hw.saved_infoframe_words[w];
    if (g_hw.snap_infoframe_was_enabled) {
        g_mmio.hdmi.wr32(kHdmiRamPacketConfig,
                         g_mmio.hdmi.rd32(kHdmiRamPacketConfig) | kAudioInfoFrameSlotBit);
        wait_slot_active();
    }
    return true;
}

/* Spec 6.5 step 5 / 6.1: re-gate the DVP audio clock when the driver itself opened it. */
void restore_dvp_gate() noexcept {
    if (!g_hw.snap_dvp_ungated) return;
    g_hw.snap_dvp_ungated = false;
    const uint32_t bit = (g_hw.port == 1u) ? kDvpGateHdmi1Bit : kDvpGateHdmi0Bit;
    g_mmio.dvp.wr32(kDvpMiscConfigOffset, g_mmio.dvp.rd32(kDvpMiscConfigOffset) | (1u << bit));
}

/* Spec 6.5 step 2: MAI back to reset with ENABLE clear, FIFO flushed, sticky flags cleared. */
void mai_reset_and_flush() noexcept {
    mai_wr(kMaiCtl, kMaiCtlReset | kMaiCtlFlush | kMaiCtlDlate | kMaiCtlErrorf | kMaiCtlErrore);
    mai_wr(kMaiCtl, 0u);
}

} // namespace

/* ------------------------------------------------------------------ */
/* Spec 3.1: enabled().                                                 */
/* ------------------------------------------------------------------ */

bool enabled() noexcept {
    int platform_gate = 0;
    /* Kernel ABI: the platform-gate boot arg keeps its historical "ravyn_pi5"
     * spelling (spec 15) — the only surviving "ravyn" in src/ and tests/. */
    kpi_PE_parse_boot_argn("ravyn_pi5", &platform_gate, static_cast<int>(sizeof(platform_gate)));
    int audio_gate = 0;
    kpi_PE_parse_boot_argn("malum_hdmi_audio", &audio_gate, static_cast<int>(sizeof(audio_gate)));
    return platform_gate == 1 && audio_gate == 1;
}

/* ------------------------------------------------------------------ */
/* Spec 3.2: capture_boot_sink().                                       */
/* ------------------------------------------------------------------ */

void capture_boot_sink(uint32_t port, const uint8_t *edid, size_t length, uint32_t hvs_version,
                       const char *monitor) noexcept {
    if (!enabled()) return;
    if (port >= 2u || edid == nullptr || length > kBootEdidMax) return;
    if (hvs_version != 0x53u && hvs_version != 0x54u) {
        klog("[MALUM-AUDIO] boot sink rejected: unsupported HVS revision 0x%x on port %u\n", hvs_version,
             port);
        return;
    }
    const uint32_t mask = calc::parse_edid_lpcm_rates(edid, length);
    if (mask == 0u) {
        klog("[MALUM-AUDIO] boot sink rejected: no 16-bit stereo LPCM rates in EDID (port %u, HVS 0x%x)\n",
             port, hvs_version);
        return;
    }
    g_sink.port = port;
    g_sink.hvs = hvs_version;
    g_sink.rate_mask = mask;
    g_sink.edid_len = static_cast<uint32_t>(length);
    mem_copy(g_sink.edid, edid, length);
    /* Bounded copy of the monitor name: up to 31 characters plus NUL; "HDMI" fallback
     * when absent or empty (spec 3.2). */
    if (monitor && monitor[0] != '\0') {
        size_t i = 0;
        for (; i + 1u < kMonitorNameMax && monitor[i] != '\0'; ++i)
            g_sink.monitor[i] = monitor[i];
        g_sink.monitor[i] = '\0';
    } else {
        g_sink.monitor[0] = 'H';
        g_sink.monitor[1] = 'D';
        g_sink.monitor[2] = 'M';
        g_sink.monitor[3] = 'I';
        g_sink.monitor[4] = '\0';
    }
    /* Publish ready with release ordering so other threads observe all captured metadata
     * (spec 3.2). Boot transition: READY set, INVALIDATED clear, generation 0 (spec 12.3). */
    __atomic_store_n(&g_sink.state, kSinkReady, __ATOMIC_RELEASE);
    klog("[MALUM-AUDIO] boot sink captured: port %u HVS 0x%x rate mask 0x%02x monitor \"%s\"\n", port,
         hvs_version, mask, g_sink.monitor);
}

/* ------------------------------------------------------------------ */
/* Spec 3.3: invalidate_link().                                         */
/* ------------------------------------------------------------------ */

void invalidate_link() noexcept {
    const uint32_t old = __atomic_load_n(&g_sink.state, __ATOMIC_ACQUIRE);
    if ((old & kSinkReady) != 0u && (old & kSinkInvalidated) == 0u)
        klog("[MALUM-AUDIO] HDMI link invalidated from ready state (state word 0x%08x)\n", old);
    __atomic_fetch_or(&g_sink.state, kSinkInvalidated, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ */
/* Spec 3.4: reconnect_sink().                                          */
/* ------------------------------------------------------------------ */

void reconnect_sink(uint32_t port, const uint8_t *edid, size_t length) noexcept {
    const uint32_t cur = __atomic_load_n(&g_sink.state, __ATOMIC_ACQUIRE);
    if ((cur & kSinkReady) == 0u) return; /* no boot sink captured (spec 3.4 first rule) */
    const bool same_port = port == g_sink.port;
    const bool same_edid = edid != nullptr && length == g_sink.edid_len && length <= kBootEdidMax &&
                           mem_equal(g_sink.edid, edid, length);
    if (!same_port || !same_edid) {
        klog("[MALUM-AUDIO] reconnect on port %u with different EDID: staying offline\n", port);
        invalidate_link();
        return;
    }
    if ((cur & kSinkInvalidated) == 0u) return; /* already ready: nothing to do */
    /* Clear INVALIDATED while incrementing the monotonic generation counter
     * (compare-exchange, acquire-release; spec 3.4 / 12.3). */
    uint32_t expected = cur;
    uint32_t next = 0;
    do {
        const uint32_t gen = expected >> kSinkGenerationShift;
        next = (expected & ~kSinkInvalidated) | ((gen + 1u) << kSinkGenerationShift);
    } while (!__atomic_compare_exchange_n(&g_sink.state, &expected, next, false, __ATOMIC_ACQUIRE,
                                          __ATOMIC_ACQUIRE));
    klog("[MALUM-AUDIO] sink reconnected on port %u with matching EDID: generation %u\n", port,
         next >> kSinkGenerationShift);
}

/* ------------------------------------------------------------------ */
/* Hardware preparation (spec 3.5, 4.2, 5.x, 9.1, 10.1).                */
/* ------------------------------------------------------------------ */

bool hw_prepare() noexcept {
    if (!sink_ready_now()) {
        klog("[MALUM-AUDIO] prepare failed: no boot sink captured (state word 0x%08x)\n",
             __atomic_load_n(&g_sink.state, __ATOMIC_ACQUIRE));
        return false;
    }
    g_hw.port = g_sink.port;
    g_hw.hvs = g_sink.hvs;
    g_hw.compatible = calc::fdt_hdmi_compatible(g_hw.port);

    /* --- Spec 4.2 step 0: read /chosen "firmware-fdt" (16-byte OSData). --- */
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree("/chosen");
    if (!chosen) {
        klog("[MALUM-AUDIO] prepare failed: no /chosen BSD registry entry for the device tree\n");
        return false;
    }
    OSObject *prop = kpi_IORegistryEntry_copyProperty(chosen, "firmware-fdt");
    /* IORegistryEntry / OSObject are only forward-declared in vma2_kpi.hpp, so the release
     * takes the raw pointer re-expressed as its OSObject base (single inheritance, no offset). */
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!prop) {
        klog("[MALUM-AUDIO] prepare failed: /chosen has no \"firmware-fdt\" property\n");
        return false;
    }
    const void *prop_bytes = kpi_OSData_getBytesNoCopy(prop);
    const unsigned int prop_len = kpi_OSData_getLength(prop);
    uint64_t fdt_pa = 0u, fdt_len = 0u;
    if (prop_bytes && prop_len >= 16u) {
        mem_copy(&fdt_pa, prop_bytes, 8u);
        mem_copy(&fdt_len, static_cast<const uint8_t *>(prop_bytes) + 8u, 8u);
    }
    kpi_OSObject_release(prop);
    if (!firmware::range_valid(fdt_pa, fdt_len)) {
        klog("[MALUM-AUDIO] prepare failed: firmware FDT range invalid (pa 0x%llx len %llu)\n",
             static_cast<uint64_t>(fdt_pa), static_cast<uint64_t>(fdt_len));
        return false;
    }

    /* Map page-aligned to kHostPageSize and copy word-by-word with a load barrier
     * (spec 2.2 / 4.2), so the Tree parser works on a coherent plain-RAM copy. */
    const uint64_t fdt_page = fdt_pa & ~static_cast<uint64_t>(kHostPageSize - 1u);
    const uint64_t fdt_off = fdt_pa - fdt_page;
    const uint64_t map_len =
        (fdt_off + fdt_len + kHostPageSize - 1u) & ~static_cast<uint64_t>(kHostPageSize - 1u);
    const uintptr_t fdt_va = kpi_ml_io_map(fdt_page, map_len);
    if (fdt_va == 0u) {
        klog("[MALUM-AUDIO] prepare failed: cannot map firmware FDT at 0x%llx\n", fdt_pa);
        return false;
    }
    auto *fdt_copy = static_cast<uint8_t *>(kpi_IOMallocData(static_cast<size_t>(fdt_len) + 8u));
    if (!fdt_copy) {
        klog("[MALUM-AUDIO] prepare failed: cannot allocate FDT copy buffer\n");
        return false;
    }
    mem_zero(fdt_copy, static_cast<size_t>(fdt_len) + 8u);
    const volatile uint8_t *fdt_src = reinterpret_cast<const volatile uint8_t *>(fdt_va + fdt_off);
    uint64_t fi = 0;
    for (; fi + 4u <= fdt_len; fi += 4u) {
        const uint32_t word = *reinterpret_cast<const volatile uint32_t *>(fdt_src + fi);
        platform::dsb_ld();
        *reinterpret_cast<uint32_t *>(fdt_copy + fi) = word;
    }
    for (; fi < fdt_len; ++fi) /* ragged tail: at most 3 bytes */
        fdt_copy[fi] = fdt_src[fi];

    /* --- Spec 4.2: FDT DMA40 route discovery (pure parse). --- */
    firmware::Tree tree(fdt_copy, static_cast<uint32_t>(fdt_len));
    calc::dma_route route = {};
    const bool route_ok = calc::parse_dma_route(tree, g_hw.port, route);
    kpi_IOFreeData(fdt_copy, static_cast<size_t>(fdt_len) + 8u);
    if (!route_ok) {
        klog("[MALUM-AUDIO] prepare failed: FDT DMA40 route discovery failed for port %u "
             "(controller, hdmi node, dmas cell or channel mask)\n",
             g_hw.port);
        return false;
    }
    g_hw.dreq = route.dreq;
    g_hw.cs_flags = route.cs_flags;

    /* --- Spec 4.1: map every register bank. --- */
    if (!g_mmio.dvp.map(kDvpClockBase, 0x10u) || !g_mmio.hd.map(kHdMaiBase, 0x100u) ||
        !g_mmio.hdmi.map(g_hw.port == 1u ? kHdmiCoreBase1 : kHdmiCoreBase0, 0x300u) ||
        !g_mmio.phy.map(g_hw.port == 1u ? kHdmiPhyBase1 : kHdmiPhyBase0, 0x300u) ||
        !g_mmio.rm.map(g_hw.port == 1u ? kHdmiRmBase1 : kHdmiRmBase0, 0x80u) ||
        !g_mmio.packet.map(g_hw.port == 1u ? kPacketRamBase1 : kPacketRamBase0, 0x200u) ||
        !g_mmio.dma.map(kDma40Base, 0x600u)) {
        klog("[MALUM-AUDIO] prepare failed: MMIO mapping failed (dvp/hd/hdmi/phy/rm/packet/dma)\n");
        return false;
    }

    /* --- Spec 12.2: link readiness. HDMI_HOTPLUG is diagnostic only (reads 0 under native
     * KMS); the scheduler HDMI_ACTIVE bit is the real requirement. --- */
    const uint32_t hotplug = g_mmio.hdmi.rd32(kHdmiHotplug);
    const uint32_t sched = g_mmio.hdmi.rd32(kHdmiSchedulerControl);
    const uint32_t ram_cfg = g_mmio.hdmi.rd32(kHdmiRamPacketConfig);
    klog("[MALUM-AUDIO] prepare: HOTPLUG=0x%x SCHEDULER=0x%x RAM_PACKET_CONFIG=0x%x\n", hotplug, sched,
         ram_cfg);
    if ((sched & kHdmiSchedulerHdmiActive) == 0u) {
        klog("[MALUM-AUDIO] prepare failed: HDMI scheduler not active (HDMI_HOTPLUG=0x%x, "
             "HDMI_SCHEDULER_CONTROL=0x%x, HDMI_RAM_PACKET_CONFIG=0x%x)\n",
             hotplug, sched, ram_cfg);
        return false;
    }
    if ((ram_cfg & (1u << kHdmiRamPacketEnableBit)) == 0u) {
        klog("[MALUM-AUDIO] prepare failed: packet RAM globally disabled "
             "(HDMI_RAM_PACKET_CONFIG=0x%x, HDMI_HOTPLUG=0x%x, SCHEDULER=0x%x)\n",
             ram_cfg, hotplug, sched);
        return false;
    }

    /* --- Spec 9.1/9.2: channel 10 must be idle before claiming it. --- */
    const uint32_t cs = dma_rd(kDmaCs);
    const uint32_t cb = dma_rd(kDmaCb);
    if (!dma_idle()) {
        klog("[MALUM-AUDIO] prepare failed: DMA40 channel 10 busy or faulted (CS=0x%08x CB=0x%08x "
             "DEBUG=0x%08x)\n",
             cs, cb, dma_rd(kDmaDebug));
        return false;
    }

    /* --- Spec 10.1: allocate the pinned DMA region: 98,304-byte sample ring followed by
     * the 32-byte control block, 16 KiB host page aligned. --- */
    if (!g_ring.alloc(kRingBytes + kCbSize, kHostPageSize)) {
        klog("[MALUM-AUDIO] prepare failed: DMA ring allocation failed (%u bytes)\n", kRingBytes + kCbSize);
        return false;
    }
    g_hw.ring_phys = g_ring.phys;
    g_hw.cb_phys = g_ring.phys + kRingBytes;
    /* Spec 5.2 DATA row: the DMA destination is the port's HDMI_MAI_DATA FIFO port; its
     * address already includes the window (0x10_7C72_001C for HDMI0, 0x10_7C72_003C for
     * HDMI1). */
    g_hw.fifo_phys = calc::mai_reg_addr(g_hw.port, kMaiData);

    calc::cb_geometry geom = {};
    geom.ring_phys = g_hw.ring_phys;
    geom.ring_bytes = kRingBytes;
    geom.cb_phys = g_hw.cb_phys;
    geom.fifo_phys = g_hw.fifo_phys;
    geom.dreq = g_hw.dreq;
    /* Spec 5.8 / 9.5: the FDT dmas cell transfer attributes map into the control block,
     * never into CS: bit 24 -> SRCI SIZE_128, bit 25 -> DESTI SIZE_128, bit 27 clear ->
     * TI WAIT_RESP = 1, bit 30 -> BURST_LENGTH = 3 in both SRCI and DESTI. */
    geom.wait_resp = !route.no_wait_resp;
    geom.wide_source = route.wide_source;
    geom.wide_dest = route.wide_dest;
    geom.burst = route.burst;
    calc::cb_words cbw = {};
    if (!calc::build_cb(geom, cbw)) {
        klog("[MALUM-AUDIO] prepare failed: DMA control block geometry invalid (ring 0x%llx cb 0x%llx "
             "fifo 0x%llx dreq %u)\n",
             static_cast<uint64_t>(geom.ring_phys), static_cast<uint64_t>(geom.cb_phys),
             static_cast<uint64_t>(geom.fifo_phys), geom.dreq);
        g_ring.release();
        return false;
    }
    auto *cb_mem = reinterpret_cast<volatile uint32_t *>(g_ring.uncached_va + kRingBytes);
    cb_mem[0] = cbw.ti;
    cb_mem[1] = cbw.src;
    cb_mem[2] = cbw.srci;
    cb_mem[3] = cbw.dest;
    cb_mem[4] = cbw.desti;
    cb_mem[5] = cbw.len;
    cb_mem[6] = cbw.next_cb;
    cb_mem[7] = cbw.reserved;
    platform::dsb_sy();

    /* --- Spec 7.3: boot-arg threshold override. --- */
    uint32_t thr = 0u;
    kpi_PE_parse_boot_argn("malum_hdmi_audio_thr", &thr, static_cast<int>(sizeof(thr)));
    if (thr != 0u)
        klog("[MALUM-AUDIO] boot-arg override malum_hdmi_audio_thr=0x%08x will be written to "
             "HDMI_MAI_THR\n",
             thr);

    g_hw.prepared = true;
    klog("[MALUM-AUDIO] prepare ok: port %u compatible \"%s\" DREQ %u FIFO phys 0x%llx ring phys 0x%llx\n",
         g_hw.port, g_hw.compatible ? g_hw.compatible : "?", g_hw.dreq, static_cast<uint64_t>(g_hw.fifo_phys),
         static_cast<uint64_t>(g_hw.ring_phys));
    return true;
}

/* ------------------------------------------------------------------ */
/* Spec 6.2 / 8.4 / 9.3 / 10.3 / 11: stream start.                      */
/* ------------------------------------------------------------------ */

int32_t hw_start_stream(uint32_t rate_hz) noexcept {
    if (!g_hw.prepared) {
        klog("[MALUM-AUDIO] start rejected: no DMA ring (hardware not prepared)\n");
        return kOfflineReturn;
    }
    const uint32_t state0 = __atomic_load_n(&g_sink.state, __ATOMIC_ACQUIRE);

    /* Spec 14.6: full start-attempt diagnostics. */
    const uint32_t hotplug = g_mmio.hdmi.rd32(kHdmiHotplug);
    const uint32_t sched = g_mmio.hdmi.rd32(kHdmiSchedulerControl);
    const uint32_t ram_cfg = g_mmio.hdmi.rd32(kHdmiRamPacketConfig);
    const uint32_t ram_status = g_mmio.hdmi.rd32(kHdmiRamPacketStatus);
    const uint32_t refclk = g_mmio.phy.rd32(kPhyPllRefclk);
    const uint32_t post_kdiv = g_mmio.phy.rd32(kPhyPostKdiv);
    const uint32_t vcoclk = g_mmio.phy.rd32(kPhyVcoClkDiv);
    const uint32_t pll_cfg = g_mmio.phy.rd32(kPhyPllCfg);
    const uint32_t word_sel = g_mmio.phy.rd32(kPhyTmdsWordSel);
    const uint32_t rm_control = g_mmio.rm.rd32(kRmControl);
    const uint32_t rm_offset = g_mmio.rm.rd32(kRmOffset);
    const uint32_t rm_format = g_mmio.rm.rd32(kRmFormat);
    calc::phy_rm_readback rb = {refclk, post_kdiv, vcoclk, rm_offset};
    const uint64_t tmds_hz = calc::recover_tmds_hz(rb);
    klog("[MALUM-AUDIO] start attempt: rate %u Hz, EDID rate mask 0x%02x, HOTPLUG=0x%x, "
         "SCHEDULER=0x%x, RAM_PACKET_CONFIG=0x%x, RAM_PACKET_STATUS=0x%x\n",
         rate_hz, g_sink.rate_mask, hotplug, sched, ram_cfg, ram_status);
    klog("[MALUM-AUDIO] start diagnostics: PHY REFCLK=0x%x POST_KDIV=0x%x VCOCLK_DIV=0x%x "
         "PLL_CFG=0x%x WORD_SEL=0x%x | RM CONTROL=0x%x OFFSET=0x%x FORMAT=0x%x | TMDS=%llu Hz\n",
         refclk, post_kdiv, vcoclk, pll_cfg, word_sel, rm_control, rm_offset, rm_format, tmds_hz);

    if (!sink_ready_now()) {
        klog("[MALUM-AUDIO] start rejected: sink not ready (state word 0x%08x)\n", state0);
        return kOfflineReturn;
    }
    if (g_hw.dma_stuck) {
        klog("[MALUM-AUDIO] start rejected: DMA40 channel 10 stuck from an earlier stop\n");
        return kOfflineReturn;
    }
    const calc::rate_info *ri = calc::find_rate(rate_hz);
    if (!ri || !calc::rate_in_mask(g_sink.rate_mask, rate_hz)) {
        klog("[MALUM-AUDIO] start rejected: unsupported PCM rate %u Hz (EDID mask 0x%02x)\n", rate_hz,
             g_sink.rate_mask);
        return kOfflineReturn;
    }
    /* Spec 9.2: both initial preparation and stream startup must verify the channel is idle. */
    if (!dma_idle()) {
        klog("[MALUM-AUDIO] start rejected: DMA40 channel 10 busy or faulted (CS=0x%08x CB=0x%08x "
             "DEBUG=0x%08x)\n",
             dma_rd(kDmaCs), dma_rd(kDmaCb), dma_rd(kDmaDebug));
        return kOfflineReturn;
    }
    if ((sched & kHdmiSchedulerHdmiActive) == 0u) {
        klog("[MALUM-AUDIO] start rejected: HDMI scheduler inactive (SCHEDULER=0x%x)\n", sched);
        return kOfflineReturn;
    }
    if (tmds_hz == 0u) {
        klog("[MALUM-AUDIO] start rejected: invalid PHY/RM readback, recovered TMDS rate is 0\n");
        return kOfflineReturn;
    }

    /* Spec 11.3 / 12.3: snapshot the sink state word and the clock registers for the
     * live-change checkpoints below and for the watchdog. */
    g_hw.snap_state = state0;
    g_hw.snap_rm_offset = rm_offset;
    g_hw.snap_vcodiv = vcoclk;

    /* Spec 6.1: open the DVP audio clock gate, recording whether the driver opened it. */
    const uint32_t gate_bit = (g_hw.port == 1u) ? kDvpGateHdmi1Bit : kDvpGateHdmi0Bit;
    const uint32_t misc = g_mmio.dvp.rd32(kDvpMiscConfigOffset);
    g_hw.snap_dvp_ungated = false;
    if ((misc >> gate_bit) & 1u) {
        g_mmio.dvp.wr32(kDvpMiscConfigOffset, misc & ~(1u << gate_bit));
        g_hw.snap_dvp_ungated = true;
    }

    /* Spec 6.2 item 1: MAI must be idle (ENABLE == 0) before taking ownership. */
    const uint32_t mai_ctl = mai_rd(kMaiCtl);
    if ((mai_ctl & kMaiCtlEnable) != 0u) {
        klog("[MALUM-AUDIO] start rejected: MAI already enabled by another owner (HDMI_MAI_CTL=0x%08x)\n",
             mai_ctl);
        restore_dvp_gate();
        return kOfflineReturn;
    }

    /* Spec 8.4 takeover: park packet RAM slot 4, save the firmware words. */
    if ((g_mmio.hdmi.rd32(kHdmiRamPacketConfig) & (1u << kHdmiRamPacketEnableBit)) == 0u) {
        klog("[MALUM-AUDIO] start rejected: packet RAM globally disabled (bit 16 clear)\n");
        restore_dvp_gate();
        return kOfflineReturn;
    }
    g_hw.snap_infoframe_was_enabled = (g_mmio.hdmi.rd32(kHdmiRamPacketConfig) & kAudioInfoFrameSlotBit) != 0u;
    g_mmio.hdmi.wr32(kHdmiRamPacketConfig, g_mmio.hdmi.rd32(kHdmiRamPacketConfig) & ~kAudioInfoFrameSlotBit);
    if (!wait_slot_parked()) {
        if (g_hw.snap_infoframe_was_enabled) {
            g_mmio.hdmi.wr32(kHdmiRamPacketConfig,
                             g_mmio.hdmi.rd32(kHdmiRamPacketConfig) | kAudioInfoFrameSlotBit);
        }
        klog("[MALUM-AUDIO] start failed: InfoFrame slot 4 did not go idle (CONFIG=0x%x STATUS=0x%x, "
             "was enabled: %d)\n",
             g_mmio.hdmi.rd32(kHdmiRamPacketConfig), g_mmio.hdmi.rd32(kHdmiRamPacketStatus),
             g_hw.snap_infoframe_was_enabled ? 1 : 0);
        restore_dvp_gate();
        return kOfflineReturn;
    }
    /* Spec 8.4 step 4: re-verify link and clock after taking the slot. */
    if (!link_and_clock_unchanged(state0)) {
        klog("[MALUM-AUDIO] start aborted: link or clock changed during InfoFrame takeover\n");
        infoframe_restore();
        restore_dvp_gate();
        return kOfflineReturn;
    }
    auto *slot =
        reinterpret_cast<volatile uint32_t *>(g_mmio.packet.raw() + kAudioInfoFrameSlot * kPacketSlotStride);
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        g_hw.saved_infoframe_words[w] = slot[w];
    g_hw.snap_infoframe_taken = true;
    klog("[MALUM-AUDIO] InfoFrame slot 4 acquired (firmware had it enabled: %s)\n",
         g_hw.snap_infoframe_was_enabled ? "yes" : "no");

    /* Spec 6.2 items 2-10: program MAI, HDMI input, packet config and ACR. Reset/flush
     * precedes ENABLE=1; the relative order of the independent config registers is free. */
    mai_reset_and_flush();
    mai_wr(kMaiSmp, calc::smp_register_value(rate_hz));
    mai_wr(kMaiCtl, (2u << kMaiCtlChnumShift) | kMaiCtlWholeSmp | kMaiCtlChalign | kMaiCtlEnable);
    /* Spec 5.2/6.2/6.4: AUDIO_FORMAT = 2 (LPCM) in bits [23:16], the MAI rate code in
     * bits [15:8]. */
    mai_wr(kMaiFmt, calc::fmt_register_value(rate_hz));
    uint32_t thr = hw_thr_override();
    if (thr == 0u) thr = hw_thr_default_word(g_hw.hvs == 0x54u);
    mai_wr(kMaiThr, thr);
    g_mmio.hdmi.wr32(kHdmiMaiConfig, kHdmiMaiConfigBitReverse | kHdmiMaiConfigFormatReverse | 0x3u);
    g_mmio.hdmi.wr32(kHdmiMaiChannelMap, 0x10u);
    g_mmio.hdmi.wr32(kHdmiAudioPacketConfig,
                     kHdmiZeroFlat | kHdmiZeroInactive | (8u << kHdmiBFrameIdentifierShift) | 0x3u);
    /* Spec 11.4: ACR N and CTS. Both CTS slots hold the same integer CTS so whichever
     * alternating slot the hardware selects produces the exact value (spec 6.2 item 10). */
    const uint64_t cts = calc::acr_cts(tmds_hz, rate_hz, ri->hdmi_n);
    g_mmio.hdmi.wr32(kHdmiCts0, static_cast<uint32_t>(cts & 0xFFFFFULL));
    g_mmio.hdmi.wr32(kHdmiCts1, static_cast<uint32_t>(cts & 0xFFFFFULL));
    g_mmio.hdmi.wr32(kHdmiCrpCfg, (ri->hdmi_n & 0xFFFFFULL) | kHdmiCrpExternalCts);

    /* Spec 10.3: (re-)fill the whole ring with silence frames carrying valid preambles,
     * channel status for the active rate code, and even parity. */
    g_hw.stream_rate = rate_hz;
    g_hw.stream_fs_code = ri->iec_fs_code;
    hw_ring_write_silence(0u, kRingFrames, ri->iec_fs_code);
    platform::dsb_sy();

    /* Spec 8.3: write the 2-channel LPCM Audio InfoFrame and arm slot 4. */
    uint32_t words[kPacketSlotWords];
    calc::infoframe_packet_words(words);
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        slot[w] = words[w];
    g_mmio.hdmi.wr32(kHdmiRamPacketConfig, g_mmio.hdmi.rd32(kHdmiRamPacketConfig) | kAudioInfoFrameSlotBit);
    if (!wait_slot_active()) {
        klog("[MALUM-AUDIO] start failed: InfoFrame slot 4 did not start (CONFIG=0x%x STATUS=0x%x)\n",
             g_mmio.hdmi.rd32(kHdmiRamPacketConfig), g_mmio.hdmi.rd32(kHdmiRamPacketStatus));
        infoframe_restore();
        restore_dvp_gate();
        return kOfflineReturn;
    }

    /* Spec 12.3: final pre-kick checkpoint (link, clock, state word). */
    if (!link_and_clock_unchanged(state0)) {
        klog("[MALUM-AUDIO] start aborted: link or clock changed before DMA kick\n");
        infoframe_restore();
        restore_dvp_gate();
        return kOfflineReturn;
    }

    /* Spec 9.3: kick DMA40 channel 10. */
    dma_wr(kDmaCb, static_cast<uint32_t>(g_hw.cb_phys >> 5));
    dma_wr(kDmaCs, kDmaCsActive | kDmaCsProt | g_hw.cs_flags);
    bool active = false;
    for (uint32_t i = 0; i < kDmaStartPollIterations; ++i) {
        const uint32_t cs_now = dma_rd(kDmaCs);
        if ((cs_now & (kDmaCsActive | kDmaCsErr)) == kDmaCsActive) {
            active = (cs_now & kDmaCsErr) == 0u;
            break;
        }
        if ((cs_now & kDmaCsErr) != 0u) break;
        kpi_IODelay(50u);
    }
    if (!active) {
        klog("[MALUM-AUDIO] start failed: DMA40 channel 10 did not enter active state without error "
             "(CS=0x%08x CB=0x%08x DEBUG=0x%08x)\n",
             dma_rd(kDmaCs), dma_rd(kDmaCb), dma_rd(kDmaDebug));
        /* Spec 9.3 step 4: run the stop/abort procedure. */
        dma_wr(kDmaCs, dma_rd(kDmaCs) & ~kDmaCsActive);
        dma_wr(kDmaDebug, kDmaDebugReset);
        infoframe_restore();
        restore_dvp_gate();
        return kOfflineReturn;
    }

    g_hw.owned = true;
    klog("[MALUM-AUDIO] stream started: port %u DMA channel %u PCM %u Hz TMDS %llu Hz CTS %llu\n", g_hw.port,
         kDmaChannel, rate_hz, tmds_hz, cts);
    return kIOReturnSuccess;
}

/* ------------------------------------------------------------------ */
/* Spec 6.5 / 8.4 / 9.4: stream stop.                                   */
/* ------------------------------------------------------------------ */

int32_t hw_stop_stream() noexcept {
    const bool was_owned = g_hw.owned;
    g_hw.owned = false;
    if (!was_owned) return kIOReturnSuccess;

    /* --- Spec 9.4: stop / abort DMA40 channel 10. Hard ordering: pause (clear ACTIVE)
     * before draining TRANSACTIONS; drain (or bounded expiry) before DEBUG.RESET. --- */
    const uint32_t cs_run = dma_rd(kDmaCs);
    dma_wr(kDmaCs, cs_run & ~kDmaCsActive); /* pause */
    for (uint32_t i = 0; i < kDmaDrainPollIterations; ++i) {
        if ((dma_rd(kDmaCs) & kDmaCsTransactions) == 0u) break;
        kpi_IODelay(50u);
    }
    dma_wr(kDmaDebug, kDmaDebugReset); /* clear the internal DMA state machine, zero CB */
    bool idle = false;
    for (uint32_t i = 0; i < kDmaIdlePollIterations; ++i) {
        if (dma_idle()) {
            idle = true;
            break;
        }
        kpi_IODelay(100u);
    }
    if (!idle) {
        /* Spec 9.4 stuck-channel invariant: refuse future starts, never free the ring. */
        g_hw.dma_stuck = true;
        klog("[MALUM-AUDIO] DMA40 channel 10 stuck on stop (CS=0x%08x CB=0x%08x DEBUG=0x%08x); "
             "sample ring stays pinned for the rest of the boot\n",
             dma_rd(kDmaCs), dma_rd(kDmaCb), dma_rd(kDmaDebug));
        return kIOReturnIOError;
    }

    /* Spec 6.5: steps 1-4 only while the same HDMI link is still active. */
    const bool same_link = link_and_clock_unchanged(g_hw.snap_state) && hdmi_active();
    if (same_link) {
        if (g_hw.snap_infoframe_taken) {
            if (!infoframe_restore()) {
                klog("[MALUM-AUDIO] InfoFrame restore timed out or link changed during parking; "
                     "aborting restore\n");
            } else {
                klog("[MALUM-AUDIO] InfoFrame slot 4 restored to firmware state (was enabled: %s)\n",
                     g_hw.snap_infoframe_was_enabled ? "yes" : "no");
            }
            g_hw.snap_infoframe_taken = false;
        }
        mai_reset_and_flush();                          /* spec 6.5 step 2 */
        g_mmio.hdmi.wr32(kHdmiCrpCfg, kHdmiCrpDisable); /* spec 6.5 step 3 */
    }
    /* Spec 6.5 step 5: restore the DVP clock gate only if the link is still the same one. */
    if (same_link) restore_dvp_gate();
    return kIOReturnSuccess;
}

/* ------------------------------------------------------------------ */
/* Spec 10.4: playback position from the live DMA40 source pointer.     */
/* ------------------------------------------------------------------ */

bool hw_dma_frame_index(uint32_t &frame, uint64_t &source_addr, uint32_t &len_rem) noexcept {
    if (!g_hw.prepared || !g_mmio.dma.valid()) return false;
    const uint32_t cs = dma_rd(kDmaCs);
    if ((cs & (kDmaCsActive | kDmaCsErr)) != kDmaCsActive)
        return false; /* channel not running: position unavailable */
    const uint32_t src_lo = dma_rd(kDmaSrc);
    const uint32_t srci = dma_rd(kDmaSrci);
    const uint64_t addr = static_cast<uint64_t>(src_lo) | ((static_cast<uint64_t>(srci & 0xFFu)) << 32);
    source_addr = addr; /* raw 40-bit source address A, retained for diagnostics (spec 10.4 step 2) */
    len_rem = dma_rd(kDmaLen) & 0x3FFFFFFFu; /* live remaining byte count (spec 10.4 step 2) */
    const uint64_t end = g_hw.ring_phys + kRingBytes;
    if (addr < g_hw.ring_phys || addr > end) return false; /* out of ring: position unavailable */
    uint64_t k = (addr - g_hw.ring_phys) / 8u;             /* 8 bytes per stereo frame */
    if (k == kRingFrames) k = kRingFrames - 1u;            /* end-of-descriptor clamp (spec 10.4 step 5) */
    frame = static_cast<uint32_t>(k);
    return true;
}

/* ------------------------------------------------------------------ */
/* Spec 10.3: write IEC 60958 silence frames into the DMA ring.         */
/* ------------------------------------------------------------------ */

void hw_ring_write_silence(uint32_t first, uint32_t count, uint8_t fs_code) noexcept {
    if (!g_ring.valid()) return;
    auto *ring = reinterpret_cast<volatile uint32_t *>(g_ring.uncached_va);
    uint32_t last = first + count;
    if (last > kRingFrames) last = kRingFrames;
    for (uint32_t f = first; f < last; ++f) {
        ring[2u * f] = calc::subframe_word(0, f, 0u, fs_code);      /* left subframe */
        ring[2u * f + 1u] = calc::subframe_word(0, f, 1u, fs_code); /* right subframe */
    }
}

/* ------------------------------------------------------------------ */
/* Accessors used by the engine (internal header).                      */
/* ------------------------------------------------------------------ */

bool hw_link_ready() noexcept {
    return sink_ready_now();
}

bool hw_clocks_unchanged() noexcept {
    return clocks_unchanged();
}

/* Spec 14.9: watchdog fault / transport dump. Raw hex for every DMA40 and MAI/packet
 * register, plus a named flag decode of CS and HDMI_MAI_CTL alongside their raw values
 * (spec 14 item 9). */
void hw_dump_transport(const char *reason, uint32_t last_frame) noexcept {
    klog("[MALUM-AUDIO] fault stop: %s (last polled frame %u)\n", reason, last_frame);
    if (g_mmio.dma.valid()) {
        const uint32_t cs = dma_rd(kDmaCs);
        klog("[MALUM-AUDIO] DMA40 ch10: CS=0x%08x CB=0x%08x DEBUG=0x%08x TI=0x%08x SRC=0x%08x "
             "SRCI=0x%08x DEST=0x%08x DESTI=0x%08x LEN=0x%08x NEXT_CB=0x%08x\n",
             cs, dma_rd(kDmaCb), dma_rd(kDmaDebug), dma_rd(kDmaTi), dma_rd(kDmaSrc), dma_rd(kDmaSrci),
             dma_rd(kDmaDest), dma_rd(kDmaDesti), dma_rd(kDmaLen), dma_rd(kDmaNextCb));
        klog("[MALUM-AUDIO] DMA40 ch10 CS decode: ACTIVE=%u END=%u INT=%u DREQ=%u RD_PAUSED=%u "
             "WR_PAUSED=%u DREQ_PAUSED=%u WAITING_FOR_WRITES=%u ERR=%u QOS=%u PANIC_QOS=%u "
             "TRANSACTIONS=%u WAIT_FOR_WRITES=%u DISDEBUG=%u\n",
             (cs >> 0) & 1u, (cs >> 1) & 1u, (cs >> 2) & 1u, (cs >> 3) & 1u, (cs >> 4) & 1u, (cs >> 5) & 1u,
             (cs >> 6) & 1u, (cs >> 7) & 1u, (cs >> 10) & 1u, (cs >> 16) & 0xFu, (cs >> 20) & 0xFu,
             (cs >> 25) & 1u, (cs >> 28) & 1u, (cs >> 29) & 1u);
    }
    if (hdmi_active() && sink_ready_now() && g_mmio.hd.valid()) {
        const uint32_t ctl = mai_rd(kMaiCtl);
        klog("[MALUM-AUDIO] MAI/packet: CTL=0x%08x THR=0x%08x FMT=0x%08x SMP=0x%08x "
             "RAM_PACKET_STATUS=0x%08x\n",
             ctl, mai_rd(kMaiThr), mai_rd(kMaiFmt), mai_rd(kMaiSmp), g_mmio.hdmi.rd32(kHdmiRamPacketStatus));
        klog("[MALUM-AUDIO] MAI/packet CTL decode: RESET=%u ERRORF=%u ERRORE=%u ENABLE=%u "
             "CHNUM=%u PAREN=%u EMPTY=%u FULL=%u WHOLSMP=%u CHALIGN=%u BUSY=%u DLATE=%u\n",
             (ctl >> 0) & 1u, (ctl >> 1) & 1u, (ctl >> 2) & 1u, (ctl >> 3) & 1u, (ctl >> 4) & 0xFu,
             (ctl >> 8) & 1u, (ctl >> 10) & 1u, (ctl >> 11) & 1u, (ctl >> 12) & 1u, (ctl >> 13) & 1u,
             (ctl >> 14) & 1u, (ctl >> 15) & 1u);
    }
}

uint32_t *hw_ring_base() noexcept {
    return g_ring.valid() ? reinterpret_cast<uint32_t *>(g_ring.uncached_va) : nullptr;
}

uint32_t hw_sink_state() noexcept {
    return __atomic_load_n(&g_sink.state, __ATOMIC_ACQUIRE);
}

const char *hw_sink_name() noexcept {
    return g_sink.monitor[0] != '\0' ? g_sink.monitor : "HDMI";
}

uint32_t hw_sink_rate_mask() noexcept {
    return g_sink.rate_mask;
}

uint32_t hw_thr_override() noexcept {
    uint32_t thr = 0u;
    kpi_PE_parse_boot_argn("malum_hdmi_audio_thr", &thr, static_cast<int>(sizeof(thr)));
    return thr;
}

bool hw_read_transport_snapshot(hw_transport_snapshot &out) noexcept {
    if (!g_mmio.dma.valid()) return false;
    out.cs = dma_rd(kDmaCs);
    out.src = dma_rd(kDmaSrc);
    out.srci = dma_rd(kDmaSrci);
    out.len = dma_rd(kDmaLen) & 0x3FFFFFFFu;
    out.debug = dma_rd(kDmaDebug);
    out.mai_ctl = g_mmio.hd.valid() ? mai_rd(kMaiCtl) : 0u;
    return true;
}

uint64_t hw_ring_phys() noexcept {
    return g_hw.ring_phys;
}

/* Spec 10.4: the probe's burst-derived byte floor, 2 x B_burst with
 * B_burst = (1 + BURST_LENGTH) x B_beat decoded from the live control block DMA40
 * actually uses — BURST_LENGTH = SRCI[11:8] (3 = 4-beat burst when the Pi DT dmas cell
 * sets the multi-beat flag, 0 = 1-beat otherwise), B_beat = 16 bytes when SRCI[14:13]
 * = 2 (SIZE_128), else 4 bytes (SIZE_32). calc::probe_floor_bytes does the arithmetic:
 * 128 bytes in the Pi DT configuration (BURST_LENGTH = 3 + SIZE_128), 32 bytes when
 * BURST_LENGTH = 0 + SIZE_128. Only called from the engine's probe while a stream is
 * active, i.e. always after hw_prepare() succeeded; the !valid() guard covers the
 * theoretical pre-prepare call with the smallest floor (1 beat, SIZE_32). */
uint32_t hw_probe_floor_bytes() noexcept {
    if (!g_ring.valid()) return 2u * 1u * 4u;
    const volatile uint32_t *cb_mem =
        reinterpret_cast<const volatile uint32_t *>(g_ring.uncached_va + kRingBytes);
    const uint32_t srci = cb_mem[2];                                    /* CB word 2 = SRCI */
    const uint32_t burst_length = (srci >> 8) & 0xFu;                   /* SRCI[11:8] */
    const uint32_t beat_bytes = ((srci >> 13) & 0x3u) == 2u ? 16u : 4u; /* SRCI[14:13] */
    return static_cast<uint32_t>(calc::probe_floor_bytes(burst_length, beat_bytes));
}

/* Spec 7.2: default thresholds derived from first principles (calc::thr_default; full
 * justification in NOTES.md "Round-8 fixes"): PANICLOW=8 (~21 us panic buffer at 192 kHz),
 * PANICHIGH=16, DREQLOW=24, DREQHIGH=28 = 32 - B with B = 4 (the Pi DT multi-beat burst
 * flag), so an in-flight 4-word burst always completes below the 32-entry FIFO ceiling.
 * Pack them into the stepping-specific field layout of HDMI_MAI_THR (spec 7.1): C0 uses
 * 6-bit fields at shifts 0/8/16/24, D0 uses 7-bit fields at shifts 0/7/15/23. */
uint32_t hw_thr_default_word(bool d0) noexcept {
    return calc::thr_pack(calc::thr_default(), d0);
}

/* ------------------------------------------------------------------ */
/* Spec 3.5: register_device().                                         */
/* ------------------------------------------------------------------ */

bool register_device() noexcept {
    static uint32_t once = 0u;
    if (__atomic_exchange_n(&once, 1u, __ATOMIC_ACQUIRE) != 0u) return false; /* one-shot (spec 3.5) */
    if (!enabled()) return false;
    if (!hw_prepare()) return false;
    return engine_register_device(g_hw.compatible);
}

} // namespace malum::hdmi_audio