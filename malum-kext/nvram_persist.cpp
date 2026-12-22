/* See nvram_persist.hpp. */

#include "nvram_persist.hpp"
#include "apple_block_raw.hpp"
#include "malum_platform.hpp"
#include "nvram_store.hpp"
#include "nvram_vars.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::nvram {
namespace {

/* macOS hands a changed variable to the controller only at a sync: at shutdown, or when a process asks for
 * one. This thread asks whenever something is unsaved, so a power cut loses a few seconds at most. */
constexpr uint32_t kPollMs = 5000u;
constexpr uint32_t kSlowPollMs = 60000u; /* after kFastWrites writes in one boot, to spare the card */
constexpr uint32_t kFastWrites = 64u;
constexpr uint64_t kMinGapUs = 1000000u; /* between writes when something syncs in a loop */
constexpr uint32_t kBankHeader = 32u;    /* checksum and generation, new in every sync */
constexpr uint32_t kMaxParents = 16u;
constexpr char kSystemPrefix[] = "40A0DDD2-77F8-4392-B4A3-1E7304206516:";
constexpr char kStoreKey[] = "MalumNVRAMStore";

struct Persist {
    nvram_store::Store *store; /* set last: save() writes from then on */
    apple_block::Disk disk;
    IORegistryEntry *options; /* IODTNVRAM */
    IOService *service;
    uint64_t last_write_us;
    uint32_t saved_crc;
    uint32_t writes;
};
constinit Persist g{};

void release(const void *object) noexcept {
    if (object) kpi_OSObject_release(static_cast<const OSObject *>(object));
}

bool disk_read(void *disk, uint64_t lba, uint32_t count, void *buffer) noexcept {
    return apple_block::read(*static_cast<apple_block::Disk *>(disk), lba, count, buffer);
}
bool disk_write(void *disk, uint64_t lba, uint32_t count, const void *buffer) noexcept {
    return apple_block::write(*static_cast<apple_block::Disk *>(disk), lba, count, buffer);
}
bool disk_flush(void *disk) noexcept {
    return apple_block::sync_cache(*static_cast<apple_block::Disk *>(disk));
}

/* Climbs from the root partition to the IOBlockStorageDriver; the IOMedia right above it is the whole disk. */
bool open_disk(const char *root_name) noexcept {
    OSDictionary *matching = kpi_IOBSDNameMatching(root_name, nullptr);
    auto *entry =
        reinterpret_cast<IORegistryEntry *>(matching ? kpi_IOService_copyMatchingService(matching) : nullptr);
    release(matching);
    bool found = false;
    for (uint32_t i = 0; entry && !found && i < kMaxParents; ++i) {
        IORegistryEntry *parent = kpi_IORegistryEntry_copyParentEntry(entry, kpi_gIOServicePlane);
        found = parent &&
                kpi_OSMetaClassBase_metaCast(reinterpret_cast<OSObject *>(parent), "IOBlockStorageDriver") &&
                apple_block::open(parent, entry, g.disk);
        release(entry);
        entry = parent;
    }
    release(entry);
    return found;
}

bool offer(const char *key, OSObject *value) noexcept {
    const bool taken = value && kpi_IORegistryEntry_setPropObj(g.options, key, value);
    release(value);
    return taken;
}

/* IODTNVRAM knows each variable's type and refuses the others, so offer the value as each in turn. `value` is
 * NUL-terminated after `bytes`. */
bool set_variable(const char *key, const uint8_t *value, uint32_t bytes) noexcept {
    if (!bytes) return false;
    if (offer(key, reinterpret_cast<OSObject *>(kpi_OSData_withBytes(value, bytes)))) return true;
    const char *text = reinterpret_cast<const char *>(value);
    for (uint32_t i = 0; i < bytes; ++i)
        if (!text[i]) return false;
    if (offer(key, kpi_OSString_withCString(text))) return true;
    if (text[0] == 't' || text[0] == 'f') return offer(key, kpi_OSBoolean_withBoolean(text[0] == 't'));
    uint64_t number = 0u; /* stored as 0 or 0x... */
    for (uint32_t i = bytes > 2u ? 2u : 0u; i < bytes; ++i) {
        const char c = text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        number = number << 4 | static_cast<uint64_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    return offer(key, kpi_OSNumber_withNumber(number, 64u));
}

void restore(const uint8_t *bank, uint32_t bytes, uint8_t *scratch) noexcept {
    uint32_t restored = 0u, skipped = 0u;
    const bool whole = nvram_store::for_each_variable(
        bank, bytes, [&](bool system, const char *name, const uint8_t *value, uint32_t length) noexcept {
            char key[sizeof(kSystemPrefix) + nvram_store::kMaxName];
            uint32_t n = 0u;
            for (const char *p = kSystemPrefix; system && *p; ++p)
                key[n++] = *p;
            for (const char *p = name; (key[n] = *p); ++p)
                ++n;
            bool ok = false;
            const uint32_t decoded =
                nvram_store::decode_value(value, length, scratch, nvram_store::kMaxBlob - 1u);
            if (decoded != ~0u && nvram_store::restorable(name)) {
                scratch[decoded] = 0u;
                /* A value set since the kernel started is newer than the disk's. */
                OSObject *present = kpi_IORegistryEntry_copyProperty(g.options, key);
                ok = !present && set_variable(key, scratch, decoded);
                release(present);
            }
            ++(ok ? restored : skipped);
        });
    klog("[MALUM-NVRAM] restored %u variables, left out %u%s\n", restored, skipped,
         whole ? "" : "; the saved bank ends early");
}

/* IODTNVRAM's format handler keeps a flag for changes it has not synced yet. gen_vma2_kpi.py reads both
 * offsets out of the kernel's own code. A racy read only delays or repeats a sync that does nothing. */
bool unsaved_changes() noexcept {
    const uint8_t *handler = *reinterpret_cast<const uint8_t *const *>(
        reinterpret_cast<const uint8_t *>(g.options) + kpi::kNvramFormatOffset);
    return handler && __atomic_load_n(handler + kpi::kNvramDirtyOffset, __ATOMIC_RELAXED);
}

void save_thread(void *) noexcept {
    OSObject *yes = kpi_OSString_withCString("1");
    while (yes && __atomic_load_n(&g.store, __ATOMIC_ACQUIRE)) {
        kpi_IOSleep(g.writes < kFastWrites ? kPollMs : kSlowPollMs);
        if (unsaved_changes())
            kpi_IORegistryEntry_setPropObj(g.options, "IONVRAM-FORCESYNCNOW-PROPERTY", yes);
    }
    release(yes);
    kpi_IOExitThread();
}

const char *start(const char *root_name, nvram_store::Store *store, uint8_t *scratch) noexcept {
    g.options = kpi_IOBSDRegistryEntryForDeviceTree("/options");
    if (!g.options || !kpi_OSMetaClassBase_metaCast(reinterpret_cast<OSObject *>(g.options), "IODTNVRAM"))
        return "macOS has no NVRAM service";
    if (!open_disk(root_name)) return "the startup disk has no usable block driver";
    const nvram_store::Disk disk = {&g.disk,    disk_read,         disk_write,
                                    disk_flush, g.disk.block_size, g.disk.total_blocks};
    if (const char *why = nvram_store::open(*store, disk)) return why;
    klog("[MALUM-NVRAM] PI5NVRAM.BIN: copy %u, sequence %llu, %u extents, first LBA %llu\n", store->newest,
         store->sequence, store->map.count, store->map.extent[0].lba);
    if (store->blob_bytes > kBankHeader) {
        const uint8_t *bank = nvram_store::blob(*store);
        g.saved_crc = nvram_store::crc32(bank + kBankHeader, store->blob_bytes - kBankHeader);
        restore(bank, store->blob_bytes, scratch);
    }
    return nullptr;
}

} // namespace

void attach_store(const char *root_name, IOService *service) noexcept {
    if (g.service) return; /* XNU can look for the root device again */
    int on = 1;
    kpi_PE_parse_boot_argn("malum_nvram_store", &on, sizeof(on));
    const char *why = "turned off by malum_nvram_store=0";
    if (on) {
        auto *store = static_cast<nvram_store::Store *>(kpi_IOMallocData(sizeof(nvram_store::Store)));
        auto *scratch = static_cast<uint8_t *>(kpi_IOMallocData(nvram_store::kMaxBlob));
        why = store && scratch ? start(root_name, store, scratch) : "out of memory";
        if (scratch) kpi_IOFreeData(scratch, nvram_store::kMaxBlob);
        if (!why) {
            g.service = service;
            __atomic_store_n(&g.store, store, __ATOMIC_RELEASE);
            if (!kpi_IOCreateThread(save_thread, nullptr))
                klog("[MALUM-NVRAM] no save thread: changes are written at shutdown only\n");
        } else if (store) {
            kpi_IOFreeData(store, sizeof(nvram_store::Store));
        }
    }
    kpi_IORegistryEntry_setPropStr(service, kStoreKey, why ? why : "on");
    if (why) klog("[MALUM-NVRAM] variables last until the next restart: %s\n", why);
}

void save(const uint8_t *bank, uint32_t bytes) noexcept {
    nvram_store::Store *store = __atomic_load_n(&g.store, __ATOMIC_ACQUIRE);
    if (!store || bytes <= kBankHeader) return;
    const uint32_t crc = nvram_store::crc32(bank + kBankHeader, bytes - kBankHeader);
    if (crc == g.saved_crc) return;
    const uint64_t since = now_usec() - g.last_write_us;
    if (g.writes && since < kMinGapUs) kpi_IOSleep(static_cast<uint32_t>((kMinGapUs - since) / 1000u));
    const char *why = nvram_store::commit(*store, bank, bytes);
    g.last_write_us = now_usec();
    if (why) {
        /* The last good copy is still on the disk. The memory stays allocated: the thread may be using it. */
        __atomic_store_n(&g.store, nullptr, __ATOMIC_RELEASE);
        kpi_IORegistryEntry_setPropStr(g.service, kStoreKey, why);
        klog("[MALUM-NVRAM] ERROR: saving stopped until the next restart: %s\n", why);
        return;
    }
    g.saved_crc = crc;
    ++g.writes;
    klog("[MALUM-NVRAM] saved, copy %u, sequence %llu\n", store->newest, store->sequence);
}

} // namespace ravyn::nvram
