// SPDX-License-Identifier: MIT
/* Host test for freeing GPU buffers. The driver's own functions (cut out of v3d71_hw.cpp by
 * test_v3d_lent_memory.py) run against a model GPU that keeps translations until it is flushed. Freeing memory
 * the model can still reach is the failure. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

#include "v3d_address_index.hpp"
#include "v3d_failure.hpp"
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
enum : uint8_t { kBoKindAlloc = 1, kBoKindPhys = 2, kBoKindIOSurface = 3 };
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

using Pages = PageArena<16384u, kMaxBos>;
using Index = AddressIndex<Pages, kMaxBos>;
struct {
    IOLock *lock, *hw_lock;
    Recovery recovery;
    MappingChanges mappings;
    volatile uint32_t *pt;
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

uint32_t g_next_handle = 100u;
/* A buffer that the GPU has used: its translation is cached. */
BoEntry *make(uint8_t kind, OSObject *memory, size_t bytes = 65536u) {
    const int slot = alloc_bo_slot_locked();
    if (slot < 0) return nullptr;
    auto &bo = g.bos[slot];
    CHECK(!bo.used && !bo.lent);
    const auto range = g.pages.take(16u);
    bo = {};
    bo.used = bo.prepared = true;
    bo.kind = kind;
    bo.handle = g_next_handle++;
    bo.gpu_va = range.first << 12;
    bo.num_pages_4k = 16u;
    bo.va_alloc_pages = range.count();
    bo.size_bytes = bytes;
    *memory = {1, 1, bo.handle};
    if (kind == kBoKindAlloc) bo.mem = static_cast<IOBufferMemoryDescriptor *>(memory);
    if (kind != kBoKindAlloc) bo.ext_md = static_cast<IOMemoryDescriptor *>(memory);
    g.addresses->assign(range, static_cast<uint32_t>(slot));
    g.pt[range.first] = 1u;
    ++g.live_bos;
    g.bo_active_end = kMaxBos;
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
    static uint32_t pt[16384];
    static Index index;
    static BoEntry bos[kMaxBos];
    static int16_t hints[kMaxBos];
    static PageRange holes[kMaxBos];
    g_case = name;
    g = {};
    q = {};
    std::memset(bos, 0, sizeof(bos));
    std::memset(hints, -1, sizeof(hints));
    g.lock = &a, g.hw_lock = &b, q.lock = &c;
    g.pt = pt, g.addresses = &index, g.bos = bos, g.handle_hint = hints;
    g.pages.reset(holes);
    q.worker_started = q.worker_sleeping = true;
    g_cached.clear();
    g_flush_works = true;
    g_flushes = g_wakeups = 0;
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

    if (g_failures) return 1;
    std::puts("v3d lent memory: ok");
    return 0;
}
