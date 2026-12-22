// SPDX-License-Identifier: MIT
/* Host test for the cache flush of a USB disk. The driver's own functions (cut out of usb_storage_rp1.cpp by
 * test_usb_flush.py) talk Bulk-Only Transport to a model disk that answers from a script. */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>

namespace {
int g_failures = 0;
const char *g_case = "";
} // namespace

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

namespace malum::usb_stor {
struct BulkDeviceConfig {
    bool (*bulk_xfer)(const BulkDeviceConfig &, bool input, void *bytes, uint32_t size, uint32_t *actual);
    void (*recover_stall)(const BulkDeviceConfig &, bool input);
    bool (*reset_recovery)(const BulkDeviceConfig &);
};
} // namespace malum::usb_stor

#include "protocol.inc"

using namespace malum::usb_stor;

namespace {
using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnIOError = -1, kIOReturnNotReady = -2;
struct IOLock {
    bool held;
};
namespace platform {
struct ScopedIoLock {
    IOLock *lock;
    explicit ScopedIoLock(IOLock *l) : lock(l) { lock->held = true; }
    ~ScopedIoLock() { lock->held = false; }
};
} // namespace platform
struct UsbDiskCtx {
    BulkDeviceConfig cfg;
    uint32_t next_tag, fail_count;
    IOLock *lock;
};
void klog(const char *, ...) {}
void udelay(uint32_t) {}
UsbDiskCtx g_disk;
UsbDiskCtx *disk_from_self(void *self) {
    return self ? &g_disk : nullptr;
}

/* How the disk answers one SYNCHRONIZE CACHE. After Dead the disk and the host disagree until a reset. */
enum class Answer { Good, Check, Phase, Dead };
struct Step {
    Answer answer;
    uint8_t key;
};
std::deque<Step> g_script; /* the last step repeats */
bool g_reset_works, g_sense_works, g_wedged;
int g_flushes, g_senses, g_resets;
uint8_t g_wrapper[31], g_key, g_status;

bool transfer(const BulkDeviceConfig &, bool input, void *bytes, uint32_t size, uint32_t *actual) {
    CHECK(g_disk.lock->held);
    *actual = 0;
    if (g_wedged) return false;
    if (!input) {
        std::memcpy(g_wrapper, bytes, sizeof(g_wrapper));
        *actual = size;
        if (g_wrapper[15] == 0x35) {
            ++g_flushes;
            const Step step = g_script.front();
            if (g_script.size() > 1u) g_script.pop_front();
            g_key = step.key;
            g_status = step.answer == Answer::Good ? 0 : step.answer == Answer::Phase ? 2 : 1;
            g_wedged = step.answer == Answer::Dead;
        } else {
            CHECK(g_wrapper[15] == 0x03);
            ++g_senses;
            g_status = 0;
            g_wedged = !g_sense_works;
        }
        return true;
    }
    auto *out = static_cast<uint8_t *>(bytes);
    std::memset(out, 0, size);
    *actual = size;
    if (size == 18u) {
        out[0] = 0x70;
        out[2] = g_key;
        out[7] = 10;
        return true;
    }
    CHECK(size == 13u);
    std::memcpy(out, "USBS", 4);
    std::memcpy(out + 4, g_wrapper + 4, 4);
    out[12] = g_status;
    return true;
}
bool reset(const BulkDeviceConfig &) {
    ++g_resets;
    if (g_reset_works) g_wedged = false;
    return g_reset_works;
}

#include "usb_flush.inc"

IOReturn run(const char *name, std::deque<Step> script, bool reset_works = true, bool sense_works = true) {
    static IOLock lock{};
    g_case = name;
    g_script = script;
    g_reset_works = reset_works;
    g_sense_works = sense_works;
    g_wedged = false;
    g_flushes = g_senses = g_resets = 0;
    g_disk = {{transfer, nullptr, reset}, 0u, 0u, &lock};
    const IOReturn r = usb_blk_doSynchronizeCache(&g_disk);
    CHECK(!lock.held);
    return r;
}
} // namespace

int main() {
    using enum Answer;
    CHECK(run("written", {{Good, 0}}) == kIOReturnSuccess);
    CHECK(g_flushes == 1 && g_resets == 0);

    CHECK(run("command not supported", {{Check, 5}}) == kIOReturnSuccess);
    CHECK(g_flushes == 1 && g_senses == 1 && g_resets == 0);

    CHECK(run("written after a correction", {{Check, 1}}) == kIOReturnSuccess);

    CHECK(run("medium error", {{Check, 3}}) == kIOReturnIOError);
    CHECK(g_flushes > 1 && g_resets == 0);

    CHECK(run("unit attention once", {{Check, 6}, {Good, 0}}) == kIOReturnSuccess);
    CHECK(g_flushes == 2 && g_resets == 0);

    CHECK(run("lost once", {{Dead, 0}, {Good, 0}}) == kIOReturnSuccess);
    CHECK(g_flushes == 2 && g_resets == 1);

    CHECK(run("phase error once", {{Phase, 0}, {Good, 0}}) == kIOReturnSuccess);
    CHECK(g_flushes == 2 && g_senses == 0 && g_resets == 1);

    CHECK(run("never answers", {{Dead, 0}}) == kIOReturnIOError);
    CHECK(g_flushes >= 2 && g_flushes <= 4);

    CHECK(run("no sense data", {{Check, 5}}, true, false) == kIOReturnIOError);
    CHECK(g_flushes == 4 && g_resets == 4);

    CHECK(run("gone", {{Dead, 0}}, false) == kIOReturnIOError);
    CHECK(g_flushes == 1 && g_resets == 1);

    CHECK(usb_blk_doSynchronizeCache(nullptr) == kIOReturnNotReady);
    if (g_failures) return 1;
    std::puts("usb flush: ok");
    return 0;
}
