// SPDX-License-Identifier: MIT
/* Minimal Radxa ROCK 5B (RK3588) serial-boot kext entry point for macOS 27.2.1 (vma2).
 *
 * Staged bring-up (docs/BOARDS.md): this initial board entry configures the EL1 trap-shim
 * policy ABI, logs hardware identification to the DW-8250 serial console, and hands off
 * directly to _IOFindBSDRoot(). Storage, networking, USB, display, and GPU drivers follow
 * in separate pull requests.
 */

#include <stddef.h>
#include <stdint.h>

#include "malum_platform.hpp"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

/* Placed at KEXT_RW_VA (verified by core/kext/build_malum_kext.py). */
__attribute__((used, section(".data.malum_trap_abi"))) malum::trap_census::Abi malum_trap_census_abi = {
    malum::trap_census::kAbiMagic, nullptr, 0u, nullptr, 0u, {}, 0u, {}, {}};

/* -mstrict-align (build_malum_kext.py) emits calls to memcpy/memset for unaligned copies. */
extern "C" void *memcpy(void *dst, const void *src, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    const auto *s = static_cast<const volatile uint8_t *>(src);
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return dst;
}

extern "C" void *memset(void *dst, int c, size_t n) {
    auto *d = static_cast<volatile uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i)
        d[i] = static_cast<uint8_t>(c);
    return dst;
}

/* Darwin ARM64 variadic ABI trampoline: x0 = fmt, x1 = const uint64_t *args, x2 = count. */
__asm__(".text\n"
        ".balign 4\n"
        ".global malum_darwin_iolog_tramp\n"
        "malum_darwin_iolog_tramp:\n"
        "  stp x29, x30, [sp, #-16]!\n"
        "  mov x29, sp\n"
        "  cbz x2, 2f\n"
        "  lsl x3, x2, #3\n"
        "  add x3, x3, #15\n"
        "  and x3, x3, #~15\n"
        "  sub sp, sp, x3\n"
        "  mov x4, #0\n"
        "1:\n"
        "  ldr x5, [x1, x4, lsl #3]\n"
        "  str x5, [sp, x4, lsl #3]\n"
        "  add x4, x4, #1\n"
        "  cmp x4, x2\n"
        "  b.lo 1b\n"
        "2:\n"
        "  bl kpi_IOLog\n"
        "  mov sp, x29\n"
        "  ldp x29, x30, [sp], #16\n"
        "  ret\n");

namespace {

bool g_rk3588_init_done = false;

void configure_el1_shim_policy() noexcept {
    uint32_t pacrw = 0u;
    const bool has_pacrw = kpi_PE_parse_boot_argn("malum_pacrw", &pacrw, sizeof(pacrw)) != 0;
    uint32_t fips_mode = 0u;
    const bool has_fips = kpi_PE_parse_boot_argn("fips_mode", &fips_mode, sizeof(fips_mode)) != 0;
    uint32_t flagm_arg = 0u;
    const bool has_flagm = kpi_PE_parse_boot_argn("malum_flagm_patch", &flagm_arg, sizeof(flagm_arg)) != 0;

    uint64_t flags = 0u;
    if (malum::trap_census::pac_rewrite_policy(has_pacrw, pacrw, has_fips, fips_mode))
        flags |= malum::trap_census::kFlagCorecryptoRw;
    /* Without a flagm_kept table yet, expose only the fast-vector emulation flag if enabled. */
    flags |= (malum::trap_census::flagm_policy(has_flagm, flagm_arg) & malum::trap_census::kFlagFlagmFast);
    __atomic_store_n(&malum_trap_census_abi.flags, flags, __ATOMIC_RELEASE);
}

} // namespace

/* Report the truthful /defaults vmm-present value (no process-specific spoofing). */
extern "C" int malum_hv_vmm_present_hook(void *oidp, void *arg1, int arg2, void *req) {
    (void)arg1;
    (void)arg2;
    uint32_t def_val = 0u;
    (void)kpi_PE_get_default("vmm-present", &def_val, sizeof(def_val));
    int vmm_present = (def_val != 0u) ? 1 : 0;
    return kpi_sysctl_handle_int(oidp, &vmm_present, 0, req);
}

/* No persistent storage/DMA drivers are attached in the serial-boot stage; let PSCI proceed. */
extern "C" void malum_halt_hook(uint32_t reboot) {
    (void)reboot;
}

extern "C" int malum_pi5_before_find_bsd_root(char *rootName, unsigned int rootNameSize, uint32_t *rootDev,
                                              uint32_t *flags) {
    if (!g_rk3588_init_done) {
        g_rk3588_init_done = true;
        uint64_t midr = 0u, mpidr = 0u, cntfrq = 0u;
        __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
        configure_el1_shim_policy();
        malum::klog("[MALUM-RK3588] Radxa ROCK 5B (RK3588) serial-boot kext online: "
                    "MIDR=0x%llx MPIDR=0x%llx CNTFRQ=%llu Hz shim_flags=0x%llx\n",
                    midr, mpidr, cntfrq, __atomic_load_n(&malum_trap_census_abi.flags, __ATOMIC_RELAXED));
    }
    return kpi_IOFindBSDRoot(rootName, rootNameSize, rootDev, flags);
}
