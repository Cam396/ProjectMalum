/* SPDX-License-Identifier: MIT
 * Host unit tests for drivers/experimental/rk3588/rk3588_topology.h.
 * Uses always-active runtime checks (never NDEBUG-stripped assert()).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rk3588_topology.h"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

int main(void) {
    /* Valid A55 (0..3), A76 (4..7), and octa-core MPIDRs including hardware RES1/MT bits */
    for (uint32_t slot = 0; slot < RK3588_MAX_CPUS; ++slot) {
        const uint64_t mpidr = 0x81000000ULL | ((uint64_t)slot << 8);
        CHECK(rk3588_mpidr_to_slot(mpidr, 0xffu) == (int)slot);
    }
    CHECK(rk3588_mpidr_to_slot(0x000ULL, 0x0fu) == 0);
    CHECK(rk3588_mpidr_to_slot(0x300ULL, 0x0fu) == 3);
    CHECK(rk3588_mpidr_to_slot(0x400ULL, 0x0fu) == -1);
    CHECK(rk3588_mpidr_to_slot(0x400ULL, 0xf0u) == 4);
    CHECK(rk3588_mpidr_to_slot(0x700ULL, 0xf0u) == 7);
    CHECK(rk3588_mpidr_to_slot(0x000ULL, 0xf0u) == -1);

    /* Non-zero Aff0, Aff2, Aff3 or Aff1 >= 8 must never alias onto a valid slot */
    CHECK(rk3588_mpidr_to_slot(0x001ULL, 0xffu) == -1);
    CHECK(rk3588_mpidr_to_slot(0x101ULL, 0xffu) == -1);
    CHECK(rk3588_mpidr_to_slot(0x800ULL, 0xffu) == -1);
    CHECK(rk3588_mpidr_to_slot(0x10000ULL, 0xffu) == -1);
    CHECK(rk3588_mpidr_to_slot(0x100000000ULL, 0xffu) == -1);

    /* PSCI CPU_ON admission for a55-4 */
    volatile uint64_t entries[RK3588_MAX_CPUS];
    memset((void *)entries, 0, sizeof(entries));
    int slot = -1;
    CHECK(rk3588_validate_cpu_on(0x000ULL, 0x000ULL, 0x0fu, entries, &slot) == RK3588_PSCI_ALREADY_ON);
    CHECK(rk3588_validate_cpu_on(0x400ULL, 0x000ULL, 0x0fu, entries, &slot) ==
          RK3588_PSCI_INVALID_PARAMETERS);
    CHECK(rk3588_validate_cpu_on(0x100ULL, 0x000ULL, 0x0fu, entries, &slot) == RK3588_PSCI_SUCCESS &&
          slot == 1);
    entries[1] = 0x43890000ULL;
    CHECK(rk3588_validate_cpu_on(0x100ULL, 0x000ULL, 0x0fu, entries, &slot) == RK3588_PSCI_ALREADY_ON);

    /* PSCI CPU_ON admission for a76-4 (boot_mpidr = 0x400) */
    memset((void *)entries, 0, sizeof(entries));
    CHECK(rk3588_validate_cpu_on(0x400ULL, 0x400ULL, 0xf0u, entries, &slot) == RK3588_PSCI_ALREADY_ON);
    CHECK(rk3588_validate_cpu_on(0x000ULL, 0x400ULL, 0xf0u, entries, &slot) ==
          RK3588_PSCI_INVALID_PARAMETERS);
    CHECK(rk3588_validate_cpu_on(0x600ULL, 0x400ULL, 0xf0u, entries, &slot) == RK3588_PSCI_SUCCESS &&
          slot == 6);

    return 0;
}
