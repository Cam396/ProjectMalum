// SPDX-License-Identifier: MIT
/* Host C++20 ASan+UBSan test driver for Malum's custom xHCI light-sleep wake hook
 * (cut out of drivers/rp1/xhci_rp1.cpp) and USB storage pre-sleep flush
 * (cut out of drivers/rp1/usb_storage_rp1.cpp). */

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "quiesce_policy.hpp"
#include "rp1_msi.hpp"
#include "sleep_pi5.hpp"
#include "usb_attachment.hpp"

namespace malum {
struct OSObject {};
struct IORegistryEntry : OSObject {};
struct IOService : IORegistryEntry {};
struct IOLock {
    std::mutex m;
};
using IOReturn = int;
inline constexpr IOReturn kIOReturnSuccess = 0;
inline constexpr IOReturn kIOReturnError = -1;
using IOInterruptHandlerFn = void (*)(OSObject *, void *, IOService *, int);
inline constexpr int kThreadUnint = 0;
inline constexpr int kThreadWaiting = 0;
inline constexpr int kThreadTimedOut = 1;
inline constexpr int kThreadAwakened = 0;

namespace usb {
inline constexpr uint32_t kCompSuccess = 1u;
inline constexpr uint32_t kCompShortPkt = 13u;
} // namespace usb

namespace usb_stor {
struct BulkDeviceConfig {
    void *transport_ctx = nullptr;
    uint8_t hc_idx = 0u;
    uint8_t slot_id = 0u;
    bool is_connected = true;
    bool connected() const noexcept { return is_connected; }
};
} // namespace usb_stor
} // namespace malum

namespace malum::xhci {
using namespace malum;

struct StopWorker : std::exception {};

struct FakeMmio;
struct MmioRegion {
    FakeMmio *dev = nullptr;
    uint32_t rd32(uint32_t off) const;
    void wr32(uint32_t off, uint32_t v) const;
    void wr32_relaxed(uint32_t off, uint32_t v) const { wr32(off, v); }
};

struct alignas(16) Trb {
    uint32_t p0, p1, status, ctrl;
};

struct DmaPage {
    void *nc_va = nullptr;
    uint64_t pa = 0u;
};

struct HidDeviceCtx {
    bool active = false;
    uint8_t hc_idx = 0u;
    volatile bool out_pending = false;
};

struct HubState {
    uint8_t ports = 0u;
};

struct FakeReadiness {
    bool due(uint64_t) const { return false; }
};
struct FakeProbe {
    FakeReadiness readiness;
    bool resume() { return true; }
};
struct DmaBuffer {
    uint8_t *va = nullptr;
    uint64_t pa = 0u;
    uint32_t size = 0u;
};

struct BulkTransportCtx {
    FakeProbe probe;
    bool active = false;
    uint8_t hc_idx = 0u;
    uint8_t slot_id = 0u;
    uint8_t in_dci = 0u;
    uint8_t out_dci = 0u;
    uint16_t in_mps = 512u;
    uint16_t out_mps = 512u;
    DmaPage in_ring{};
    DmaPage out_ring{};
    uint32_t in_enq = 0u;
    uint32_t out_enq = 0u;
    uint8_t in_pcs = 1u;
    uint8_t out_pcs = 1u;
    DmaBuffer xfer_buf{};
};
struct DeviceDone {};

#include "usb_sleep_types.inc"

inline constexpr uint32_t kOpUsbCmdRs = 1u << 0;

struct XhciController {
    bool online = false;
    uint8_t idx = 0u;
    MmioRegion mmio{};
    uint32_t op_off = 0x20u;
    uint32_t db_off = 0x2000u;
    uint32_t rt_off = 0x1000u;
    uint32_t max_slots = 16u;
    uint32_t max_ports = 4u;
    uint32_t ctx_size = 64u;
    uint32_t cmd_enq = 0u;
    uint8_t cmd_pcs = 1u;
    uint32_t evt_deq = 0u;
    uint8_t evt_ccs = 1u;
    IOLock *lock = nullptr;
    uint8_t port_enumerated[16]{};
    uint8_t port_tries[16]{};
    uint8_t port_slot[16]{};
    uint8_t slot_live[kMaxSlotsPerHc + 1u]{};
    HubState hub[kMaxSlotsPerHc + 1u]{};
    DmaPage evt_ring{};

    bool irq_routed = false;
    bool irq_enabled = false;
    bool irq_level = false;
    IOService *irq_nub = nullptr;
    volatile uint32_t irq_hits = 0u;
    volatile uint32_t irq_empty = 0u;
    volatile uint32_t irq_pending = 0u;
    bool sleep_armed = false;
    bool sleep_wake_paused = false;
    bool sleep_started_irq = false;
    bool sleep_saved_ewe = false;
    bool sleep_early_wake = false;
    uint32_t sleep_saved_imod = 0u;
};

struct UsbDriverState {
    XhciController hc[kNumControllers];
    HidDeviceCtx hid[kMaxHidDevs];
    BulkTransportCtx bulk[1];
    uint64_t rp1_bar1_pa = 0x1c00000000ULL;
    uint32_t irq_wake = 0u;
    bool irq_on = false;
    bool sleeping = false;
    uint32_t irq_wakeups = 0u;
    uint32_t irq_late = 0u;
    uint32_t irq_storms = 0u;
};

UsbDriverState *g_usb = nullptr;
bool g_sleep_hook_added = false;
bool g_sleep_warned_no_wake = false;

inline uint64_t to_rp1_dma(uint64_t host_pa) {
    return host_pa | kRp1DmaHiMask;
}
inline uint32_t op_rd32(const XhciController &hc, uint32_t off) {
    return hc.mmio.rd32(hc.op_off + off);
}
inline void op_wr32(const XhciController &hc, uint32_t off, uint32_t v) {
    hc.mmio.wr32(hc.op_off + off, v);
}
inline uint32_t ir_rd32(const XhciController &hc, uint32_t off) {
    return hc.mmio.rd32(hc.rt_off + 0x20u + off);
}
inline void ir_wr32(const XhciController &hc, uint32_t off, uint32_t v) {
    hc.mmio.wr32(hc.rt_off + 0x20u + off, v);
}

namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) {
        if (l) l->m.lock();
    }
    ~ScopedIoLock() {
        if (l) l->m.unlock();
    }
};
template <class Fn> bool wait_us_until(uint32_t, uint32_t, Fn &&fn) {
    for (int i = 0; i < 10; ++i)
        if (fn()) return true;
    return false;
}
} // namespace platform

struct FakeMmio {
    uint32_t usbcmd = kOpUsbCmdRs | kOpUsbCmdInte;
    uint32_t usbsts = 0u;
    uint32_t iman = 0u;
    uint32_t imod = kIrImodDefault;
    uint32_t erdp_lo = 0u;
    uint32_t erdp_hi = 0u;
    uint32_t portsc[16]{};
    bool ehb = false;

    uint32_t seq = 0u;
    uint32_t last_eint_clear_seq = 0u;
    uint32_t last_iman_ip_clear_seq = 0u;
    uint32_t last_iman_ie_on_seq = 0u;
    uint32_t erdp_ehb_clears = 0u;
    bool ped_cleared_by_write = false;
};

struct Harness {
    FakeMmio hw[kNumControllers];
    Trb evt_rings[kNumControllers][kRingTrbs]{};
    uint32_t evt_enq[kNumControllers]{};
    uint8_t evt_pcs[kNumControllers]{1u, 1u};
    IOLock locks[kNumControllers];
    IOService fake_nub;

    bool sleep_requested = true;
    unsigned fdt_usb_mask = 0x3u;
    bool nub_present = true;
    bool msi_prepare_ok = true;
    bool msi_route_ok[kNumControllers] = {true, true};
    bool deliver_selftest_irq[kNumControllers] = {true, true};
    bool add_wake_spi_ok[512];
    bool flush_result = true;

    std::atomic<uint64_t> fake_now_us{4000000u};
    std::atomic<uint32_t> event_seq{0u};
    std::atomic<uint32_t> flush_calls{0u};
    std::atomic<uint32_t> flush_seq{0u};
    std::atomic<uint32_t> route_calls{0u};
    std::atomic<uint32_t> first_arm_seq{0u};
    std::atomic<uint32_t> ack_calls{0u};
    std::atomic<uint32_t> register_calls{0u};
    std::atomic<uint32_t> unregister_calls{0u};
    std::atomic<uint32_t> hid_events_dispatched{0u};
    std::atomic<uint32_t> add_wake_spi_calls{0u};
    std::atomic<uint64_t> last_wake_time{0u};
    std::atomic<uint32_t> set_wake_time_calls{0u};
    std::atomic<uint32_t> user_wake_calls{0u};
    uint32_t wake_spi_bitmap[16]{};

    sleep::Hook registered_hook{};
    bool hook_registered = false;
    IOInterruptHandlerFn handlers[kNumControllers]{};
    void *handler_refcons[kNumControllers]{};
    bool irq_enabled[kNumControllers]{};

    std::mutex log_mu;
    std::vector<std::string> logs;

    std::mutex wait_mu;
    std::condition_variable wait_cv;
    bool wakeup_pending = false;
    std::atomic<bool> stop_worker{false};

    Trb bulk_rings[2][kRingTrbs]{};
    uint8_t bulk_buf[4096]{};
    uint64_t last_bulk_trb_dma = 0u;
    std::function<void(XhciController &, uint8_t, uint8_t)> on_bulk_db;

    Harness() {
        for (bool &b : add_wake_spi_ok)
            b = true;
    }
};

Harness *g_h = nullptr;

uint32_t MmioRegion::rd32(uint32_t off) const {
    if (off == 0x20u + kOpUsbCmd) return dev->usbcmd;
    if (off == 0x20u + kOpUsbSts) return dev->usbsts;
    if (off >= 0x20u + kOpPortScBase && off < 0x20u + kOpPortScBase + 16u * 0x10u &&
        ((off - (0x20u + kOpPortScBase)) & 0xFu) == 0u) {
        const uint32_t p = (off - (0x20u + kOpPortScBase)) / 0x10u;
        return dev->portsc[p];
    }
    if (off == 0x1020u + kIrIman) return dev->iman;
    if (off == 0x1020u + kIrImod) return dev->imod;
    if (off == 0x1020u + kIrErdpLo) return (dev->erdp_lo & ~kIrErdpEhb) | (dev->ehb ? kIrErdpEhb : 0u);
    if (off == 0x1020u + kIrErdpHi) return dev->erdp_hi;
    return 0u;
}

void MmioRegion::wr32(uint32_t off, uint32_t v) const {
    if (off == 0x20u + kOpUsbCmd) {
        dev->usbcmd = v;
        return;
    }
    if (off == 0x20u + kOpUsbSts) {
        if (v & kOpUsbStsEint) {
            dev->usbsts &= ~kOpUsbStsEint;
            dev->last_eint_clear_seq = ++dev->seq;
        }
        return;
    }
    if (off >= 0x20u + kOpPortScBase && off < 0x20u + kOpPortScBase + 16u * 0x10u &&
        ((off - (0x20u + kOpPortScBase)) & 0xFu) == 0u) {
        const uint32_t p = (off - (0x20u + kOpPortScBase)) / 0x10u;
        if (v & (1u << 1)) { /* PED is RW1CS: writing 1 disables the port! */
            dev->portsc[p] &= ~(1u << 1);
            dev->ped_cleared_by_write = true;
        }
        /* Clear RW1C bits 17..23 */
        dev->portsc[p] &= ~(v & kOpPortScChangeMask);
        /* Preserve PP (bit 9) from write */
        dev->portsc[p] = (dev->portsc[p] & ~(1u << 9)) | (v & (1u << 9));
        return;
    }
    if (off == 0x1020u + kIrIman) {
        if (v & kIrImanIp) {
            dev->iman &= ~kIrImanIp;
            dev->last_iman_ip_clear_seq = ++dev->seq;
        }
        if (v & kIrImanIe) {
            dev->iman |= kIrImanIe;
            dev->last_iman_ie_on_seq = ++dev->seq;
            uint32_t expected = 0u;
            g_h->first_arm_seq.compare_exchange_strong(expected, g_h->event_seq.fetch_add(1u) + 1u);
        } else {
            dev->iman &= ~kIrImanIe;
        }
        return;
    }
    if (off == 0x1020u + kIrImod) {
        dev->imod = v;
        return;
    }
    if (off == 0x1020u + kIrErdpLo) {
        dev->erdp_lo = v & ~kIrErdpEhb;
        if (v & kIrErdpEhb) {
            dev->ehb = false;
            dev->erdp_ehb_clears++;
        }
        return;
    }
    if (off == 0x1020u + kIrErdpHi) {
        dev->erdp_hi = v;
        return;
    }
}

void post_event_trb_full(uint32_t c, uint32_t trb_type, uint8_t slot, uint8_t ep, uint64_t trb_dma,
                         bool raise_irq) {
    Trb &slot_trb = g_h->evt_rings[c][g_h->evt_enq[c]];
    slot_trb.p0 = static_cast<uint32_t>(trb_dma & 0xFFFFFFFFULL);
    slot_trb.p1 = static_cast<uint32_t>(trb_dma >> 32);
    slot_trb.status = 1u << 24;
    slot_trb.ctrl = (static_cast<uint32_t>(slot) << 24) | (static_cast<uint32_t>(ep) << 16) |
                    (trb_type << 10) | (g_h->evt_pcs[c] & 1u);
    g_h->evt_enq[c]++;
    if (g_h->evt_enq[c] >= kRingTrbs) {
        g_h->evt_enq[c] = 0u;
        g_h->evt_pcs[c] ^= 1u;
    }
    FakeMmio &hw = g_h->hw[c];
    const bool can_assert = !hw.ehb && (hw.usbcmd & kOpUsbCmdInte) != 0u && (hw.iman & kIrImanIe) != 0u;
    hw.ehb = true;
    hw.usbsts |= kOpUsbStsEint;
    hw.iman |= kIrImanIp;
    if (raise_irq && can_assert && g_h->irq_enabled[c] && g_h->handlers[c]) {
        g_h->handlers[c](&g_h->fake_nub, g_h->handler_refcons[c], &g_h->fake_nub,
                         static_cast<int>(kXhciMsiVectorBase + c));
    }
}

void post_event_trb(uint32_t c, uint32_t trb_type, bool raise_irq) {
    post_event_trb_full(c, trb_type, 0u, 0u, 0u, raise_irq);
}

void klog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_h->log_mu);
    g_h->logs.emplace_back(buf);
}

uint64_t now_usec() {
    return g_h->fake_now_us.fetch_add(1000u, std::memory_order_relaxed);
}
void kpi_IOSleep(uint32_t ms) {
    g_h->fake_now_us.fetch_add(uint64_t(ms) * 1000u, std::memory_order_relaxed);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (g_h->stop_worker.load()) throw StopWorker{};
}
void kpi_PE_parse_boot_argn(const char *name, void *val, int) {
    if (std::strcmp(name, "malum_xhci_irq") == 0) *static_cast<uint32_t *>(val) = 0u;
    if (std::strcmp(name, "malum_xhci_irq_level") == 0) *static_cast<uint32_t *>(val) = 0u;
}
IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(char *) {
    return g_h->nub_present ? &g_h->fake_nub : nullptr;
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *o, const char *) {
    return o;
}
void kpi_OSObject_release(const OSObject *) {}
IOReturn kpi_IOService_registerInterrupt(IOService *, int idx, OSObject *, IOInterruptHandlerFn fn,
                                         void *ref) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->handlers[c] = fn;
    g_h->handler_refcons[c] = ref;
    g_h->register_calls++;
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_unregisterInterrupt(IOService *, int idx) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->handlers[c] = nullptr;
    g_h->unregister_calls++;
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_enableInterrupt(IOService *, int idx) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->irq_enabled[c] = true;
    return kIOReturnSuccess;
}
IOReturn kpi_IOService_disableInterrupt(IOService *, int idx) {
    const uint32_t c = static_cast<uint32_t>(idx) - kXhciMsiVectorBase;
    assert(c < kNumControllers);
    g_h->irq_enabled[c] = false;
    return kIOReturnSuccess;
}
void kpi_clock_get_uptime(uint64_t *out) {
    *out = g_h->fake_now_us.load();
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) {
    *out = ns / 1000u;
}
int kpi_assert_wait_deadline(volatile void *, int, uint64_t) {
    return kThreadWaiting;
}
int kpi_thread_wakeup_prim(volatile void *, bool, int) {
    {
        std::lock_guard<std::mutex> lk(g_h->wait_mu);
        g_h->wakeup_pending = true;
    }
    g_h->wait_cv.notify_all();
    return 0;
}
int kpi_thread_block(void *) {
    std::unique_lock<std::mutex> lk(g_h->wait_mu);
    const bool woken = g_h->wait_cv.wait_for(lk, std::chrono::milliseconds(5),
                                             []() { return g_h->wakeup_pending || g_h->stop_worker.load(); });
    const bool was_pending = g_h->wakeup_pending;
    g_h->wakeup_pending = false;
    lk.unlock();
    if (g_h->stop_worker.load()) throw StopWorker{};
    return (woken || was_pending) ? kThreadAwakened : kThreadTimedOut;
}

bool submit_cmd(XhciController &hc, uint32_t, uint32_t, uint32_t, uint32_t ctrl, Trb &comp) {
    assert(((ctrl >> 10) & 0x3Fu) == kTrbNoOpCmd);
    const bool should_fire = g_h->deliver_selftest_irq[hc.idx] && (g_h->hw[hc.idx].imod == 0u);
    post_event_trb(hc.idx, kTrbCmdCompEvt, should_fire);
    comp.ctrl = (kTrbCmdCompEvt << 10);
    return true;
}

void mem_copy(void *dst, const void *src, size_t n) {
    std::memcpy(dst, src, n);
}
void cpu_cache_clean(const void *, size_t) {}
void cpu_cache_clean_inv(const void *, size_t) {}
void udelay(uint32_t) {}
void ring_reserve(Trb *, uint64_t, uint32_t &, uint8_t &, uint32_t) {}
uint64_t ring_push(Trb *, uint64_t ring_dma, uint32_t &enq, uint8_t &, uint32_t, uint32_t, uint32_t,
                   uint32_t) {
    const uint64_t dma = ring_dma + static_cast<uint64_t>(enq) * sizeof(Trb);
    enq = (enq + 1u) % (kRingTrbs - 1u);
    g_h->last_bulk_trb_dma = dma;
    return dma;
}
void ring_db(XhciController &hc, uint8_t slot_id, uint8_t dci) {
    if (g_h->on_bulk_db) g_h->on_bulk_db(hc, slot_id, dci);
}
bool resync_bulk_ep_locked(XhciController &, BulkTransportCtx &, bool) {
    return false;
}
void dispatch_hid_xfer_event_locked(XhciController &, const Trb &) {
    g_h->hid_events_dispatched++;
}
void recover_hid_eps_locked(XhciController &) {}
void send_hid_output_reports_locked(XhciController &) {}
void teardown_port_slot_locked(XhciController &, uint32_t) {}
bool enumerate_port_locked(XhciController &, uint32_t) {
    return false;
}
void scan_hub_locked(XhciController &, uint8_t, bool) {}
void hid_watchdog_locked(XhciController &) {}
DeviceDone stop_bulk_locked(XhciController &, BulkTransportCtx &) {
    return {};
}
void release_bulk_memory(BulkTransportCtx &, DeviceDone) {}

} // namespace malum::xhci

namespace malum::bootdev {
unsigned usb_interrupts() {
    return malum::xhci::g_h->fdt_usb_mask;
}
} // namespace malum::bootdev

namespace malum::pwrbtn {
void on_wake(bool by_button) noexcept {
    if (by_button) malum::xhci::g_h->user_wake_calls++;
}
} // namespace malum::pwrbtn

namespace malum::rp1::msi {
bool prepare(uint64_t) noexcept {
    return malum::xhci::g_h->msi_prepare_ok;
}
bool route(unsigned line, unsigned vector, Trigger, unsigned) noexcept {
    const uint32_t c = vector - malum::xhci::kXhciMsiVectorBase;
    assert(c < malum::xhci::kNumControllers);
    assert(line == malum::xhci::kXhciMsiLines[c]);
    malum::xhci::g_h->route_calls++;
    return malum::xhci::g_h->msi_route_ok[c];
}
void acknowledge(unsigned) noexcept {
    malum::xhci::g_h->ack_calls++;
}
} // namespace malum::rp1::msi

namespace malum::sleep {
bool requested() noexcept {
    return malum::xhci::g_h->sleep_requested;
}
bool add_hook(const Hook &hook) noexcept {
    malum::xhci::g_h->registered_hook = hook;
    malum::xhci::g_h->hook_registered = true;
    return true;
}
bool add_wake_spi(uint32_t intid) noexcept {
    malum::xhci::g_h->add_wake_spi_calls++;
    if (intid < 32u || intid >= 512u || !malum::xhci::g_h->add_wake_spi_ok[intid]) return false;
    malum::xhci::g_h->wake_spi_bitmap[intid / 32u] |= (1u << (intid % 32u));
    return true;
}
void set_wake_time(uint64_t counter) noexcept {
    malum::xhci::g_h->last_wake_time.store(counter);
    malum::xhci::g_h->set_wake_time_calls++;
}
} // namespace malum::sleep

namespace malum::usb_stor {
bool flush_all_caches() noexcept {
    malum::xhci::g_h->flush_calls++;
    malum::xhci::g_h->flush_seq.store(malum::xhci::g_h->event_seq.fetch_add(1u) + 1u);
    return malum::xhci::g_h->flush_result;
}
} // namespace malum::usb_stor

namespace malum::xhci {
#include "usb_sleep.inc"

void reset_env(UsbDriverState &st, Harness &h) {
    st = UsbDriverState{};
    h.~Harness();
    new (&h) Harness{};
    g_usb = &st;
    g_h = &h;
    g_sleep_hook_added = false;
    g_sleep_warned_no_wake = false;
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        XhciController &hc = st.hc[c];
        hc.online = true;
        hc.idx = static_cast<uint8_t>(c);
        hc.mmio.dev = &h.hw[c];
        hc.lock = &h.locks[c];
        hc.evt_ring.nc_va = h.evt_rings[c];
        hc.evt_ring.pa = 0x40000000ULL + c * 0x1000ULL;
    }
}

bool wake_spi_set(const Harness &h, uint32_t intid) {
    return (h.wake_spi_bitmap[intid / 32u] & (1u << (intid % 32u))) != 0u;
}

bool has_log_containing(Harness &h, const char *needle) {
    std::lock_guard<std::mutex> lk(h.log_mu);
    for (const auto &s : h.logs)
        if (s.find(needle) != std::string::npos) return true;
    return false;
}

/* 1. Without malum_sleep=1, register_sleep() does nothing. With it, registers "usb" once. */
void test_registration_and_ready() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.sleep_requested = false;
    register_sleep();
    assert(!h.hook_registered);

    h.sleep_requested = true;
    register_sleep();
    assert(h.hook_registered);
    assert(std::strcmp(h.registered_hook.name, "usb") == 0);
    assert(h.registered_hook.ready(sleep::Kind::Light));
    assert(!h.registered_hook.ready(sleep::Kind::Deep));
    assert(!h.registered_hook.ready(sleep::Kind::None));

    /* ready() stays true when FDT has no RP1 USB MSI-X wiring, and logs why. */
    reset_env(st, h);
    h.fdt_usb_mask = 0u;
    assert(usb_sleep_ready(sleep::Kind::Light));
    assert(has_log_containing(h, "keyboard and mouse will not wake"));
}

/* 2. Polling mode: flush disks -> route & enable MSI-X -> clear EWE/PORTSC/stale ring -> add_wake_spi;
 *    did_wake puts driver back in polling mode; second sleep reuses irq_routed without re-routing. */
void test_polling_mode_two_sleeps() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    /* Set EWE=1, stale PORTSC change bits + PP + PED, stuck EHB, stale HID event. */
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        h.hw[c].usbcmd = kOpUsbCmdRs | kOpUsbCmdInte | kOpUsbCmdEwe;
        h.hw[c].portsc[0] = (1u << 0) | (1u << 1) | (1u << 9) | (1u << 17) | (1u << 21) | (1u << 22);
        h.hw[c].ehb = true;
        h.hw[c].usbsts = kOpUsbStsEint;
        h.hw[c].iman = kIrImanIp;
    }
    post_event_trb(0u, kTrbXferEvt, false);

    usb_will_sleep(sleep::Kind::Light);

    assert(h.flush_calls.load() == 1u);
    assert(h.flush_seq.load() > 0u && h.flush_seq.load() < h.first_arm_seq.load());
    assert(h.route_calls.load() == 2u);
    assert(h.register_calls.load() == 2u);
    assert(h.hid_events_dispatched.load() == 1u);
    assert(wake_spi_set(h, 167u) && wake_spi_set(h, 168u));
    assert(st.sleeping);
    assert(!st.irq_on);

    for (uint32_t c = 0; c < kNumControllers; ++c) {
        assert(st.hc[c].irq_routed);
        assert(st.hc[c].irq_enabled);
        assert(st.hc[c].sleep_armed);
        assert(st.hc[c].sleep_started_irq);
        assert((h.hw[c].usbcmd & kOpUsbCmdEwe) == 0u);
        assert((h.hw[c].usbcmd & kOpUsbCmdInte) != 0u);
        assert((h.hw[c].portsc[0] & kOpPortScChangeMask) == 0u);
        assert((h.hw[c].portsc[0] & (1u << 1)) != 0u); /* PED preserved */
        assert((h.hw[c].portsc[0] & (1u << 9)) != 0u); /* PP preserved */
        assert(!h.hw[c].ped_cleared_by_write);
        assert(!h.hw[c].ehb);
        assert((h.hw[c].usbsts & kOpUsbStsEint) == 0u);
        assert((h.hw[c].iman & kIrImanIp) == 0u);
        assert((h.hw[c].iman & kIrImanIe) != 0u);
        assert(h.hw[c].imod == 0u);
        assert(h.hw[c].last_eint_clear_seq < h.hw[c].last_iman_ip_clear_seq);
    }

    usb_did_wake(sleep::Kind::Light, sleep::Reason::Interrupt);

    assert(!st.sleeping);
    assert(!st.irq_on);
    assert(h.unregister_calls.load() == 2u);
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        assert(st.hc[c].irq_routed);   /* stays routed */
        assert(!st.hc[c].irq_enabled); /* back to polling */
        assert(!st.hc[c].sleep_armed);
        assert(!st.hc[c].sleep_started_irq);
        assert((h.hw[c].iman & kIrImanIe) == 0u);
        assert(h.hw[c].imod == kIrImodDefault);
        assert((h.hw[c].usbcmd & kOpUsbCmdEwe) != 0u); /* restored */
    }

    /* Second sleep: must NOT re-call rp1::msi::route(), must still arm & call add_wake_spi. */
    usb_will_sleep(sleep::Kind::Light);
    assert(h.route_calls.load() == 2u);
    assert(h.register_calls.load() == 4u);
    assert(h.add_wake_spi_calls.load() == 4u);
    assert(st.hc[0].sleep_armed && st.hc[1].sleep_armed);

    /* WillNotSleep aborts cleanly via did_wake(Light, Never). */
    usb_did_wake(sleep::Kind::Light, sleep::Reason::Never);
    assert(!st.sleeping);
    assert(!st.hc[0].irq_enabled && !st.hc[1].irq_enabled);
    assert(h.unregister_calls.load() == 4u);
}

/* 3. IRQ mode (malum_xhci_irq=1): stays in IRQ mode across sleep/wake without re-registering. */
void test_irq_mode_stays_irq() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    assert(start_interrupts(st.rp1_bar1_pa, false, 0x3u));
    st.irq_on = true;
    assert(h.route_calls.load() == 2u && h.register_calls.load() == 2u);

    usb_will_sleep(sleep::Kind::Light);
    assert(h.route_calls.load() == 2u);
    assert(h.register_calls.load() == 2u);
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        assert(st.hc[c].sleep_armed);
        assert(!st.hc[c].sleep_started_irq);
        assert((h.hw[c].iman & kIrImanIe) != 0u);
        assert(h.hw[c].imod == 0u);
    }

    usb_did_wake(sleep::Kind::Light, sleep::Reason::Interrupt);
    assert(st.irq_on);
    assert(h.unregister_calls.load() == 0u);
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        assert(st.hc[c].irq_enabled);
        assert(h.hw[c].imod == kIrImodDefault);
        assert((h.hw[c].iman & kIrImanIe) == 0u);
    }
    stop_interrupts();
}

/* 4. Concurrent worker thread running in IRQ mode must NOT undo will_sleep's IMAN.IE arming. */
void test_concurrent_worker_does_not_disarm() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    assert(start_interrupts(st.rp1_bar1_pa, false, 0x3u));
    st.irq_on = true;

    std::thread worker([]() {
        try {
            xhci_worker_thread(nullptr);
        } catch (const StopWorker &) {
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    usb_will_sleep(sleep::Kind::Light);

    /* Let worker run while sleeping is true; IMAN.IE must remain armed on both controllers. */
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    for (uint32_t c = 0; c < kNumControllers; ++c) {
        platform::ScopedIoLock lk(st.hc[c].lock);
        assert(st.hc[c].sleep_armed);
        assert((h.hw[c].iman & kIrImanIe) != 0u);
    }

    usb_did_wake(sleep::Kind::Light, sleep::Reason::Button);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    h.stop_worker.store(true);
    kpi_thread_wakeup_prim(&st.irq_wake, true, kThreadAwakened);
    worker.join();
    stop_interrupts();
}

/* 5. Early interrupt arriving while falling asleep triggers set_wake_time(nonzero); did_wake clears it
 *    and signals user-activity wake on Reason::Time, but not on cancelled sleep (Reason::Never) or
 *    timed wake without an early USB event. */
void test_early_interrupt_while_falling_asleep() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);

    /* Twice in a row: early USB wake -> Reason::Time signals user wake once per cycle. */
    for (uint32_t rep = 1u; rep <= 2u; ++rep) {
        usb_will_sleep(sleep::Kind::Light);
        post_event_trb(0u, kTrbXferEvt, true);
        assert(h.last_wake_time.load() != 0u);
        assert(st.hc[0].sleep_early_wake);

        usb_did_wake(sleep::Kind::Light, sleep::Reason::Time);
        assert(h.last_wake_time.load() == 0u);
        assert(!st.hc[0].sleep_early_wake);
        assert(h.user_wake_calls.load() == rep);
    }

    /* Cancelled sleep (Reason::Never) with early USB event must NOT signal user wake. */
    usb_will_sleep(sleep::Kind::Light);
    post_event_trb(0u, kTrbXferEvt, true);
    assert(st.hc[0].sleep_early_wake);
    usb_did_wake(sleep::Kind::Light, sleep::Reason::Never);
    assert(h.last_wake_time.load() == 0u);
    assert(!st.hc[0].sleep_early_wake);
    assert(h.user_wake_calls.load() == 2u);

    /* Normal timed wake without early USB event must NOT signal user wake. */
    usb_will_sleep(sleep::Kind::Light);
    usb_did_wake(sleep::Kind::Light, sleep::Reason::Time);
    assert(h.user_wake_calls.load() == 2u);
}

/* 6. Partial failures: add_wake_spi failure on xHCI1 rolls back xHCI1 while keeping xHCI0 armed. */
void test_partial_failure_rollback() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    h.add_wake_spi_ok[168] = false;

    usb_will_sleep(sleep::Kind::Light);
    assert(st.hc[0].sleep_armed && st.hc[0].irq_enabled);
    assert(!st.hc[1].sleep_armed && !st.hc[1].irq_enabled);
    assert((h.hw[1].iman & kIrImanIe) == 0u);
    assert(h.hw[1].imod == kIrImodDefault);
    assert(has_log_containing(h, "add_wake_spi 168 failed"));

    usb_did_wake(sleep::Kind::Light, sleep::Reason::Button);
    assert(!st.hc[0].irq_enabled && !st.hc[1].irq_enabled);
}

usb_stor::BulkDeviceConfig setup_bulk_disk(UsbDriverState &st, Harness &h) {
    BulkTransportCtx &b = st.bulk[0];
    b.active = true;
    b.hc_idx = 0u;
    b.slot_id = 3u;
    b.in_dci = 5u;
    b.out_dci = 4u;
    b.in_mps = 512u;
    b.out_mps = 512u;
    b.in_ring.nc_va = h.bulk_rings[0];
    b.in_ring.pa = 0x41000000ULL;
    b.out_ring.nc_va = h.bulk_rings[1];
    b.out_ring.pa = 0x41001000ULL;
    b.xfer_buf.va = h.bulk_buf;
    b.xfer_buf.pa = 0x42000000ULL;
    b.xfer_buf.size = sizeof(h.bulk_buf);
    usb_stor::BulkDeviceConfig port{};
    port.transport_ctx = &b;
    port.hc_idx = 0u;
    port.slot_id = 3u;
    port.is_connected = true;
    return port;
}

/* 7. Host-initiated USB disk transfer between will_sleep and real sleep must NOT abort sleep,
 *    and must leave wake interrupts armed so a later key press still wakes. */
void test_bulk_xfer_during_sleep_does_not_abort() {
    UsbDriverState st;
    Harness h;
    reset_env(st, h);
    auto port = setup_bulk_disk(st, h);

    usb_will_sleep(sleep::Kind::Light);
    assert(h.set_wake_time_calls.load() == 0u);
    assert(st.hc[0].sleep_armed && (h.hw[0].iman & kIrImanIe) != 0u);

    h.on_bulk_db = [&](XhciController &hc, uint8_t slot, uint8_t dci) {
        post_event_trb_full(hc.idx, kTrbXferEvt, slot, dci, h.last_bulk_trb_dma, true);
    };
    uint8_t data[31]{};
    uint32_t got = 0u;
    assert(xhci_bulk_xfer(port, false, data, sizeof(data), &got));
    assert(got == sizeof(data));
    assert(h.set_wake_time_calls.load() == 0u);
    assert(!st.hc[0].sleep_early_wake);
    assert(st.hc[0].sleep_armed && (h.hw[0].iman & kIrImanIe) != 0u);

    /* A key press arriving after the disk transfer must still wake. */
    post_event_trb_full(0u, kTrbXferEvt, 2u, 3u, 0u, true);
    assert(h.set_wake_time_calls.load() == 1u);
    assert(h.last_wake_time.load() != 0u);
    assert(st.hc[0].sleep_early_wake);

    usb_did_wake(sleep::Kind::Light, sleep::Reason::Time);
    assert(h.last_wake_time.load() == 0u);
}

/* 8. A key press or device plug-in arriving while a post-will_sleep USB disk transfer runs
 *    must still end sleep and never be lost, whether it lands before or after the bulk event. */
void test_wake_events_during_bulk_xfer_are_not_lost() {
    struct Case {
        uint32_t ev_type;
        uint8_t ev_slot;
        uint8_t ev_ep;
        bool before_bulk;
    };
    const Case cases[] = {
        {kTrbXferEvt, 2u, 3u, true},           /* key press before bulk completion */
        {kTrbXferEvt, 2u, 3u, false},          /* key press after bulk completion */
        {kTrbPortStatusChgEvt, 0u, 0u, true},  /* device plug-in before bulk completion */
        {kTrbPortStatusChgEvt, 0u, 0u, false}, /* device plug-in after bulk completion */
    };
    for (const Case &tc : cases) {
        UsbDriverState st;
        Harness h;
        reset_env(st, h);
        auto port = setup_bulk_disk(st, h);

        usb_will_sleep(sleep::Kind::Light);
        h.on_bulk_db = [&](XhciController &hc, uint8_t slot, uint8_t dci) {
            if (tc.before_bulk) {
                post_event_trb_full(hc.idx, tc.ev_type, tc.ev_slot, tc.ev_ep, 0u, true);
                post_event_trb_full(hc.idx, kTrbXferEvt, slot, dci, h.last_bulk_trb_dma, true);
            } else {
                post_event_trb_full(hc.idx, kTrbXferEvt, slot, dci, h.last_bulk_trb_dma, true);
                post_event_trb_full(hc.idx, tc.ev_type, tc.ev_slot, tc.ev_ep, 0u, true);
            }
        };
        uint8_t data[31]{};
        uint32_t got = 0u;
        assert(xhci_bulk_xfer(port, false, data, sizeof(data), &got));
        assert(got == sizeof(data));
        assert(h.set_wake_time_calls.load() == 1u);
        assert(h.last_wake_time.load() != 0u);
        assert(st.hc[0].sleep_early_wake);
        if (tc.ev_type == kTrbXferEvt) assert(h.hid_events_dispatched.load() == 1u);

        usb_did_wake(sleep::Kind::Light, sleep::Reason::Time);
        assert(h.last_wake_time.load() == 0u);
        assert(!st.hc[0].sleep_early_wake);
        assert(!st.hc[0].sleep_armed);
    }
}

} // namespace malum::xhci

/* ---- Separate host test for usb_stor::flush_all_caches() cut from usb_storage_rp1.cpp ---- */
namespace usb_stor_test {
using namespace malum::usb_stor;

struct IOLock {
    std::mutex m;
};
namespace platform {
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *lock) : l(lock) {
        if (l) l->m.lock();
    }
    ~ScopedIoLock() {
        if (l) l->m.unlock();
    }
};
} // namespace platform

struct BulkDeviceConfig;
using BulkXferFn = bool (*)(const BulkDeviceConfig &, bool, void *, uint32_t, uint32_t *) noexcept;
using RecoverFn = bool (*)(const BulkDeviceConfig &, bool) noexcept;
using ResetRecoveryFn = bool (*)(const BulkDeviceConfig &) noexcept;

struct BulkDeviceConfig {
    void *host = nullptr;
    void *transport_ctx = nullptr;
    const Attachment *owner = nullptr;
    Attachment::Ticket ticket{};
    BulkXferFn bulk_xfer = nullptr;
    RecoverFn recover_stall = nullptr;
    ResetRecoveryFn reset_recovery = nullptr;
    uint16_t vid = 0u;
    uint16_t pid = 0u;
    uint32_t max_xfer_bytes = 0u;
    uint8_t hc_idx = 0u;
    uint8_t slot_id = 0u;
    uint8_t proto = 0u;
    bool is_superspeed = false;
};

#include "usb_stor_protocol.inc"
namespace bot = malum::usb_stor::bot;

inline constexpr uint32_t kMaxUsbDisks = 4u;
struct UsbDiskCtx {
    BulkDeviceConfig cfg{};
    uint32_t next_tag = 0u;
    uint32_t fail_count = 0u;
    char vendor[9]{};
    char product[17]{};
    Attachment attachment{};
    IOLock *lock = nullptr;
};

UsbDiskCtx g_disks[kMaxUsbDisks]{};
IOLock g_disk_locks[kMaxUsbDisks]{};
int g_flush_logs = 0;

void klog(const char *, ...) {
    ++g_flush_logs;
}
void udelay(uint32_t) {}

#include "usb_stor_flush_all.inc"

struct FakeDisk {
    int sync_count = 0;
    bool fail_sync = false;
    bool illegal_req = false;
    uint8_t last_op = 0u;
};

bool fake_bulk(const BulkDeviceConfig &port, bool dir_in, void *buf, uint32_t len, uint32_t *got) noexcept {
    auto *fd = static_cast<FakeDisk *>(port.transport_ctx);
    auto *bytes = static_cast<uint8_t *>(buf);
    if (!dir_in && len == 31u && bytes[0] == 'U' && bytes[1] == 'S' && bytes[2] == 'B' && bytes[3] == 'C') {
        fd->last_op = bytes[15];
        if (fd->last_op == 0x35u) fd->sync_count++;
        *got = 31u;
        return true;
    }
    if (dir_in && len == 18u && fd->last_op == 0x03u) {
        std::memset(bytes, 0, 18u);
        bytes[0] = 0x70u;
        bytes[2] = fd->illegal_req ? 5u : 3u;
        bytes[7] = 10u;
        *got = 18u;
        return true;
    }
    if (dir_in && len == 13u) {
        std::memset(bytes, 0, 13u);
        bytes[0] = 'U';
        bytes[1] = 'S';
        bytes[2] = 'B';
        bytes[3] = 'S';
        /* Echo tag from disk's next_tag */
        for (auto &d : g_disks) {
            if (d.cfg.transport_ctx == fd) {
                malum::usb_stor::bot::store32(bytes + 4, d.next_tag);
                break;
            }
        }
        bytes[12] = (fd->last_op == 0x35u && (fd->fail_sync || fd->illegal_req)) ? 1u : 0u;
        *got = 13u;
        return true;
    }
    return false;
}

void test_flush_all_caches() {
    FakeDisk d0{}, d1{}, d2{};
    /* Slot 0: Live disk, normal flush succeeds. */
    auto t0 = Attachment::ticket(1u, 0u, 1u);
    assert(g_disks[0].attachment.claim(t0));
    assert(g_disks[0].attachment.begin(t0, false));
    assert(g_disks[0].attachment.publish(t0));
    g_disks[0].lock = &g_disk_locks[0];
    g_disks[0].cfg.transport_ctx = &d0;
    g_disks[0].cfg.bulk_xfer = fake_bulk;

    /* Slot 1: Live disk that returns ILLEGAL REQUEST (no cache) -> treated as success. */
    d1.illegal_req = true;
    auto t1 = Attachment::ticket(2u, 0u, 2u);
    assert(g_disks[1].attachment.claim(t1));
    assert(g_disks[1].attachment.begin(t1, false));
    assert(g_disks[1].attachment.publish(t1));
    g_disks[1].lock = &g_disk_locks[1];
    g_disks[1].cfg.transport_ctx = &d1;
    g_disks[1].cfg.bulk_xfer = fake_bulk;

    /* Slot 2: Still Probing -> must be skipped! */
    auto t2 = Attachment::ticket(3u, 1u, 1u);
    assert(g_disks[2].attachment.claim(t2));
    g_disks[2].lock = &g_disk_locks[2];
    g_disks[2].cfg.transport_ctx = &d2;
    g_disks[2].cfg.bulk_xfer = fake_bulk;

    assert(flush_all_caches());
    assert(d0.sync_count == 1);
    assert(d1.sync_count == 1);
    assert(d2.sync_count == 0);

    /* Now make slot 0 fail its flush -> flush_all_caches returns false and logs. */
    d0.fail_sync = true;
    g_flush_logs = 0;
    assert(!flush_all_caches());
    assert(g_flush_logs > 0);
}

} // namespace usb_stor_test

int main() {
    malum::xhci::test_registration_and_ready();
    malum::xhci::test_polling_mode_two_sleeps();
    malum::xhci::test_irq_mode_stays_irq();
    malum::xhci::test_concurrent_worker_does_not_disarm();
    malum::xhci::test_early_interrupt_while_falling_asleep();
    malum::xhci::test_partial_failure_rollback();
    malum::xhci::test_bulk_xfer_during_sleep_does_not_abort();
    malum::xhci::test_wake_events_during_bulk_xfer_are_not_lost();
    usb_stor_test::test_flush_all_caches();
    std::printf("usb sleep: PASS\n");
    return 0;
}
