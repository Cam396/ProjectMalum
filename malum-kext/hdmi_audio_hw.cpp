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

/* One per HDMI connector. Written under the sink writer lock while the state word is not ready (spec
 * 12.3); readers take the state word before and after using the rest. */
struct sink_slot {
    uint32_t state; /* atomic sink state word (spec 12.3) */
    uint32_t rate_mask;
    uint32_t edid_len;  /* identity of the monitor: EDID length and hash */
    uint64_t edid_hash; /* (the kext's writable data is nearly full, so no copy) */
    char monitor[kMonitorNameMax];
};

sink_slot g_sinks[2] = {};
uint32_t g_preferred_port = calc::kNoPort; /* first sink that takes audio */
uint32_t g_hvs_version = 0x53u;
uint32_t g_sink_writer = 0u; /* atomic: held by capture_boot_sink / sink_ready */

/* Publication of the IOAudioDevice: by register_device(), or by the first audio sink after it. */
uint32_t g_hw_claimed = 0u; /* atomic: hw_prepare() succeeded */
uint32_t g_published = 0u;  /* atomic: one engine_register_device() call per boot */

struct mmio_blocks {
    MmioRegion dvp; /* spec 4.1: DVP clock & reset */
    MmioRegion hd;  /* spec 4.1: HD / MAI shared block */
    MmioRegion dma; /* spec 5.7: DMA40 controller */
};

struct port_blocks {
    MmioRegion hdmi;   /* spec 4.1: HDMI core */
    MmioRegion phy;    /* spec 5.5: HDMI TX PHY */
    MmioRegion rm;     /* spec 5.6: rate manager */
    MmioRegion packet; /* spec 5.4: packet RAM */
};

mmio_blocks g_mmio = {};
port_blocks g_ports[2] = {};
platform::UncachedDmaRegion g_ring = {};

struct hw_state {
    bool prepared = false;
    bool dma_stuck = false;
    bool quiesced = false; /* halt/restart in progress (atomic) */
    bool owned = false;    /* MAI + DMA ownership while a stream runs */
    uint32_t port = 0;     /* connector of the running (or last) stream */
    bool route_ok[2] = {};
    calc::dma_route route[2] = {};
    uint64_t ring_phys = 0;
    uint64_t cb_phys = 0; /* cyclic block; the one-shot resume block follows it */
    /* Stream-start snapshots (spec 11.3, 12.3): live values are compared against these on
     * every start checkpoint and watchdog tick. */
    uint32_t snap_state = 0;
    uint32_t snap_rm_offset = 0;
    uint32_t snap_vcodiv = 0;
    bool snap_dvp_ungated = false; /* the driver itself opened the DVP audio clock gate */
    bool snap_infoframe_taken = false;
    bool snap_infoframe_was_enabled = false;
    bool mai_touched = false;   /* MAI programmed by the current stream */
    bool mai_abandoned[2] = {}; /* left running when its link went away: ours to reset */
    uint32_t saved_infoframe_words[kPacketSlotWords] = {};
    hw_stream_info info = {};
};

hw_state g_hw = {};

port_blocks &regs() noexcept {
    return g_ports[g_hw.port];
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

uint32_t sink_word(uint32_t p) noexcept {
    return __atomic_load_n(&g_sinks[p].state, __ATOMIC_ACQUIRE);
}

/* Spec 12.2 condition 2: the HDMI data-island scheduler is actively running. */
bool hdmi_active() noexcept {
    return regs().hdmi.valid() && (regs().hdmi.rd32(kHdmiSchedulerControl) & kHdmiSchedulerHdmiActive) != 0u;
}

/* Spec 11.3 / 12.3: same sink generation and, only while that holds, unchanged clock registers. The state
 * word goes first: once the display driver has invalidated the link it may be reprogramming the port. */
bool link_and_clock_unchanged() noexcept {
    return sink_word(g_hw.port) == g_hw.snap_state && calc::sink_word_ready(g_hw.snap_state) &&
           regs().rm.rd32(kRmOffset) == g_hw.snap_rm_offset &&
           regs().phy.rd32(kPhyVcoClkDiv) == g_hw.snap_vcodiv;
}

/* Spec 8.3: bounded poll for HDMI_RAM_PACKET_STATUS bit 4 to read 0 (slot parked). */
bool wait_slot_parked() noexcept {
    for (uint32_t i = 0; i < kPacketSlotPollIterations; ++i) {
        if ((regs().hdmi.rd32(kHdmiRamPacketStatus) & kAudioInfoFrameSlotBit) == 0u) return true;
        kpi_IOSleep(1u);
    }
    return false;
}

/* Spec 8.3: bounded poll for HDMI_RAM_PACKET_STATUS bit 4 to read 1 (slot transmitting). */
bool wait_slot_active() noexcept {
    for (uint32_t i = 0; i < kPacketSlotPollIterations; ++i) {
        if ((regs().hdmi.rd32(kHdmiRamPacketStatus) & kAudioInfoFrameSlotBit) != 0u) return true;
        kpi_IOSleep(1u);
    }
    return false;
}

/* Write the 9 saved firmware words back into packet RAM slot 4 and re-arm the slot when
 * firmware had it enabled (spec 8.4 restore, steps 2-4). Returns false when parking timed
 * out (caller logs and aborts the restore). */
bool infoframe_restore() noexcept {
    regs().hdmi.wr32(kHdmiRamPacketConfig, regs().hdmi.rd32(kHdmiRamPacketConfig) & ~kAudioInfoFrameSlotBit);
    if (!wait_slot_parked()) return false;
    auto *slot =
        reinterpret_cast<volatile uint32_t *>(regs().packet.raw() + kAudioInfoFrameSlot * kPacketSlotStride);
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        slot[w] = g_hw.saved_infoframe_words[w];
    if (g_hw.snap_infoframe_was_enabled) {
        regs().hdmi.wr32(kHdmiRamPacketConfig,
                         regs().hdmi.rd32(kHdmiRamPacketConfig) | kAudioInfoFrameSlotBit);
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

/* Spec 9.4: stop DMA40 channel 10. Hard ordering: pause (clear ACTIVE) before draining TRANSACTIONS;
 * drain (or bounded expiry) before DEBUG.RESET. PROT reads back as 0 and END/INT are write-one-to-clear,
 * so the pause writes the known configuration instead of the value read. Busy-waits only. Returns false
 * when the channel stays busy. */
bool dma_halt() noexcept {
    dma_wr(kDmaCs, kDmaCsProt | g_hw.route[g_hw.port].cs_flags);
    for (uint32_t i = 0; i < kDmaDrainPollIterations; ++i) {
        if ((dma_rd(kDmaCs) & kDmaCsTransactions) == 0u) break;
        kpi_IODelay(50u);
    }
    dma_wr(kDmaDebug, kDmaDebugReset); /* clear the internal DMA state machine, zero CB */
    for (uint32_t i = 0; i < kDmaIdlePollIterations; ++i) {
        if (dma_idle()) return true;
        kpi_IODelay(100u);
    }
    /* Spec 9.4 stuck-channel invariant: refuse future starts, never free the ring. */
    g_hw.dma_stuck = true;
    klog("[MALUM-AUDIO] DMA40 channel 10 stuck on stop (CS=0x%08x CB=0x%08x DEBUG=0x%08x); "
         "sample ring stays pinned for the rest of the boot\n",
         dma_rd(kDmaCs), dma_rd(kDmaCb), dma_rd(kDmaDebug));
    return false;
}

/* Undo everything a start (complete or not) did to the port, after the DMA stopped (spec 6.5, 8.4). Only
 * the same live link may be touched; otherwise the display driver owns the port again: it reprograms the
 * packet RAM and clocks, and the MAI is marked so the next start on this port resets it. */
void release_port() noexcept {
    if (link_and_clock_unchanged() && hdmi_active()) {
        if (g_hw.snap_infoframe_taken && !infoframe_restore())
            klog("[MALUM-AUDIO] InfoFrame restore timed out: slot 4 left disabled\n");
        if (g_hw.mai_touched) {
            mai_reset_and_flush();                          /* spec 6.5 step 2 */
            regs().hdmi.wr32(kHdmiCrpCfg, kHdmiCrpDisable); /* spec 6.5 step 3 */
        }
        restore_dvp_gate(); /* spec 6.5 step 5 */
    } else if (g_hw.mai_touched) {
        g_hw.mai_abandoned[g_hw.port] = true;
    }
    g_hw.snap_infoframe_taken = false;
    g_hw.snap_dvp_ungated = false;
    g_hw.mai_touched = false;
}

void sink_writer_enter() noexcept {
    while (__atomic_exchange_n(&g_sink_writer, 1u, __ATOMIC_ACQUIRE) != 0u)
        kpi_IOSleep(1u);
}

void sink_writer_exit() noexcept {
    __atomic_store_n(&g_sink_writer, 0u, __ATOMIC_RELEASE);
}

/* Record the sink on a port and mark it ready with a new generation, or not ready when it takes no audio.
 * Returns true when the port can play now. */
bool adopt_sink(uint32_t p, const uint8_t *edid, size_t length, uint32_t hvs_version,
                const char *monitor) noexcept {
    if (p >= 2u || !edid || length > kBootEdidMax) return false;
    if (hvs_version != 0x53u && hvs_version != 0x54u) {
        klog("[MALUM-AUDIO] sink rejected: unsupported HVS revision 0x%x on port %u\n", hvs_version, p);
        return false;
    }
    sink_slot &sink = g_sinks[p];
    sink_writer_enter();
    g_hvs_version = hvs_version;
    const uint32_t cur = sink_word(p);
    const uint64_t hash = calc::edid_hash(edid, length);
    const bool same = length != 0u && length == sink.edid_len && hash == sink.edid_hash;
    if (same && (sink.rate_mask == 0u || calc::sink_word_ready(cur))) {
        sink_writer_exit(); /* nothing new: still silent, or still playing */
        return sink.rate_mask != 0u;
    }
    if (!same) {
        /* another monitor: take the port offline before its description changes */
        (void)__atomic_fetch_or(&sink.state, kSinkInvalidated, __ATOMIC_ACQ_REL);
        sink.rate_mask = calc::parse_edid_lpcm_rates(edid, length);
        sink.edid_len = static_cast<uint32_t>(length);
        sink.edid_hash = hash;
        if (monitor && monitor[0] != '\0') {
            size_t i = 0;
            for (; i + 1u < kMonitorNameMax && monitor[i] != '\0'; ++i)
                sink.monitor[i] = monitor[i];
            sink.monitor[i] = '\0';
        } else {
            (void)calc::edid_monitor_name(edid, length, sink.monitor, sizeof(sink.monitor));
        }
    }
    const uint32_t mask = sink.rate_mask;
    uint32_t next = cur;
    if (mask != 0u) {
        if (__atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE) == calc::kNoPort)
            __atomic_store_n(&g_preferred_port, p, __ATOMIC_RELEASE);
        next = calc::sink_word_next_ready(cur);
        /* publish the description before the state word; also orders against g_hw_claimed */
        __atomic_store_n(&sink.state, next, __ATOMIC_SEQ_CST);
    }
    sink_writer_exit();
    if (mask != 0u)
        klog("[MALUM-AUDIO] sink on port %u: \"%s\" HVS 0x%x rate mask 0x%02x generation %u (%s EDID)\n", p,
             sink.monitor[0] ? sink.monitor : "HDMI", hvs_version, mask, next >> kSinkGenerationShift,
             same ? "same" : "new");
    else
        klog("[MALUM-AUDIO] sink on port %u takes no 16-bit stereo LPCM (EDID %u bytes): no audio there\n", p,
             static_cast<uint32_t>(length));
    return mask != 0u;
}

/* Publish the IOAudioDevice once per boot, as soon as the hardware is claimed and a sink takes audio. */
bool publish_device_once() noexcept {
    if (__atomic_load_n(&g_hw_claimed, __ATOMIC_SEQ_CST) == 0u || !hw_link_ready()) return false;
    if (__atomic_exchange_n(&g_published, 1u, __ATOMIC_ACQ_REL) != 0u) return false;
    return engine_register_device(
        calc::fdt_hdmi_compatible(__atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE)));
}

/* IOAudioFamily loads and starts on a thread of its own: the caller is the display's hot-plug thread. */
void publish_thread(void *arg) noexcept {
    (void)arg;
    if (!publish_device_once()) klog("[MALUM-AUDIO] device not published for the connected sink\n");
    kpi_IOExitThread();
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
    if (!adopt_sink(port, edid, length, hvs_version, monitor))
        klog("[MALUM-AUDIO] boot sink on port %u not used for audio\n", port);
}

/* ------------------------------------------------------------------ */
/* Spec 3.3: invalidate_link().                                         */
/* ------------------------------------------------------------------ */

void invalidate_link(uint32_t port) noexcept {
    if (port >= 2u) return;
    const uint32_t old = __atomic_fetch_or(&g_sinks[port].state, kSinkInvalidated, __ATOMIC_ACQ_REL);
    if (calc::sink_word_ready(old))
        klog("[MALUM-AUDIO] HDMI link on port %u invalidated (state word 0x%08x)\n", port, old);
}

/* ------------------------------------------------------------------ */
/* Spec 3.4: sink_ready() (reconnect).                                  */
/* ------------------------------------------------------------------ */

void sink_ready(uint32_t port, const uint8_t *edid, size_t length, uint32_t hvs_version) noexcept {
    if (!enabled() || !adopt_sink(port, edid, length, hvs_version, nullptr)) return;
    if (__atomic_load_n(&g_hw_claimed, __ATOMIC_SEQ_CST) == 0u ||
        __atomic_load_n(&g_published, __ATOMIC_ACQUIRE) != 0u)
        return;
    if (!kpi_IOCreateThread(publish_thread, nullptr))
        klog("[MALUM-AUDIO] no thread to publish the audio device\n");
}

namespace {

/* Spec 5.8 / 9.5: control block inputs for a port. The FDT dmas cell transfer attributes map into the
 * control block, never into CS: bit 24 -> SRCI SIZE_128, bit 25 -> DESTI SIZE_128, bit 27 clear -> TI
 * WAIT_RESP = 1, bit 30 -> BURST_LENGTH = 3 in both SRCI and DESTI. The destination is the port's
 * HDMI_MAI_DATA FIFO; its address includes the window (spec 5.2). */
calc::cb_geometry port_geometry(uint32_t p) noexcept {
    const calc::dma_route &route = g_hw.route[p];
    calc::cb_geometry geom = {};
    geom.ring_phys = g_hw.ring_phys;
    geom.ring_bytes = kRingBytes;
    geom.cb_phys = g_hw.cb_phys;
    geom.fifo_phys = calc::mai_reg_addr(p, kMaiData);
    geom.dreq = route.dreq;
    geom.wait_resp = !route.no_wait_resp;
    geom.wide_source = route.wide_source;
    geom.wide_dest = route.wide_dest;
    geom.burst = route.burst;
    return geom;
}

void write_cb(uint32_t index, const calc::cb_words &w) noexcept {
    auto *cb = reinterpret_cast<volatile uint32_t *>(g_ring.uncached_va + kRingBytes + index * kCbSize);
    cb[0] = w.ti;
    cb[1] = w.src;
    cb[2] = w.srci;
    cb[3] = w.dest;
    cb[4] = w.desti;
    cb[5] = w.len;
    cb[6] = w.next_cb;
    cb[7] = w.reserved;
}

} // namespace

/* ------------------------------------------------------------------ */
/* Hardware preparation (spec 3.5, 4.2, 5.x, 9.1, 10.1).                */
/* ------------------------------------------------------------------ */

bool hw_prepare() noexcept {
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
    for (uint32_t p = 0; p < 2u; ++p)
        g_hw.route_ok[p] = calc::parse_dma_route(tree, p, g_hw.route[p]);
    kpi_IOFreeData(fdt_copy, static_cast<size_t>(fdt_len) + 8u);
    if (!g_hw.route_ok[0] && !g_hw.route_ok[1]) {
        klog("[MALUM-AUDIO] prepare failed: FDT DMA40 route discovery failed for both ports "
             "(controller, hdmi node, dmas cell or channel mask)\n");
        return false;
    }

    /* --- Spec 4.1: map every register bank, both ports: a sink may turn up on either later. --- */
    if (!g_mmio.dvp.map(kDvpClockBase, 0x10u) || !g_mmio.hd.map(kHdMaiBase, 0x100u) ||
        !g_mmio.dma.map(kDma40Base, 0x600u) || !g_ports[0].hdmi.map(kHdmiCoreBase0, 0x300u) ||
        !g_ports[0].phy.map(kHdmiPhyBase0, 0x300u) || !g_ports[0].rm.map(kHdmiRmBase0, 0x80u) ||
        !g_ports[0].packet.map(kPacketRamBase0, 0x200u) || !g_ports[1].hdmi.map(kHdmiCoreBase1, 0x300u) ||
        !g_ports[1].phy.map(kHdmiPhyBase1, 0x300u) || !g_ports[1].rm.map(kHdmiRmBase1, 0x80u) ||
        !g_ports[1].packet.map(kPacketRamBase1, 0x200u)) {
        klog("[MALUM-AUDIO] prepare failed: MMIO mapping failed (dvp/hd/hdmi/phy/rm/packet/dma)\n");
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

    /* --- Spec 10.1: allocate the pinned DMA region: 98,304-byte sample ring followed by the cyclic and
     * the one-shot 32-byte control blocks, 16 KiB host page aligned. --- */
    if (!g_ring.alloc(kRingBytes + 2u * kCbSize, kHostPageSize)) {
        klog("[MALUM-AUDIO] prepare failed: DMA ring allocation failed (%u bytes)\n",
             kRingBytes + 2u * kCbSize);
        return false;
    }
    g_hw.ring_phys = g_ring.phys;
    g_hw.cb_phys = g_ring.phys + kRingBytes;
    for (uint32_t p = 0; p < 2u; ++p) {
        calc::cb_words words = {};
        if (g_hw.route_ok[p] && !calc::build_cb(port_geometry(p), words)) {
            klog("[MALUM-AUDIO] port %u unusable: DMA control block geometry invalid (ring 0x%llx dreq %u)\n",
                 p, static_cast<uint64_t>(g_hw.ring_phys), g_hw.route[p].dreq);
            g_hw.route_ok[p] = false;
        }
    }
    if (!g_hw.route_ok[0] && !g_hw.route_ok[1]) {
        g_ring.release();
        return false;
    }

    /* --- Spec 7.3: boot-arg threshold override. --- */
    uint32_t thr = 0u;
    kpi_PE_parse_boot_argn("malum_hdmi_audio_thr", &thr, static_cast<int>(sizeof(thr)));
    if (thr != 0u)
        klog("[MALUM-AUDIO] boot-arg override malum_hdmi_audio_thr=0x%08x will be written to "
             "HDMI_MAI_THR\n",
             thr);

    g_hw.prepared = true;
    klog("[MALUM-AUDIO] prepare ok: DREQ HDMI0 %u (%s) HDMI1 %u (%s) ring phys 0x%llx\n", g_hw.route[0].dreq,
         g_hw.route_ok[0] ? "ok" : "no route", g_hw.route[1].dreq, g_hw.route_ok[1] ? "ok" : "no route",
         static_cast<uint64_t>(g_hw.ring_phys));
    return true;
}

/* ------------------------------------------------------------------ */
/* Spec 6.2 / 8.4 / 9.3 / 10.3 / 11: stream start.                      */
/* ------------------------------------------------------------------ */

int32_t hw_start_stream(uint32_t rate_hz, resume_frame_fn resume, void *ctx) noexcept {
    if (!g_hw.prepared) {
        klog("[MALUM-AUDIO] start rejected: no DMA ring (hardware not prepared)\n");
        return kOfflineReturn;
    }
    if (hw_unusable()) {
        klog("[MALUM-AUDIO] start rejected: DMA40 channel 10 %s\n",
             g_hw.dma_stuck ? "stuck from an earlier stop" : "stopped for halt or restart");
        return kOfflineReturn;
    }
    /* The sink comes first: without a live link the display driver may have the port's clocks off, and
     * no register of it is read. */
    const uint32_t word[2] = {sink_word(0u), sink_word(1u)};
    const uint32_t chosen = calc::pick_port(__atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE),
                                            g_hw.route_ok[0] ? word[0] : 0u, g_hw.route_ok[1] ? word[1] : 0u);
    if (chosen == calc::kNoPort) {
        klog("[MALUM-AUDIO] start rejected: no sink ready (state words 0x%08x 0x%08x)\n", word[0], word[1]);
        return kOfflineReturn;
    }
    g_hw.port = chosen;
    g_hw.snap_state = word[chosen];
    const uint32_t rate_mask = g_sinks[chosen].rate_mask;

    /* Spec 14.6: full start-attempt diagnostics. */
    const uint32_t hotplug = regs().hdmi.rd32(kHdmiHotplug);
    const uint32_t sched = regs().hdmi.rd32(kHdmiSchedulerControl);
    const uint32_t ram_cfg = regs().hdmi.rd32(kHdmiRamPacketConfig);
    const uint32_t ram_status = regs().hdmi.rd32(kHdmiRamPacketStatus);
    const uint32_t refclk = regs().phy.rd32(kPhyPllRefclk);
    const uint32_t post_kdiv = regs().phy.rd32(kPhyPostKdiv);
    const uint32_t vcoclk = regs().phy.rd32(kPhyVcoClkDiv);
    const uint32_t pll_cfg = regs().phy.rd32(kPhyPllCfg);
    const uint32_t word_sel = regs().phy.rd32(kPhyTmdsWordSel);
    const uint32_t rm_control = regs().rm.rd32(kRmControl);
    const uint32_t rm_offset = regs().rm.rd32(kRmOffset);
    const uint32_t rm_format = regs().rm.rd32(kRmFormat);
    calc::phy_rm_readback rb = {refclk, post_kdiv, vcoclk, rm_offset};
    const uint64_t tmds_hz = calc::recover_tmds_hz(rb);
    klog("[MALUM-AUDIO] start attempt: rate %u Hz, EDID rate mask 0x%02x, HOTPLUG=0x%x, "
         "SCHEDULER=0x%x, RAM_PACKET_CONFIG=0x%x, RAM_PACKET_STATUS=0x%x\n",
         rate_hz, rate_mask, hotplug, sched, ram_cfg, ram_status);
    klog("[MALUM-AUDIO] start diagnostics: PHY REFCLK=0x%x POST_KDIV=0x%x VCOCLK_DIV=0x%x "
         "PLL_CFG=0x%x WORD_SEL=0x%x | RM CONTROL=0x%x OFFSET=0x%x FORMAT=0x%x | TMDS=%llu Hz\n",
         refclk, post_kdiv, vcoclk, pll_cfg, word_sel, rm_control, rm_offset, rm_format, tmds_hz);

    const calc::rate_info *ri = calc::find_rate(rate_hz);
    if (!ri || !calc::rate_in_mask(rate_mask, rate_hz)) {
        klog("[MALUM-AUDIO] start rejected: unsupported PCM rate %u Hz (EDID mask 0x%02x)\n", rate_hz,
             rate_mask);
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

    /* Spec 11.3 / 12.3: snapshot the clock registers for the live-change checkpoints below and for the
     * watchdog (the state word was taken above). */
    g_hw.snap_rm_offset = rm_offset;
    g_hw.snap_vcodiv = vcoclk;
    g_hw.snap_infoframe_taken = false;
    g_hw.mai_touched = false;

    /* Spec 6.1: open the DVP audio clock gate, recording whether the driver opened it. */
    const uint32_t gate_bit = (g_hw.port == 1u) ? kDvpGateHdmi1Bit : kDvpGateHdmi0Bit;
    const uint32_t misc = g_mmio.dvp.rd32(kDvpMiscConfigOffset);
    g_hw.snap_dvp_ungated = false;
    if ((misc >> gate_bit) & 1u) {
        g_mmio.dvp.wr32(kDvpMiscConfigOffset, misc & ~(1u << gate_bit));
        g_hw.snap_dvp_ungated = true;
    }

    /* Spec 6.2 item 1: MAI must be idle (ENABLE == 0) before taking ownership, unless it is still running
     * because our own last stream lost its link. */
    const uint32_t mai_ctl = mai_rd(kMaiCtl);
    if ((mai_ctl & kMaiCtlEnable) != 0u) {
        if (!g_hw.mai_abandoned[g_hw.port]) {
            klog("[MALUM-AUDIO] start rejected: MAI already enabled by another owner (HDMI_MAI_CTL=0x%08x)\n",
                 mai_ctl);
            release_port();
            return kOfflineReturn;
        }
        mai_reset_and_flush();
    }
    g_hw.mai_abandoned[g_hw.port] = false;

    /* Spec 8.4 takeover: park packet RAM slot 4, save the firmware words. */
    if ((regs().hdmi.rd32(kHdmiRamPacketConfig) & (1u << kHdmiRamPacketEnableBit)) == 0u) {
        klog("[MALUM-AUDIO] start rejected: packet RAM globally disabled (bit 16 clear)\n");
        release_port();
        return kOfflineReturn;
    }
    g_hw.snap_infoframe_was_enabled = (regs().hdmi.rd32(kHdmiRamPacketConfig) & kAudioInfoFrameSlotBit) != 0u;
    regs().hdmi.wr32(kHdmiRamPacketConfig, regs().hdmi.rd32(kHdmiRamPacketConfig) & ~kAudioInfoFrameSlotBit);
    if (!wait_slot_parked()) {
        if (g_hw.snap_infoframe_was_enabled) {
            regs().hdmi.wr32(kHdmiRamPacketConfig,
                             regs().hdmi.rd32(kHdmiRamPacketConfig) | kAudioInfoFrameSlotBit);
        }
        klog("[MALUM-AUDIO] start failed: InfoFrame slot 4 did not go idle (CONFIG=0x%x STATUS=0x%x, "
             "was enabled: %d)\n",
             regs().hdmi.rd32(kHdmiRamPacketConfig), regs().hdmi.rd32(kHdmiRamPacketStatus),
             g_hw.snap_infoframe_was_enabled ? 1 : 0);
        release_port();
        return kOfflineReturn;
    }
    /* Spec 8.4 step 4: re-verify link and clock after taking the slot. */
    if (!link_and_clock_unchanged()) {
        klog("[MALUM-AUDIO] start aborted: link or clock changed during InfoFrame takeover\n");
        release_port();
        return kOfflineReturn;
    }
    auto *slot =
        reinterpret_cast<volatile uint32_t *>(regs().packet.raw() + kAudioInfoFrameSlot * kPacketSlotStride);
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        g_hw.saved_infoframe_words[w] = slot[w];
    g_hw.snap_infoframe_taken = true;
    klog("[MALUM-AUDIO] InfoFrame slot 4 acquired (firmware had it enabled: %s)\n",
         g_hw.snap_infoframe_was_enabled ? "yes" : "no");

    /* Spec 6.2 items 2-10: program MAI, HDMI input, packet config and ACR. The format, divider and
     * thresholds are in place before ENABLE. */
    g_hw.mai_touched = true;
    mai_reset_and_flush();
    mai_wr(kMaiSmp, calc::smp_register_value(rate_hz));
    /* Spec 5.2/6.2/6.4: AUDIO_FORMAT = 2 (LPCM) in bits [23:16], the MAI rate code in
     * bits [15:8]. */
    mai_wr(kMaiFmt, calc::fmt_register_value(rate_hz));
    uint32_t thr = hw_thr_override();
    if (thr == 0u) thr = hw_thr_default_word(g_hvs_version == 0x54u);
    mai_wr(kMaiThr, thr);
    mai_wr(kMaiCtl, kMaiCtlRun);
    regs().hdmi.wr32(kHdmiMaiConfig, kHdmiMaiConfigBitReverse | kHdmiMaiConfigFormatReverse | 0x3u);
    regs().hdmi.wr32(kHdmiMaiChannelMap, 0x10u);
    regs().hdmi.wr32(kHdmiAudioPacketConfig,
                     kHdmiZeroFlat | kHdmiZeroInactive | (8u << kHdmiBFrameIdentifierShift) | 0x3u);
    /* Spec 11.4: ACR N and CTS. Both CTS slots hold the same integer CTS so whichever
     * alternating slot the hardware selects produces the exact value (spec 6.2 item 10). */
    const uint32_t acr_n = calc::pick_acr_n(tmds_hz, rate_hz, ri->hdmi_n);
    const uint64_t cts = calc::acr_cts(tmds_hz, rate_hz, acr_n);
    regs().hdmi.wr32(kHdmiCts0, static_cast<uint32_t>(cts & 0xFFFFFULL));
    regs().hdmi.wr32(kHdmiCts1, static_cast<uint32_t>(cts & 0xFFFFFULL));
    regs().hdmi.wr32(kHdmiCrpCfg, (acr_n & 0xFFFFFULL) | kHdmiCrpExternalCts);

    /* Spec 8.3: write the 2-channel LPCM Audio InfoFrame and arm slot 4. */
    uint32_t words[kPacketSlotWords];
    calc::infoframe_packet_words(words);
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        slot[w] = words[w];
    regs().hdmi.wr32(kHdmiRamPacketConfig, regs().hdmi.rd32(kHdmiRamPacketConfig) | kAudioInfoFrameSlotBit);
    if (!wait_slot_active()) {
        klog("[MALUM-AUDIO] start failed: InfoFrame slot 4 did not start (CONFIG=0x%x STATUS=0x%x)\n",
             regs().hdmi.rd32(kHdmiRamPacketConfig), regs().hdmi.rd32(kHdmiRamPacketStatus));
        release_port();
        return kOfflineReturn;
    }

    /* Spec 12.3: final pre-kick checkpoint (link, clock, state word). */
    if (!link_and_clock_unchanged() || hw_unusable()) {
        klog("[MALUM-AUDIO] start aborted: link or clock changed before DMA kick\n");
        release_port();
        return kOfflineReturn;
    }

    /* Spec 9.3: kick DMA40 channel 10, at frame 0 with the cyclic block or at the timeline's current frame
     * with the one-shot block that links to it. */
    const calc::cb_geometry geom = port_geometry(g_hw.port);
    calc::cb_words words_cb = {};
    (void)calc::build_cb(geom, words_cb); /* validated in hw_prepare */
    write_cb(0u, words_cb);
    const uint32_t first = resume ? calc::align_resume_frame(resume(ctx), kRingFrames) : 0u;
    uint64_t kick_cb = g_hw.cb_phys;
    if (first != 0u && calc::build_resume_cb(geom, first, words_cb)) {
        write_cb(1u, words_cb);
        kick_cb += kCbSize;
    }
    platform::dsb_sy();
    dma_wr(kDmaCb, static_cast<uint32_t>(kick_cb >> 5));
    dma_wr(kDmaCs, kDmaCsActive | kDmaCsProt | g_hw.route[g_hw.port].cs_flags);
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
        (void)dma_halt(); /* spec 9.3 step 4: run the stop/abort procedure */
        release_port();
        return kOfflineReturn;
    }

    g_hw.info = {g_hw.port, acr_n, static_cast<uint32_t>(cts), tmds_hz};
    __atomic_store_n(&g_hw.owned, true, __ATOMIC_RELEASE);
    klog("[MALUM-AUDIO] stream started: port %u DMA channel %u PCM %u Hz TMDS %llu Hz N %u CTS %llu frame "
         "%u\n",
         g_hw.port, kDmaChannel, rate_hz, tmds_hz, acr_n, cts, first);
    return kIOReturnSuccess;
}

/* ------------------------------------------------------------------ */
/* Spec 6.5 / 8.4 / 9.4: stream stop.                                   */
/* ------------------------------------------------------------------ */

int32_t hw_stop_stream() noexcept {
    if (!__atomic_exchange_n(&g_hw.owned, false, __ATOMIC_ACQ_REL)) return kIOReturnSuccess;
    const bool idle = dma_halt();
    release_port();
    return idle ? kIOReturnSuccess : kIOReturnIOError;
}

/* Halt/restart: PSCI does not stop the DMA40, which would keep reading the ring while the next kernel
 * loads over it. Runs in the shutdown path, so no sleeping and no InfoFrame handshake. */
void quiesce() noexcept {
    if (!g_hw.prepared) return;
    __atomic_store_n(&g_hw.quiesced, true, __ATOMIC_RELEASE);
    if (!__atomic_exchange_n(&g_hw.owned, false, __ATOMIC_ACQ_REL)) return;
    const bool idle = dma_halt();
    if (link_and_clock_unchanged()) mai_reset_and_flush();
    klog("[MALUM-AUDIO] stopped for halt/restart (DMA %s)\n", idle ? "idle" : "stuck");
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
    volatile uint64_t *ring = hw_ring_base();
    uint32_t last = first + count;
    if (last > kRingFrames) last = kRingFrames;
    for (uint32_t f = first; f < last; ++f)
        ring[f] = static_cast<uint64_t>(calc::subframe_word(0, f, 0u, fs_code)) |
                  (static_cast<uint64_t>(calc::subframe_word(0, f, 1u, fs_code)) << 32);
}

/* ------------------------------------------------------------------ */
/* Accessors used by the engine (internal header).                      */
/* ------------------------------------------------------------------ */

bool hw_link_ready() noexcept {
    return calc::sink_word_ready(sink_word(0u)) || calc::sink_word_ready(sink_word(1u));
}

bool hw_unusable() noexcept {
    return g_hw.dma_stuck || __atomic_load_n(&g_hw.quiesced, __ATOMIC_ACQUIRE);
}

bool hw_stream_link_ok() noexcept {
    return link_and_clock_unchanged();
}

uint64_t hw_sink_key() noexcept {
    return static_cast<uint64_t>(sink_word(0u)) | (static_cast<uint64_t>(sink_word(1u)) << 32);
}

uint32_t hw_take_mai_errors() noexcept {
    if (!link_and_clock_unchanged()) return 0u;
    const uint32_t flags = mai_rd(kMaiCtl) & (kMaiCtlErrorf | kMaiCtlErrore | kMaiCtlDlate);
    if (flags != 0u) mai_wr(kMaiCtl, kMaiCtlRun | flags); /* write-one-to-clear */
    return flags;
}

hw_stream_info hw_get_stream_info() noexcept {
    return g_hw.info;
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
    if (link_and_clock_unchanged() && hdmi_active()) {
        const uint32_t ctl = mai_rd(kMaiCtl);
        klog("[MALUM-AUDIO] MAI/packet: CTL=0x%08x THR=0x%08x FMT=0x%08x SMP=0x%08x "
             "RAM_PACKET_STATUS=0x%08x\n",
             ctl, mai_rd(kMaiThr), mai_rd(kMaiFmt), mai_rd(kMaiSmp), regs().hdmi.rd32(kHdmiRamPacketStatus));
        klog("[MALUM-AUDIO] MAI/packet CTL decode: RESET=%u ERRORF=%u ERRORE=%u ENABLE=%u "
             "CHNUM=%u PAREN=%u EMPTY=%u FULL=%u WHOLSMP=%u CHALIGN=%u BUSY=%u DLATE=%u\n",
             (ctl >> 0) & 1u, (ctl >> 1) & 1u, (ctl >> 2) & 1u, (ctl >> 3) & 1u, (ctl >> 4) & 0xFu,
             (ctl >> 8) & 1u, (ctl >> 10) & 1u, (ctl >> 11) & 1u, (ctl >> 12) & 1u, (ctl >> 13) & 1u,
             (ctl >> 14) & 1u, (ctl >> 15) & 1u);
    }
}

volatile uint64_t *hw_ring_base() noexcept {
    return g_ring.valid() ? reinterpret_cast<volatile uint64_t *>(g_ring.uncached_va) : nullptr;
}

/* The device keeps the name and rates of the sink it was published for. */
static const sink_slot &first_sink() noexcept {
    const uint32_t p = __atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE);
    return g_sinks[p < 2u ? p : 0u];
}

const char *hw_sink_name() noexcept {
    return first_sink().monitor[0] != '\0' ? first_sink().monitor : "HDMI";
}

uint32_t hw_sink_rate_mask() noexcept {
    return first_sink().rate_mask;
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
    __atomic_store_n(&g_hw_claimed, 1u, __ATOMIC_SEQ_CST);
    if (!hw_link_ready()) {
        klog("[MALUM-AUDIO] no sink that takes audio yet: the device appears when one is connected\n");
        return false;
    }
    return publish_device_once();
}

} // namespace malum::hdmi_audio