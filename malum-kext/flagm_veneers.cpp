/* See flagm_veneers.hpp. */

#include "flagm_veneers.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::flagm_veneers {
namespace {

constexpr int kReadWrite = 3, kReadExecute = 5; /* mach/vm_prot.h */
constexpr int kFixed = 0;                       /* mach/vm_statistics.h: at this address or not at all */

/* The last programs with a pool. The memory is the program's and goes with it, so an entry can be of one that has ended. */
struct Pool {
    void *map;
    uint64_t base; /* if full from the start: where no room was */
    int32_t pid;
    uint32_t used;
};
Pool g_pools[32];
uint32_t g_next;
IOLock *g_lock;
uint64_t g_mark; /* the first word of a pool, another one after each start */

/* Is it still there? A program may have unmapped it, and another may have its map and number. */
bool alive(const Pool &pool) noexcept {
    uint64_t head[2] = {};
    return kpi_copyin(pool.base, head, sizeof(head)) == 0 && head[0] == g_mark && head[1] == pool.base;
}

/* Written once and then executed only, as macOS allows it for a program that may not have both. The shim writes to it through
 * the kernel's own mapping, of which the pager does not know: so it is wired. */
bool make(void *map, uint64_t base) noexcept {
    uint64_t at = base;
    if (kpi_mach_vm_allocate(map, &at, kPoolBytes, kFixed) != 0) return false;
    const uint64_t head[2] = {g_mark, base};
    if (kpi_copyout(head, base, sizeof(head)) == 0 &&
        kpi_vm_map_wire(map, base, base + kPoolBytes, kReadWrite, 1) == 0 &&
        kpi_mach_vm_protect(map, base, kPoolBytes, 0, kReadExecute) == 0)
        return true;
    (void)kpi_mach_vm_deallocate(map, base, kPoolBytes);
    return false;
}

uint64_t slot_locked(uint64_t pc) noexcept {
    void *const map = kpi_get_task_map(kpi_current_task());
    const int32_t pid = kpi_proc_selfpid();
    if (!map) return 0u;
    for (Pool &pool : g_pools) {
        if (pool.map != map || pool.pid != pid || !in_reach(pc, pool.base)) continue;
        if (pool.used == kSlots) {
            if (pool.base & (kStep - 1u)) return 0u; /* none was found here before */
            continue;
        }
        if (alive(pool)) return pool.base + kSlotBytes * pool.used++;
        pool = {};
    }
    Pool &pool = g_pools[g_next++ % (sizeof(g_pools) / sizeof(g_pools[0]))];
    pool = {map, (pc & ~(kStep - 1u)) | 4u, pid, kSlots};
    for (uint32_t step = 0u; step < kSteps; ++step) {
        const uint64_t base = candidate(pc, step);
        if (!base || !in_reach(pc, base) || !make(map, base)) continue;
        klog("[malum:flagm] program %d: %u veneers from 0x%llx for code at 0x%llx\n", pid, kSlots - 1u,
             static_cast<unsigned long long>(base), static_cast<unsigned long long>(pc));
        pool.base = base;
        pool.used = 2u; /* the head is in slot 0 */
        return base + kSlotBytes;
    }
    klog("[malum:flagm] program %d: no room for veneers near 0x%llx\n", pid,
         static_cast<unsigned long long>(pc));
    return 0u;
}

} // namespace

uint64_t slot(uint64_t pc, uint32_t w, uint32_t code[FV_WORDS]) noexcept {
    if (flagm_veneer(code, w, pc, pc + 64u) == 0u) return 0u;
    const bool interrupts = kpi_ml_set_interrupts_enabled(true);
    kpi_IOLockLock(g_lock);
    const uint64_t at = slot_locked(pc);
    kpi_IOLockUnlock(g_lock);
    (void)kpi_ml_set_interrupts_enabled(interrupts);
    const uint32_t words = at != 0u ? flagm_veneer(code, w, pc, at) : 0u;
    for (uint32_t i = words; i < FV_WORDS; ++i)
        code[i] = 0u; /* undefined */
    return words != 0u ? at : 0u;
}

bool start() noexcept {
    uint64_t now = 0u;
    kpi_clock_get_uptime(&now);
    g_mark = (now ^ 0x9e3779b97f4a7c15ull) * 0xbf58476d1ce4e5b9ull | 1u;
    g_lock = kpi_IOLockAlloc();
    return g_lock != nullptr;
}

} // namespace malum::flagm_veneers
