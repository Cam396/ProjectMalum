"""Host tests for the Pi 5 sleep kext policy, wiring, KPI definitions, and Ethernet RX sleep restart."""

import re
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

ETH_SLEEP_DRIVER_CPP = r"""
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint32_t kDltEn10mb = 1u, kThreadUnint = 0u;
constexpr uint32_t kMbufCsumDidIp = 1u, kMbufCsumIpGood = 2u, kMbufCsumDidData = 4u, kMbufCsumPseudoHdr = 8u;
constexpr int kThreadWaiting = -1, kThreadAwakened = 0, kThreadTimedOut = 1;

struct mbuf {
    uint32_t idx;
};
using mbuf_t = mbuf *;
struct ifnet {};
using ifnet_t = ifnet *;
struct ifnet_stat_increment_param {
    uint32_t packets_in, bytes_in, errors_in, dropped;
};
struct IOLock {
    int held;
};
void kpi_IOLockLock(IOLock *l) {
    assert(l->held++ == 0);
}
void kpi_IOLockUnlock(IOLock *l) {
    assert(--l->held == 0);
}

namespace platform {
struct ScopedIoLock {
    IOLock *lock;
    explicit ScopedIoLock(IOLock *l) : lock(l) { kpi_IOLockLock(lock); }
    ~ScopedIoLock() { kpi_IOLockUnlock(lock); }
};
} // namespace platform

#include "eth_sleep_types.inc"

struct SleepRing {
    uint64_t ring_pa;
    uint64_t dma_mask;
    uint32_t ring_len;
    uint32_t rbof;
    uint8_t mac[6];
};

struct GemModel {
    uint32_t ncr, ncfgr, rsr, idr_writes, ier_writes, hrb, hrt;
    uint32_t rbqp, rbqph;
    bool re_was_off_during_rbqp;
    uint32_t clean_inv_count;
    uint32_t worker_wakeups;
    uint32_t input_packets;
} g_gem;

GemDesc64 g_rx_ring[kRxRingSize];
mbuf g_rx_mbuf_pool[kRxRingSize];
uint8_t g_rx_bufs[kRxRingSize][kRxBufSize];
ifnet g_ifp;
IOLock g_rx_lock, g_tx_lock;

struct MmioRegion {
    uint32_t rd32(uint32_t off) const {
        if (off == kRegNcr) return g_gem.ncr;
        if (off == kRegNcfgr) return g_gem.ncfgr;
        if (off == kRegRsr) return g_gem.rsr;
        if (off == kRegRbqp) return g_gem.rbqp;
        return 0u;
    }
    void wr32(uint32_t off, uint32_t v) const {
        if (off == kRegNcr) {
            assert(g_tx_lock.held == 1);
            g_gem.ncr = v;
        } else if (off == kRegNcfgr) {
            g_gem.ncfgr = v;
        } else if (off == kRegRsr) {
            g_gem.rsr &= ~v;
        } else if (off == kRegHrb) {
            g_gem.hrb = v;
        } else if (off == kRegHrt) {
            g_gem.hrt = v;
        } else if (off == kRegRbqp) {
            g_gem.re_was_off_during_rbqp = (g_gem.ncr & kNcrRe) == 0u;
            g_gem.rbqp = v;
        } else if (off == kRegRbqph) {
            g_gem.rbqph = v;
        } else if (off == kRegIdr) {
            g_gem.idr_writes++;
        } else if (off == kRegIer) {
            g_gem.ier_writes++;
        }
    }
};

struct DriverState {
    MmioRegion mmio;
    IOLock *rx_lock;
    IOLock *tx_lock;
    ifnet_t ifp;
    GemDesc64 *rx_ring;
    uint64_t rx_ring_pa;
    uint64_t dma_hi_mask;
    mbuf_t rx_mbufs[kRxRingSize];
    uint32_t rx_tail;
    uint8_t mac[6];
    uint32_t speed_mbps;
    bool full_duplex, promisc, sleep_filter, running, stopped, online, raw_on, irq_on;
    uint32_t irq_hits, irq_status;
    uint64_t wakeups, rx_packets, rx_drops;
};

DriverState g_state, *g_drv = &g_state;

uint64_t to_rp1_dma(uint64_t pa) {
    return pa | g_drv->dma_hi_mask;
}
void mem_copy(void *dst, const void *src, size_t n) {
    std::memcpy(dst, src, n);
}
void *kpi_mbuf_data(mbuf_t m) {
    return g_rx_bufs[m->idx];
}
uint64_t kpi_mbuf_data_to_physical(void *p) {
    const ptrdiff_t off = static_cast<uint8_t *>(p) - &g_rx_bufs[0][0];
    return 0x50000000ULL + static_cast<uint64_t>(off);
}
mbuf_t alloc_rx_mbuf(uint64_t *out_pa) {
    static uint32_t next = 0u;
    mbuf_t m = &g_rx_mbuf_pool[next++ % kRxRingSize];
    *out_pa = to_rp1_dma(kpi_mbuf_data_to_physical(kpi_mbuf_data(m)));
    return m;
}
void cpu_cache_clean_inv(void *, size_t) {
    g_gem.clean_inv_count++;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = 0u;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
}
int kpi_assert_wait_deadline(const void *, uint32_t, uint64_t) {
    return kThreadWaiting;
}
int kpi_thread_wakeup_prim(const void *, bool, int) {
    g_gem.worker_wakeups++;
    return 0;
}
int kpi_thread_block(void *) {
    return kThreadTimedOut;
}
void kpi_ifnet_input_extended(ifnet_t, mbuf_t, mbuf_t, ifnet_stat_increment_param *st) {
    assert(g_rx_lock.held == 0);
    g_gem.input_packets += st->packets_in;
}
template <typename... A> void kpi_mbuf_pkthdr_setheader(A...) {}
template <typename... A> void kpi_mbuf_setdata(A...) {}
template <typename... A> void kpi_mbuf_pkthdr_setlen(A...) {}
template <typename... A> void kpi_mbuf_pkthdr_setrcvif(A...) {}
template <typename... A> void kpi_mbuf_setnextpkt(A...) {}
template <typename... A> void kpi_mbuf_set_csum_performed(A...) {}
template <typename... A> void kpi_bpf_tap_in(A...) {}
template <typename... A> void klog(const char *, A...) {}
namespace netdisk {
bool receive(const uint8_t *, uint32_t) {
    return false;
}
} // namespace netdisk

#include "eth_sleep.inc"

} // namespace

int main() {
    g_state = {};
    g_gem = {};
    g_rx_lock = {};
    g_tx_lock = {};
    g_state.rx_lock = &g_rx_lock;
    g_state.tx_lock = &g_tx_lock;
    g_state.ifp = &g_ifp;
    g_state.rx_ring = g_rx_ring;
    g_state.rx_ring_pa = 0x48000000ULL;
    g_state.dma_hi_mask = 0x1000000000ULL;
    g_state.speed_mbps = 1000u;
    g_state.full_duplex = true;
    g_state.promisc = true;
    g_state.running = true;
    g_state.online = true;
    g_state.irq_on = true;
    const uint8_t mac[6] = {0x02u, 0x4du, 0x61u, 0x6cu, 0x75u, 0x6du};
    std::memcpy(g_state.mac, mac, 6u);
    for (uint32_t i = 0u; i < kRxRingSize; ++i) {
        g_rx_mbuf_pool[i].idx = i;
        g_state.rx_mbufs[i] = &g_rx_mbuf_pool[i];
        arm_rx_desc(i, to_rp1_dma(kpi_mbuf_data_to_physical(kpi_mbuf_data(g_state.rx_mbufs[i]))));
    }
    g_gem.ncr = kNcrMpe | kNcrRe | kNcrTe;
    g_gem.hrb = 0xFFFFFFFFu;
    g_gem.hrt = 0xFFFFFFFFu;
    g_state.rx_tail = 17u;

    /* Calling leave_sleep_filter() when not armed is a no-op. */
    leave_sleep_filter();
    assert(g_state.rx_tail == 17u && g_gem.clean_inv_count == 0u && g_gem.worker_wakeups == 0u);

    /* Arm sleep filter: pauses worker RX, masks IDR, tightens HRB/HRT/NCFGR. */
    SleepRing sr{};
    assert(enter_sleep_filter(sr));
    assert(sr.ring_pa == g_state.rx_ring_pa && sr.ring_len == kRxRingSize && sr.rbof == kRxBufOffset);
    assert(g_gem.hrb == 0u && g_gem.hrt == 0u && (g_gem.ncfgr & (kNcfgrMti | kNcfgrCaf)) == 0u);
    assert(g_gem.idr_writes == 1u);

    /* Frames arriving while sleep_filter is armed must NOT be consumed by worker or enable IER. */
    g_rx_ring[17].ctrl = kRxCtrlSof | kRxCtrlEof | 64u;
    g_rx_ring[17].addr |= kRxAddrUsed;
    g_rx_ring[511].ctrl = kRxCtrlSof | kRxCtrlEof | 64u;
    g_rx_ring[511].addr |= kRxAddrUsed;
    assert(poll_rx_batch(0u) == 0u);
    assert(g_state.rx_tail == 17u);
    assert((g_rx_ring[17].addr & kRxAddrUsed) != 0u);
    const uint32_t ier_before = g_gem.ier_writes;
    (void)wait_for_interrupt(1000u);
    assert(g_gem.ier_writes == ier_before);

    /* Simulate BNA latched during sleep, then leave_sleep_filter() on wake/abort. */
    g_gem.rsr = 0x05u; /* BNA | RXOVR */
    leave_sleep_filter();
    assert(!g_state.sleep_filter);
    assert(g_gem.re_was_off_during_rbqp);
    assert(g_gem.clean_inv_count == kRxRingSize);
    assert(g_state.rx_tail == 0u);
    assert(g_gem.rbqp == static_cast<uint32_t>(to_rp1_dma(g_state.rx_ring_pa) & 0xFFFFFFFFULL));
    assert(g_gem.rbqph == static_cast<uint32_t>(to_rp1_dma(g_state.rx_ring_pa) >> 32));
    assert(g_gem.rsr == 0u);
    assert((g_gem.ncr & (kNcrMpe | kNcrRe | kNcrTe)) == (kNcrMpe | kNcrRe | kNcrTe));
    assert(g_gem.hrb == 0xFFFFFFFFu && g_gem.hrt == 0xFFFFFFFFu);
    assert((g_gem.ncfgr & (kNcfgrMti | kNcfgrCaf)) == (kNcfgrMti | kNcfgrCaf));
    assert(g_gem.worker_wakeups >= 1u);
    for (uint32_t i = 0u; i < kRxRingSize; ++i) {
        assert((g_rx_ring[i].addr & kRxAddrUsed) == 0u);
        assert(((g_rx_ring[i].addr & kRxAddrWrap) != 0u) == (i == kRxRingSize - 1u));
        assert(g_rx_ring[i].ctrl == 0u);
    }

    /* Driver receives normally from slot 0 after wake. */
    g_rx_ring[0].ctrl = kRxCtrlSof | kRxCtrlEof | 64u;
    g_rx_ring[0].addr |= kRxAddrUsed;
    assert(poll_rx_batch(0u) == 1u);
    assert(g_state.rx_tail == 1u && g_gem.input_packets == 1u);

    /* The network disk uses the port: the sleep hook asks this and refuses. */
    assert(!raw_active());
    g_state.raw_on = true;
    assert(raw_active());

    std::puts("eth sleep restart: PASS");
    return 0;
}
"""


def cut(source: str, start: str, end: str = "\n}\n") -> str:
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestSleep(unittest.TestCase):
    def test_policy(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "sleep_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 *source_tree.KEXT.includes, TESTS / "sleep_driver.cpp", "-o", exe],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("sleep: PASS", out)

    def test_enable_after_find_bsd_root(self) -> None:
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertEqual(entry.count("sleep::enable()"), 1)
        self.assertLess(entry.index("= kpi_IOFindBSDRoot("), entry.index("malum::sleep::enable()"))
        self.assertLess(entry.index("malum::sleep::add_hook("), entry.index("malum::sleep::enable()"))

    def test_wol_feature_gating(self) -> None:
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        sleep_cpp = (PI / "kext/sleep_pi5.cpp").read_text()
        self.assertNotIn("publish_feature()", entry)
        self.assertIn("wol::on_sleep_enabled();", sleep_cpp)
        self.assertLess(sleep_cpp.index("if (outcome.enabled)"), sleep_cpp.index("wol::on_sleep_enabled();"))

    def test_no_sleep_with_network_disk(self) -> None:
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertIn("if (!malum::eth::raw_active()) return true;", entry)

    def test_eth_sleep_ring_restart(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "eth_rp1_macb.cpp").read_text()
        constants = re.findall(
            r"^inline constexpr \w+ k(?:Reg|Int|Rx|Ncr|Ncfgr|Napi)\w*\s*=[^;]*;", source, re.M)
        types = "".join("[[maybe_unused]] " + c + "\n" for c in constants) + cut(
            source, "struct alignas(16) GemDesc64 {", "\n};\n")
        code = "".join(cut(source, f) for f in [
            "void apply_mac_link_config(",
            "void arm_rx_desc(",
            "uint32_t poll_rx_batch(",
            "bool wait_for_interrupt(",
            "void restart_rx_locked(",
            "bool raw_active(",
            "bool enter_sleep_filter(",
            "void leave_sleep_filter(",
        ])
        code = re.sub(r"__asm__ volatile\([^;]*\);", "", code)
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "eth_sleep_types.inc").write_text(types)
            (t / "eth_sleep.inc").write_text(code)
            src = t / "eth_sleep_driver.cpp"
            exe = t / "eth_sleep_driver"
            src.write_text(ETH_SLEEP_DRIVER_CPP)
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 "-I", tmp, str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("eth sleep restart: PASS", out)

    def test_kpi_and_board_wiring(self) -> None:
        gen = (ROOT / "core/kext/gen_vma2_kpi.py").read_text()
        kpi = (ROOT / "core/kext/vma2_kpi.hpp").read_text()
        board = (PI / "board.toml").read_text()
        self.assertIn('("kpi_registerPrioritySleepWakeInterest", "_registerPrioritySleepWakeInterest")', gen)
        self.assertIn("kpi_registerPrioritySleepWakeInterest(", kpi)
        self.assertEqual(board.count('"sleep_pi5.cpp"'), 3)  # sources, small, far_text


if __name__ == "__main__":
    unittest.main()
