/* See jit_code.hpp. */

#include "jit_code.hpp"
#include "vma2_kpi.hpp"

namespace malum::jit_code {
namespace {

/* The last regions found: JavaScriptCore has one for each program, and asking looks at every page of it. */
struct Region {
    void *map;
    uint64_t low, high;
    int32_t pid;
};
constexpr uint32_t kRegions = 32u;
Region *g_regions; /* not in the kext's own data, which has no room */
uint32_t g_next;
IOLock *g_lock;

bool is_apples(int32_t pid) noexcept {
    void *const process = kpi_proc_find(pid);
    if (!process) return false;
    const bool yes = kpi_csproc_get_platform_binary(process) != 0;
    (void)kpi_proc_rele(process);
    return yes;
}

bool marked(void *map, uint64_t pc, uint64_t &low, uint64_t &high) noexcept {
    constexpr int kExtendedInfo = 13;         /* mach/vm_region.h */
    constexpr uint32_t kJavaScriptCode = 64u; /* mach/vm_statistics.h */
    struct {
        int protection;
        uint32_t user_tag, rest[7];
    } info{};
    uint64_t at = pc, size = 0u;
    uint32_t words = sizeof(info) / sizeof(uint32_t);
    void *object = nullptr;
    if (kpi_mach_vm_region(map, &at, &size, kExtendedInfo, &info, &words, &object) != 0 || at > pc ||
        info.user_tag != kJavaScriptCode)
        return false;
    low = at;
    high = at + size;
    return true;
}

bool generated_locked(uint64_t pc) noexcept {
    void *const map = kpi_get_task_map(kpi_current_task());
    const int32_t pid = kpi_proc_selfpid();
    for (uint32_t i = 0u; i < kRegions; ++i) {
        const Region &region = g_regions[i];
        if (map && region.map == map && region.pid == pid && pc >= region.low && pc < region.high)
            return true;
    }
    uint64_t low = 0u, high = 0u;
    if (!map || !is_apples(pid) || !marked(map, pc, low, high)) return false;
    g_regions[g_next++ % kRegions] = {map, low, high, pid};
    return true;
}

} // namespace

bool generated(uint64_t pc) noexcept {
    const bool interrupts = kpi_ml_set_interrupts_enabled(true);
    kpi_IOLockLock(g_lock);
    const bool yes = generated_locked(pc);
    kpi_IOLockUnlock(g_lock);
    (void)kpi_ml_set_interrupts_enabled(interrupts);
    return yes;
}

bool start() noexcept {
    g_regions = static_cast<Region *>(kpi_IOMallocData(kRegions * sizeof(Region)));
    if (g_regions) kpi_bzero(g_regions, kRegions * sizeof(Region));
    g_lock = kpi_IOLockAlloc();
    return g_regions && g_lock;
}

} // namespace malum::jit_code
