"""Host tests for NVMe sleep/wake power-state transitions, policy, and driver thin entry."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
ROOT = source_tree.ROOT
PI = ROOT / source_tree.PI
KEXT = source_tree.KEXT

FEATURE_CMD_DRIVER_CPP = r"""
#include "nvme_sleep_policy.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

inline constexpr uint32_t kRegCsts = 0x001Cu;
inline constexpr uint8_t kAdminSetFeatures = 0x09u;
inline constexpr uint8_t kAdminGetFeatures = 0x0Au;

struct IOLock {
    int held = 0;
};
void kpi_IOLockLock(IOLock *l) { assert(l->held++ == 0); }
void kpi_IOLockUnlock(IOLock *l) { assert(--l->held == 0); }

namespace platform {
struct ScopedIoLock {
    IOLock *lock;
    explicit ScopedIoLock(IOLock *l) : lock(l) { kpi_IOLockLock(lock); }
    ~ScopedIoLock() { kpi_IOLockUnlock(lock); }
};
void dsb_st() noexcept {}
void dsb_ld() noexcept {}
template <class Fn> bool wait_us_until(uint64_t, uint32_t, Fn &&fn) noexcept { return fn(); }
} // namespace platform

namespace chip {
[[maybe_unused]] inline constexpr bool kReadOnly = false;
} // namespace chip

struct alignas(64) NvmeSqe {
    uint8_t opc;
    uint8_t flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsvd2;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
};

struct alignas(16) NvmeCqe {
    uint32_t dw0;
    uint32_t rsvd;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;
};

struct FakeDma {
    void *ptr = nullptr;
    template <class T> T *as() const noexcept { return static_cast<T *>(ptr); }
};

struct QueuePair {
    uint16_t qid = 0u;
    uint16_t depth = 8u;
    uint16_t sq_tail = 0u;
    uint16_t cq_head = 0u;
    uint16_t next_cid = 1u;
    uint16_t cq_phase = 1u;
    FakeDma sq_dma{};
    FakeDma cq_dma{};
};

struct FakeBar0 {
    uint32_t csts = 1u; /* RDY=1 */
    uint32_t rd32(uint32_t off) const noexcept { return off == kRegCsts ? csts : 0u; }
};

struct NvmeDriver {
    bool online = true;
    bool needs_reset = false;
    IOLock *lock = nullptr;
    FakeBar0 bar0{};
    QueuePair admin_q{};
    uint64_t io_errors = 0u;
    uint8_t controller_id[4096]{};
};

NvmeSqe g_sq[8]{};
NvmeCqe g_cq[8]{};
IOLock g_lock{};
NvmeDriver g_drv{};
NvmeDriver *g_nvme = &g_drv;

enum class SimMode { Ok, Refused, Timeout };
SimMode g_mode = SimMode::Ok;
uint16_t g_sim_status = 0u;
uint32_t g_sim_dw0 = 0u;
uint32_t g_recover_calls = 0u;
NvmeSqe g_last_cmd{};

void mem_copy(void *dst, const void *src, size_t n) noexcept { std::memcpy(dst, src, n); }
bool driver_online(const NvmeDriver &d) noexcept { return d.online; }

void ring_sq_doorbell(NvmeDriver &, QueuePair &q) noexcept {
    const uint16_t slot = static_cast<uint16_t>((q.sq_tail + q.depth - 1u) % q.depth);
    g_last_cmd = g_sq[slot];
    if (g_mode == SimMode::Timeout) return; /* leave CQ phase unchanged -> timeout */
    NvmeCqe &cqe = g_cq[q.cq_head];
    cqe.dw0 = g_sim_dw0;
    cqe.cid = g_last_cmd.cid;
    const uint16_t st = (g_mode == SimMode::Refused) ? g_sim_status : 0u;
    cqe.status = static_cast<uint16_t>((st << 1) | (q.cq_phase & 1u));
}

void ring_cq_doorbell(NvmeDriver &, QueuePair &) noexcept {}

bool nvme_recover_controller_locked(NvmeDriver &d) noexcept {
    ++g_recover_calls;
    d.needs_reset = false;
    return true;
}

} // namespace

namespace malum::nvme {
using ::driver_online;
using ::g_nvme;
using ::kAdminGetFeatures;
using ::kAdminSetFeatures;
using ::kRegCsts;
using ::mem_copy;
using ::nvme_recover_controller_locked;
using ::NvmeCqe;
using ::NvmeDriver;
using ::NvmeSqe;
using ::QueuePair;
using ::ring_cq_doorbell;
using ::ring_sq_doorbell;
namespace chip = ::chip;
namespace platform = ::platform;

#include "nvme_feature_cmd.inc"
} // namespace malum::nvme

int main() {
    g_drv.lock = &g_lock;
    g_drv.admin_q.sq_dma.ptr = g_sq;
    g_drv.admin_q.cq_dma.ptr = g_cq;
    g_drv.controller_id[263] = 4u;

    assert(malum::nvme::identify_controller() == g_drv.controller_id);
    assert(malum::nvme::admin_cmd_timeout_us() == 1000000ULL);

    /* Set Features PS=4 succeeds */
    g_mode = SimMode::Ok;
    auto res = malum::nvme::feature_cmd(true, 0x02u, 4u);
    assert(res.status == malum::nvme_sleep::CmdStatus::Ok);
    assert(g_last_cmd.opc == kAdminSetFeatures && g_last_cmd.cdw10 == 0x02u && g_last_cmd.cdw11 == 4u);
    assert(g_recover_calls == 0u);

    /* Get Features returns DW0 */
    g_sim_dw0 = 0x00000004u;
    res = malum::nvme::feature_cmd(false, 0x02u, 0u);
    assert(res.status == malum::nvme_sleep::CmdStatus::Ok && res.dw0 == 4u);
    assert(g_last_cmd.opc == kAdminGetFeatures && g_last_cmd.cdw10 == 0x02u && g_last_cmd.cdw11 == 0u);

    /* Refused returns real NVMe status without controller reset */
    g_mode = SimMode::Refused;
    g_sim_status = 0x0002u;
    res = malum::nvme::feature_cmd(true, 0x02u, 4u);
    assert(res.status == malum::nvme_sleep::CmdStatus::Refused && res.nvme_status == 0x0002u);
    assert(g_recover_calls == 0u);

    /* Timeout triggers controller reset and returns Timeout */
    g_mode = SimMode::Timeout;
    res = malum::nvme::feature_cmd(true, 0x02u, 0u);
    assert(res.status == malum::nvme_sleep::CmdStatus::Timeout);
    assert(g_recover_calls == 1u);

    /* Removed drive (CSTS == 0xFFFFFFFF) returns Offline immediately without touching queues */
    g_drv.bar0.csts = 0xFFFFFFFFu;
    g_mode = SimMode::Ok;
    res = malum::nvme::feature_cmd(true, 0x02u, 0u);
    assert(res.status == malum::nvme_sleep::CmdStatus::Offline);
    assert(g_recover_calls == 1u);

    /* Offline driver returns Offline and null identify */
    g_drv.bar0.csts = 1u;
    g_drv.online = false;
    assert(malum::nvme::identify_controller() == nullptr);
    res = malum::nvme::feature_cmd(true, 0x02u, 0u);
    assert(res.status == malum::nvme_sleep::CmdStatus::Offline);

    std::puts("nvme feature_cmd: PASS");
    return 0;
}
"""


def cut(source: str, start: str, end: str = "\n}\n") -> str:
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestNvmeSleep(unittest.TestCase):
    def test_policy_and_session(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "nvme_sleep_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 *source_tree.KEXT.includes, TESTS / "nvme_sleep_driver.cpp", "-o", exe],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("nvme sleep: PASS", out)

    def test_driver_feature_cmd(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = source_tree.nvme_driver()
        snippet = "".join([
            cut(nvme, "bool submit_sync_cmd("),
            cut(nvme, "bool submit_admin_cmd_locked("),
            "inline constexpr uint64_t kAdminFeatureTimeoutUs = 1000000ULL;\n",
            cut(nvme, "const uint8_t *identify_controller("),
            cut(nvme, "uint64_t admin_cmd_timeout_us("),
            cut(nvme, "nvme_sleep::CmdResult feature_cmd("),
        ])
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "nvme_feature_cmd.inc").write_text(snippet)
            src = t / "feature_cmd_driver.cpp"
            exe = t / "feature_cmd_driver"
            src.write_text(FEATURE_CMD_DRIVER_CPP)
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 *source_tree.KEXT.includes, "-I", tmp, str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("nvme feature_cmd: PASS", out)

    def test_board_and_entry_wiring(self) -> None:
        board = (PI / "board.toml").read_text()
        # Present in sources, small, and far_text
        self.assertEqual(board.count('"nvme_sleep.cpp"'), 3)
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertIn("malum::nvme_sleep::will_sleep()", entry)
        self.assertIn("malum::nvme_sleep::did_wake()", entry)


if __name__ == "__main__":
    unittest.main()
