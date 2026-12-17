"""Deterministic host unit tests for GPU FIFO write batching and endEncoding cache-sync gating."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
METAL_DIR = REPO_ROOT / "malum-metal"
METAL_SRC = METAL_DIR / "MalumV3DMetal.m"

HARNESS_C = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "malum_gpu_txbuf.h"

struct mock_sink {
    uint8_t *out;
    size_t cap;
    size_t len;
    int calls;
    int fail_on_call;
};

static int mock_write(void *ctx, const void *buf, size_t len) {
    struct mock_sink *s = (struct mock_sink *)ctx;
    s->calls++;
    if (s->fail_on_call > 0 && s->calls == s->fail_on_call) {
        return -1;
    }
    assert(s->len + len <= s->cap);
    memcpy(s->out + s->len, buf, len);
    s->len += len;
    return 0;
}

static void test_coalesce_multiple_messages_into_one_write(void) {
    uint8_t storage[512];
    uint8_t wire[1024];
    struct mock_sink sink = {wire, sizeof wire, 0, 0, 0};
    struct mg_txbuf tx;
    mg_txbuf_init(&tx, storage, sizeof storage, mock_write, &sink);

    uint32_t seq = 0;
    struct mg_pass pass;
    memset(&pass, 0, sizeof pass);
    pass.id = 0x1122334455667788ull;
    pass.w = 1920;
    pass.h = 1080;

    uint64_t rel_id = 0xdeadbeefcafebabeull;
    struct mg_present pres;
    memset(&pres, 0, sizeof pres);
    pres.id = pass.id;
    pres.w = 1920;
    pres.h = 1080;

    assert(mg_txbuf_msg(&tx, MG_PASS, &seq, &pass, sizeof pass, NULL, 0) == 0);
    assert(mg_txbuf_msg(&tx, MG_TEX_RELEASE, &seq, &rel_id, sizeof rel_id, NULL, 0) == 0);
    assert(mg_txbuf_msg(&tx, MG_PRESENT, &seq, &pres, sizeof pres, NULL, 0) == 0);

    /* Nothing written to the underlying FIFO before explicit flush */
    assert(sink.calls == 0);
    assert(tx.len == 3 * sizeof(struct mg_hdr) + sizeof pass + sizeof rel_id + sizeof pres);

    assert(mg_txbuf_flush(&tx) == 0);
    assert(sink.calls == 1);
    assert(tx.len == 0);
    assert(sink.len == 3 * sizeof(struct mg_hdr) + sizeof pass + sizeof rel_id + sizeof pres);

    /* Parse wire stream back to verify framing integrity */
    size_t off = 0;
    struct mg_hdr h;
    memcpy(&h, wire + off, sizeof h);
    off += sizeof h;
    assert(h.magic == MG_MAGIC && h.type == MG_PASS && h.len == sizeof pass && h.seq == 1);
    assert(memcmp(wire + off, &pass, sizeof pass) == 0);
    off += sizeof pass;

    memcpy(&h, wire + off, sizeof h);
    off += sizeof h;
    assert(h.magic == MG_MAGIC && h.type == MG_TEX_RELEASE && h.len == sizeof rel_id && h.seq == 2);
    assert(memcmp(wire + off, &rel_id, sizeof rel_id) == 0);
    off += sizeof rel_id;

    memcpy(&h, wire + off, sizeof h);
    off += sizeof h;
    assert(h.magic == MG_MAGIC && h.type == MG_PRESENT && h.len == sizeof pres && h.seq == 3);
    assert(memcmp(wire + off, &pres, sizeof pres) == 0);
    off += sizeof pres;
    assert(off == sink.len);

    /* Flushing an empty buffer is a no-op */
    assert(mg_txbuf_flush(&tx) == 0);
    assert(sink.calls == 1);
}

static void test_auto_flush_and_oversized_payload(void) {
    uint8_t storage[64];
    uint8_t wire[1024];
    struct mock_sink sink = {wire, sizeof wire, 0, 0, 0};
    struct mg_txbuf tx;
    mg_txbuf_init(&tx, storage, sizeof storage, mock_write, &sink);

    uint8_t small_a[40];
    uint8_t small_b[40];
    uint8_t big[128];
    memset(small_a, 0xAA, sizeof small_a);
    memset(small_b, 0xBB, sizeof small_b);
    memset(big, 0xCC, sizeof big);

    assert(mg_txbuf_append(&tx, small_a, sizeof small_a) == 0);
    assert(sink.calls == 0);

    /* Adding 40 more bytes exceeds 64-byte cap -> auto-flushes small_a, buffers small_b */
    assert(mg_txbuf_append(&tx, small_b, sizeof small_b) == 0);
    assert(sink.calls == 1);
    assert(sink.len == sizeof small_a);
    assert(tx.len == sizeof small_b);

    /* Oversized 128-byte payload (> 64 cap) flushes small_b then streams big directly */
    assert(mg_txbuf_append(&tx, big, sizeof big) == 0);
    assert(sink.calls == 3);
    assert(tx.len == 0);
    assert(sink.len == sizeof small_a + sizeof small_b + sizeof big);
    assert(memcmp(wire, small_a, sizeof small_a) == 0);
    assert(memcmp(wire + sizeof small_a, small_b, sizeof small_b) == 0);
    assert(memcmp(wire + sizeof small_a + sizeof small_b, big, sizeof big) == 0);
}

static void test_error_handling_reset_and_bounds(void) {
    uint8_t storage[64];
    uint8_t wire[256];
    struct mock_sink sink = {wire, sizeof wire, 0, 0, 1};
    struct mg_txbuf tx;
    mg_txbuf_init(&tx, storage, sizeof storage, mock_write, &sink);

    uint32_t seq = 0;
    uint64_t val = 42;
    assert(mg_txbuf_msg(&tx, MG_TEX_RELEASE, &seq, &val, sizeof val, NULL, 0) == 0);
    assert(tx.len == sizeof(struct mg_hdr) + sizeof val);

    /* Flush fails on write_fn error and clears tx.len so stale data cannot leak */
    assert(mg_txbuf_flush(&tx) == -1);
    assert(tx.len == 0);

    /* Reset discards buffered data without invoking write_fn */
    sink.fail_on_call = 0;
    sink.calls = 0;
    assert(mg_txbuf_msg(&tx, MG_TEX_RELEASE, &seq, &val, sizeof val, NULL, 0) == 0);
    assert(tx.len > 0);
    mg_txbuf_reset(&tx);
    assert(tx.len == 0);
    assert(mg_txbuf_flush(&tx) == 0);
    assert(sink.calls == 0);

    /* Reject null pointers with nonzero length and uint32_t payload length overflow */
    assert(mg_txbuf_msg(&tx, MG_TEX, &seq, NULL, 8, NULL, 0) == -1);
    assert(mg_txbuf_msg(&tx, MG_TEX, &seq, &val, sizeof val, NULL, 8) == -1);
    assert(mg_txbuf_msg(&tx, MG_TEX, &seq, &val, (size_t)UINT32_MAX, &val, 1) == -1);
    assert(mg_txbuf_append(&tx, NULL, 4) == -1);
    assert(mg_txbuf_append(&tx, NULL, 0) == 0);
}

static void test_end_encoding_cache_sync_predicate(void) {
    /* GPU daemon pass (epoch != 0): CPU never touched target -> skip kernel BO clean */
    assert(malum_gpu_needs_end_encoding_cache_sync(1u, 7u) == 0);
    assert(malum_gpu_needs_end_encoding_cache_sync(42u, 1u) == 0);
    assert(malum_gpu_needs_end_encoding_cache_sync(1u, 0u) == 0);

    /* CPU fallback pass (epoch == 0): clean BO iff handle is nonzero */
    assert(malum_gpu_needs_end_encoding_cache_sync(0u, 7u) == 1);
    assert(malum_gpu_needs_end_encoding_cache_sync(0u, 0u) == 0);
}

int main(void) {
    test_coalesce_multiple_messages_into_one_write();
    test_auto_flush_and_oversized_payload();
    test_error_handling_reset_and_bounds();
    test_end_encoding_cache_sync_predicate();
    puts("GPU_TXBUF_TESTS_OK");
    return 0;
}
"""


class TestGpuTxbufAndEndEncoding(unittest.TestCase):
    def test_c_harness(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "A host C compiler (clang or gcc) is required")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "harness.c"
            exe = Path(tmp) / "harness"
            src.write_text(HARNESS_C, encoding="utf-8")
            subprocess.run(
                [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-I{METAL_DIR}", str(src), "-o", str(exe)],
                check=True,
                timeout=30,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30)
            self.assertIn("GPU_TXBUF_TESTS_OK", res.stdout)

    def test_metal_plugin_wires_txbuf_and_cache_sync_gate(self) -> None:
        src = METAL_SRC.read_text(encoding="utf-8")
        self.assertIn('#include "malum_gpu_txbuf.h"', src)
        self.assertIn("mg_txbuf_init(&gGpuTx,", src)
        self.assertIn("mg_txbuf_msg(&gGpuTx,", src)
        self.assertIn("mg_txbuf_append(&gGpuTx, gGpuBuf, need)", src)
        self.assertIn("mg_txbuf_flush(&gGpuTx)", src)
        self.assertIn("mg_txbuf_reset(&gGpuTx)", src)
        self.assertIn("malum_gpu_needs_end_encoding_cache_sync(_gpuEpoch, _colorTex->_boHandle)", src)


if __name__ == "__main__":
    unittest.main()
