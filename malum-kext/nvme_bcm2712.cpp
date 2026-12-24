/* Clean-room BCM2712 PCIe1 x1 Root Complex & NVMe 1.4+ Storage Driver (`MalumPi5NVMe`).
 *
 * Implements native PCIe1 link/ECAM bring-up, proven BCM2712 RC_BAR4+UBUS inbound DMA,
 * NVMe Admin & I/O queues, Identify/SMART telemetry, PRP1/PRP2/PRP-List 64-bit DMA with
 * explicit ARM64 cache maintenance, TRIM/DSM, Flush, CSTS.CFS/timeout reset recovery,
 * and macOS IOBlockStorageDevice registration.
 */

#include "nvme_bcm2712.hpp"
#include "boot_device.hpp"
#include "device_memory.hpp"
#include "irq_kernel.hpp"
#include "nvme_host_memory.hpp"
#include "nvme_io_slots.hpp"
#include "nvme_msix.hpp"
#include "nvme_smart_uc.hpp"
#include "led_bcm2712.hpp"
#include "malum_platform.hpp"
#include "partition_map.hpp"
#include "pcie_bcm2712.hpp"
#include "pcie_link_wait.hpp"
#include "quiesce_policy.hpp"
#include "request_memory.hpp"
#include "rp1_msi.hpp"
#include "storage_props.hpp"
#include "vma2_kpi.hpp"

namespace malum::nvme {

namespace {

/* NVMe Controller Registers (BAR0) */
inline constexpr uint32_t kRegCapLo = 0x0000u;
inline constexpr uint32_t kRegCapHi = 0x0004u;
inline constexpr uint32_t kRegVs = 0x0008u;
inline constexpr uint32_t kRegIntms = 0x000Cu;
inline constexpr uint32_t kRegIntmc = 0x0010u;
inline constexpr uint32_t kRegCc = 0x0014u;
inline constexpr uint32_t kRegCsts = 0x001Cu;
inline constexpr uint32_t kRegAqa = 0x0024u;
inline constexpr uint32_t kRegAsqLo = 0x0028u;
inline constexpr uint32_t kRegAsqHi = 0x002Cu;
inline constexpr uint32_t kRegAcqLo = 0x0030u;
inline constexpr uint32_t kRegAcqHi = 0x0034u;
inline constexpr uint32_t kRegDoorbellBase = 0x1000u;

/* NVMe Opcodes */
inline constexpr uint8_t kAdminCreateIoSq = 0x01u;
inline constexpr uint8_t kAdminGetLogPage = 0x02u;
inline constexpr uint8_t kAdminCreateIoCq = 0x05u;
inline constexpr uint8_t kAdminIdentify = 0x06u;
/* Linux include/linux/nvme.h: nvme_admin_set_features=0x09, nvme_admin_get_features=0x0a,
 * NVME_FEAT_VOLATILE_WC=0x06 (bit 0 of CDW11/CQE DW0 = WCE). */
inline constexpr uint8_t kAdminSetFeatures = 0x09u;
inline constexpr uint8_t kAdminGetFeatures = 0x0Au;
inline constexpr uint32_t kFeatVolatileWc = 0x06u;

inline constexpr uint8_t kIoFlush = 0x00u;
inline constexpr uint8_t kIoWrite = 0x01u;
inline constexpr uint8_t kIoRead = 0x02u;
inline constexpr uint8_t kIoDsm = 0x09u;

inline constexpr uint32_t kAdminQDepth = 32u;
inline constexpr uint32_t kIoQDepth = 64u;
inline constexpr uint32_t kPrpPageSize = 4096u;
inline constexpr uint32_t kMaxPrpListEntries = 512u;
/* I/O commands in flight at once: an SQ of N entries holds N - 1. */
inline constexpr uint32_t kIoSlots = kIoQDepth - 1u;
inline constexpr uint32_t kBlkInstanceSize = 0x400u;
inline constexpr uint32_t kProvInstanceSize = 0x200u;

inline constexpr uint32_t kPcieStatusPhylinkup = (1u << 4);
inline constexpr uint32_t kPcieStatusDlActive = (1u << 5);
inline constexpr uint32_t kPciBusMaster = 1u << 2; /* PCI Command register */
inline constexpr uint32_t kPciIntxDisable = 1u << 10;
inline constexpr uint32_t kBar0Bytes = 0x10000u;
inline constexpr uint32_t kPcieCapLinkStatusOff = 0xBCu;

struct alignas(64) NvmeSqe {
    uint8_t opc;
    uint8_t flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsvd2;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
};
static_assert(sizeof(NvmeSqe) == 64u, "NVMe SQE must be 64 bytes");

struct alignas(16) NvmeCqe {
    uint32_t dw0;
    uint32_t dw1;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;
};
static_assert(sizeof(NvmeCqe) == 16u, "NVMe CQE must be 16 bytes");

struct NvmeDsmRange {
    uint32_t cattr;
    uint32_t nlb;
    uint64_t slba;
};
static_assert(sizeof(NvmeDsmRange) == 16u, "NVMe DSM range must be 16 bytes");

struct QueuePair {
    platform::UncachedDmaRegion sq_dma;
    platform::UncachedDmaRegion cq_dma;
    uint32_t depth;
    uint16_t qid;
    uint16_t sq_tail;
    uint16_t cq_head;
    uint16_t next_cid;
    uint8_t cq_phase;
};

/* Host memory buffer chunks stay allocated for the life of the driver (heap, inside
 * NvmeDriver: ~6 KiB, no static RW). Free them only while the controller is not using them. */
struct HostMemory {
    platform::UncachedDmaRegion list;
    platform::DeviceDmaRegion chunks[hmb::kMaxEntries];
    uint32_t count;
    uint64_t bytes;
    bool enabled;

    void release() noexcept {
        for (uint32_t i = 0; i < count; ++i)
            chunks[i].release();
        list.release();
        count = 0u;
        bytes = 0ULL;
        enabled = false;
    }
};

struct NvmeDriver {
    bool online;
    bool needs_reset; /* a command timed out or completed out of order: queues are out of sync */
    IOLock *lock;
    MmioRegion rc;
    MmioRegion bar0;
    uint32_t db_stride_bytes;
    uint32_t timeout_ms;
    QueuePair admin_q;
    QueuePair io_q;
    platform::UncachedDmaRegion scratch_dma;
    platform::UncachedDmaRegion slot_pages; /* one 4 KiB page per I/O slot: its PRP list, or its DSM ranges */
    slots::Table<kIoSlots> io;
    /* When the last I/O completion was reaped, or the queue last went from idle to busy. */
    uint64_t io_progress_us;
    /* Up to io_poller_max waiters poll the CQ; the others sleep on their slot's entry here until a reap finds
     * their command done. Threads waiting for a free slot sleep on io_free_waiters. All under the lock. */
    uint32_t io_pollers;
    /* 1 by default, so a 4-core Pi keeps one core busy however many threads wait. Boot-arg
     * malum_nvme_pollers=N (1..kIoSlots) lets more poll, for machines where an XNU thread wakeup is slow. */
    uint32_t io_poller_max;
    uint8_t io_sleeping[kIoSlots];
    uint32_t io_free_waiters;
    bool irq_wanted; /* malum_nvme_irq=1: the I/O CQ may interrupt */
    bool msix;       /* every completion raises MSI-X vector 0; under the lock */
    msix::Place msix_place;
    HostMemory hmb;
    ControllerInfo info;
    uint8_t controller_id[smart::kIdentifySize];
    uint8_t namespace_id[smart::kIdentifySize];
    smart::HealthLog health;
    uint64_t read_ops;
    uint64_t write_ops;
    uint64_t trim_ops;
    uint64_t io_errors;
    uint32_t resets;
};

NvmeDriver *g_nvme = nullptr;
DeviceInterrupt g_irq{}; /* the drive's completion interrupt; until enable_interrupt() every wait polls */
CustomMetaClass g_prov_meta{};
CustomMetaClass g_blk_meta{};
uint64_t *g_prov_vptr = nullptr;
uint64_t *g_blk_vptr = nullptr;
void *g_prov_inst = nullptr;
void *g_blk_inst = nullptr;
bool g_publish_deferred = false;
SmartRefreshPolicy g_smart_policy{};

inline void trim_ascii(char *dst, const uint8_t *src, size_t len) noexcept {
    size_t end = len;
    while (end > 0u && (src[end - 1u] == ' ' || src[end - 1u] == '\0'))
        --end;
    for (size_t i = 0; i < end; ++i) {
        const uint8_t ch = src[i];
        dst[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : ' ';
    }
    dst[end] = 0;
}

inline uint64_t read_le64(const uint8_t *p) noexcept {
    uint64_t v = 0ULL;
    for (uint32_t i = 0; i < 8u; ++i)
        v |= static_cast<uint64_t>(p[i]) << (i * 8u);
    return v;
}

inline uint32_t read_le32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t read_le16(const uint8_t *p) noexcept {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
}

inline void ring_sq_doorbell(NvmeDriver &d, const QueuePair &q) noexcept {
    const uint32_t off = kRegDoorbellBase + static_cast<uint32_t>(2u * q.qid) * d.db_stride_bytes;
    d.bar0.wr32(off, q.sq_tail);
    platform::dsb_st();
}

inline void ring_cq_doorbell(NvmeDriver &d, const QueuePair &q) noexcept {
    const uint32_t off = kRegDoorbellBase + static_cast<uint32_t>(2u * q.qid + 1u) * d.db_stride_bytes;
    d.bar0.wr32(off, q.cq_head);
    platform::dsb_st();
}

void reset_queue_indices(QueuePair &q) noexcept {
    if (q.sq_dma.valid()) mem_zero(reinterpret_cast<void *>(q.sq_dma.uncached_va), q.sq_dma.size_bytes);
    if (q.cq_dma.valid()) mem_zero(reinterpret_cast<void *>(q.cq_dma.uncached_va), q.cq_dma.size_bytes);
    q.sq_tail = 0u;
    q.cq_head = 0u;
    q.next_cid = 1u;
    q.cq_phase = 1u;
    platform::dsb_sy();
}

bool init_queue_pair(QueuePair &q, uint16_t qid, uint32_t depth) noexcept {
    if (!q.sq_dma.alloc_combined(depth * sizeof(NvmeSqe), 4096u)) return false;
    if (!q.cq_dma.alloc_combined(depth * sizeof(NvmeCqe), 4096u)) {
        q.sq_dma.release();
        return false;
    }
    q.qid = qid;
    q.depth = depth;
    reset_queue_indices(q);
    return true;
}

void release_queue_pair(QueuePair &q) noexcept {
    q.sq_dma.release();
    q.cq_dma.release();
    q.depth = 0u;
}

/* Frees everything, or nothing if the controller may still write to it. */
void cleanup_driver(NvmeDriver *drv, DeviceDone done) noexcept {
    if (!drv) return;
    if (!done) {
        klog("[PI5-NVME] the controller cannot be stopped, keeping its memory\n");
        return;
    }
    release_queue_pair(drv->io_q);
    release_queue_pair(drv->admin_q);
    drv->slot_pages.release();
    drv->scratch_dma.release();
    drv->hmb.release();
    if (drv->lock) {
        kpi_IOLockFree(drv->lock);
        drv->lock = nullptr;
    }
    kpi_IOFreeData(drv, sizeof(NvmeDriver));
}

bool submit_sync_cmd(NvmeDriver &d, QueuePair &q, NvmeSqe cmd, uint64_t timeout_us,
                     uint32_t *dw0_out = nullptr) noexcept {
    auto *sq = q.sq_dma.as<volatile NvmeSqe>();
    auto *cq = q.cq_dma.as<volatile NvmeCqe>();
    const uint16_t cid = q.next_cid++;
    if (q.next_cid == 0u) q.next_cid = 1u;
    cmd.cid = cid;

    const uint16_t slot = q.sq_tail;
    mem_copy(const_cast<NvmeSqe *>(&sq[slot]), &cmd, sizeof(NvmeSqe));
    platform::dsb_st();

    q.sq_tail = static_cast<uint16_t>((q.sq_tail + 1u) % q.depth);
    ring_sq_doorbell(d, q);

    const bool got_cqe = platform::wait_us_until(timeout_us, 1u, [&]() noexcept {
        platform::dsb_ld();
        return (cq[q.cq_head].status & 1u) == q.cq_phase;
    });
    if (!got_cqe) {
        /* The command is still outstanding: its late CQE would be consumed by the next command,
         * leaving every later completion off by one. Only a controller reset resynchronizes. */
        ++d.io_errors;
        d.needs_reset = true;
        return false;
    }
    /* The barrier in the loop comes before the phase bit is read. Without one after it, the CPU may have
     * read the rest of the entry, or the data the command returned, before the controller wrote them. */
    platform::dsb_ld();

    const uint32_t dw0 = cq[q.cq_head].dw0;
    const uint16_t cqe_cid = cq[q.cq_head].cid;
    const uint16_t status_code = static_cast<uint16_t>(cq[q.cq_head].status >> 1);

    q.cq_head = static_cast<uint16_t>(q.cq_head + 1u);
    if (q.cq_head >= q.depth) {
        q.cq_head = 0u;
        q.cq_phase ^= 1u;
    }
    ring_cq_doorbell(d, q);

    if (dw0_out) *dw0_out = dw0;
    if (cqe_cid != cid) d.needs_reset = true;
    if (cqe_cid != cid || status_code != 0u) {
        ++d.io_errors;
        return false;
    }
    return true;
}

bool wait_csts_ready(NvmeDriver &d, bool expect_ready) noexcept {
    const uint64_t wait_us = static_cast<uint64_t>(d.timeout_ms) * 1000ULL;
    return platform::wait_us_until(wait_us, 100u, [&]() noexcept {
        const uint32_t csts = d.bar0.rd32(kRegCsts);
        if (expect_ready && (csts & (1u << 1))) return false; /* CSTS.CFS */
        return ((csts & 1u) != 0u) == expect_ready;
    });
}

/* Ends the controller's access to host memory. Needed before memory it knows about is freed when it did not
 * confirm a reset or a command: it may still be working on what it was given. A hung controller can ignore
 * CC.EN, so the endpoint loses Bus Master as well. The read back completes only after the writes the drive
 * had already sent. With the link down the drive cannot reach memory, and there is nothing to access. */
DeviceDone stop_controller_dma(NvmeDriver &d) noexcept {
    constexpr uint32_t kUp = kPcieStatusPhylinkup | kPcieStatusDlActive;
    if ((d.rc.rd32(platform::kPcieMiscPcieStatus) & kUp) != kUp) return DeviceDone::when(true);
    d.bar0.wr32(kRegCc, 0u);
    pcie::ep_wr32(d.rc, 0x04u, pcie::ep_rd32(d.rc, 0x04u) & 0xFFFFu & ~kPciBusMaster);
    return DeviceDone::when((pcie::ep_rd32(d.rc, 0x04u) & kPciBusMaster) == 0u);
}

/* The drive's configuration space, for nvme_msix.hpp. */
struct DriveConfig {
    MmioRegion &rc;
    uint32_t read(uint32_t off) noexcept { return pcie::ep_rd32(rc, static_cast<uint16_t>(off)); }
    void write(uint32_t off, uint32_t v) noexcept { pcie::ep_wr32(rc, static_cast<uint16_t>(off), v); }
};

/* Admin commands have completed since the ticket, and each raises the interrupt. Without it, back to polling. */
bool check_interrupt(NvmeDriver &d, uint32_t ticket) noexcept {
    if (platform::wait_us_until(20000ULL, 50u, [&]() noexcept { return g_irq.ticket() != ticket; }))
        return true;
    g_irq.disable();
    DriveConfig drive{d.rc};
    msix::disable(drive, d.msix_place);
    d.msix = false;
    klog("[PI5-NVME] no interrupt arrived, polling for completions\n");
    return false;
}

bool enable_controller_and_create_ioq(NvmeDriver &d) noexcept {
    const uint32_t ticket = g_irq.ticket();
    /* With MSI-X on, the mask registers must be left alone. */
    if (!d.msix) d.bar0.wr32(kRegIntms, 0xFFFFFFFFu);
    d.bar0.wr32(kRegCc, 0u);
    if (!wait_csts_ready(d, false)) return false;

    reset_queue_indices(d.admin_q);
    const uint64_t asq_dma = platform::phys_to_bcm2712_dma(d.admin_q.sq_dma.phys);
    const uint64_t acq_dma = platform::phys_to_bcm2712_dma(d.admin_q.cq_dma.phys);
    d.bar0.wr32(kRegAqa, (kAdminQDepth - 1u) | ((kAdminQDepth - 1u) << 16));
    d.bar0.wr32(kRegAsqLo, static_cast<uint32_t>(asq_dma));
    d.bar0.wr32(kRegAsqHi, static_cast<uint32_t>(asq_dma >> 32));
    d.bar0.wr32(kRegAcqLo, static_cast<uint32_t>(acq_dma));
    d.bar0.wr32(kRegAcqHi, static_cast<uint32_t>(acq_dma >> 32));
    platform::dsb_st();
    d.bar0.wr32(kRegCc, 1u | (6u << 16) | (4u << 20));
    if (!wait_csts_ready(d, true)) return false;

    NvmeSqe set_nq{};
    set_nq.opc = kAdminSetFeatures;
    set_nq.cdw10 = 0x07u;
    set_nq.cdw11 = 0u;
    if (!submit_sync_cmd(d, d.admin_q, set_nq, 1000000ULL)) return false;

    reset_queue_indices(d.io_q);
    NvmeSqe mk_cq{};
    mk_cq.opc = kAdminCreateIoCq;
    mk_cq.prp1 = platform::phys_to_bcm2712_dma(d.io_q.cq_dma.phys);
    mk_cq.cdw10 = 1u | ((kIoQDepth - 1u) << 16);
    mk_cq.cdw11 = d.irq_wanted ? 3u : 1u; /* contiguous; interrupts on vector 0, as the admin CQ's */
    if (!submit_sync_cmd(d, d.admin_q, mk_cq, 1000000ULL)) return false;

    NvmeSqe mk_sq{};
    mk_sq.opc = kAdminCreateIoSq;
    mk_sq.prp1 = platform::phys_to_bcm2712_dma(d.io_q.sq_dma.phys);
    mk_sq.cdw10 = 1u | ((kIoQDepth - 1u) << 16);
    mk_sq.cdw11 = 1u | (1u << 16);
    if (!submit_sync_cmd(d, d.admin_q, mk_sq, 1000000ULL)) return false;
    if (d.msix) (void)check_interrupt(d, ticket);
    d.needs_reset = false;
    return true;
}

/* Offer the allocated host memory buffer (Set Features 0Dh). After a controller reset, MR tells
 * the controller that the same buffer returns with its contents intact. */
bool enable_host_memory(NvmeDriver &d, bool returning) noexcept {
    auto &h = d.hmb;
    if (!h.count) return false;
    NvmeSqe cmd{};
    cmd.opc = kAdminSetFeatures;
    cmd.cdw10 = hmb::kFeatureId;
    cmd.cdw11 = hmb::kEnable | (returning ? hmb::kReturn : 0u);
    cmd.cdw12 = static_cast<uint32_t>(h.bytes / hmb::kPageSize); /* HSIZE */
    const uint64_t list = platform::phys_to_bcm2712_dma(h.list.phys);
    cmd.cdw13 = static_cast<uint32_t>(list);
    cmd.cdw14 = static_cast<uint32_t>(list >> 32);
    cmd.cdw15 = h.count; /* HMDLEC */
    h.enabled = submit_sync_cmd(d, d.admin_q, cmd, 1000000ULL);
    return h.enabled;
}

/* Allocate up to the planned size in the largest chunks available, halving the chunk size when
 * contiguous memory runs short. Boot-arg pi5_nvme_hmb_mb=<MiB> changes the 128 MiB cap; 0 = off.
 * The drive works without the buffer. False means that the controller no longer answers. */
bool setup_host_memory(NvmeDriver &d) noexcept {
    const auto &info = d.info;
    uint32_t cap_mb = static_cast<uint32_t>(hmb::kDefaultCapBytes >> 20);
    (void)kpi_PE_parse_boot_argn("pi5_nvme_hmb_mb", &cap_mb, sizeof(cap_mb));
    const auto plan = hmb::plan(info.hmpre_pages, info.hmmin_pages, info.hmminds_pages, info.hmmaxd,
                                uint64_t(cap_mb) << 20);
    if (!plan.target) {
        if (info.hmpre_pages)
            klog("[PI5-NVME] HMB not offered (preferred %u pages, minimum %u, cap %u MiB)\n",
                 info.hmpre_pages, info.hmmin_pages, cap_mb);
        return true;
    }
    auto &h = d.hmb;
    if (!h.list.alloc_combined(hmb::kPageSize, hmb::kPageSize)) return true;
    auto *entries = h.list.as<volatile hmb::Entry>();
    for (uint64_t chunk = plan.largest; chunk >= plan.smallest; chunk /= 2u) {
        while (h.bytes < plan.target && h.count < plan.entries) {
            const uint64_t remaining = plan.target - h.bytes;
            const uint64_t size = remaining < chunk ? remaining : chunk;
            if (size < plan.smallest) break;
            auto &region = h.chunks[h.count];
            if (!region.alloc(static_cast<size_t>(size), hmb::kPageSize)) break;
            entries[h.count].address = platform::phys_to_bcm2712_dma(region.phys);
            entries[h.count].pages = static_cast<uint32_t>(size / hmb::kPageSize);
            entries[h.count].reserved = 0u;
            h.bytes += size;
            ++h.count;
        }
        if (h.bytes >= plan.target || hmb::usable(h.bytes, plan)) break;
        for (uint32_t i = 0; i < h.count; ++i)
            h.chunks[i].release();
        h.count = 0u;
        h.bytes = 0ULL;
    }
    platform::dsb_st();
    if (!hmb::usable(h.bytes, plan) || !enable_host_memory(d, false)) {
        klog("[PI5-NVME] HMB unavailable (%llu of %llu MiB allocated)\n", h.bytes >> 20, plan.target >> 20);
        /* A Set Features that timed out can still take effect. Reset the controller before the buffer goes. */
        if (d.needs_reset && !enable_controller_and_create_ioq(d)) return false;
        h.release();
        return true;
    }
    d.info.hmb_bytes = h.bytes;
    klog("[PI5-NVME] HMB enabled: %llu MiB in %u descriptors (preferred %llu MiB)\n", h.bytes >> 20, h.count,
         (uint64_t(info.hmpre_pages) * hmb::kPageSize) >> 20);
    return true;
}

/* Wakes every sleeping waiter whose command is done. The one that polls may be asleep until the interrupt while
 * another thread reaped its command, or reset the controller. */
void wake_done_locked(NvmeDriver &d) noexcept {
    for (uint32_t j = 0; j < kIoSlots; ++j) {
        if (d.io_sleeping[j] && d.io.done(static_cast<int>(j))) {
            d.io_sleeping[j] = 0u;
            (void)kpi_thread_wakeup_prim(&d.io_sleeping[j], true, kThreadAwakened);
        }
    }
    g_irq.signal();
}

bool nvme_recover_controller_locked(NvmeDriver &d) noexcept {
    ++d.resets;
    klog("[PI5-NVME] Controller timeout/CFS detected; executing reset recovery #%u\n", d.resets);
    /* A controller reset disables the host memory buffer. Return the same one. */
    const bool ok = enable_controller_and_create_ioq(d) && (!d.hmb.count || enable_host_memory(d, true));
    /* The owners of the failed commands free their buffers. After a reset nothing in flight can complete, but
     * a controller that did not confirm the reset could still write to them. */
    if (!ok && !stop_controller_dma(d)) klog("[PI5-NVME] the controller cannot be stopped\n");
    d.io.fail_issued();
    wake_done_locked(d);
    if (!ok) {
        d.online = false;
        d.info.online = false;
        klog("[PI5-NVME] Controller reset recovery failed; marking offline\n");
    }
    return ok;
}

/* ---- I/O commands, several in flight. The lock covers slot state, the SQ tail and the CQ head, never a
 * wait: each caller polls for its own commands and reaps every completion it finds, so the I/O path needs
 * no interrupt and the drive sees up to kIoSlots commands at once. With malum_nvme_irq=1 the caller that polls
 * sleeps until the drive's interrupt instead. The interrupt only wakes it: all else is the same. ---- */

void reap_io_locked(NvmeDriver &d) noexcept {
    QueuePair &q = d.io_q;
    uint32_t strays = 0u;
    const uint32_t n = slots::reap(q.cq_dma.as<volatile NvmeCqe>(), q.depth, q.cq_head, q.cq_phase, d.io,
                                   strays, [] { platform::dsb_ld(); });
    if (strays) {
        d.io_errors += strays;
        d.needs_reset = true; /* a CQE for no command in flight: the queues are out of sync */
    }
    if (n) {
        ring_cq_doorbell(d, q);
        __atomic_store_n(&d.io_progress_us, now_usec(), __ATOMIC_RELAXED);
        wake_done_locked(d);
    }
}

/* The next CQE looks posted. Without the lock this is only a hint. */
bool cqe_posted(const NvmeDriver &d) noexcept {
    const QueuePair &q = d.io_q;
    platform::dsb_ld();
    return (q.cq_dma.as<volatile NvmeCqe>()[q.cq_head].status & 1u) == q.cq_phase;
}

void poll_io(NvmeDriver &d) noexcept {
    if (!cqe_posted(d)) return;
    platform::ScopedIoLock guard(d.lock);
    reap_io_locked(d);
}

inline void pause_io() noexcept {
    for (int i = 0; i < 32; ++i)
        __asm__ volatile("yield" ::: "memory");
}

/* A free slot; -1 if none is free, -2 once the drive is offline. */
int try_acquire_slot(NvmeDriver &d) noexcept {
    platform::ScopedIoLock guard(d.lock);
    if (!d.online) return -2;
    return d.io.try_acquire();
}

/* Called with the lock held; drops it and sleeps on chan for at most 1 ms, so a missed wakeup costs no more.
 * The wait is queued before the lock is dropped, so a wakeup sent under the lock is never lost, and the
 * woken thread doesn't take the lock again, as IOLockSleep would. */
void unlock_and_sleep(NvmeDriver &d, void *chan) noexcept {
    uint64_t now_abs = 0ULL, delta_abs = 0ULL;
    kpi_clock_get_uptime(&now_abs);
    kpi_nanoseconds_to_absolutetime(1000000ULL, &delta_abs);
    const int w = kpi_assert_wait_deadline(chan, kThreadUnint, now_abs + delta_abs);
    kpi_IOLockUnlock(d.lock);
    if (w == kThreadWaiting) (void)kpi_thread_block(nullptr);
}

/* Only for a caller that holds no other slot, so the ones it waits for are released by others. */
int acquire_slot(NvmeDriver &d) noexcept {
    for (;;) {
        kpi_IOLockLock(d.lock);
        if (!d.online) {
            kpi_IOLockUnlock(d.lock);
            return -1;
        }
        const int i = d.io.try_acquire();
        if (i >= 0) {
            kpi_IOLockUnlock(d.lock);
            return i;
        }
        __atomic_add_fetch(&d.io_free_waiters, 1u, __ATOMIC_RELAXED);
        unlock_and_sleep(d, &d.io_free_waiters);
        __atomic_sub_fetch(&d.io_free_waiters, 1u, __ATOMIC_RELAXED);
    }
}

void release_slot(NvmeDriver &d, int i) noexcept {
    platform::ScopedIoLock guard(d.lock);
    d.io.release(i);
    if (__atomic_load_n(&d.io_free_waiters, __ATOMIC_RELAXED))
        (void)kpi_thread_wakeup_prim(&d.io_free_waiters, true, kThreadAwakened);
}

/* The page slot i owns, for its PRP list or DSM ranges. */
inline volatile uint64_t *slot_page(NvmeDriver &d, int i) noexcept {
    return reinterpret_cast<volatile uint64_t *>(d.slot_pages.uncached_va +
                                                 static_cast<uintptr_t>(i) * kPrpPageSize);
}
inline uint64_t slot_page_dma(const NvmeDriver &d, int i) noexcept {
    return platform::phys_to_bcm2712_dma(d.slot_pages.phys + static_cast<uint64_t>(i) * kPrpPageSize);
}

bool issue_io(NvmeDriver &d, int i, NvmeSqe cmd) noexcept {
    platform::ScopedIoLock guard(d.lock);
    /* The drive can have gone offline since the caller got its slot, with needs_reset still set. Another reset
     * would only keep every other request waiting, or undo the shutdown notification. */
    if (!d.online || (d.needs_reset && !nvme_recover_controller_locked(d))) return false;
    QueuePair &q = d.io_q;
    if (d.io.in_flight() == 0u) __atomic_store_n(&d.io_progress_us, now_usec(), __ATOMIC_RELAXED);
    cmd.cid = d.io.issue(i);
    mem_copy(const_cast<NvmeSqe *>(&q.sq_dma.as<volatile NvmeSqe>()[q.sq_tail]), &cmd, sizeof(NvmeSqe));
    platform::dsb_st();
    q.sq_tail = static_cast<uint16_t>((q.sq_tail + 1u) % q.depth);
    ring_sq_doorbell(d, q);
    return true;
}

/* Waits for slot i's command; true if it succeeded. It times out only after timeout_us with no I/O completion
 * at all, so time spent queued behind other commands doesn't count, or after kIoMaxWaitUs in total. A timeout
 * resets the controller, which ends every command in flight with kAborted. */
inline constexpr uint64_t kIoMaxWaitUs = 30000000ULL;

bool stalled(const NvmeDriver &d, uint64_t start, uint64_t timeout_us) noexcept {
    const uint64_t now = now_usec();
    const uint64_t progress = __atomic_load_n(&d.io_progress_us, __ATOMIC_RELAXED);
    const uint64_t since = progress > start ? progress : start;
    if (since >= now) return false; /* another waiter reaped after this one read the clock */
    return now - since >= timeout_us || now - start >= kIoMaxWaitUs;
}

/* The caller that polls waits here before it looks at the CQ again. A small read takes about as long as the spin
 * and a wake-up, so it still polls that long. A lost interrupt costs one nap. */
inline constexpr DeviceInterrupt::Limits kPollerWait = {20u, 10000u, 10000u};

void await_cqe(NvmeDriver &d, int i) noexcept {
    if (!g_irq.enabled()) return pause_io();
    (void)g_irq.until(
        kPollerWait, [&]() noexcept { return cqe_posted(d) || d.io.done(i); }, []() noexcept {},
        []() noexcept {});
}

bool await_io(NvmeDriver &d, int i, uint64_t timeout_us) noexcept {
    const uint64_t start = now_usec();
    bool polling = false; /* this thread is the one that polls the CQ */
    while (!d.io.done(i)) {
        if (polling) {
            poll_io(d);
            if (d.io.done(i)) break;
        } else {
            kpi_IOLockLock(d.lock);
            reap_io_locked(d);
            if (d.io.done(i)) {
                kpi_IOLockUnlock(d.lock);
                break;
            }
            if (d.io_pollers < d.io_poller_max) {
                ++d.io_pollers;
                polling = true;
                kpi_IOLockUnlock(d.lock);
            } else {
                d.io_sleeping[i] = 1u;
                unlock_and_sleep(d, &d.io_sleeping[i]);
                __atomic_store_n(&d.io_sleeping[i], 0u, __ATOMIC_RELAXED);
                if (d.io.done(i)) break;
            }
        }
        if (stalled(d, start, timeout_us)) {
            platform::ScopedIoLock guard(d.lock);
            reap_io_locked(d);
            if (d.io.done(i)) break;
            if (!stalled(d, start, timeout_us)) continue; /* another waiter reaped some just now */
            ++d.io_errors;
            klog("[PI5-NVME] I/O command 0x%x timed out\n", d.io.slots[i].cid);
            (void)nvme_recover_controller_locked(d);
            break;
        }
        if (polling) await_cqe(d, i);
    }
    if (polling) { /* hand the CQ to a waiter whose command is still in flight */
        platform::ScopedIoLock guard(d.lock);
        --d.io_pollers;
        for (uint32_t j = 0; j < kIoSlots; ++j) {
            if (d.io_sleeping[j] && !d.io.done(static_cast<int>(j))) {
                (void)kpi_thread_wakeup_prim(&d.io_sleeping[j], true, kThreadAwakened);
                break;
            }
        }
    }
    const uint16_t st = d.io.slots[i].status;
    if (st != 0u && st != slots::kAborted) {
        ++d.io_errors;
        if ((d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u) d.needs_reset = true; /* CFS */
    }
    return st == 0u;
}

/* A controller reset ended slot i's command before it completed. */
inline bool aborted(const NvmeDriver &d, int i) noexcept {
    return d.io.slots[i].status == slots::kAborted;
}

/* One command without data in its own slot: flush, or DSM with ranges written by fill(page). Both are
 * idempotent, so one a reset aborted is issued once more. */
template <typename Fill> bool run_io(NvmeDriver &d, NvmeSqe cmd, uint64_t timeout_us, Fill &&fill) noexcept {
    const int i = acquire_slot(d);
    if (i < 0) return false;
    fill(slot_page(d, i), slot_page_dma(d, i), cmd);
    bool ok = issue_io(d, i, cmd) && await_io(d, i, timeout_us);
    if (!ok && aborted(d, i) && d.online) ok = issue_io(d, i, cmd) && await_io(d, i, timeout_us);
    release_slot(d, i);
    return ok;
}

/* Waits until no I/O command is in flight, as before a shutdown notification. */
void drain_io(NvmeDriver &d, uint64_t timeout_us) noexcept {
    const uint64_t start = now_usec();
    for (;;) {
        {
            platform::ScopedIoLock guard(d.lock);
            reap_io_locked(d);
            if (d.io.in_flight() == 0u || now_usec() - start >= timeout_us) return;
        }
        pause_io();
    }
}

bool submit_admin_cmd_locked(NvmeDriver &d, const NvmeSqe &cmd, uint64_t timeout_us,
                             uint32_t *dw0_out = nullptr) noexcept {
    if (!d.online) return false;
    if (d.needs_reset && !nvme_recover_controller_locked(d)) return false;
    const bool ok = submit_sync_cmd(d, d.admin_q, cmd, timeout_us, dw0_out);
    if (!ok && (d.needs_reset || (d.bar0.rd32(kRegCsts) & (1u << 1)) != 0u)) {
        (void)nvme_recover_controller_locked(d);
    }
    return ok;
}

bool nvme_identify_and_smart(NvmeDriver &d) noexcept {
    NvmeSqe id_ctrl{};
    id_ctrl.opc = kAdminIdentify;
    id_ctrl.prp1 = platform::phys_to_bcm2712_dma(d.scratch_dma.phys);
    id_ctrl.cdw10 = 1u;
    if (!submit_sync_cmd(d, d.admin_q, id_ctrl, 2000000ULL)) return false;

    smart::snapshot(d.controller_id, d.scratch_dma.as<const volatile uint8_t>());
    const auto *ctrl = d.controller_id;
    trim_ascii(d.info.serial, ctrl + 4u, 20u);
    trim_ascii(d.info.model, ctrl + 24u, 40u);
    trim_ascii(d.info.firmware, ctrl + 64u, 8u);
    const uint8_t mdts = ctrl[77u];
    d.info.hmpre_pages = read_le32(ctrl + 272u);
    d.info.hmmin_pages = read_le32(ctrl + 276u);
    d.info.hmminds_pages = read_le32(ctrl + 332u);
    d.info.hmmaxd = read_le16(ctrl + 336u);
    const uint16_t oncs = read_le16(ctrl + 520u);
    const uint8_t vwc = ctrl[525u];
    d.info.supports_trim = (oncs & (1u << 2)) != 0u;
    d.info.supports_vwc = (vwc & 1u) != 0u;
    const uint32_t mdts_bytes = (mdts > 0u && mdts < 12u) ? (kPrpPageSize << mdts) : (256u * 1024u);
    d.info.max_transfer_bytes =
        mdts_bytes > (kMaxPrpListEntries * kPrpPageSize) ? (kMaxPrpListEntries * kPrpPageSize) : mdts_bytes;

    NvmeSqe id_ns{};
    id_ns.opc = kAdminIdentify;
    id_ns.nsid = 1u;
    id_ns.prp1 = platform::phys_to_bcm2712_dma(d.scratch_dma.phys);
    id_ns.cdw10 = 0u;
    if (!submit_sync_cmd(d, d.admin_q, id_ns, 2000000ULL)) return false;

    smart::snapshot(d.namespace_id, d.scratch_dma.as<const volatile uint8_t>());
    const auto *ns = d.namespace_id;
    d.info.total_blocks = read_le64(ns + 0u);
    const uint8_t flbas = ns[26u] & 0x0Fu;
    const uint32_t lbaf = read_le32(ns + 128u + static_cast<size_t>(flbas) * 4u);
    const uint8_t lbads = static_cast<uint8_t>((lbaf >> 16) & 0xFFu);
    if (lbads < 9u || lbads > 16u || d.info.total_blocks == 0ULL) return false;
    d.info.sector_bytes = 1u << lbads;

    NvmeSqe smart_cmd{};
    smart_cmd.opc = kAdminGetLogPage;
    smart_cmd.nsid = 0xFFFFFFFFu;
    smart_cmd.prp1 = platform::phys_to_bcm2712_dma(d.scratch_dma.phys);
    smart_cmd.cdw10 = 0x02u | (127u << 16);
    if (submit_sync_cmd(d, d.admin_q, smart_cmd, 1000000ULL)) {
        platform::dsb_ld();
        smart::snapshot(d.health.bytes, d.scratch_dma.as<const volatile uint8_t>());
        d.health.available = true;
        d.health.next_us = now_usec() + smart::kRefreshIntervalUs;
        d.info.smart = decode_smart_log(d.health.bytes);
        uint8_t prev_warn = 0u;
        if (g_smart_policy.warning_changed(d.info.smart.critical_warning, prev_warn)) {
            klog("[PI5-NVME] SMART critical warning at init: 0x%02x (temp=%uC spare=%u%% used=%u%%)\n",
                 d.info.smart.critical_warning, temperature_c(d.info.smart.temperature_k),
                 d.info.smart.avail_spare, d.info.smart.pct_used);
        }
    }
    return true;
}

bool sample_health_locked(NvmeDriver &d, uint64_t timeout_us, bool &refreshed_out) noexcept {
    refreshed_out = false;
    if (d.needs_reset) return false;
    const uint64_t now = now_usec();
    const bool will_refresh = (now >= d.health.next_us);
    const bool ok = d.health.sample(
        now, d.info.smart, [&]() noexcept -> const volatile uint8_t * {
            NvmeSqe smart_cmd{};
            smart_cmd.opc = kAdminGetLogPage;
            smart_cmd.nsid = 0xFFFFFFFFu;
            smart_cmd.prp1 = platform::phys_to_bcm2712_dma(d.scratch_dma.phys);
            smart_cmd.cdw10 = 0x02u | (127u << 16);
            if (!submit_admin_cmd_locked(d, smart_cmd, timeout_us)) return nullptr;
            platform::dsb_ld();
            return d.scratch_dma.as<const volatile uint8_t>();
        });
    refreshed_out = ok && will_refresh;
    return ok;
}

void publish_smart_props(IOService *prov, const SmartHealth &s) noexcept {
    if (!prov || !s.valid) return;
    kpi_IORegistryEntry_setPropU64(prov, "SMARTCriticalWarning", s.critical_warning, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTTemperatureC", temperature_c(s.temperature_k), 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTAvailableSpare", s.avail_spare, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTAvailableSpareThreshold", s.avail_spare_thresh, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTPercentUsed", s.pct_used, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTDataUnitsRead", s.data_units_read, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTDataUnitsWritten", s.data_units_written, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTPowerCycles", s.power_cycles, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTPowerOnHours", s.power_on_hours, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTUnsafeShutdowns", s.unsafe_shutdowns, 64u);
    kpi_IORegistryEntry_setPropU64(prov, "SMARTMediaErrors", s.media_errors, 64u);
}

/* Kernel mapping of a block request's buffer for ARM64 cache maintenance.
 * Map the descriptor once per request, not once per controller transfer:
 * the cluster layer sends writes of up to 64 MiB, and mapping the whole
 * descriptor for each MDTS-sized command dominated the write path
 * (~30 MB/s before, ~390 MB/s after on a Phison E13 at Gen 3 x1). */
struct BufferMapping {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0u;
    uint64_t length = 0ULL;

    explicit BufferMapping(IOMemoryDescriptor *md) noexcept {
        if (!md || !(map = kpi_IOMemoryDescriptor_map(md, 0u))) return;
        va = kpi_IOMemoryMap_getVirtualAddress(map);
        length = va ? kpi_IOMemoryDescriptor_getLength(md) : 0ULL;
    }
    ~BufferMapping() { unmap(); }
    /* Call this before completing the request: its owner may then free the pages, and XNU panics
     * (pmap_recycle_page) when a freed page is still mapped. */
    void unmap() noexcept {
        if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
        map = nullptr;
        va = 0u;
    }
    BufferMapping(const BufferMapping &) = delete;
    BufferMapping &operator=(const BufferMapping &) = delete;

    /* Clean dirty lines before DMA WRITE, or evict stale lines around DMA READ. */
    void sync(uint64_t offset, uint64_t bytes) const noexcept {
        if (!va || bytes == 0ULL || offset >= length) return;
        const uint64_t avail = length - offset;
        cpu_cache_clean_inv(reinterpret_cast<void *>(va + static_cast<uintptr_t>(offset)),
                            static_cast<size_t>(bytes < avail ? bytes : avail));
    }
};

/* Issues, in slot i, one read or write of bytes [md_offset, md_offset + bytes) of md at lba, with that
 * slot's page as its PRP list. The caller maintains the cache. */
bool start_rw(NvmeDriver &d, int i, IOMemoryDescriptor *md, uint64_t md_offset, uint64_t lba,
              uint64_t total_bytes, bool is_write) noexcept {
    const uint64_t nblocks = total_bytes / d.info.sector_bytes;
    if (nblocks == 0u || lba >= d.info.total_blocks || nblocks > (d.info.total_blocks - lba)) return false;
    if (total_bytes > d.info.max_transfer_bytes) return false;

    auto *prp_list = slot_page(d, i);
    uint64_t prp1 = 0ULL;
    uint64_t prp2 = 0ULL;
    uint32_t list_count = 0u;
    uint64_t done = 0ULL;

    while (done < total_bytes) {
        uint64_t seg_len = 0ULL;
        const uint64_t pa = request_memory::segment(md, md_offset + done, &seg_len);
        if (pa == 0ULL || seg_len == 0ULL) return false;

        uint64_t rem_seg = seg_len;
        uint64_t cur_pa = pa;
        while (rem_seg > 0ULL && done < total_bytes) {
            const uint64_t page_off = cur_pa & (kPrpPageSize - 1u);
            uint64_t chunk = kPrpPageSize - page_off;
            if (chunk > rem_seg) chunk = rem_seg;
            if (chunk > (total_bytes - done)) chunk = total_bytes - done;
            /* PRP entries describe whole pages: every chunk but the last must end on a page
             * boundary, or the controller would read/write past it into the wrong memory. */
            if (done + chunk < total_bytes && ((cur_pa + chunk) & (kPrpPageSize - 1u)) != 0ULL) return false;

            const uint64_t dma_addr = platform::phys_to_bcm2712_dma(cur_pa);
            if (done == 0ULL) {
                prp1 = dma_addr;
            } else {
                if (page_off != 0ULL) return false;
                if (list_count >= kMaxPrpListEntries) return false;
                prp_list[list_count++] = dma_addr;
            }
            cur_pa += chunk;
            rem_seg -= chunk;
            done += chunk;
        }
    }

    if (list_count == 1u) {
        prp2 = prp_list[0];
    } else if (list_count > 1u) {
        platform::dsb_st();
        prp2 = slot_page_dma(d, i);
    }

    NvmeSqe io{};
    io.opc = is_write ? kIoWrite : kIoRead;
    io.nsid = 1u;
    io.prp1 = prp1;
    io.prp2 = prp2;
    io.cdw10 = static_cast<uint32_t>(lba & 0xFFFFFFFFULL);
    io.cdw11 = static_cast<uint32_t>(lba >> 32);
    io.cdw12 = static_cast<uint32_t>(nblocks - 1u);
    return issue_io(d, i, io);
}

/* =========================================================================
 * IOBlockStorageDevice virtual methods (`MalumPi5NVMe`)
 * ========================================================================= */
const OSMetaClass *prov_getMetaClass(const void *) noexcept {
    return g_prov_meta.as_meta();
}
const OSMetaClass *blk_getMetaClass(const void *) noexcept {
    return g_blk_meta.as_meta();
}
OSObject *meta_alloc_null(const OSMetaClass *) noexcept {
    return nullptr;
}
void dtor_noop(void *) noexcept {}

IOReturn blk_doEjectMedia(void *) noexcept {
    return kIOReturnUnsupported;
}
IOReturn blk_doFormatMedia(void *, uint64_t) noexcept {
    return kIOReturnUnsupported;
}
uint32_t blk_doGetFormatCapacities(void *, uint64_t *caps, uint32_t max_caps) noexcept {
    if (caps && max_caps > 0u && g_nvme) {
        caps[0] = g_nvme->info.total_blocks * g_nvme->info.sector_bytes;
        return 1u;
    }
    return 0u;
}
IOReturn blk_doLockUnlockMedia(void *, bool) noexcept {
    return kIOReturnSuccess;
}
IOReturn blk_doSynchronizeCache(void *) noexcept {
    if (!g_nvme || !g_nvme->online) return kIOReturnNotReady;
    NvmeSqe fl{};
    fl.opc = kIoFlush;
    fl.nsid = 1u;
    const bool ok = run_io(*g_nvme, fl, 5000000ULL, [](volatile uint64_t *, uint64_t, NvmeSqe &) noexcept {});
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}
const char *blk_getVendor(void *) noexcept {
    return "NVMe";
}
const char *blk_getProduct(void *) noexcept {
    return (g_nvme && g_nvme->info.model[0]) ? g_nvme->info.model : "BCM2712 NVMe";
}
const char *blk_getRevision(void *) noexcept {
    return (g_nvme && g_nvme->info.firmware[0]) ? g_nvme->info.firmware : "1.4";
}
const char *blk_getInfo(void *) noexcept {
    return "BCM2712 PCIe1 NVMe";
}
IOReturn blk_reportBlockSize(void *, uint64_t *bs) noexcept {
    if (!bs || !g_nvme) return kIOReturnBadArgument;
    *bs = g_nvme->info.sector_bytes;
    return kIOReturnSuccess;
}
IOReturn blk_reportEjectability(void *, bool *ej) noexcept {
    if (ej) *ej = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportLockability(void *, bool *lk) noexcept {
    if (lk) *lk = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportMaxValidBlock(void *, uint64_t *mb) noexcept {
    if (!mb || !g_nvme || g_nvme->info.total_blocks == 0ULL) return kIOReturnBadArgument;
    *mb = g_nvme->info.total_blocks - 1ULL;
    return kIOReturnSuccess;
}
IOReturn blk_reportMediaState(void *, bool *pres, bool *chg) noexcept {
    if (pres) *pres = (g_nvme && g_nvme->online);
    if (chg) *chg = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportPollReqs(void *, bool *pr, bool *pe) noexcept {
    if (pr) *pr = false;
    if (pe) *pe = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportRemovability(void *, bool *rm) noexcept {
    if (rm) *rm = false;
    return kIOReturnSuccess;
}
IOReturn blk_reportWriteProtection(void *, bool *wp) noexcept {
    if (wp) *wp = false;
    return kIOReturnSuccess;
}
IOReturn blk_getWriteCache(void *, bool *en) noexcept {
    if (!en) return kIOReturnBadArgument;
    if (!g_nvme || !g_nvme->online) {
        *en = false;
        return kIOReturnNotReady;
    }
    if (!g_nvme->info.supports_vwc) {
        *en = false;
        return kIOReturnSuccess;
    }
    NvmeSqe cmd{};
    cmd.opc = kAdminGetFeatures;
    cmd.cdw10 = kFeatVolatileWc; /* SEL=0: current value */
    uint32_t dw0 = 0u;
    bool ok = false;
    {
        platform::ScopedIoLock guard(g_nvme->lock);
        ok = submit_admin_cmd_locked(*g_nvme, cmd, 1000000ULL, &dw0);
    }
    if (!ok) return kIOReturnIOError;
    *en = (dw0 & 1u) != 0u;
    return kIOReturnSuccess;
}
IOReturn blk_setWriteCache(void *, bool enable) noexcept {
    if (!g_nvme || !g_nvme->online) return kIOReturnNotReady;
    if (!g_nvme->info.supports_vwc) return kIOReturnUnsupported;
    NvmeSqe cmd{};
    cmd.opc = kAdminSetFeatures;
    cmd.cdw10 = kFeatVolatileWc;
    cmd.cdw11 = enable ? 1u : 0u;
    bool ok = false;
    {
        platform::ScopedIoLock guard(g_nvme->lock);
        ok = submit_admin_cmd_locked(*g_nvme, cmd, 1000000ULL);
    }
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}
IOReturn blk_doSynchronize(void *self, uint64_t, uint64_t, uint32_t) noexcept {
    return blk_doSynchronizeCache(self);
}

/* =========================================================================
 * TRIM: Dataset Management, Deallocate. IOBlockStorageDriver calls doUnmap
 * only when the device publishes IOStorageFeatures { Unmap = true }.
 * ========================================================================= */
struct IOBlockStorageDeviceExtent {
    uint64_t blockStart;
    uint64_t blockCount;
};

/* One DSM range covers at most 2^32-1 blocks; one 4 KiB scratch page holds 256 ranges. */
inline constexpr uint32_t kDsmMaxRanges = kPrpPageSize / sizeof(NvmeDsmRange);
inline constexpr uint64_t kDsmMaxRangeBlocks = 0xFFFFFFFFULL;

/* Pack every extent into as few DSM commands as possible (Pectin issues one per extent). Each command's
 * ranges go straight into its slot's own page. */
IOReturn blk_doUnmap(void *, IOBlockStorageDeviceExtent *extents, uint32_t extentsCount, uint32_t) noexcept {
    if (!g_nvme || !g_nvme->online) return kIOReturnNotReady;
    if (!g_nvme->info.supports_trim) return kIOReturnUnsupported;
    if (!extents || extentsCount == 0u) return kIOReturnSuccess;
    NvmeDriver &d = *g_nvme;
    const uint64_t total = d.info.total_blocks;
    for (uint32_t i = 0u; i < extentsCount; ++i) {
        const uint64_t start = extents[i].blockStart;
        const uint64_t count = extents[i].blockCount;
        if (start >= total || count > total - start) return kIOReturnBadArgument;
    }

    uint32_t e = 0u;
    uint64_t lba = extents[0].blockStart, left = extents[0].blockCount;
    for (;;) {
        while (left == 0ULL && ++e < extentsCount) { /* empty extents send nothing */
            lba = extents[e].blockStart;
            left = extents[e].blockCount;
        }
        if (e >= extentsCount) break;
        uint32_t used = 0u;
        NvmeSqe dsm{};
        dsm.opc = kIoDsm;
        dsm.nsid = 1u;
        dsm.cdw11 = (1u << 2); /* AD: attribute - deallocate */
        const bool ok = run_io(
            d, dsm, 5000000ULL, [&](volatile uint64_t *page, uint64_t page_dma, NvmeSqe &cmd) noexcept {
                auto *ranges = reinterpret_cast<volatile NvmeDsmRange *>(page);
                while (e < extentsCount && used < kDsmMaxRanges) {
                    if (left == 0ULL) {
                        if (++e < extentsCount) {
                            lba = extents[e].blockStart;
                            left = extents[e].blockCount;
                        }
                        continue;
                    }
                    const uint64_t n = left > kDsmMaxRangeBlocks ? kDsmMaxRangeBlocks : left;
                    ranges[used].cattr = 0u;
                    ranges[used].nlb = static_cast<uint32_t>(n); /* range length is not 0's based */
                    ranges[used].slba = lba;
                    ++used;
                    lba += n;
                    left -= n;
                }
                platform::dsb_st();
                cmd.prp1 = page_dma;
                cmd.cdw10 = used - 1u; /* NR is 0's based; used >= 1, since left > 0 on entry */
            });
        if (!ok) return kIOReturnIOError;
        platform::ScopedIoLock guard(d.lock);
        ++d.trim_ops;
    }
    return kIOReturnSuccess;
}

IOReturn blk_doDiscard(void *self, uint64_t block, uint64_t nblks) noexcept {
    IOBlockStorageDeviceExtent extent{block, nblks};
    return blk_doUnmap(self, &extent, 1u, 0u);
}

/* Reads or writes nblks blocks at block straight from or into buffer. moved is what the drive transferred. */
IOReturn direct_rw(NvmeDriver &d, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks, bool is_write,
                   uint64_t &moved) noexcept {
    const uint32_t max_blks_per_cmd = d.info.max_transfer_bytes / d.info.sector_bytes;
    /* Up to kWindow commands of this request in flight. The cache is maintained for each command's part of the
     * buffer while others transfer: cleaned before the command is issued, so that no dirty line is written over
     * the drive's data, and for reads invalidated again once the command has completed, because the CPU may have
     * read old bytes ahead of time. Parts of a read never share a cache line. Parts of a write may, but nobody
     * writes the buffer meanwhile, so cleaning a line twice changes nothing. */
    constexpr uint32_t kWindow = 16u;
    const uint64_t sb = d.info.sector_bytes;
    BufferMapping mapping(buffer);
    /* Without a mapping there is no cache maintenance: a write would store stale memory, and a read would be
     * overwritten by dirty lines later. */
    if (nblks != 0u && !mapping.va) return kIOReturnNoMemory;
    /* If other data shares a cache line with the buffer, writing that data brings the line back into the cache
     * and later into RAM, over what the drive put there. Every length is a multiple of 512 bytes, so only the
     * start matters. The drive wants every address on a 4-byte boundary, and may ignore the lowest bits of one
     * that isn't. */
    if ((mapping.va & (is_write ? 3u : 63u)) != 0u) return kIOReturnNoMemory;

    int win_slot[kWindow];
    uint64_t win_blk[kWindow], win_cnt[kWindow];
    uint32_t head = 0u, used = 0u;
    uint64_t next = 0ULL, good_until = nblks; /* blocks before the first failed command */
    auto finish_oldest = [&]() noexcept {
        const uint32_t k = head;
        head = (head + 1u) % kWindow;
        --used;
        bool ok = await_io(d, win_slot[k], 5000000ULL);
        /* Retry once: a read after any error, a write only when a reset aborted it, as it then never completed. */
        if (!ok && d.online && (!is_write || aborted(d, win_slot[k]))) {
            ok = start_rw(d, win_slot[k], buffer, win_blk[k] * sb, block + win_blk[k], win_cnt[k] * sb,
                          is_write) &&
                 await_io(d, win_slot[k], 5000000ULL);
        }
        platform::dsb_sy(); /* the completion was seen before the cache is touched */
        if (!is_write) mapping.sync(win_blk[k] * sb, win_cnt[k] * sb);
        release_slot(d, win_slot[k]);
        if (ok) {
            platform::ScopedIoLock guard(d.lock);
            if (is_write)
                ++d.write_ops;
            else
                ++d.read_ops;
        } else if (win_blk[k] < good_until) {
            good_until = win_blk[k];
        }
    };
    while (next < nblks && good_until == nblks) {
        if (used == kWindow) finish_oldest();
        int i = try_acquire_slot(d);
        if (i == -1) { /* none free: finish one of ours, or wait for other callers to finish theirs */
            if (used > 0u) {
                finish_oldest();
                continue;
            }
            i = acquire_slot(d);
        }
        const uint64_t cnt = (nblks - next) > max_blks_per_cmd ? max_blks_per_cmd : nblks - next;
        mapping.sync(next * sb, cnt * sb);
        if (i < 0 || !start_rw(d, i, buffer, next * sb, block + next, cnt * sb, is_write)) {
            if (i >= 0) release_slot(d, i);
            good_until = next;
            break;
        }
        const uint32_t k = (head + used) % kWindow;
        win_slot[k] = i;
        win_blk[k] = next;
        win_cnt[k] = cnt;
        ++used;
        next += cnt;
    }
    while (used > 0u)
        finish_oldest();

    moved = good_until * sb;
    return good_until == nblks ? kIOReturnSuccess : kIOReturnIOError;
}

/* The same through a buffer of our own, for a request whose memory the drive can't be pointed at, or can't read
 * into without risk to the data. */
IOReturn bounced_rw(NvmeDriver &d, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks, bool is_write,
                    uint64_t &moved) noexcept {
    const uint64_t sb = d.info.sector_bytes;
    const uint64_t total = nblks * sb;
    const uint64_t step = total < d.info.max_transfer_bytes ? total : d.info.max_transfer_bytes / sb * sb;
    auto *own = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, step, 4096u);
    if (!own) return kIOReturnNoMemory;
    auto *md = reinterpret_cast<IOMemoryDescriptor *>(own);
    void *bytes = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(own);
    IOReturn st = kIOReturnNoMemory;
    if (bytes && kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) == kIOReturnSuccess) {
        st = kIOReturnSuccess;
        while (moved < total && st == kIOReturnSuccess) {
            const uint64_t n = total - moved < step ? total - moved : step;
            uint64_t part = 0ULL;
            if (is_write && kpi_IOMemoryDescriptor_readBytes(buffer, moved, bytes, n) != n) {
                st = kIOReturnIOError;
                break;
            }
            st = direct_rw(d, md, block + moved / sb, n / sb, is_write, part);
            if (!is_write && kpi_IOMemoryDescriptor_writeBytes(buffer, moved, bytes, part) != part) {
                st = kIOReturnIOError;
                break;
            }
            moved += part;
        }
        kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(own));
    return st;
}

IOReturn blk_doAsyncReadWrite(void *, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks,
                              IOStorageAttributes *, IOStorageCompletion *completion) noexcept {
    if (!g_nvme || !g_nvme->online || !buffer) return kIOReturnBadArgument;
    NvmeDriver &d = *g_nvme;
    const bool is_write = kpi_IOMemoryDescriptor_getDirection(buffer) == kIODirectionOut;
    if (d.info.max_transfer_bytes < d.info.sector_bytes) return kIOReturnIOError;

    led::activity();
    uint64_t moved = 0ULL;
    IOReturn st = request_memory::has_segments(buffer) ? direct_rw(d, buffer, block, nblks, is_write, moved)
                                                       : kIOReturnNoMemory;
    if (st == kIOReturnNoMemory && nblks != 0u) st = bounced_rw(d, buffer, block, nblks, is_write, moved);
    if (st == kIOReturnNoMemory && moved == 0ULL) return st;
    if (completion && completion->action)
        completion->action(completion->target, completion->parameter, st, moved);
    return kIOReturnSuccess;
}

storage::gpt::Partitions probe_nvme_partitions(NvmeDriver &d) noexcept {
    if (!d.online || !d.info.sector_bytes || d.info.sector_bytes > 4096u || !d.scratch_dma.valid()) return {};
    const uint32_t batch = 4096u / d.info.sector_bytes;
    return storage::gpt::probe(
        d.info.total_blocks, d.info.sector_bytes, batch,
        [&](uint64_t lba, uint32_t blocks) -> const uint8_t * {
            if (blocks == 0u || blocks > batch) return nullptr;
            NvmeSqe cmd{};
            cmd.opc = kIoRead;
            cmd.nsid = 1u;
            cmd.prp1 = platform::phys_to_bcm2712_dma(d.scratch_dma.phys);
            cmd.cdw10 = static_cast<uint32_t>(lba & 0xFFFFFFFFULL);
            cmd.cdw11 = static_cast<uint32_t>(lba >> 32);
            cmd.cdw12 = blocks - 1u;
            if (!submit_sync_cmd(d, d.io_q, cmd, 500000ULL)) return nullptr;
            return d.scratch_dma.as<const uint8_t>();
        },
        bootdev::entry_is_recorded_root);
}

} // namespace

/* The message is an edge, so there is nothing to silence. */
void nvme_interrupt(OSObject *, void *, IOService *, int) noexcept {
    g_irq.signal();
}

/* Switches the running controller to MSI-X and proves the interrupt with one admin command. INTx is off since
 * register_nvme(), and its mask has to be cleared before MSI-X is on. */
bool start_msix_locked(NvmeDriver &d) noexcept {
    DriveConfig drive{d.rc};
    d.bar0.wr32(kRegIntmc, 0xFFFFFFFFu);
    if (!msix::enable(drive, d.bar0, d.msix_place, rp1::msi::messageAddress, rp1::msi::nvmeVector))
        return false;
    d.msix = true;
    const uint32_t ticket = g_irq.ticket();
    NvmeSqe probe{};
    probe.opc = kAdminGetFeatures;
    probe.cdw10 = 0x07u; /* number of queues */
    (void)submit_admin_cmd_locked(d, probe, 1000000ULL);
    return d.online && d.msix && check_interrupt(d, ticket);
}

/* Null when it works, else the reason why not. */
const char *setup_interrupt(NvmeDriver &d) noexcept {
    namespace msi = rp1::msi;
    if (!bootdev::pcie1_msi()) return "other wiring in the firmware's device tree";
    DriveConfig drive{d.rc};
    MmioRegion mip{};
    if (!mip.map(msi::mip1Base, msi::mipSize)) return "MIP1 not mapped";
    platform::ScopedIoLock guard(d.lock);
    if (!d.online) return "drive offline";
    d.msix_place = msix::find(drive, kBar0Bytes);
    if (!d.msix_place.cap) return "no MSI-X table in BAR0";
    if (!msi::map_message_window(d.rc, msi::mip1Base)) return "message window in use";
    IOService *nub = take_interrupt("/arm-io/nvme-msi", 0, nvme_interrupt, nullptr);
    if (!nub) return "no interrupt";
    if (relay_spi(msi::nvmeIntid, true)) {
        msi::accept(mip, msi::nvmeVector);
        if (g_irq.enable() && start_msix_locked(d)) return nullptr;
        g_irq.disable();
        (void)relay_spi(msi::nvmeIntid, false);
    }
    give_back_interrupt(nub, 0);
    return "MSI-X did not start";
}

/* Needs the kernel's interrupt controller, so it runs after the drivers that prove it works, as SD's does. The
 * drive may be in use by then: a running wait may switch at any time. */
bool enable_interrupt() noexcept {
    if (!g_nvme || !g_nvme->irq_wanted) return false;
    const char *why = setup_interrupt(*g_nvme);
    klog("[PI5-NVME] completions: %s%s%s\n", why ? "polled (" : "MSI-X", why ? why : "", why ? ")" : "");
    return why == nullptr;
}

WaitStats wait_stats() noexcept {
    return g_irq.stats();
}

bool is_online() noexcept {
    return g_nvme != nullptr && g_nvme->online;
}

void query_info(ControllerInfo &out) noexcept {
    if (!g_nvme) {
        mem_zero(&out, sizeof(out));
        return;
    }
    mem_copy(&out, &g_nvme->info, sizeof(out));
}

bool read_temperature_millic(uint32_t *out_millic) noexcept {
    if (!out_millic || !g_nvme || !g_nvme->online) return false;
    SmartHealth s{};
    {
        platform::ScopedIoLock guard(g_nvme->lock);
        s = g_nvme->info.smart;
    }
    if (!s.valid || s.temperature_k <= 273u) return false;
    const uint32_t mc = temperature_c(s.temperature_k) * 1000u;
    if (mc == 0u || mc >= 125000u) return false;
    *out_millic = mc;
    return true;
}

bool trim_range(uint64_t start_lba, uint32_t block_count) noexcept {
    if (block_count == 0u) return false;
    return blk_doDiscard(nullptr, start_lba, block_count) == kIOReturnSuccess;
}

/* Normal shutdown notification before the board resets or powers off. Clearing `online` under the
 * driver lock makes every later request fail fast instead of reaching a controller that is shutting
 * down; the I/O commands already in flight are then drained (up to 2 s). The controller then flushes its
 * volatile state and reports CSTS.SHST = complete, which is what keeps the SMART unsafe-shutdown
 * count from climbing on every reboot. */
bool shutdown_notify() noexcept {
    if (!g_nvme) return false;
    NvmeDriver &d = *g_nvme;
    {
        platform::ScopedIoLock guard(d.lock);
        if (!d.online) return false;
        d.online = false; /* no new commands; the ones in flight finish below */
        d.info.online = false;
    }
    drain_io(d, 2000000ULL);
    platform::ScopedIoLock guard(d.lock);

    const uint32_t csts = d.bar0.rd32(kRegCsts);
    if (csts == 0xFFFFFFFFu || (csts & 1u) == 0u) {
        klog("[PI5-NVME] shutdown: controller not ready (CSTS=0x%08x), skipping notification\n", csts);
        return false;
    }
    const uint32_t rtd3e = read_le32(d.controller_id + quiesce::kNvmeIdRtd3eOffset);
    const uint32_t timeout_ms = quiesce::nvme_shutdown_timeout_ms(rtd3e);
    const uint64_t t0 = now_usec();
    d.bar0.wr32(kRegCc, quiesce::nvme_cc_with_shutdown(d.bar0.rd32(kRegCc)));
    platform::dsb_sy();
    const bool done =
        platform::wait_us_until(static_cast<uint64_t>(timeout_ms) * 1000ULL, 1000u, [&]() noexcept {
            return quiesce::nvme_shutdown_complete(d.bar0.rd32(kRegCsts));
        });
    const uint32_t took_ms = static_cast<uint32_t>((now_usec() - t0) / 1000ULL);
    klog("[PI5-NVME] shutdown notification %s in %u ms (CSTS=0x%08x RTD3E=%u us limit=%u ms)\n",
         done ? "complete" : "TIMED OUT", took_ms, d.bar0.rd32(kRegCsts), rtd3e, timeout_ms);
    return done;
}

/* Starts the controller. On failure the driver is freed, after the controller has lost access to it. */
bool start_controller(NvmeDriver *drv) noexcept {
    if (enable_controller_and_create_ioq(*drv) && nvme_identify_and_smart(*drv) && setup_host_memory(*drv))
        return true;
    klog("[PI5-NVME] NVMe controller init/Identify failed\n");
    cleanup_driver(drv, stop_controller_dma(*drv));
    return false;
}

bool register_nvme() noexcept {
    if (g_nvme && g_nvme->online) return true;

    uint32_t nvme_arg = 1u;
    const bool has_nvme_arg = kpi_PE_parse_boot_argn("malum_nvme", &nvme_arg, sizeof(nvme_arg));
    if (!pcie::nvme_enabled(has_nvme_arg, nvme_arg)) {
        klog("[PI5-NVME] skipped (malum_nvme=0)\n");
        return false;
    }

    MmioRegion rc{};
    if (!rc.map(platform::kPcie1RcBase, 0x10000u)) return false;

    const uint32_t pcie_st = rc.rd32(platform::kPcieMiscPcieStatus);
    if ((pcie_st & (kPcieStatusPhylinkup | kPcieStatusDlActive)) !=
        (kPcieStatusPhylinkup | kPcieStatusDlActive)) {
        /* Speed limit: boot-arg pi5_pcie_gen=1..3 wins, then config.txt dtparam=pciex1_gen
         * (firmware FDT max-link-speed, as Linux brcm_pcie_set_gen() uses it), then Gen 2. */
        const uint32_t dt_gen = bootdev::pcie1_link_speed();
        uint32_t gen = 0u;
        const bool from_arg =
            kpi_PE_parse_boot_argn("pi5_pcie_gen", &gen, sizeof(gen)) && gen >= 1u && gen <= 3u;
        if (!from_arg) gen = dt_gen ? dt_gen : 2u;
        klog("[PI5-NVME] PCIe1 link down (status=0x%08x); bringing up RC at Gen%u (%s)\n", pcie_st, gen,
             from_arg ? "pi5_pcie_gen"
             : dt_gen ? "dtparam=pciex1_gen"
                      : "default");
        if (!pcie::bring_up_pcie1(rc, static_cast<uint8_t>(gen))) {
            klog("[PI5-NVME] PCIe1 bring-up failed (no NVMe SSD attached?)\n");
            return false;
        }
    }

    const uint32_t lnksta = rc.rd32(kPcieCapLinkStatusOff) >> 16;
    const uint8_t link_gen = static_cast<uint8_t>(lnksta & 0xFu);
    const uint8_t link_width = static_cast<uint8_t>((lnksta >> 4) & 0x3Fu);

    /* Program proven BCM2712 64 GiB hole-free inbound DMA (RC_BAR4=0x15 + UBUS_BAR4_REMAP) */
    platform::configure_bcm2712_inbound_dma(rc);

    const uint32_t id = pcie::ep_rd32(rc, 0x00u);
    const uint32_t cls = pcie::ep_rd32(rc, 0x08u);
    if (id == 0xFFFFFFFFu || id == 0u || ((cls >> 8) & 0xFFFFFFu) != 0x010802u) {
        klog("[PI5-NVME] PCIe1 Gen%u x%u endpoint id=0x%08x class=0x%06x is not NVMe\n", link_gen, link_width,
             id, (cls >> 8) & 0xFFFFFFu);
        return false;
    }

    int irq = 0;
    (void)kpi_PE_parse_boot_argn("malum_nvme_irq", &irq, sizeof(irq));
    const uint32_t cmd_reg = pcie::ep_rd32(rc, 0x04u);
    pcie::ep_wr32(rc, 0x04u, (cmd_reg & 0xFFFFu) | 0x0006u | (irq ? kPciIntxDisable : 0u));

    const uint32_t bar0_lo = pcie::ep_rd32(rc, 0x10u) & ~0xFu;
    const uint32_t bar0_hi = pcie::ep_rd32(rc, 0x14u);
    uint64_t bar0_pa = (static_cast<uint64_t>(bar0_hi) << 32) | bar0_lo;
    if (bar0_pa < platform::kPcie1MemBase) bar0_pa = platform::kPcie1MemBase | (bar0_pa & 0xFFFFFFFu);

    auto *drv = static_cast<NvmeDriver *>(kpi_IOMallocData(sizeof(NvmeDriver)));
    if (!drv) return false;
    mem_zero(drv, sizeof(NvmeDriver));
    drv->lock = kpi_IOLockAlloc();
    drv->rc = rc;
    drv->irq_wanted = irq != 0;
    drv->info.pcie_gen = link_gen;
    drv->info.pcie_width = link_width;
    drv->info.vendor_id = static_cast<uint16_t>(id & 0xFFFFu);
    drv->info.device_id = static_cast<uint16_t>(id >> 16);

    if (!drv->lock || !drv->bar0.map(bar0_pa, kBar0Bytes) || !drv->scratch_dma.alloc_combined(4096u, 4096u) ||
        !drv->slot_pages.alloc_combined(kIoSlots * kPrpPageSize, 4096u) ||
        !init_queue_pair(drv->admin_q, 0u, kAdminQDepth) || !init_queue_pair(drv->io_q, 1u, kIoQDepth)) {
        klog("[PI5-NVME] Failed to map BAR0 @ 0x%llx or allocate DMA rings\n", bar0_pa);
        cleanup_driver(drv, DeviceDone::never_given());
        return false;
    }

    klog("[PI5-NVME] queues in memory of type 0x%02x (0x44 is write-combined)\n",
         memory_attribute(drv->io_q.sq_dma.as<const void>()));
    const uint64_t cap = static_cast<uint64_t>(drv->bar0.rd32(kRegCapLo)) |
                         (static_cast<uint64_t>(drv->bar0.rd32(kRegCapHi)) << 32);
    drv->info.nvme_version = drv->bar0.rd32(kRegVs);
    drv->db_stride_bytes = 4u << ((cap >> 32) & 0xFu);
    const uint32_t to_500ms = static_cast<uint32_t>((cap >> 24) & 0xFFu);
    drv->timeout_ms = (to_500ms ? to_500ms : 10u) * 500u;
    uint32_t pollers = 1u;
    (void)kpi_PE_parse_boot_argn("malum_nvme_pollers", &pollers, sizeof(pollers));
    drv->io_poller_max = pollers < 1u ? 1u : pollers > kIoSlots ? kIoSlots : pollers;
    if (drv->io_poller_max != 1u) klog("[PI5-NVME] %u I/O waiters poll the CQ\n", drv->io_poller_max);

    if (!start_controller(drv)) return false;

    drv->online = true;
    drv->info.online = true;
    g_nvme = drv;

    klog("[PI5-NVME] Online! PCIe1 Gen%u x%u %04x:%04x '%s' fw=%s %llu blks x %uB (%llu MiB) TRIM=%u "
         "HMB=%u/%u "
         "SMART=%u temp=%uC\n",
         drv->info.pcie_gen, drv->info.pcie_width, drv->info.vendor_id, drv->info.device_id, drv->info.model,
         drv->info.firmware, drv->info.total_blocks, drv->info.sector_bytes,
         (drv->info.total_blocks * drv->info.sector_bytes) >> 20, drv->info.supports_trim ? 1u : 0u,
         static_cast<uint32_t>(drv->info.hmb_bytes / hmb::kPageSize), drv->info.hmpre_pages,
         drv->info.smart.valid ? 1u : 0u,
         drv->info.smart.temperature_k > 273u ? (drv->info.smart.temperature_k - 273u) : 0u);

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!g_prov_meta.init("MalumPi5NVMeController", &kpi_gMetaClass_IOService, kProvInstanceSize,
                          meta_alloc_null) ||
        !g_blk_meta.init("MalumPi5NVMe", &kpi_gMetaClass_IOBlockStorageDevice, kBlkInstanceSize,
                         meta_alloc_null)) {
        if (mod) kpi_OSMetaClass_postModLoad(mod);
        return false;
    }
    if (drv->info.smart.valid) {
        (void)smart::init_metaclass();
    }
    if (mod) kpi_OSMetaClass_postModLoad(mod);

    g_prov_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_blk_vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    g_prov_inst = kpi_IOMallocData(kProvInstanceSize);
    g_blk_inst = kpi_IOMallocData(kBlkInstanceSize);
    if (!g_prov_vptr || !g_blk_vptr || !g_prov_inst || !g_blk_inst) return false;

    mem_zero(g_prov_inst, kProvInstanceSize);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotGetMetaClass, prov_getMetaClass);
    auto *prov = static_cast<IOService *>(g_prov_inst);
    kpi_IOService_ctor(prov, g_prov_meta.as_meta());
    install_vptr(prov, g_prov_vptr);
    kpi_OSMetaClass_instanceConstructed(g_prov_meta.as_meta());
    if (!kpi_IOService_init(prov, nullptr)) return false;
    kpi_IORegistryEntry_setName(prov, "MalumPi5NVMeController", nullptr);
    kpi_IORegistryEntry_setPropStr(prov, "Model", drv->info.model);
    kpi_IORegistryEntry_setPropStr(prov, "Serial Number", drv->info.serial);
    kpi_IORegistryEntry_setPropStr(prov, "Firmware Revision", drv->info.firmware);
    kpi_IORegistryEntry_setPropU64(prov, "PCIeLinkGen", drv->info.pcie_gen, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "HMBPreferredPages", drv->info.hmpre_pages, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "HMBAllocatedPages", drv->info.hmb_bytes / hmb::kPageSize, 32u);
    publish_smart_props(prov, drv->info.smart);
    if (drv->info.smart.valid) g_smart_policy.mark_refreshed(static_cast<uint32_t>(now_usec() / 1000u));

    mem_zero(g_blk_inst, kBlkInstanceSize);
    set_vslot(g_blk_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotGetMetaClass, blk_getMetaClass);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoEjectMedia, blk_doEjectMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoFormatMedia, blk_doFormatMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoGetFormatCapacities, blk_doGetFormatCapacities);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoLockUnlockMedia, blk_doLockUnlockMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoSynchronizeCache, blk_doSynchronizeCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetVendorString, blk_getVendor);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetProductString, blk_getProduct);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetRevisionString, blk_getRevision);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetAdditionalInfo, blk_getInfo);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportBlockSize, blk_reportBlockSize);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportEjectability, blk_reportEjectability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportLockability, blk_reportLockability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportMaxValidBlock, blk_reportMaxValidBlock);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportMediaState, blk_reportMediaState);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportPollRequirements, blk_reportPollReqs);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportRemovability, blk_reportRemovability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportWriteProtection, blk_reportWriteProtection);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetWriteCacheState, blk_getWriteCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkSetWriteCacheState, blk_setWriteCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_doAsyncReadWrite);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoSynchronize, blk_doSynchronize);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoDiscard, blk_doDiscard);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoUnmap, blk_doUnmap);

    auto *blk = static_cast<IOService *>(g_blk_inst);
    kpi_IOBlockStorageDevice_ctor(blk, g_blk_meta.as_meta());
    install_vptr(blk, g_blk_vptr);
    kpi_OSMetaClass_instanceConstructed(g_blk_meta.as_meta());
    if (!kpi_IOBlockStorageDevice_init(blk, nullptr)) return false; /* see usb_storage_rp1.cpp */
    kpi_IORegistryEntry_setName(blk, "MalumPi5NVMe", nullptr);
    storage_props::publish(blk, {nullptr, drv->info.model, drv->info.firmware, drv->info.serial,
                                 "Solid State", "PCI-Express", "Internal"});
    /* IOBlockStorageDriver copies these at start: Unmap routes APFS TRIM to doUnmap. */
    if (OSObject *feat = kpi_OSDictionary_withCapacity(2u)) {
        if (OSObject *unmap = kpi_OSBoolean_withBoolean(drv->info.supports_trim))
            kpi_OSDictionary_setObject(feat, "Unmap", unmap); /* OSBoolean singletons: no release */
        if (OSObject *barrier = kpi_OSBoolean_withBoolean(true))
            kpi_OSDictionary_setObject(feat, "Barrier", barrier);
        kpi_IORegistryEntry_setPropObj(blk, "IOStorageFeatures", feat);
        kpi_OSObject_release(feat);
    }
    if (drv->info.smart.valid) {
        const smart::Backend backend{
            drv,
            [](void *ctx, bool is_ns) noexcept -> const uint8_t * {
                auto *d = static_cast<NvmeDriver *>(ctx);
                if (!d) return nullptr;
                platform::ScopedIoLock guard(d->lock);
                if (!d->online) return nullptr;
                return is_ns ? d->namespace_id : d->controller_id;
            },
            [](void *ctx, uint8_t *out_buf, uint32_t copy_size,
               SmartHealth *summary_out) noexcept -> int32_t {
                auto *d = static_cast<NvmeDriver *>(ctx);
                if (!d) return kIOReturnOffline;
                bool refreshed = false;
                SmartHealth summary{};
                {
                    platform::ScopedIoLock guard(d->lock);
                    if (!d->online) return kIOReturnOffline;
                    if (!sample_health_locked(*d, 500000ULL, refreshed)) return kIOReturnIOError;
                    summary = d->info.smart;
                    if (out_buf && copy_size > 0u) {
                        const uint32_t n = copy_size > smart::kHealthSize ? smart::kHealthSize : copy_size;
                        mem_copy(out_buf, d->health.bytes, n);
                    }
                }
                if (summary_out) *summary_out = summary;
                if (refreshed && g_prov_inst) {
                    publish_smart_props(static_cast<IOService *>(g_prov_inst), summary);
                }
                return kIOReturnSuccess;
            },
        };
        (void)smart::publish(blk, g_blk_vptr, backend);
    }

    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(prov, resources)) return false;
    kpi_IOService_start(prov, resources);
    if (!kpi_IOService_attach(blk, prov)) return false;
    kpi_IOService_start(blk, prov);

    const auto disk = probe_nvme_partitions(*drv);
    if (bootdev::publish_before_root(bootdev::Transport::Nvme, disk.hasApfs, disk.hasRoot, drv->info.model)) {
        g_publish_deferred = false;
        kpi_IOService_registerService(blk, 0u);
    } else {
        g_publish_deferred = true;
        klog("[PI5-NVME] drive is not the startup disk -> deferring registration until after root\n");
    }
    return true;
}

void root_device_resolved() noexcept {
    if (g_nvme && g_nvme->online && g_publish_deferred && g_blk_inst) {
        g_publish_deferred = false;
        klog("[PI5-NVME] root device resolved -> registering deferred NVMe drive now\n");
        kpi_IOService_registerService(static_cast<IOService *>(g_blk_inst), 0u);
    }
}

void poll_smart(uint32_t now_ms) noexcept {
    if (!g_nvme || !g_nvme->online || !g_prov_inst) return;
    if (!g_smart_policy.should_refresh(now_ms)) return;
    g_smart_policy.mark_refreshed(now_ms);

    NvmeSqe smart_cmd{};
    smart_cmd.opc = kAdminGetLogPage;
    smart_cmd.nsid = 0xFFFFFFFFu;
    smart_cmd.prp1 = platform::phys_to_bcm2712_dma(g_nvme->scratch_dma.phys);
    smart_cmd.cdw10 = 0x02u | (127u << 16);

    SmartHealth next{};
    bool ok = false;
    {
        platform::ScopedIoLock guard(g_nvme->lock);
        ok = submit_admin_cmd_locked(*g_nvme, smart_cmd, 1000000ULL);
        if (ok) {
            platform::dsb_ld();
            smart::snapshot(g_nvme->health.bytes, g_nvme->scratch_dma.as<const volatile uint8_t>());
            g_nvme->health.available = true;
            g_nvme->health.next_us = now_usec() + smart::kRefreshIntervalUs;
            next = decode_smart_log(g_nvme->health.bytes);
            g_nvme->info.smart = next;
        }
    }
    if (!ok) return;
    publish_smart_props(static_cast<IOService *>(g_prov_inst), next);
    uint8_t prev_warn = 0u;
    if (g_smart_policy.warning_changed(next.critical_warning, prev_warn)) {
        klog("[PI5-NVME] SMART critical warning changed: 0x%02x -> 0x%02x (temp=%uC spare=%u%% used=%u%%)\n",
             prev_warn, next.critical_warning, temperature_c(next.temperature_k), next.avail_spare,
             next.pct_used);
    }
}

} // namespace malum::nvme
