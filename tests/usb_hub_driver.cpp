// SPDX-License-Identifier: MIT
/* Host test for the hot-plug scan of a USB hub's ports. The driver's own functions (cut out of xhci_rp1.cpp by
 * test_usb_hub.py) talk to a model hub. */

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "usb_protocol.hpp"

namespace usb = malum::usb;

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

constexpr uint32_t kMaxSlotsPerHc = 16u;
constexpr uint8_t kHub = 3u;
#include "usb_hub_state.inc"
struct XhciController {
    uint8_t idx;
    uint8_t slot_parent[kMaxSlotsPerHc + 1u], slot_live[kMaxSlotsPerHc + 1u];
    uint8_t slot_hub_port[kMaxSlotsPerHc + 1u];
    HubState hub[kMaxSlotsPerHc + 1u];
} hc;

struct Port {
    bool device, enabled, changed, broken;
} g_port[5];
bool g_answers;
int g_asked, g_resets, g_enumerated, g_torn_down;
uint32_t g_last_speed;

void klog(const char *, ...) {}
void udelay(uint32_t) {}
bool usb_control_xfer(XhciController &, uint8_t slot, uint8_t type, uint8_t request, uint16_t value,
                      uint16_t index, uint16_t length, void *data, uint32_t *got) {
    CHECK(slot == kHub && index >= 1u && index <= 4u);
    ++g_asked;
    if (!g_answers) return false;
    Port &p = g_port[index];
    if (type == 0xA3u) {
        CHECK(request == 0u && length == 4u);
        const uint8_t reply[4] = {static_cast<uint8_t>(p.device | (p.enabled << 1)),
                                  static_cast<uint8_t>(p.device ? 4 : 0), p.changed, 0};
        std::memcpy(data, reply, 4);
        *got = 4u;
    } else if (request == 3u && value == usb::kHubFeatPortReset) {
        ++g_resets;
        p.enabled = p.device && !p.broken;
    } else if (request == 1u && value == usb::kHubFeatCPortConn) {
        p.changed = false;
    }
    return true;
}
void enumerate_device_locked(XhciController &c, uint32_t root, uint32_t speed, uint32_t route, uint8_t parent,
                             uint8_t port) {
    CHECK(root == 1u && route == port && g_port[port].enabled);
    ++g_enumerated;
    g_last_speed = speed;
    for (uint8_t s = kHub + 1u; s <= kMaxSlotsPerHc; ++s) {
        if (c.slot_live[s]) continue;
        c.slot_live[s] = 1u, c.slot_parent[s] = parent, c.slot_hub_port[s] = port;
        return;
    }
}
void teardown_slot_locked(XhciController &c, uint8_t slot) {
    CHECK(c.slot_live[slot] && slot != kHub);
    c.slot_live[slot] = 0u;
    ++g_torn_down;
}

#include "usb_hub.inc"

void plug(int port) {
    g_port[port] = {true, false, true, false};
}
void unplug(int port) {
    g_port[port] = {false, false, true, false};
}
int devices() {
    int n = 0;
    for (uint32_t s = kHub + 1u; s <= kMaxSlotsPerHc; ++s)
        n += hc.slot_live[s];
    return n;
}
void start(const char *name, uint8_t speed = 3u) {
    g_case = name;
    hc = {};
    std::memset(g_port, 0, sizeof(g_port));
    hc.slot_live[kHub] = 1u;
    hc.hub[kHub].ports = 4u, hc.hub[kHub].speed = speed, hc.hub[kHub].root_port = 1u;
    g_answers = true;
    g_asked = g_resets = g_enumerated = g_torn_down = 0;
}

} // namespace

int main() {
    start("there from the start");
    plug(1), plug(3);
    scan_hub_locked(hc, kHub, true);
    CHECK(devices() == 2 && g_last_speed == 3u);
    for (int i = 0; i < 5; ++i)
        scan_hub_locked(hc, kHub, false);
    CHECK(g_enumerated == 2 && g_resets == 2 && g_torn_down == 0);

    unplug(3);
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 1 && g_torn_down == 1 && !hc.hub[kHub].up[3] && hc.hub[kHub].up[1]);

    plug(3);
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 1); /* let it settle */
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 2 && g_enumerated == 3);

    g_case = "replugged between two scans";
    plug(1);
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 1 && g_torn_down == 2);
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 2 && g_enumerated == 4);

    g_case = "replugged, enabled again by the hub";
    g_port[1].changed = true;
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 1 && g_torn_down == 3);
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 2 && g_enumerated == 5);

    g_case = "port switched off";
    g_port[1].enabled = false;
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 2 && g_torn_down == 4 && g_enumerated == 6);

    start("super speed", 4u);
    plug(2);
    scan_hub_locked(hc, kHub, true);
    CHECK(devices() == 1 && g_last_speed == 4u);

    start("reset never takes");
    plug(2);
    g_port[2].broken = true;
    for (int i = 0; i < 20; ++i)
        scan_hub_locked(hc, kHub, false);
    CHECK(g_enumerated == 0 && g_resets == static_cast<int>(kMaxPortResetTries));
    plug(2); /* taken out and put in again */
    for (int i = 0; i < 2; ++i)
        scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 1);

    start("silent hub");
    plug(1);
    scan_hub_locked(hc, kHub, true);
    g_answers = false;
    g_asked = 0;
    for (int i = 0; i < 20; ++i)
        scan_hub_locked(hc, kHub, false);
    CHECK(g_asked == static_cast<int>(kHubSilentLimit) && g_torn_down == 0);

    start("silent for a moment");
    plug(1);
    scan_hub_locked(hc, kHub, true);
    g_answers = false;
    scan_hub_locked(hc, kHub, false);
    g_answers = true;
    unplug(1);
    scan_hub_locked(hc, kHub, false);
    CHECK(devices() == 0);

    if (g_failures) return 1;
    std::puts("usb hub: ok");
    return 0;
}
