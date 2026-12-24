// SPDX-License-Identifier: MIT
/* Host test: Ethernet finds its PHY on every board. It compiles the driver's own MDIO functions (cut out of
 * eth_rp1_macb.cpp by test_eth_phy.py) against a model of the GEM's management port, on which an address without
 * a PHY reads as all ones. */

#include <cstdint>
#include <cstdio>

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

#include "eth_phy_types.inc"

struct IOLock {
    int held;
};
void kpi_IOLockLock(IOLock *lock) {
    ++lock->held;
}
void kpi_IOLockUnlock(IOLock *lock) {
    --lock->held;
}
void udelay(uint32_t) {}

constexpr int kNoPhy = -1;
struct MmioRegion {
    int phy_at;
    bool stuck; /* the management port never gets idle */
    uint32_t man;

    uint32_t rd32(uint32_t reg) const {
        return reg == kRegNsr ? (stuck ? 0u : 4u) : man;
    }
    void wr32(uint32_t, uint32_t cmd) {
        const int addr = static_cast<int>((cmd >> 23) & 0x1Fu);
        const uint32_t reg = (cmd >> 18) & 0x1Fu;
        man = addr != phy_at ? 0xFFFFu : reg == 2u ? 0x600Du : reg == 3u ? 0x84A2u : 0u;
    }
};

struct DriverState {
    MmioRegion mmio;
    IOLock *mdio_lock;
    uint32_t phy_addr;
};
IOLock g_lock;
DriverState g_state, *g_drv = &g_state;

#include "eth_phy.inc"

void found_at(const char *name, int phy_at) {
    g_case = name;
    g_state = {{phy_at, false, 0u}, &g_lock, 31u};
    int id1 = -1, id2 = -1;
    CHECK(find_phy(id1, id2));
    CHECK(g_drv->phy_addr == static_cast<uint32_t>(phy_at));
    CHECK(id1 == 0x600D && id2 == 0x84A2);
    CHECK(g_lock.held == 0);
}

void not_found(const char *name, int phy_at, bool stuck) {
    g_case = name;
    g_state = {{phy_at, stuck, 0u}, &g_lock, 31u};
    int id1 = 0, id2 = 0;
    CHECK(!find_phy(id1, id2));
    CHECK(g_lock.held == 0);
}

} // namespace

int main() {
    found_at("Pi 5", 1);
    found_at("CM5", 0);
    not_found("no PHY", kNoPhy, false);
    not_found("management port stuck", 1, true);
    if (!g_failures) std::puts("eth PHY address: OK");
    return g_failures ? 1 : 0;
}
