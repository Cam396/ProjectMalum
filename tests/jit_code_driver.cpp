/* jit_code.cpp against a small model of the kernel. */
#include "jit_code.hpp"
#include "vma2_kpi.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace malum::jit_code;

namespace {
int g_failed;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) std::printf("FAIL %d: %s\n", __LINE__, #x), g_failed = 1;                                  \
    } while (0)

constexpr uint64_t kCode = 0x119c08000u, kSize = 512u << 20;
bool g_apples = true, g_interrupts;
uint32_t g_tag = 64u;
int g_process, g_asked, g_references, g_locked;
} // namespace

extern "C" {
bool kpi_ml_set_interrupts_enabled(bool on) {
    const bool before = g_interrupts;
    g_interrupts = on;
    return before;
}
malum::IOLock *kpi_IOLockAlloc(void) {
    return reinterpret_cast<malum::IOLock *>(&g_locked);
}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
void kpi_bzero(void *at, size_t n) {
    std::memset(at, 0, n);
}
void kpi_IOLockLock(malum::IOLock *) {
    CHECK(g_interrupts && g_locked++ == 0); /* it can sleep */
}
void kpi_IOLockUnlock(malum::IOLock *) {
    --g_locked;
}
malum::task_t kpi_current_task(void) {
    return reinterpret_cast<malum::task_t>(&g_process);
}
void *kpi_get_task_map(malum::task_t task) {
    return reinterpret_cast<void *>(task);
}
int32_t kpi_proc_selfpid(void) {
    return 100 + g_process;
}
void *kpi_proc_find(int32_t) {
    ++g_references;
    return &g_process;
}
int32_t kpi_proc_rele(void *) {
    return --g_references;
}
int kpi_csproc_get_platform_binary(void *) {
    return g_apples;
}
int kpi_mach_vm_region(void *, uint64_t *at, uint64_t *size, int flavor, void *info, uint32_t *count,
                       void **) {
    CHECK(flavor == 13 && *count == 9u);
    ++g_asked;
    if (*at >= kCode + kSize) return 1;
    *at = kCode; /* the region at or after the address */
    *size = kSize;
    static_cast<uint32_t *>(info)[1] = g_tag;
    return 0;
}
}

int main() {
    CHECK(start());
    g_apples = false;
    CHECK(!generated(kCode) && g_asked == 0);
    g_apples = true;
    g_tag = 0u;
    CHECK(!generated(kCode));
    g_tag = 64u;
    CHECK(!generated(kCode - 4u) && !generated(kCode + kSize));
    CHECK(generated(kCode + 0x60bc8u));
    /* known now, but not to another program with the same map */
    const int asked = g_asked;
    CHECK(generated(kCode) && generated(kCode + kSize - 4u) && g_asked == asked);
    CHECK(!generated(kCode - 4u) && !generated(kCode + kSize));
    g_apples = false;
    g_process = 1;
    CHECK(!generated(kCode));
    /* more programs than entries */
    g_apples = true;
    for (g_process = 2; g_process < 80; ++g_process)
        CHECK(generated(kCode));
    CHECK(g_references == 0 && g_locked == 0 && !g_interrupts);
    if (!g_failed) std::puts("ok");
    return g_failed;
}
