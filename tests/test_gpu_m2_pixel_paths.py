"""Deterministic host unit tests for Milestone M2 GPU / CPU pixel-path optimizations."""

from __future__ import annotations

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

HOST_DRIVER_CPP = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

uint8_t g_half_lut[65536];

uint64_t half_to_fixed24(uint32_t h) {
    const uint32_t e = (h >> 10) & 0x1fu;
    const uint32_t m = h & 0x3ffu;
    if (e == 0u) return m;
    return static_cast<uint64_t>(1024u + m) << (e - 1u);
}

void build_half_lut_linear_scale() {
    for (uint32_t h = 0u; h < 65536u; ++h) {
        uint32_t v;
        if (h & 0x8000u) {
            v = 0u;
        } else if (((h >> 10) & 0x1fu) == 0x1fu) {
            v = (h & 0x3ffu) ? 0u : 255u;
        } else {
            const uint64_t f = half_to_fixed24(h);
            v = (f >= (1ULL << 24)) ? 255u : static_cast<uint32_t>((f * 255u + (1u << 23)) >> 24);
        }
        g_half_lut[h] = static_cast<uint8_t>(v);
    }
}

inline uint32_t convert_half_pixel(uint64_t p, const uint8_t *lut) {
    return 0xff000000u | (static_cast<uint32_t>(lut[p & 0xffffu]) << 16) |
           (static_cast<uint32_t>(lut[(p >> 16) & 0xffffu]) << 8) | lut[(p >> 32) & 0xffffu];
}

void convert_half_row_ref(uint32_t *out, const uint64_t *in, uint32_t n) {
    for (uint32_t x = 0u; x < n; ++x)
        out[x] = convert_half_pixel(in[x], g_half_lut);
}

void convert_half_row_paired(uint32_t *out, const uint64_t *in, uint32_t n) {
    const uint8_t *lut = g_half_lut;
    uint32_t x = 0u;
    if ((reinterpret_cast<uintptr_t>(out) & 7u) != 0u && x < n) {
        out[0] = convert_half_pixel(in[0], lut);
        ++x;
    }
    if (x + 1u < n) {
        auto *o64 = reinterpret_cast<uint64_t *>(out + x);
        const uint32_t pairs = (n - x) >> 1;
        for (uint32_t q = 0u; q < pairs; ++q) {
            const uint32_t p0 = convert_half_pixel(in[x], lut);
            const uint32_t p1 = convert_half_pixel(in[x + 1u], lut);
            o64[q] = static_cast<uint64_t>(p0) | (static_cast<uint64_t>(p1) << 32);
            x += 2u;
        }
    }
    for (; x < n; ++x)
        out[x] = convert_half_pixel(in[x], lut);
}

void test_convert_half_row() {
    build_half_lut_linear_scale();
    const uint16_t edge_halves[] = {
        0x0000u, 0x8000u, 0x0001u, 0x03ffu, 0x3555u, 0x3800u, 0x3c00u,
        0x4000u, 0x7bffu, 0x7c00u, 0x7e00u, 0xfc00u, 0xbc00u, 0x3a00u,
    };
    const uint32_t counts[] = {0u, 1u, 2u, 3u, 4u, 7u, 16u, 33u, 1920u};
    for (uint32_t n : counts) {
        std::vector<uint64_t> src(n);
        for (uint32_t i = 0u; i < n; ++i) {
            uint64_t r = edge_halves[(i * 3u + 0u) % 14u];
            uint64_t g = edge_halves[(i * 3u + 1u) % 14u];
            uint64_t b = edge_halves[(i * 3u + 2u) % 14u];
            uint64_t a = 0x3c00u;
            src[i] = r | (g << 16) | (b << 32) | (a << 48);
        }
        for (uint32_t misalign = 0u; misalign <= 1u; ++misalign) {
            std::vector<uint32_t> ref_buf(n + 2u, 0xdeadbeefu);
            std::vector<uint32_t> opt_buf(n + 2u, 0xdeadbeefu);
            convert_half_row_ref(ref_buf.data() + misalign, src.data(), n);
            convert_half_row_paired(opt_buf.data() + misalign, src.data(), n);
            assert(std::memcmp(ref_buf.data(), opt_buf.data(), (n + 2u) * sizeof(uint32_t)) == 0);
        }
    }
}

struct Rect {
    uint32_t x0, y0, x1, y1;
    bool empty() const { return x0 >= x1 || y0 >= y1; }
    bool operator==(const Rect &o) const { return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1; }
};

Rect rect_union(const Rect &a, const Rect &b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return Rect{a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1};
}

void test_double_buffer_dirty_rects() {
    const Rect screen{0u, 0u, 1920u, 1080u};
    Rect buf_dirty[2]{};
    Rect cursor_drawn{};
    uint32_t back = 0u;

    auto swap = [&](bool full, Rect new_cursor) -> Rect {
        const Rect delta = full ? screen : rect_union(cursor_drawn, new_cursor);
        buf_dirty[0] = rect_union(buf_dirty[0], delta);
        buf_dirty[1] = rect_union(buf_dirty[1], delta);
        Rect composed = buf_dirty[back];
        buf_dirty[back] = Rect{};
        back ^= 1u;
        cursor_drawn = new_cursor;
        return composed;
    };

    assert(swap(true, Rect{100u, 100u, 132u, 132u}) == screen);
    assert(swap(false, Rect{110u, 100u, 142u, 132u}) == screen);
    Rect c2 = swap(false, Rect{120u, 100u, 152u, 132u});
    assert((c2 == Rect{100u, 100u, 152u, 132u}));
    Rect c3 = swap(false, Rect{130u, 100u, 162u, 132u});
    assert((c3 == Rect{110u, 100u, 162u, 132u}));
}

constexpr uint32_t kBoMapWcFlag = 0x80000000u;
constexpr uint32_t kMapCopybackCache = 0x00000300u;
constexpr uint32_t kMapWriteCombineCache = 0x00000400u;

struct MapDecode {
    bool is_fb;
    bool want_wc;
    uint32_t handle;
    uint32_t options;
};

MapDecode decode_client_memory(uint32_t type) {
    const bool is_fb = (type == 0xFB00u);
    const bool want_wc = !is_fb && ((type & kBoMapWcFlag) != 0u);
    const uint32_t handle = want_wc ? (type & ~kBoMapWcFlag) : type;
    const uint32_t opts = is_fb ? 0u : (want_wc ? kMapWriteCombineCache : kMapCopybackCache);
    return MapDecode{is_fb, want_wc, handle, opts};
}

void test_wc_flag_decode() {
    auto fb = decode_client_memory(0xFB00u);
    assert(fb.is_fb && !fb.want_wc && fb.options == 0u);

    auto cb = decode_client_memory(42u);
    assert(!cb.is_fb && !cb.want_wc && cb.handle == 42u && cb.options == kMapCopybackCache);

    auto wc = decode_client_memory(42u | kBoMapWcFlag);
    assert(!wc.is_fb && wc.want_wc && wc.handle == 42u && wc.options == kMapWriteCombineCache);

    auto alias = decode_client_memory(0xFB00u | kBoMapWcFlag);
    assert(!alias.is_fb && alias.want_wc && alias.handle == 0xFB00u &&
           alias.options == kMapWriteCombineCache);
}

constexpr size_t kCap = 256u;
uint8_t g_tx_buf[kCap];
size_t g_tx_used = 0u;
std::vector<uint8_t> g_wire;
unsigned g_write_calls = 0u;

int fake_wr(const void *p, size_t n) {
    ++g_write_calls;
    const auto *b = static_cast<const uint8_t *>(p);
    g_wire.insert(g_wire.end(), b, b + n);
    return 0;
}

int fake_flush() {
    if (!g_tx_used) return 0;
    size_t n = g_tx_used;
    g_tx_used = 0;
    return fake_wr(g_tx_buf, n);
}

int fake_buf(const void *p, size_t n) {
    if (!n) return 0;
    if (n > kCap) {
        if (fake_flush()) return -1;
        return fake_wr(p, n);
    }
    if (g_tx_used + n > kCap) {
        if (fake_flush()) return -1;
    }
    std::memcpy(g_tx_buf + g_tx_used, p, n);
    g_tx_used += n;
    return 0;
}

void test_fifo_batching() {
    g_tx_used = 0;
    g_wire.clear();
    g_write_calls = 0;

    std::vector<uint8_t> expected;
    for (int i = 0; i < 10; ++i) {
        uint8_t msg[20];
        std::memset(msg, static_cast<int>(0x10 + i), sizeof(msg));
        assert(fake_buf(msg, sizeof(msg)) == 0);
        expected.insert(expected.end(), msg, msg + sizeof(msg));
    }
    assert(g_write_calls == 0u);
    assert(fake_flush() == 0);
    assert(g_write_calls == 1u);
    assert(g_wire == expected);

    uint8_t small1[32];
    std::memset(small1, 0xAA, sizeof(small1));
    uint8_t big[300];
    for (size_t i = 0; i < sizeof(big); ++i) big[i] = static_cast<uint8_t>(i & 0xffu);
    uint8_t small2[16];
    std::memset(small2, 0x55, sizeof(small2));

    assert(fake_buf(small1, sizeof(small1)) == 0);
    assert(fake_buf(big, sizeof(big)) == 0);
    assert(fake_buf(small2, sizeof(small2)) == 0);
    assert(fake_flush() == 0);

    expected.insert(expected.end(), small1, small1 + sizeof(small1));
    expected.insert(expected.end(), big, big + sizeof(big));
    expected.insert(expected.end(), small2, small2 + sizeof(small2));
    assert(g_wire == expected);
    assert(g_write_calls == 4u);
}

} // namespace

int main() {
    test_convert_half_row();
    test_double_buffer_dirty_rects();
    test_wc_flag_decode();
    test_fifo_batching();
    std::printf("ALL M2 HOST DRIVER CHECKS PASSED\n");
    return 0;
}
"""


class TestGpuM2PixelPaths(unittest.TestCase):
    def test_host_cpp_invariants(self) -> None:
        with tempfile.TemporaryDirectory(prefix="malum-m2-test-") as tmp:
            src = Path(tmp) / "m2_driver.cpp"
            exe = Path(tmp) / "m2_driver"
            src.write_text(HOST_DRIVER_CPP)
            subprocess.run(
                ["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)],
                check=True,
                timeout=30,
            )
            res = subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=15)
            self.assertIn("ALL M2 HOST DRIVER CHECKS PASSED", res.stdout)

    def test_source_wiring_invariants(self) -> None:
        v3d_svc = (REPO_ROOT / "malum-kext/malum_v3d_service.cpp").read_text()
        self.assertIn("kBoMapWcFlag", v3d_svc)
        self.assertIn("kMapWriteCombineCache", v3d_svc)

        drm = (REPO_ROOT / "malum-metal/drm-xnu/malum_drm_xnu.c").read_text()
        self.assertIn("handle | kBoMapWcFlag", drm)
        self.assertIn("drm_cpu_dsb()", drm)
        self.assertIn("MALUM_DRM_FORCE_SYNC", drm)

        metal = (REPO_ROOT / "malum-metal/MalumV3DMetal.m").read_text()
        self.assertIn("if (!_gpuEpoch && _colorTex && _cb && _colorTex->_boHandle)", metal)
        self.assertIn("malum_gpu_flush()", metal)
        self.assertIn("MALUM_DUMP_PPM", metal)

        gpud = (REPO_ROOT / "malum-metal/rwa/malum_gpud.c").read_text()
        self.assertNotIn("rb_buf", gpud)
        self.assertIn("rwa_texture_read(e->t, 0, 0, o3, s3, dst, MG_FB_STRIDE", gpud)

        iomfb = (REPO_ROOT / "malum-kext/iomfb_pi5.cpp").read_text()
        self.assertIn("g_buf_dirty[2]", iomfb)
        self.assertIn("convert_half_pixel", iomfb)

    def test_cpu_pixel_paths_audit_doc_references(self) -> None:
        doc = REPO_ROOT / "docs/CPU_PIXEL_PATHS.md"
        self.assertTrue(doc.is_file(), "docs/CPU_PIXEL_PATHS.md must exist")
        text = doc.read_text()
        refs = re.findall(r"`((?:malum-kext|malum-metal)/[^:`]+):(\d+)`", text)
        self.assertGreaterEqual(len(refs), 8)
        for rel_path, line_str in refs:
            target = REPO_ROOT / rel_path
            self.assertTrue(target.is_file(), f"referenced file missing: {rel_path}")
            line_no = int(line_str)
            total_lines = len(target.read_text().splitlines())
            self.assertGreaterEqual(line_no, 1)
            self.assertLessEqual(line_no, total_lines, f"{rel_path}:{line_no} exceeds {total_lines} lines")


if __name__ == "__main__":
    unittest.main()
