// SPDX-License-Identifier: MIT
/* Host test: the SD driver moves the right bytes for every type of request buffer, and never asks one for its
 * addresses in a way that panics the kernel. It compiles DirectBuffer and blk_doAsyncReadWrite() (cut out of
 * sdhci_bcm2712.cpp by test_request_memory.py). */

#include "fake_descriptors.hpp"
#if __has_include("request_memory.hpp")
#include "request_memory.hpp"
#endif

namespace malum {

constexpr uint32_t kBlockSize = 512u, kMaxChunkSectors = 1024u, kDmaBufBytes = kMaxChunkSectors * kBlockSize;
constexpr uint64_t kDiskBytes = 8ULL << 20;
uint8_t g_disk[kDiskBytes], g_bounce[kDmaBufBytes];
bool g_direct;
uint64_t g_moved;

struct PhysSeg {
    uint64_t phys;
    uint32_t len;
};
struct {
    bool use_adma2 = true, direct_read = true, direct_write = true, online = true, read_only = false;
    IOLock *lock = reinterpret_cast<IOLock *>(g_bounce);
    uint64_t block_count = kDiskBytes / kBlockSize;
    uint8_t *bounce = g_bounce;
} g_ctl;

namespace led {
void activity() {}
} // namespace led
bool is_active_instance(const void *) {
    return true;
}
void completed(void *, void *, IOReturn status, uint64_t bytes) {
    CHECK(status == kIOReturnSuccess);
    g_moved = bytes;
}

/* The card: moves the data by physical address, as its DMA engine does. */
bool transfer(uint64_t lba, uint32_t count, bool is_read, uint8_t *va, const PhysSeg *segs = nullptr,
              uint32_t seg_count = 0u) {
    uint8_t *medium = g_disk + lba * kBlockSize;
    const uint64_t bytes = static_cast<uint64_t>(count) * kBlockSize;
    if (!segs) {
        std::memcpy(is_read ? va : medium, is_read ? medium : va, bytes);
        return true;
    }
    g_direct = true;
    uint64_t done = 0u;
    for (uint32_t i = 0u; i < seg_count; ++i) {
        uint8_t *ram = fake::at(segs[i].phys);
        std::memcpy(is_read ? ram : medium + done, is_read ? medium + done : ram, segs[i].len);
        done += segs[i].len;
    }
    return done == bytes;
}

#include "sd_request.inc"

} // namespace malum

void kpi_IOLockLock(IOLock *) {}
void kpi_IOLockUnlock(IOLock *) {}

int main() {
    fake::every_type(g_disk, kDiskBytes,
                     [](IOMemoryDescriptor *md, uint64_t block, uint64_t bytes, bool &direct) {
                         IOStorageCompletion done{};
                         done.action = completed;
                         g_direct = false;
                         g_moved = 0u;
                         CHECK(blk_doAsyncReadWrite(nullptr, md, block, bytes / kBlockSize, nullptr, &done) ==
                               kIOReturnSuccess);
                         direct = g_direct;
                         return g_moved;
                     });
    if (g_failures) return 1;
    std::puts("sd request memory: OK");
    return 0;
}
