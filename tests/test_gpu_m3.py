#!/usr/bin/env python3
"""Host unit tests for M3 GPU optimization & coherence contracts.

Verifies:
  1. V3D write-combined BO flags, cache-mode selection, and SUBMIT_CL_BATCH
     coalescing / ABI layout alignment between malum-kext and libdrm-xnu.
  2. IOMFB double-buffered per-backbuffer generation tracking and cursor-only
     partial recomposition (no full-screen recomposite when layer 0 is unchanged,
     no ghost cursors across buffer flips or hide/show transitions).
  3. Metal GPU daemon FIFO write-batching buffer framing, overflow streaming,
     flush-before-reply semantics, and reset on disconnect.
"""
from __future__ import annotations

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


class TestGpuM3Contracts(unittest.TestCase):
    def test_abi_constants_and_source_wiring(self) -> None:
        hw_hpp = (REPO_ROOT / "malum-kext/v3d71_hw.hpp").read_text()
        svc_cpp = (REPO_ROOT / "malum-kext/malum_v3d_service.cpp").read_text()
        drm_c = (REPO_ROOT / "malum-metal/drm-xnu/malum_drm_xnu.c").read_text()
        mtl_m = (REPO_ROOT / "malum-metal/MalumV3DMetal.m").read_text()

        self.assertIn("kBoFlagWriteCombine = (1u << 0)", hw_hpp)
        self.assertIn("kIOMapWriteCombineCache = 0x00000400u", svc_cpp)
        self.assertIn("kIOMapCopybackCache = 0x00000300u", svc_cpp)
        self.assertIn("kSelSubmitClBatch = 11", drm_c)
        self.assertIn("kBoFlagWriteCombine = (1u << 0)", drm_c)
        self.assertIn("malum_gpu_flush", mtl_m)
        self.assertIn("malum_gpu_needs_end_encoding_cache_sync(_gpuEpoch, _colorTex->_boHandle)", mtl_m)

        # Ensure CREATE_BO rejects unknown flags and upper-32-bit garbage in scalarInput[1].
        self.assertRegex(svc_cpp, r"scalarInput\[1\]\s*>\s*0xffffffffULL")
        self.assertRegex(svc_cpp, r"flags\s*&\s*~v3d::kBoFlagsValidMask")

        # Verify compile-time ABI assertions exist in both real source files.
        self.assertIn("static_assert(sizeof(ClBatchReq) == 180u", hw_hpp)
        self.assertIn("_Static_assert(sizeof(struct KClBatchReq) == 180u", drm_c)

        # Extract the real struct definitions from v3d71_hw.hpp and malum_drm_xnu.c and
        # compile-check their exact layout equivalence with host clang++.
        def extract_struct(src: str, name: str) -> str:
            m = re.search(rf"struct\s+{name}\s*\{{[^}}]*\}};", src, re.DOTALL)
            self.assertIsNotNone(m, f"struct {name} not found")
            return m.group(0)

        abi_check = "\n".join([
            "#include <cstddef>",
            "#include <cstdint>",
            extract_struct(hw_hpp, "ClJobReq"),
            extract_struct(hw_hpp, "ClBatchReq"),
            extract_struct(drm_c, "KClJobReq"),
            extract_struct(drm_c, "KClBatchReq"),
            'static_assert(sizeof(ClJobReq) == sizeof(KClJobReq) && sizeof(ClJobReq) == 28u, "ClJobReq size");',
            'static_assert(sizeof(ClBatchReq) == sizeof(KClBatchReq) && sizeof(ClBatchReq) == 180u, "ClBatchReq size");',
            'static_assert(offsetof(ClBatchReq, cl) == offsetof(KClBatchReq, cl), "cl offset");',
            'static_assert(offsetof(ClBatchReq, pre_sync_count) == offsetof(KClBatchReq, pre_sync_count), "pre_sync_count");',
            'static_assert(offsetof(ClBatchReq, post_sync_count) == offsetof(KClBatchReq, post_sync_count), "post_sync_count");',
            'static_assert(offsetof(ClBatchReq, pre_sync_handles) == offsetof(KClBatchReq, pre_sync_handles), "pre_sync_handles");',
            'static_assert(offsetof(ClBatchReq, post_sync_handles) == offsetof(KClBatchReq, post_sync_handles), "post_sync_handles");',
            "int main() { return 0; }",
        ])
        self._compile_and_run(abi_check, "test_real_abi_layout")

    def test_v3d_wc_and_batch_coalescing_harness(self) -> None:
        code = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

constexpr uint32_t kBoFlagWriteCombine = (1u << 0);
constexpr uint32_t kBoFlagsValidMask = kBoFlagWriteCombine;
constexpr uint32_t kIOMapCopybackCache = 0x00000300u;
constexpr uint32_t kIOMapWriteCombineCache = 0x00000400u;

struct MockBo {
    uint32_t handle = 0;
    uintptr_t owner = 0;
    bool write_combined = false;
    void *kvaddr = nullptr;
};

struct MockKernel {
    std::vector<MockBo> bos;
    uint32_t next_handle = 1;
    uint32_t cache_cleans = 0;
    uint32_t barriers = 0;
    uint32_t submit_cl_calls = 0;
    uint32_t submit_batch_calls = 0;
    uint32_t cache_sync_syscalls = 0;

    bool create_bo(uintptr_t owner, uint64_t raw_flags, uint32_t *out_handle, uint32_t *out_flags) {
        if (owner == 0 || raw_flags > 0xffffffffULL) return false;
        const uint32_t flags = static_cast<uint32_t>(raw_flags);
        if ((flags & ~kBoFlagsValidMask) != 0u) return false;
        const bool wc = (flags & kBoFlagWriteCombine) != 0u;
        MockBo b;
        b.handle = next_handle++;
        b.owner = owner;
        b.write_combined = wc;
        /* One-time initial zero + clean+inv at creation; WC BOs clear kvaddr afterwards. */
        cache_cleans++;
        b.kvaddr = wc ? nullptr : reinterpret_cast<void *>(0x10000u + b.handle);
        bos.push_back(b);
        *out_handle = b.handle;
        *out_flags = wc ? kBoFlagWriteCombine : 0u;
        return true;
    }

    MockBo *find(uint32_t h, uintptr_t owner) {
        for (auto &b : bos)
            if (b.handle == h && b.owner == owner) return &b;
        return nullptr;
    }

    uint32_t map_cache_option(uint32_t h, uintptr_t owner) {
        MockBo *b = find(h, owner);
        assert(b != nullptr);
        return b->write_combined ? kIOMapWriteCombineCache : kIOMapCopybackCache;
    }

    bool cache_sync(uint32_t h, uintptr_t owner) {
        cache_sync_syscalls++;
        MockBo *b = find(h, owner);
        if (!b) return false;
        if (b->write_combined) {
            barriers++;
            return true;
        }
        if (b->kvaddr) {
            cache_cleans++;
            return true;
        }
        return false;
    }

    bool submit_cl_coalesced(uintptr_t owner, const std::vector<uint32_t> &handles) {
        uint32_t cached[32];
        uint32_t n_cached = 0;
        bool any_wc = false;
        bool overflow = false;
        for (uint32_t h : handles) {
            if (!h) continue;
            MockBo *b = find(h, owner);
            assert(b != nullptr);
            if (b->write_combined) {
                any_wc = true;
                continue;
            }
            bool dup = false;
            for (uint32_t j = 0; j < n_cached; ++j)
                if (cached[j] == h) dup = true;
            if (dup) continue;
            if (n_cached < 32u)
                cached[n_cached++] = h;
            else {
                overflow = true;
                break;
            }
        }
        if (overflow) {
            for (uint32_t h : handles)
                if (h && !find(h, owner)->write_combined) cache_sync(h, owner);
            submit_cl_calls++;
            for (uint32_t h : handles)
                if (h && !find(h, owner)->write_combined) cache_sync(h, owner);
            return true;
        }
        if (any_wc) barriers++;
        if (n_cached == 0u) {
            submit_cl_calls++;
            if (any_wc) barriers++;
            return true;
        }
        submit_batch_calls++;
        for (uint32_t i = 0; i < n_cached; ++i) cache_cleans++; /* pre-sync */
        if (n_cached <= 4u) {
            for (uint32_t i = 0; i < n_cached; ++i) cache_cleans++; /* post-sync in batch */
        } else {
            for (uint32_t i = 0; i < n_cached; ++i) cache_sync(cached[i], owner);
        }
        if (any_wc) barriers++;
        return true;
    }
};

int main() {
    MockKernel k;
    const uintptr_t client = 0xCAFEu;
    uint32_t h = 0, fl = 0;

    /* Invalid flags rejected */
    assert(!k.create_bo(client, 0x2u, &h, &fl));
    assert(!k.create_bo(client, 1ULL << 32, &h, &fl));
    assert(!k.create_bo(0, kBoFlagWriteCombine, &h, &fl));

    /* Create WC BO and legacy copyback BO */
    uint32_t wc1 = 0, wc2 = 0, cb1 = 0, cb2 = 0;
    assert(k.create_bo(client, kBoFlagWriteCombine, &wc1, &fl) && fl == kBoFlagWriteCombine);
    assert(k.create_bo(client, kBoFlagWriteCombine, &wc2, &fl) && fl == kBoFlagWriteCombine);
    assert(k.create_bo(client, 0, &cb1, &fl) && fl == 0);
    assert(k.create_bo(client, 0, &cb2, &fl) && fl == 0);

    assert(k.map_cache_option(wc1, client) == kIOMapWriteCombineCache);
    assert(k.map_cache_option(cb1, client) == kIOMapCopybackCache);
    assert(k.find(wc1, client)->kvaddr == nullptr);
    assert(k.find(cb1, client)->kvaddr != nullptr);

    /* All-WC submit: zero cache cleans, zero cache_sync syscalls, 1 submit_cl, 2 barriers */
    const uint32_t cleans_before = k.cache_cleans;
    assert(k.submit_cl_coalesced(client, {wc1, wc2, wc1, 0}));
    assert(k.cache_cleans == cleans_before);
    assert(k.cache_sync_syscalls == 0);
    assert(k.submit_cl_calls == 1);
    assert(k.barriers == 2);

    /* Mixed submit (WC + duplicate copyback): 1 batch syscall, 0 extra cache_sync syscalls,
     * deduplicated copyback cleans (2 pre + 2 post = 4) */
    assert(k.submit_cl_coalesced(client, {wc1, cb1, cb2, cb1, wc2}));
    assert(k.submit_batch_calls == 1);
    assert(k.cache_sync_syscalls == 0);
    assert(k.cache_cleans == cleans_before + 4);

    /* Explicit cache_sync on WC BO uses barrier only, no dc civac */
    const uint32_t cleans_before2 = k.cache_cleans;
    const uint32_t barriers_before = k.barriers;
    assert(k.cache_sync(wc1, client));
    assert(k.cache_cleans == cleans_before2);
    assert(k.barriers == barriers_before + 1);
    return 0;
}
"""
        self._compile_and_run(code, "test_v3d_wc")

    def test_iomfb_double_buffered_cursor_partial_compose(self) -> None:
        code = r"""
#include <cassert>
#include <cstdint>
#include <vector>

inline uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }
inline uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }

struct Rect {
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const { return x0 >= x1 || y0 >= y1; }
    bool operator==(const Rect &o) const { return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1; }
};

inline Rect rect_union(const Rect &a, const Rect &b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return Rect{umin(a.x0, b.x0), umin(a.y0, b.y0), umax(a.x1, b.x1), umax(a.y1, b.y1)};
}

struct MockIomfb {
    uint32_t width = 1920, height = 1080;
    uint32_t back = 0;
    uint64_t l0_gen = 0;
    uint64_t buf_gen[2] = {0, 0};
    Rect buf_cursor[2] = {};
    bool cur_visible = false;
    Rect cur_screen = {};
    uint32_t full_composes = 0;
    uint32_t partial_composes = 0;
    Rect last_rect = {};
    uint32_t last_buf = 0;

    void swap(bool full, bool cursor_upd, bool visible, Rect screen) {
        if (full) {
            if (++l0_gen == 0u) l0_gen = 1u;
        }
        if (cursor_upd) {
            cur_visible = visible;
            cur_screen = visible ? screen : Rect{};
        }
        last_buf = back;
        if (!full && l0_gen != 0u && buf_gen[back] == l0_gen) {
            last_rect = rect_union(buf_cursor[back], cur_screen);
            partial_composes++;
        } else {
            last_rect = Rect{0, 0, width, height};
            buf_gen[back] = l0_gen;
            full_composes++;
        }
        buf_cursor[back] = cur_visible ? cur_screen : Rect{};
        back ^= 1u;
    }
};

int main() {
    MockIomfb m;
    const Rect full_screen{0, 0, 1920, 1080};

    /* 1. Initial layer-0 swap -> full compose on buf 0 */
    m.swap(true, true, true, Rect{100, 100, 132, 132});
    assert(m.last_buf == 0 && m.last_rect == full_screen && m.full_composes == 1);

    /* 2. Cursor-only swap on buf 1 (stale l0_gen) -> must full compose buf 1 once */
    m.swap(false, true, true, Rect{110, 100, 142, 132});
    assert(m.last_buf == 1 && m.last_rect == full_screen && m.full_composes == 2);

    /* 3. Cursor-only swap on buf 0 (now current!) -> partial union of old buf0 cursor + new cursor */
    m.swap(false, true, true, Rect{120, 105, 152, 137});
    assert(m.last_buf == 0 && m.partial_composes == 1);
    assert(m.last_rect == (Rect{100, 100, 152, 137}));

    /* 4. Cursor-only swap on buf 1 (also current!) -> partial union of old buf1 cursor + new cursor */
    m.swap(false, true, true, Rect{130, 110, 162, 142});
    assert(m.last_buf == 1 && m.partial_composes == 2);
    assert(m.last_rect == (Rect{110, 100, 162, 142}));

    /* 5. Cursor hide on buf 0 -> repaints old buf0 cursor rect to erase ghost */
    m.swap(false, true, false, Rect{});
    assert(m.last_buf == 0 && m.partial_composes == 3);
    assert(m.last_rect == (Rect{120, 105, 152, 137}));

    /* 6. New layer-0 frame invalidates BOTH buffers -> full compose on buf 1, then buf 0 */
    m.swap(true, false, false, Rect{});
    assert(m.last_buf == 1 && m.last_rect == full_screen && m.full_composes == 3);
    m.swap(false, true, true, Rect{200, 200, 232, 232});
    assert(m.last_buf == 0 && m.last_rect == full_screen && m.full_composes == 4);

    /* 7. Generation wraparound skips 0 */
    m.l0_gen = UINT64_MAX;
    m.swap(true, false, false, Rect{});
    assert(m.l0_gen == 1u);
    return 0;
}
"""
        self._compile_and_run(code, "test_iomfb_partial")

    def test_fifo_write_batching_harness(self) -> None:
        code = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

struct MgHdr {
    uint32_t magic, type, len, seq;
};

struct MockPipe {
    static constexpr size_t kCap = 256; /* small cap to stress flush/overflow boundaries */
    uint8_t tx_buf[kCap] = {};
    size_t tx_len = 0;
    uint32_t write_calls = 0;
    std::vector<uint8_t> wire;
    uint32_t seq = 0;

    int raw_wr(const void *p, size_t n) {
        write_calls++;
        const auto *b = static_cast<const uint8_t *>(p);
        wire.insert(wire.end(), b, b + n);
        return 0;
    }

    int flush() {
        if (!tx_len) return 0;
        size_t n = tx_len;
        tx_len = 0;
        return raw_wr(tx_buf, n);
    }

    int send(const void *p, size_t n) {
        if (!n) return 0;
        if (n <= kCap - tx_len) {
            memcpy(tx_buf + tx_len, p, n);
            tx_len += n;
            return 0;
        }
        if (flush()) return -1;
        if (n <= kCap) {
            memcpy(tx_buf, p, n);
            tx_len = n;
            return 0;
        }
        return raw_wr(p, n);
    }

    int msg(uint32_t type, const void *a, size_t alen, const void *b, size_t blen) {
        MgHdr h = {0x4D475055u, type, static_cast<uint32_t>(alen + blen), ++seq};
        if (send(&h, sizeof h)) return -1;
        if (alen && send(a, alen)) return -1;
        if (blen && send(b, blen)) return -1;
        return 0;
    }

    void drop() { tx_len = 0; }
};

int main() {
    MockPipe mp;
    /* 1. Coalesce 8 small messages into 1 single write() on flush */
    uint64_t payload = 0x1122334455667788ULL;
    for (int i = 0; i < 8; ++i) {
        assert(mp.msg(1, &payload, sizeof payload, nullptr, 0) == 0);
    }
    assert(mp.write_calls == 0);
    assert(mp.flush() == 0);
    assert(mp.write_calls == 1);
    assert(mp.wire.size() == 8 * (sizeof(MgHdr) + sizeof(uint64_t)));

    /* Verify exact framing on wire */
    for (uint32_t i = 0; i < 8; ++i) {
        size_t off = i * (sizeof(MgHdr) + sizeof(uint64_t));
        MgHdr h{};
        uint64_t v = 0;
        memcpy(&h, mp.wire.data() + off, sizeof h);
        memcpy(&v, mp.wire.data() + off + sizeof h, sizeof v);
        assert(h.magic == 0x4D475055u && h.type == 1 && h.len == 8 && h.seq == i + 1);
        assert(v == payload);
    }

    /* 2. Oversized payload (> kCap) flushes pending bytes first, then streams directly in order */
    mp.wire.clear();
    mp.write_calls = 0;
    std::vector<uint8_t> big(400);
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i & 0xffu);
    assert(mp.msg(2, &payload, sizeof payload, big.data(), big.size()) == 0);
    assert(mp.flush() == 0);
    assert(mp.wire.size() == sizeof(MgHdr) + sizeof(uint64_t) + big.size());
    assert(memcmp(mp.wire.data() + sizeof(MgHdr) + sizeof(uint64_t), big.data(), big.size()) == 0);

    /* 3. drop() discards unsent buffered bytes so reconnects start clean */
    mp.wire.clear();
    mp.write_calls = 0;
    assert(mp.msg(3, &payload, sizeof payload, nullptr, 0) == 0);
    assert(mp.tx_len > 0);
    mp.drop();
    assert(mp.tx_len == 0);
    assert(mp.flush() == 0);
    assert(mp.write_calls == 0 && mp.wire.empty());
    return 0;
}
"""
        self._compile_and_run(code, "test_fifo_batch")

    def _compile_and_run(self, cpp_source: str, name: str) -> None:
        with tempfile.TemporaryDirectory(prefix=f"malum-{name}-") as td:
            src = Path(td) / f"{name}.cpp"
            exe = Path(td) / name
            src.write_text(cpp_source)
            comp = subprocess.run(
                ["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-O2", str(src), "-o", str(exe)],
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(comp.returncode, 0, msg=f"compile failed:\n{comp.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, msg=f"test failed:\n{run.stderr}")


if __name__ == "__main__":
    unittest.main()
