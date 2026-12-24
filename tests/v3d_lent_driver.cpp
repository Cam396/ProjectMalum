// SPDX-License-Identifier: MIT
/* Host test for making and freeing GPU buffers. The driver's own functions (cut out of v3d71_hw.cpp by
 * test_v3d_lent_memory.py) run against a model GPU that keeps translations until it is flushed. Freeing memory
 * the model can still reach is a failure, and so is a read just past a buffer that finds no page or another
 * buffer's. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

#include "v3d_address_index.hpp"
#include "v3d_failure.hpp"
#include "v3d_page_table.hpp"
#include "v3d_recovery.hpp"

using namespace malum;
using namespace malum::v3d;

namespace {

int g_failures = 0;
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

constexpr uint32_t kMaxBos = 8u;
constexpr uint32_t kIODirectionInOut = 3u;
constexpr uint32_t kV3dPtEntries = 1u << 20;
constexpr uint64_t kV3dScratchPhys = 0x06001000ull;
enum BoKind : uint8_t { kBoKindAlloc = 1, kBoKindPhys = 2, kBoKindIOSurface = 3 };
struct OSObject {
    int refs;
    int wired;
    uint32_t page; /* names its translation in the GPU; addresses are used again */
};
struct IOBufferMemoryDescriptor : OSObject {};
struct IOMemoryDescriptor : OSObject {};
struct IOMemoryMap : OSObject {};
struct IOSurface : OSObject {};
struct IOLock {
    bool held;
};

#include "v3d_entry.inc"

using Pages = PageArena<kV3dPtEntries, kMaxBos>;
using Index = AddressIndex<Pages, kMaxBos>;
struct {
    IOLock *lock, *hw_lock;
    Recovery recovery;
    MappingChanges mappings;
    volatile uint32_t *pt;
    bool online;
    uint32_t next_handle;
    BoFailure bo_failure;
    Pages pages;
    Index *addresses;
    BoEntry *bos;
    int16_t *handle_hint;
    uint32_t bo_active_end, live_bos, lent_head, lent_tail;
    uint64_t lent_bytes, bo_alloc_bytes;
} g;
ReleasedRanges<32> g_released;
struct {
    IOLock *lock;
    uint32_t count;
    bool worker_started, worker_sleeping, reclaim;
} q;

/* The model */
std::set<uint32_t> g_cached; /* memory the GPU holds a translation for */
bool g_flush_works = true;
int g_flushes, g_wakeups;
void (*g_during_flush)();

bool mmu_flush_all() {
    CHECK(g.hw_lock->held);
    ++g_flushes;
    if (g_during_flush) {
        auto f = g_during_flush;
        g_during_flush = nullptr;
        g_cached.clear();
        f();
        return true;
    }
    if (g_flush_works) g_cached.clear();
    return g_flush_works;
}
void kpi_IOLockLock(IOLock *l) {
    CHECK(!l->held);
    CHECK(l != g.hw_lock || !g.lock->held);
    l->held = true;
}
void kpi_IOLockUnlock(IOLock *l) {
    CHECK(l->held);
    l->held = false;
}
void kpi_IOLockWakeup(IOLock *l, void *, bool) {
    CHECK(l->held);
    ++g_wakeups;
}
void gone(const OSObject *o) {
    CHECK(!g_cached.count(o->page));
}
void kpi_OSObject_release(const OSObject *o) {
    if (--const_cast<OSObject *>(o)->refs == 0) gone(o);
}
void kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *md, uint32_t) {
    gone(md);
    --md->wired;
}
void mem_zero(void *p, size_t n) {
    std::memset(p, 0, n);
}

#include "v3d_lent.inc"

/* Memory of buffer n: 256 MiB apart. */
constexpr uint64_t memory_of(uint32_t n) {
    return uint64_t{n} << 28;
}
BoEntry *install(uint8_t kind, size_t bytes) {
    const uint64_t at = memory_of(g.next_handle);
    return install_buffer_locked(static_cast<BoKind>(kind), bytes,
                                 [=](uint64_t offset) { return PhysicalRun{at + offset, bytes - offset}; });
}
/* What the GPU finds at an address: a physical one, or 0 for a fault. */
uint64_t reach(uint64_t va, uint32_t rights) {
    const uint32_t entry = g.pt[va >> 12];
    return (entry & rights) == rights ? (uint64_t{entry & 0xffffffu} << 12) + va % 4096u : 0u;
}
/* A buffer that the GPU has used: its translation is cached. */
BoEntry *make(uint8_t kind, OSObject *memory, size_t bytes = 65536u) {
    BoEntry *made = install(kind, bytes);
    if (!made) return nullptr;
    auto &bo = *made;
    bo.prepared = true;
    *memory = {1, 1, bo.handle};
    if (kind == kBoKindAlloc) bo.mem = static_cast<IOBufferMemoryDescriptor *>(memory);
    if (kind != kBoKindAlloc) bo.ext_md = static_cast<IOMemoryDescriptor *>(memory);
    g_cached.insert(memory->page);
    return &bo;
}
bool destroy(BoEntry *bo) {
    kpi_IOLockLock(g.lock);
    const bool ok = destroy_bo_locked(bo->handle);
    kpi_IOLockUnlock(g.lock);
    return ok;
}
/* What a job does first. */
bool job_begins() {
    kpi_IOLockLock(g.hw_lock);
    const bool ok = g.mappings.synchronize(mmu_flush_all);
    kpi_IOLockUnlock(g.hw_lock);
    return ok;
}
void start(const char *name) {
    static IOLock a, b, c;
    static uint32_t pt[kV3dPtEntries];
    static Index index;
    static BoEntry bos[kMaxBos];
    static int16_t hints[kMaxBos];
    static PageRange holes[kMaxBos];
    g_case = name;
    g = {};
    q = {};
    std::memset(bos, 0, sizeof(bos));
    std::memset(hints, -1, sizeof(hints));
    std::memset(pt, 0, sizeof(pt));
    g.lock = &a, g.hw_lock = &b, q.lock = &c;
    g.pt = pt, g.addresses = &index, g.bos = bos, g.handle_hint = hints;
    g.pages.reset(holes);
    g.online = true, g.next_handle = 1u;
    q.worker_started = q.worker_sleeping = true;
    g_cached.clear();
    g_flush_works = true;
    g_flushes = g_wakeups = 0;
}

/* The bytes of a buffer are its own. Right behind its pages the GPU reads the scratch page and cannot write. */
void check_ends(const BoEntry &bo) {
    const uint64_t last = bo.gpu_va + bo.size_bytes - 1u, end = (last | 4095u) + 1u;
    CHECK(reach(bo.gpu_va, PageTable::writable) == memory_of(bo.handle));
    CHECK(reach(last, PageTable::writable) == memory_of(bo.handle) + bo.size_bytes - 1u);
    for (const uint64_t past : {0u, 3u, 63u, 4095u}) {
        CHECK(reach(end + past, PageTable::valid) == kV3dScratchPhys + past);
        CHECK(!reach(end + past, PageTable::writable));
    }
}

void page_behind_a_buffer() {
    /* less than a page, less than a group of 64 KiB, exactly one or more groups, one byte more */
    for (const size_t bytes : {1u, 4096u, 16384u, 61440u, 65535u, 65536u, 65537u, 131072u, 1u << 20}) {
        start("the page behind a buffer");
        BoEntry *bo[3];
        for (auto &b : bo) {
            b = install(kBoKindAlloc, bytes);
            CHECK(b);
            if (!b) return;
        }
        for (const auto *b : bo)
            check_ends(*b);
        const uint32_t va = bo[1]->gpu_va, pages = bo[1]->num_pages_4k;
        CHECK(destroy(bo[1]));
        for (uint32_t i = 0; i <= pages; ++i)
            CHECK(!g.pt[(va >> 12) + i]);
        check_ends(*bo[0]);
        check_ends(*bo[2]);
        /* the address is used again, by a smaller one */
        const auto *next = install(kBoKindIOSurface, 1u);
        CHECK(next && next->gpu_va == va);
        if (next) check_ends(*next);
        check_ends(*bo[0]);
        check_ends(*bo[2]);
    }

    start("a buffer without memory leaves no page behind");
    CHECK(!install_buffer_locked(kBoKindAlloc, 65536u, [](uint64_t offset) {
        return PhysicalRun{offset ? 0u : memory_of(1u), 4096u};
    }));
    CHECK(g.bo_failure == BoFailure::kPages && !g.live_bos && g.pages.frontier == g.pages.base);
    for (uint32_t i = 0; i < 64u; ++i)
        CHECK(!g.pt[g.pages.base + i]);
}

IOBufferMemoryDescriptor g_a, g_b;
IOMemoryDescriptor g_md;

} // namespace

int main() {
    start("the next job frees it");
    auto *bo = make(kBoKindAlloc, &g_a);
    const uint32_t va = bo->gpu_va;
    CHECK(destroy(bo));
    CHECK(g_a.refs == 1 && g_a.wired == 1);
    CHECK(g.live_bos == 0u && g.lent_bytes == 65536u);
    CHECK(!g.addresses->resolve(g.bos, va, 16));
    return_lent();
    CHECK(g_a.refs == 1);
    CHECK(job_begins());
    return_lent();
    CHECK(g_a.refs == 0 && g_a.wired == 0 && g.lent_bytes == 0u && !any_lent());

    start("an idle worker is woken");
    CHECK(destroy(make(kBoKindAlloc, &g_a)) && destroy(make(kBoKindAlloc, &g_b)));
    settle_lent();
    CHECK(g_wakeups == 1 && q.reclaim && g_a.refs == 1 && g_flushes == 0);
    reclaim_lent();
    CHECK(g_a.refs == 0 && g_b.refs == 0 && g_flushes == 1);
    settle_lent();
    CHECK(g_wakeups == 1);

    start("no worker yet");
    q.worker_started = false;
    CHECK(destroy(make(kBoKindAlloc, &g_a)));
    settle_lent();
    CHECK(g_a.refs == 0 && g_flushes == 1);

    start("much memory held");
    CHECK(destroy(make(kBoKindAlloc, &g_a, 200u << 20)));
    settle_lent();
    CHECK(g_a.refs == 0 && g_flushes == 1);

    start("destroyed during the flush");
    static BoEntry *late;
    CHECK(destroy(make(kBoKindAlloc, &g_a)));
    late = make(kBoKindAlloc, &g_b);
    g_during_flush = [] {
        g_cached.insert(g_b.page); /* used again after the cache was cleared */
        CHECK(destroy(late));
    };
    CHECK(job_begins());
    return_lent();
    CHECK(g_a.refs == 0 && g_b.refs == 1);
    CHECK(job_begins());
    return_lent();
    CHECK(g_b.refs == 0 && g_flushes == 2);

    start("flush fails");
    CHECK(destroy(make(kBoKindAlloc, &g_a)));
    g_flush_works = false;
    CHECK(!job_begins());
    reclaim_lent();
    CHECK(g_a.refs == 1);
    g_flush_works = true;
    reclaim_lent();
    CHECK(g_a.refs == 0);

    start("GPU blocked");
    CHECK(destroy(make(kBoKindAlloc, &g_a)));
    g.recovery.unavailable = true;
    reclaim_lent();
    CHECK(g_a.refs == 1 && g_flushes == 0);

    start("a held slot is not used again");
    static IOBufferMemoryDescriptor many[kMaxBos];
    for (auto &m : many)
        CHECK(destroy(make(kBoKindAlloc, &m)));
    CHECK(!make(kBoKindAlloc, &g_a));
    reclaim_lent();
    for (auto &m : many)
        CHECK(m.refs == 0);
    CHECK(make(kBoKindAlloc, &g_a));

    start("surface and scanout memory");
    static IOSurface surface, source;
    static IOMemoryMap map;
    bo = make(kBoKindIOSurface, &g_md);
    surface = {{1, 0, g_md.page}}, map = {{1, 0, g_md.page}}, source = {{1, 0, 0}};
    bo->iosurf = &surface, bo->iomap = &map, bo->scanout_source = &source;
    CHECK(destroy(bo));
    CHECK(surface.refs == 1 && map.refs == 1 && g_md.wired == 1);
    reclaim_lent();
    CHECK(surface.refs == 0 && map.refs == 0 && source.refs == 0 && g_md.wired == 0 && g_md.refs == 1);
    CHECK(destroy(make(kBoKindPhys, &g_md)));
    CHECK(g_md.refs == 1);
    reclaim_lent();
    CHECK(g_md.refs == 0 && g_md.wired == 1);

    page_behind_a_buffer();

    if (g_failures) return 1;
    std::puts("v3d lent memory: ok");
    return 0;
}
