/* Clean-room USB Mass Storage (Bulk-Only Transport / SCSI-10 & SCSI-16) Block Storage
 * Driver (`RavynUSBStorage`) publishing attached USB flash drives and SSDs as native
 * macOS `IOBlockStorageDevice` instances on Raspberry Pi 5 RP1 xHCI.
 */

#include "usb_storage_rp1.hpp"
#include "malum_platform.hpp"
#include "usb_protocol.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::usb_stor {

namespace {

inline constexpr uint32_t kMaxUsbDisks = 4u;
inline constexpr uint32_t kBlkInstanceSize = 0x400u;
inline constexpr uint32_t kDiskCtxOffset = 0x380u;
inline constexpr uint32_t kMaxBotBufBytes = 262144u;  /* 256 KiB max SuperSpeed BOT transfer */
inline constexpr uint32_t kHsBotChunkBytes = 122880u; /* 120 KiB (240 sectors): Linux USB 2.0 safe cap */

struct UsbDiskCtx {
    bool active;
    bool online;
    bool use_rw16;
    BulkDeviceConfig cfg;
    IOLock *lock;
    uint32_t next_tag;
    uint32_t block_size;
    uint32_t max_chunk_bytes;
    uint64_t total_blocks;
    char vendor[9];
    char product[17];
    char revision[5];
    uint8_t *bounce; /* persistent per-slot buffer (same lifetime as lock, avoids UAF on detach) */
    void *blk_obj;
};

UsbDiskCtx *g_disks = nullptr;
CustomMetaClass g_blk_meta{};
uint64_t *g_blk_vptr = nullptr;
bool g_meta_ready = false;

inline UsbDiskCtx **disk_slot_ref(void *self) noexcept {
    return reinterpret_cast<UsbDiskCtx **>(static_cast<uint8_t *>(self) + kDiskCtxOffset);
}

/* Cleared (atomically) on detach, so a terminated IOBlockStorageDevice no longer reaches the slot. */
inline UsbDiskCtx *disk_from_self(void *self) noexcept {
    return __atomic_load_n(disk_slot_ref(self), __ATOMIC_ACQUIRE);
}

inline void copy_scsi_str(char *dst, const uint8_t *src, size_t len) noexcept {
    size_t end = len;
    while (end > 0u && (src[end - 1u] == ' ' || src[end - 1u] == '\0'))
        --end;
    for (size_t i = 0; i < end; ++i) {
        const uint8_t ch = src[i];
        dst[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : ' ';
    }
    dst[end] = 0;
}

inline uint32_t read_be32(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t read_be64(const uint8_t *p) noexcept {
    return (static_cast<uint64_t>(read_be32(p)) << 32) | read_be32(p + 4u);
}

/* allow_short: for INQUIRY/REQUEST SENSE, where a device may legitimately return less than asked
 * (the caller zero-fills the buffer). Block I/O always requires the full transfer. */
bool bot_scsi_cmd_locked(UsbDiskCtx &d, const uint8_t *cdb, uint8_t cdb_len, bool dir_in, void *data,
                         uint32_t data_len, bool allow_short = false) noexcept {
    if (!d.cfg.bulk_xfer || cdb_len == 0u || cdb_len > 16u) return false;

    usb::BulkCbw cbw{};
    cbw.signature = usb::kCbwSignature;
    cbw.tag = ++d.next_tag;
    cbw.data_xfer_len = data_len;
    cbw.flags = dir_in ? 0x80u : 0x00u;
    cbw.lun = 0u;
    cbw.cb_len = cdb_len;
    mem_copy(cbw.cb, cdb, cdb_len);

    uint32_t got = 0u;
    if (!d.cfg.bulk_xfer(d.cfg.transport_ctx, false, &cbw, sizeof(cbw), &got)) {
        if (d.cfg.recover_stall) d.cfg.recover_stall(d.cfg.transport_ctx, false);
        return false;
    }

    /* A stalled, failed or short data phase still has to be followed by the CSW read (BOT 6.7),
     * but the command must not be reported as successful: the buffer was not fully transferred. */
    bool data_ok = true;
    if (data_len > 0u && data != nullptr) {
        uint32_t data_got = 0u;
        if (!d.cfg.bulk_xfer(d.cfg.transport_ctx, dir_in, data, data_len, &data_got)) {
            data_ok = false;
            if (d.cfg.recover_stall) d.cfg.recover_stall(d.cfg.transport_ctx, dir_in);
        } else if (data_got != data_len && !allow_short) {
            data_ok = false;
        }
    }

    usb::BulkCsw csw{};
    got = 0u;
    if (!d.cfg.bulk_xfer(d.cfg.transport_ctx, true, &csw, sizeof(csw), &got)) {
        if (d.cfg.recover_stall) d.cfg.recover_stall(d.cfg.transport_ctx, true);
        got = 0u;
        if (!d.cfg.bulk_xfer(d.cfg.transport_ctx, true, &csw, sizeof(csw), &got)) return false;
    }

    return data_ok && got == sizeof(csw) && csw.signature == usb::kCswSignature && csw.tag == cbw.tag &&
           csw.status == 0u && (allow_short || csw.data_residue == 0u);
}

bool probe_scsi_lun_locked(UsbDiskCtx &d) noexcept {
    uint8_t inq_cdb[6] = {usb::kScsiInquiry, 0u, 0u, 0u, 36u, 0u};
    uint8_t inq[36]{};
    if (!bot_scsi_cmd_locked(d, inq_cdb, 6u, true, inq, sizeof(inq), true)) return false;
    copy_scsi_str(d.vendor, inq + 8u, 8u);
    copy_scsi_str(d.product, inq + 16u, 16u);
    copy_scsi_str(d.revision, inq + 32u, 4u);

    uint8_t tur_cdb[6] = {usb::kScsiTestUnitReady, 0u, 0u, 0u, 0u, 0u};
    uint8_t sense_cdb[6] = {usb::kScsiRequestSense, 0u, 0u, 0u, 18u, 0u};
    uint8_t sense[18]{};
    bool ready = false;
    for (uint32_t attempt = 0; attempt < 6u; ++attempt) {
        if (bot_scsi_cmd_locked(d, tur_cdb, 6u, true, nullptr, 0u)) {
            ready = true;
            break;
        }
        (void)bot_scsi_cmd_locked(d, sense_cdb, 6u, true, sense, sizeof(sense), true);
        udelay(50000u);
    }
    if (!ready) return false;

    uint8_t cap_cdb[10] = {usb::kScsiReadCapacity10, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    uint8_t cap[8]{};
    if (!bot_scsi_cmd_locked(d, cap_cdb, 10u, true, cap, sizeof(cap))) return false;
    const uint32_t last_lba32 = read_be32(cap + 0u);
    uint32_t blk_sz = read_be32(cap + 4u);
    uint64_t total_blks = static_cast<uint64_t>(last_lba32) + 1ULL;

    if (last_lba32 == 0xFFFFFFFFu) {
        /* >2 TiB drive: query READ_CAPACITY_16 */
        uint8_t cap16_cdb[16]{};
        cap16_cdb[0] = usb::kScsiServiceActionIn16;
        cap16_cdb[1] = usb::kScsiSaReadCapacity16;
        cap16_cdb[13] = 32u;
        uint8_t cap16[32]{};
        if (!bot_scsi_cmd_locked(d, cap16_cdb, 16u, true, cap16, sizeof(cap16))) return false;
        total_blks = read_be64(cap16 + 0u) + 1ULL;
        blk_sz = read_be32(cap16 + 8u);
        d.use_rw16 = true;
    }

    if (blk_sz < 512u || blk_sz > 4096u || (blk_sz & (blk_sz - 1u)) != 0u || total_blks == 0ULL) return false;
    d.block_size = blk_sz;
    d.total_blocks = total_blks;
    d.online = true;
    return true;
}

/* IOBlockStorageDevice virtual methods */
const OSMetaClass *usb_blk_getMetaClass(const void *) noexcept {
    return g_blk_meta.as_meta();
}
OSObject *usb_blk_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void usb_blk_dtor_noop(void *) noexcept {}

IOReturn usb_blk_doEjectMedia(void *) noexcept {
    return kIOReturnSuccess;
}
IOReturn usb_blk_doFormatMedia(void *, uint64_t) noexcept {
    return kIOReturnUnsupported;
}
uint32_t usb_blk_doGetFormatCapacities(void *self, uint64_t *caps, uint32_t max_caps) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    if (d && caps && max_caps > 0u) {
        caps[0] = d->total_blocks * d->block_size;
        return 1u;
    }
    return 0u;
}
IOReturn usb_blk_doLockUnlockMedia(void *, bool) noexcept {
    return kIOReturnSuccess;
}
IOReturn usb_blk_doSynchronizeCache(void *self) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    if (!d || !d->online) return kIOReturnNotReady;
    platform::ScopedIoLock guard(d->lock);
    if (disk_from_self(self) != d || !d->online) return kIOReturnNotReady;
    uint8_t cdb[10] = {usb::kScsiSyncCache10, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    (void)bot_scsi_cmd_locked(*d, cdb, 10u, false, nullptr, 0u);
    return kIOReturnSuccess;
}
const char *usb_blk_getVendor(void *self) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    return (d && d->vendor[0]) ? d->vendor : "USB";
}
const char *usb_blk_getProduct(void *self) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    return (d && d->product[0]) ? d->product : "RP1 USB Storage";
}
const char *usb_blk_getRevision(void *self) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    return (d && d->revision[0]) ? d->revision : "1.0";
}
const char *usb_blk_getInfo(void *) noexcept {
    return "RP1 USB 3.0 Mass Storage";
}
IOReturn usb_blk_reportBlockSize(void *self, uint64_t *bs) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    if (!d || !bs) return kIOReturnBadArgument;
    *bs = d->block_size;
    return kIOReturnSuccess;
}
IOReturn usb_blk_reportEjectability(void *, bool *ej) noexcept {
    if (ej) *ej = true;
    return kIOReturnSuccess;
}
IOReturn usb_blk_reportLockability(void *, bool *lk) noexcept {
    if (lk) *lk = false;
    return kIOReturnSuccess;
}
IOReturn usb_blk_reportMaxValidBlock(void *self, uint64_t *mb) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    if (!d || !mb || d->total_blocks == 0ULL) return kIOReturnBadArgument;
    *mb = d->total_blocks - 1ULL;
    return kIOReturnSuccess;
}
IOReturn usb_blk_reportMediaState(void *self, bool *pres, bool *chg) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    if (pres) *pres = (d && d->online);
    if (chg) *chg = false;
    return kIOReturnSuccess;
}
IOReturn usb_blk_reportPollReqs(void *, bool *pr, bool *pe) noexcept {
    if (pr) *pr = false;
    if (pe) *pe = false;
    return kIOReturnSuccess;
}
IOReturn usb_blk_reportRemovability(void *, bool *rm) noexcept {
    if (rm) *rm = true;
    return kIOReturnSuccess;
}
IOReturn usb_blk_reportWriteProtection(void *, bool *wp) noexcept {
    if (wp) *wp = false;
    return kIOReturnSuccess;
}
IOReturn usb_blk_getWriteCache(void *, bool *en) noexcept {
    if (en) *en = false;
    return kIOReturnSuccess;
}
IOReturn usb_blk_setWriteCache(void *, bool) noexcept {
    return kIOReturnSuccess;
}
IOReturn usb_blk_doSynchronize(void *self, uint64_t, uint64_t, uint32_t) noexcept {
    return usb_blk_doSynchronizeCache(self);
}

IOReturn usb_blk_doAsyncReadWrite(void *self, IOMemoryDescriptor *buffer, uint64_t block, uint64_t nblks,
                                  IOStorageAttributes *, IOStorageCompletion *completion) noexcept {
    UsbDiskCtx *d = disk_from_self(self);
    if (!d || !d->online || !buffer || d->block_size == 0u) return kIOReturnBadArgument;
    if (block >= d->total_blocks || nblks > (d->total_blocks - block)) return kIOReturnBadArgument;

    const bool is_write = (kpi_IOMemoryDescriptor_getDirection(buffer) == kIODirectionOut);
    if (!d->bounce) return kIOReturnNoMemory;
    const uint32_t chunk_cap = d->max_chunk_bytes ? d->max_chunk_bytes : 16384u;
    const uint32_t max_chunk_blks = chunk_cap / d->block_size;
    if (max_chunk_blks == 0u) return kIOReturnBadArgument;
    uint64_t done_blks = 0ULL;
    bool ok = true;

    {
        platform::ScopedIoLock guard(d->lock);
        /* Re-check under the lock: if this object was detached (and the slot possibly reused by a
         * newly attached disk) while we waited, its pointer was cleared, so never touch the slot. */
        while (done_blks < nblks && disk_from_self(self) == d && d->online) {
            const uint32_t chunk = ((nblks - done_blks) > max_chunk_blks)
                                       ? max_chunk_blks
                                       : static_cast<uint32_t>(nblks - done_blks);
            const uint32_t byte_len = chunk * d->block_size;
            const uint64_t byte_off = done_blks * d->block_size;
            const uint64_t lba = block + done_blks;

            if (is_write) {
                kpi_IOMemoryDescriptor_readBytes(buffer, byte_off, d->bounce, byte_len);
            }
            bool cmd_ok = false;
            if (d->use_rw16 || lba > 0xFFFFFFFFULL) {
                uint8_t cdb[16]{};
                cdb[0] = is_write ? usb::kScsiWrite16 : usb::kScsiRead16;
                for (uint32_t b = 0; b < 8u; ++b)
                    cdb[2u + b] = static_cast<uint8_t>((lba >> (56u - b * 8u)) & 0xFFu);
                cdb[10] = static_cast<uint8_t>((chunk >> 24) & 0xFFu);
                cdb[11] = static_cast<uint8_t>((chunk >> 16) & 0xFFu);
                cdb[12] = static_cast<uint8_t>((chunk >> 8) & 0xFFu);
                cdb[13] = static_cast<uint8_t>(chunk & 0xFFu);
                cmd_ok = bot_scsi_cmd_locked(*d, cdb, 16u, !is_write, d->bounce, byte_len);
            } else {
                const uint32_t lba32 = static_cast<uint32_t>(lba);
                uint8_t cdb[10] = {
                    is_write ? usb::kScsiWrite10 : usb::kScsiRead10,
                    0u,
                    static_cast<uint8_t>((lba32 >> 24) & 0xFFu),
                    static_cast<uint8_t>((lba32 >> 16) & 0xFFu),
                    static_cast<uint8_t>((lba32 >> 8) & 0xFFu),
                    static_cast<uint8_t>(lba32 & 0xFFu),
                    0u,
                    static_cast<uint8_t>((chunk >> 8) & 0xFFu),
                    static_cast<uint8_t>(chunk & 0xFFu),
                    0u,
                };
                cmd_ok = bot_scsi_cmd_locked(*d, cdb, 10u, !is_write, d->bounce, byte_len);
            }
            if (!cmd_ok) {
                ok = false;
                break;
            }
            if (!is_write) {
                kpi_IOMemoryDescriptor_writeBytes(buffer, byte_off, d->bounce, byte_len);
            }
            done_blks += chunk;
        }
    }

    const uint64_t bytes = done_blks * d->block_size;
    const IOReturn st = (ok && done_blks == nblks) ? kIOReturnSuccess : kIOReturnIOError;
    if (completion && completion->action) {
        completion->action(completion->target, completion->parameter, st, bytes);
    }
    return kIOReturnSuccess;
}

bool ensure_meta() noexcept {
    if (g_meta_ready) return true;
    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool ok = g_blk_meta.init("RavynUSBStorage", &kpi_gMetaClass_IOBlockStorageDevice, kBlkInstanceSize,
                                    usb_blk_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!ok) return false;
    g_blk_vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    if (!g_blk_vptr) return false;
    set_vslot(g_blk_vptr, kpi::kSlotDtorD1, usb_blk_dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotDtorD0, usb_blk_dtor_noop);
    set_vslot(g_blk_vptr, kpi::kSlotGetMetaClass, usb_blk_getMetaClass);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoEjectMedia, usb_blk_doEjectMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoFormatMedia, usb_blk_doFormatMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoGetFormatCapacities, usb_blk_doGetFormatCapacities);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoLockUnlockMedia, usb_blk_doLockUnlockMedia);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoSynchronizeCache, usb_blk_doSynchronizeCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetVendorString, usb_blk_getVendor);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetProductString, usb_blk_getProduct);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetRevisionString, usb_blk_getRevision);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetAdditionalInfo, usb_blk_getInfo);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportBlockSize, usb_blk_reportBlockSize);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportEjectability, usb_blk_reportEjectability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportLockability, usb_blk_reportLockability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportMaxValidBlock, usb_blk_reportMaxValidBlock);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportMediaState, usb_blk_reportMediaState);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportPollRequirements, usb_blk_reportPollReqs);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportRemovability, usb_blk_reportRemovability);
    set_vslot(g_blk_vptr, kpi::kSlotBlkReportWriteProtection, usb_blk_reportWriteProtection);
    set_vslot(g_blk_vptr, kpi::kSlotBlkGetWriteCacheState, usb_blk_getWriteCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkSetWriteCacheState, usb_blk_setWriteCache);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoAsyncReadWrite, usb_blk_doAsyncReadWrite);
    set_vslot(g_blk_vptr, kpi::kSlotBlkDoSynchronize, usb_blk_doSynchronize);
    g_meta_ready = true;
    return true;
}

} // namespace

bool attach_bot_device(const BulkDeviceConfig &cfg) noexcept {
    if (!g_disks) {
        g_disks = static_cast<UsbDiskCtx *>(kpi_IOMallocData(sizeof(UsbDiskCtx) * kMaxUsbDisks));
        if (!g_disks) return false;
        mem_zero(g_disks, sizeof(UsbDiskCtx) * kMaxUsbDisks);
    }
    UsbDiskCtx *slot = nullptr;
    for (uint32_t i = 0; i < kMaxUsbDisks; ++i) {
        if (!g_disks[i].active) {
            slot = &g_disks[i];
            break;
        }
    }
    if (!slot || !ensure_meta()) return false;
    /* A slot's lock and bounce buffer live as long as the driver: an I/O thread from a detached
     * disk may still be unwinding, so both are reused rather than freed. */
    IOLock *lk = slot->lock ? slot->lock : kpi_IOLockAlloc();
    if (!lk) return false;
    uint8_t *bounce = slot->bounce ? slot->bounce : static_cast<uint8_t *>(kpi_IOMallocData(kMaxBotBufBytes));
    if (!bounce) {
        if (!slot->lock) kpi_IOLockFree(lk);
        return false;
    }

    uint32_t chunk_cap = cfg.is_superspeed ? kMaxBotBufBytes : kHsBotChunkBytes;
    if (cfg.max_xfer_bytes > 0u && cfg.max_xfer_bytes < chunk_cap) chunk_cap = cfg.max_xfer_bytes;
    if (chunk_cap < 16384u) chunk_cap = 16384u;

    bool ok = false;
    {
        platform::ScopedIoLock guard(lk);
        mem_zero(slot, sizeof(*slot));
        slot->lock = lk;
        slot->bounce = bounce;
        slot->cfg = cfg;
        ok = probe_scsi_lun_locked(*slot);
        if (ok) {
            /* Clamp chunk_cap to whole blocks and to READ_10 16-bit block count when not rw16. */
            uint32_t blks = chunk_cap / slot->block_size;
            if (!slot->use_rw16 && blks > 0xFFFFu) blks = 0xFFFFu;
            if (blks == 0u) blks = 1u;
            slot->max_chunk_bytes = blks * slot->block_size;
        } else {
            slot->online = false;
        }
    }
    if (!ok) return false;

    void *obj = kpi_IOMallocData(kBlkInstanceSize);
    if (!obj) {
        slot->online = false;
        return false;
    }
    mem_zero(obj, kBlkInstanceSize);
    auto *blk = static_cast<IOService *>(obj);
    kpi_IOBlockStorageDevice_ctor(blk, g_blk_meta.as_meta());
    install_vptr(blk, g_blk_vptr);
    kpi_OSMetaClass_instanceConstructed(g_blk_meta.as_meta());
    *reinterpret_cast<UsbDiskCtx **>(static_cast<uint8_t *>(obj) + kDiskCtxOffset) = slot;

    IOService *resources = kpi_IOService_getResourceService();
    /* IOBlockStorageDevice::init (not IOService::init) allocates the storage expansion data the
     * IOBlockStorageDriver needs; with plain IOService::init no IOMedia/BSD disk ever appeared. */
    if (!kpi_IOBlockStorageDevice_init(blk, nullptr) || !resources || !kpi_IOService_attach(blk, resources)) {
        kpi_IOFreeData(obj, kBlkInstanceSize);
        slot->online = false;
        return false;
    }

    kpi_IORegistryEntry_setName(blk, "RavynUSBStorage", nullptr);
    kpi_IORegistryEntry_setPropStr(blk, "IOClass", "RavynUSBStorage");
    kpi_IORegistryEntry_setPropStr(blk, "Vendor Name", slot->vendor);
    kpi_IORegistryEntry_setPropStr(blk, "Product Name", slot->product);
    const uint64_t max_blks = slot->max_chunk_bytes / slot->block_size;
    kpi_IORegistryEntry_setPropU64(blk, "idVendor", cfg.vid, 32u);
    kpi_IORegistryEntry_setPropU64(blk, "idProduct", cfg.pid, 32u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountRead", slot->max_chunk_bytes, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumByteCountWrite", slot->max_chunk_bytes, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumBlockCountRead", max_blks, 64u);
    kpi_IORegistryEntry_setPropU64(blk, "IOMaximumBlockCountWrite", max_blks, 64u);
    kpi_IOService_start(blk, resources);
    kpi_IOService_registerService(blk, 0u);
    slot->blk_obj = obj;
    slot->active = true;

    klog("[RAVYN-USB] Attached Mass Storage '%s %s' (VID=%04x PID=%04x rw16=%u chunk=%uKiB) %llu blks x %uB "
         "(%llu MiB)\n",
         slot->vendor, slot->product, cfg.vid, cfg.pid, slot->use_rw16 ? 1u : 0u, slot->max_chunk_bytes >> 10,
         slot->total_blocks, slot->block_size, (slot->total_blocks * slot->block_size) >> 20);
    return true;
}

void detach_slot(uint8_t hc_idx, uint8_t slot_id) noexcept {
    if (!g_disks) return;
    for (uint32_t i = 0; i < kMaxUsbDisks; ++i) {
        UsbDiskCtx &d = g_disks[i];
        if (d.active && d.cfg.hc_idx == hc_idx && d.cfg.slot_id == slot_id) {
            /* Called from the xHCI worker with hc.lock held. I/O threads take d.lock and then
             * hc.lock, so taking d.lock here would deadlock; instead mark the disk offline
             * (in-flight transfers already fail because the bulk transport is inactive) and
             * keep d.lock alive for any thread still waiting on it. */
            __atomic_store_n(&d.online, false, __ATOMIC_RELEASE);
            if (d.blk_obj) {
                __atomic_store_n(disk_slot_ref(d.blk_obj), static_cast<UsbDiskCtx *>(nullptr),
                                 __ATOMIC_RELEASE);
                kpi_IOService_terminate(static_cast<IOService *>(d.blk_obj), 0u);
                d.blk_obj = nullptr;
            }
            d.active = false;
            klog("[RAVYN-USB] Detached Mass Storage xHCI%u slot=%u\n", hc_idx, slot_id);
        }
    }
}

} // namespace ravyn::usb_stor
