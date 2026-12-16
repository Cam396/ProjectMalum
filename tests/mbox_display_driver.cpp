// Host regression test for vc_mailbox.cpp display settings (Note 1) and
// explicit display-selection batching (Issue #8).

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace {

alignas(4096) uint8_t g_mbox_reg[0x100] = {};
alignas(4096) uint8_t g_mbox_dma[4096] = {};

struct CapturedCall {
    uint32_t words[48];
    uint32_t count;
};
CapturedCall g_calls[16] = {};
uint32_t g_call_count = 0u;
uint32_t g_reply_len_override = 64u;
bool g_fail_double_buf = false;

}  // namespace

extern "C" {
void ravyn_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
void kpi_IOSleep(uint32_t) {}
void *kpi_IOMallocData(uint64_t sz) { return new uint8_t[sz](); }
void kpi_IOFreeData(void *p, uint64_t) { delete[] static_cast<uint8_t *>(p); }
ravyn::IOLock *kpi_IOLockAlloc(void) { return reinterpret_cast<ravyn::IOLock *>(new int(0)); }
void kpi_IOLockLock(ravyn::IOLock *) {}
void kpi_IOLockUnlock(ravyn::IOLock *) {}
void kpi_IOLockFree(ravyn::IOLock *l) { delete reinterpret_cast<int *>(l); }
void kpi_clock_get_uptime(uint64_t *r) { *r = 1000000ULL; }
void kpi_absolutetime_to_nanoseconds(uint64_t a, uint64_t *r) { *r = a; }
int kpi_PE_parse_boot_argn(const char *, void *, int) { return 0; }
bool kpi_ml_set_interrupts_enabled(bool) { return true; }
void *kpi_IOCreateThread(void (*)(void *), void *) { return reinterpret_cast<void *>(1); }
uintptr_t kpi_ml_io_map(uint64_t phys, uint64_t) {
    if (phys == 0x107c010000ULL || phys == 0x107c013000ULL || phys == 0x107c013880ULL) return reinterpret_cast<uintptr_t>(g_mbox_reg);
    if (phys == 0x06000000ULL) return reinterpret_cast<uintptr_t>(g_mbox_dma);
    return 0;
}
}  // extern "C"

namespace ravyn::nvme {
bool query_smart_temperature(uint32_t *) noexcept { return false; }
}
namespace ravyn::status {
void note_mbox_timeout() noexcept {}
void set_fan_state(uint32_t, uint32_t, uint32_t) noexcept {}
}
namespace ravyn::eth {
void get_mac_address(uint8_t out[6]) noexcept { std::memset(out, 0, 6); }
}
namespace ravyn::fan {
void update(uint32_t, uint32_t *) noexcept {}
}
namespace ravyn::cpu_report {
void acknowledged(uint32_t) noexcept {}
}

// Intercept proto::transact by specializing or wrapping call_property?
// Instead, we inspect/respond directly via a fake HwMboxOps!
// Wait: call_property uses g.reg and g.dma with proto::transact(ops, ring, ...).
// We can simulate the VideoCore firmware responder inside a background thread or simpler:
// hook kpi_IOLockUnlock? No, proto::transact runs BEFORE kpi_IOLockUnlock.
// Even cleaner: #define call_property? No, let's test the real call_property by having
// a tiny thread respond to kMboxWrite, OR override MmioRegion::wr32?
// Actually, proto::transact calls ops.wr_reg(kMboxWrite, word) then polls ops.rd_reg(kMboxStatus)!
// In host test, let's intercept via a responder thread on g_mbox_reg[kMboxWrite]!
#include <atomic>
#include <thread>

extern "C" int kpi_hz = 100;
#include "cpu_dvfs_governor.hpp"
extern "C" int kpi_ml_get_cpu_count() { return 4; }

namespace ravyn::cpu_report {
bool start(const ravyn::dvfs::Table &, uint32_t) noexcept { return false; }
} // namespace ravyn::cpu_report

namespace ravyn::eth {
uint64_t rp1_bar1_phys() noexcept { return 0; }
} // namespace ravyn::eth

#include "vc_mailbox.cpp"

namespace {

std::atomic<bool> g_stop_responder{false};

void respond_to_property_buffer(volatile uint32_t *buf) {
    const uint32_t total_bytes = buf[0];
    const uint32_t nwords = total_bytes / 4u;
    if (g_call_count < 16u && nwords <= 48u) {
        g_calls[g_call_count].count = nwords;
        for (uint32_t i = 0; i < nwords; ++i) g_calls[g_call_count].words[i] = buf[i];
        ++g_call_count;
    }
    buf[1] = 0x80000000u;  // response OK
    uint32_t i = 2u;
    while (i + 3u <= nwords && buf[i] != 0u) {
        const uint32_t tag = buf[i];
        const uint32_t blen = buf[i + 1u];
        const uint32_t val_words = blen / 4u;
        if (tag == 0x00040014u) {
            // GET_DISPLAY_SETTINGS (64-byte payload)
            buf[i + 2u] = 0x80000000u | g_reply_len_override;
            buf[i + 3u] = 1u;     // display_num
            buf[i + 4u] = 2560u;  // width
            buf[i + 5u] = 1440u;  // height
            buf[i + 6u] = 32u;    // depth (word 3)
            buf[i + 7u] = 10240u; // pitch (word 4)
            buf[i + 8u] = 2560u;  // virtual_width
            buf[i + 9u] = 2880u;  // virtual_height
            buf[i + 10u] = 12u;   // virtual_offset_x (word 7 - NOT pixel_order!)
            buf[i + 11u] = 34u;   // virtual_offset_y
            buf[i + 12u] = 1u;    // overscan_top
            buf[i + 13u] = 2u;    // overscan_bottom
            buf[i + 14u] = 3u;    // overscan_left
            buf[i + 15u] = 4u;    // overscan_right
            buf[i + 16u] = 1u;    // pixel_order (word 13)
            buf[i + 17u] = 2u;    // alpha_mode (word 14)
            buf[i + 18u] = 0u;    // pad
        } else if (tag == 0x00048013u) {
            buf[i + 2u] = 0x80000000u | 4u;
        } else if (tag == 0x00048003u || tag == 0x00048004u || tag == 0x00048009u) {
            buf[i + 2u] = 0x80000000u | 8u;
        } else if (tag == 0x00048005u || tag == 0x00048006u || tag == 0x0004800eu || tag == 0x00040002u) {
            buf[i + 2u] = 0x80000000u | 4u;
        } else if (tag == 0x00040001u) {
            // Allocate FB: optionally fail first (double-buffered) call
            buf[i + 2u] = 0x80000000u | 8u;
            if (g_fail_double_buf) {
                g_fail_double_buf = false;
                buf[i + 3u] = 0u;
                buf[i + 4u] = 0u;
            } else {
                buf[i + 3u] = 0xC1000000u;
                buf[i + 4u] = 1920u * 1080u * 4u;
            }
        } else if (tag == 0x00040008u) {
            buf[i + 2u] = 0x80000000u | 4u;
            buf[i + 3u] = 1920u * 4u;
        }
        i += 3u + val_words;
    }
}

void responder_loop() {
    auto *reg = reinterpret_cast<volatile uint32_t *>(g_mbox_reg + 0x3880u);
    // Start with RX empty (bit 30 = 0x40000000)
    reg[ravyn::mbox::proto::kMboxRegStatus / 4u] = ravyn::mbox::proto::kMboxEmpty;
    while (!g_stop_responder.load(std::memory_order_acquire)) {
        const uint32_t w = __atomic_exchange_n(
            reinterpret_cast<uint32_t *>(g_mbox_reg + 0x3880u + ravyn::mbox::proto::kMboxRegWrite), 0u, __ATOMIC_ACQ_REL);
        if (w != 0u) {
            const uint32_t slot_off = (w & ~0xFu) - static_cast<uint32_t>(ravyn::mbox::kMboxDmaPhys);
            respond_to_property_buffer(reinterpret_cast<volatile uint32_t *>(g_mbox_dma + slot_off));
            reg[ravyn::mbox::proto::kMboxRegRead / 4u] = w;
            __atomic_store_n(reinterpret_cast<uint32_t *>(g_mbox_reg + 0x3880u + ravyn::mbox::proto::kMboxRegStatus), 0u,
                             __ATOMIC_RELEASE);
        }
    }
}

}  // namespace

int main() {
    using namespace ravyn::mbox;
    g.lock = kpi_IOLockAlloc();
    assert(g.reg.map(kVcMboxPhys, 0x100u));
    assert(g.dma.map(kMboxDmaPhys, 4096u));
    g.ready = true;

    std::thread responder(responder_loop);

    // Wait briefly for responder to set kStatusEmpty
    while ((*reinterpret_cast<volatile uint32_t *>(g_mbox_reg + 0x3880u + ravyn::mbox::proto::kMboxRegStatus) & ravyn::mbox::proto::kMboxEmpty) == 0u) {
    }

    // 1. Note 1: get_display_settings uses 64-byte payload, validates length, and decodes exact fields
    DisplaySettings ds{};
    g_reply_len_override = 64u;
    assert(get_display_settings(1u, ds));
    assert(g_call_count == 1u);
    assert(g_calls[0].words[2] == 0x00040014u);
    assert(g_calls[0].words[3] == 64u);
    assert(ds.display_num == 1u);
    assert(ds.width == 2560u && ds.height == 1440u);
    assert(ds.depth == 32u && ds.pitch == 10240u);
    assert(ds.virtual_width == 2560u && ds.virtual_height == 2880u);
    assert(ds.virtual_offset_x == 12u && ds.virtual_offset_y == 34u);
    assert(ds.overscan_top == 1u && ds.overscan_bottom == 2u && ds.overscan_left == 3u && ds.overscan_right == 4u);
    assert(ds.pixel_order == 1u && ds.alpha_mode == 2u);

    // Truncated 32-byte reply MUST be rejected!
    g_reply_len_override = 32u;
    assert(!get_display_settings(1u, ds));

    // 2. Issue #8: explicit display selection batched with blank, vsync, virtual offset, and FB alloc + retry
    const uint32_t base_calls = g_call_count;
    assert(blank_screen_for_display(0u, true));
    assert(g_calls[base_calls].words[2] == 0x00048013u && g_calls[base_calls].words[5] == 0u);
    assert(g_calls[base_calls].words[6] == 0x00040002u && g_calls[base_calls].words[9] == 1u);

    assert(wait_vsync_for_display(0u));
    assert(g_calls[base_calls + 1u].words[2] == 0x00048013u && g_calls[base_calls + 1u].words[5] == 0u);
    assert(g_calls[base_calls + 1u].words[6] == 0x0004800eu);

    assert(set_virtual_offset_for_display(0u, 0u, 1080u));
    assert(g_calls[base_calls + 2u].words[2] == 0x00048013u && g_calls[base_calls + 2u].words[5] == 0u);
    assert(g_calls[base_calls + 2u].words[6] == 0x00048009u && g_calls[base_calls + 2u].words[10] == 1080u);

    // alloc_framebuffer_for_display retry (double_buffer=true fails -> retries double_buffer=false)
    // BOTH attempts must carry SET_DISPLAY_NUM (0x00048013) = 0!
    g_fail_double_buf = true;
    FramebufferInfo fbi{};
    assert(alloc_framebuffer_for_display(0u, 1920u, 1080u, 32u, fbi, true));
    assert(g_call_count == base_calls + 5u);
    assert(g_calls[base_calls + 3u].words[2] == 0x00048013u && g_calls[base_calls + 3u].words[5] == 0u);
    assert(g_calls[base_calls + 4u].words[2] == 0x00048013u && g_calls[base_calls + 4u].words[5] == 0u);
    assert(fbi.width == 1920u && fbi.height == 1080u && fbi.pitch == 1920u * 4u);

    g_stop_responder.store(true, std::memory_order_release);
    responder.join();
    kpi_IOLockFree(g.lock);
    return 0;
}
