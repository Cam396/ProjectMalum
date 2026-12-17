"""Deterministic host unit tests for GPU FIFO write batching, write-retry I/O, and cache-sync gating."""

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

/* Simulates malum_gpud draining a coalesced wire batch: one-way messages (MG_PASS,
 * MG_TEX, MG_TEX_VIEW, MG_TEX_RELEASE, MG_DRAW) produce no reply; MG_PRESENT produces
 * one MG_REPLY carrying the MG_PRESENT frame's seq. */
static int simulate_daemon_batch(const uint8_t *wire, size_t wire_len, struct mg_hdr *reply_hdr_out) {
    size_t off = 0;
    int replies = 0;
    while (off < wire_len) {
        assert(off + sizeof(struct mg_hdr) <= wire_len);
        struct mg_hdr h;
        memcpy(&h, wire + off, sizeof h);
        off += sizeof h;
        assert(h.magic == MG_MAGIC);
        assert(off + h.len <= wire_len);
        off += h.len;
        if (h.type == MG_HELLO || h.type == MG_PRESENT) {
            reply_hdr_out->magic = MG_MAGIC;
            reply_hdr_out->type = MG_REPLY;
            reply_hdr_out->len = sizeof(struct mg_reply);
            reply_hdr_out->seq = h.seq;
            replies++;
        }
    }
    assert(off == wire_len);
    return replies;
}

static void test_coalesce_and_reply_seq_invariant(void) {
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

    /* Daemon emits exactly one MG_REPLY for MG_PRESENT whose seq equals current gGpuSeq */
    struct mg_hdr rep_hdr;
    memset(&rep_hdr, 0, sizeof rep_hdr);
    assert(simulate_daemon_batch(wire, sink.len, &rep_hdr) == 1);
    assert(rep_hdr.magic == MG_MAGIC && rep_hdr.type == MG_REPLY && rep_hdr.seq == seq);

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

    assert(mg_txbuf_append(&tx, small_b, sizeof small_b) == 0);
    assert(sink.calls == 1);
    assert(sink.len == sizeof small_a);
    assert(tx.len == sizeof small_b);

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
    assert(mg_txbuf_flush(&tx) == -1);
    assert(tx.len == 0);

    sink.fail_on_call = 0;
    sink.calls = 0;
    assert(mg_txbuf_msg(&tx, MG_TEX_RELEASE, &seq, &val, sizeof val, NULL, 0) == 0);
    mg_txbuf_reset(&tx);
    assert(tx.len == 0);
    assert(mg_txbuf_flush(&tx) == 0);
    assert(sink.calls == 0);

    assert(mg_txbuf_msg(&tx, MG_TEX, &seq, NULL, 8, NULL, 0) == -1);
    assert(mg_txbuf_msg(&tx, MG_TEX, &seq, &val, sizeof val, NULL, 8) == -1);
    assert(mg_txbuf_msg(&tx, MG_TEX, &seq, &val, (size_t)UINT32_MAX, &val, 1) == -1);
    assert(mg_txbuf_append(&tx, NULL, 4) == -1);
    assert(mg_txbuf_append(&tx, NULL, 0) == 0);
}

/* Mock I/O environment for testing production mg_tx_write_all() retry/error paths */
enum {
    TEST_EINTR = 4,
    TEST_EPIPE = 32,
    TEST_EAGAIN = 35,
    TEST_ETIMEDOUT = 60,
    TEST_EIO = 5
};

struct mock_io {
    uint8_t out[256];
    size_t out_len;
    int err;
    uint64_t now;
    int step;
    int wait_calls;
    int wait_rc;
    int drop_calls;
    int mode;
};

static long mock_write_once(void *ctx, const void *buf, size_t len) {
    struct mock_io *io = (struct mock_io *)ctx;
    io->step++;
    if (io->mode == 0) {
        /* Partial write (3 bytes), EAGAIN, EINTR, then remainder */
        if (io->step == 1) {
            size_t n = len < 3 ? len : 3;
            memcpy(io->out + io->out_len, buf, n);
            io->out_len += n;
            return (long)n;
        }
        if (io->step == 2) {
            io->err = TEST_EAGAIN;
            return -1;
        }
        if (io->step == 3) {
            io->err = TEST_EINTR;
            io->now += 10;
            return -1;
        }
        memcpy(io->out + io->out_len, buf, len);
        io->out_len += len;
        return (long)len;
    }
    if (io->mode == 1) {
        /* EINTR past deadline */
        io->err = TEST_EINTR;
        io->now = 1000;
        return -1;
    }
    if (io->mode == 2) {
        /* EAGAIN with failing poll/wait */
        io->err = TEST_EAGAIN;
        return -1;
    }
    if (io->mode == 3) {
        /* Zero-byte write -> EPIPE + drop */
        return 0;
    }
    /* Hard error */
    io->err = TEST_EIO;
    return -1;
}

static int mock_wait(void *ctx, uint64_t deadline) {
    struct mock_io *io = (struct mock_io *)ctx;
    (void)deadline;
    io->wait_calls++;
    return io->wait_rc;
}

static uint64_t mock_now(void *ctx) {
    return ((struct mock_io *)ctx)->now;
}

static int *mock_errno(void *ctx) {
    return &((struct mock_io *)ctx)->err;
}

static void mock_drop(void *ctx) {
    ((struct mock_io *)ctx)->drop_calls++;
}

static void test_write_all_retries_and_errors(void) {
    const struct mg_tx_io_ops ops = {
        mock_write_once, mock_wait, mock_now, mock_errno, mock_drop,
        TEST_EAGAIN,     TEST_EINTR, TEST_EPIPE, TEST_ETIMEDOUT,
    };
    const uint8_t payload[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};

    /* 1. Partial write + EAGAIN->wait + EINTR->retry -> full delivery, no drop */
    struct mock_io io;
    memset(&io, 0, sizeof io);
    io.mode = 0;
    assert(mg_tx_write_all(&ops, &io, payload, sizeof payload, 500) == 0);
    assert(io.out_len == sizeof payload);
    assert(memcmp(io.out, payload, sizeof payload) == 0);
    assert(io.wait_calls == 1);
    assert(io.drop_calls == 0);

    /* 2. EINTR at/after deadline -> ETIMEDOUT + drop */
    memset(&io, 0, sizeof io);
    io.mode = 1;
    assert(mg_tx_write_all(&ops, &io, payload, sizeof payload, 500) == -1);
    assert(io.err == TEST_ETIMEDOUT);
    assert(io.drop_calls == 1);

    /* 3. EAGAIN when wait_writable fails -> drop */
    memset(&io, 0, sizeof io);
    io.mode = 2;
    io.wait_rc = -1;
    assert(mg_tx_write_all(&ops, &io, payload, sizeof payload, 500) == -1);
    assert(io.wait_calls == 1);
    assert(io.drop_calls == 1);

    /* 4. Zero-byte write -> EPIPE + drop */
    memset(&io, 0, sizeof io);
    io.mode = 3;
    assert(mg_tx_write_all(&ops, &io, payload, sizeof payload, 500) == -1);
    assert(io.err == TEST_EPIPE);
    assert(io.drop_calls == 1);

    /* 5. Hard I/O error -> preserve errno + drop */
    memset(&io, 0, sizeof io);
    io.mode = 4;
    assert(mg_tx_write_all(&ops, &io, payload, sizeof payload, 500) == -1);
    assert(io.err == TEST_EIO);
    assert(io.drop_calls == 1);
}

static void test_end_encoding_cache_sync_predicate(void) {
    assert(malum_gpu_needs_end_encoding_cache_sync(1u, 7u) == 0);
    assert(malum_gpu_needs_end_encoding_cache_sync(42u, 1u) == 0);
    assert(malum_gpu_needs_end_encoding_cache_sync(1u, 0u) == 0);
    assert(malum_gpu_needs_end_encoding_cache_sync(0u, 7u) == 1);
    assert(malum_gpu_needs_end_encoding_cache_sync(0u, 0u) == 0);
}

int main(void) {
    test_coalesce_and_reply_seq_invariant();
    test_auto_flush_and_oversized_payload();
    test_error_handling_reset_and_bounds();
    test_write_all_retries_and_errors();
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
        self.assertIn("mg_tx_write_all(", src)
        self.assertIn("mg_txbuf_init(&gGpuTx,", src)
        self.assertIn("mg_txbuf_msg(&gGpuTx,", src)
        self.assertIn("mg_txbuf_append(&gGpuTx, gGpuBuf, need)", src)
        self.assertIn("mg_txbuf_flush(&gGpuTx)", src)
        self.assertIn("mg_txbuf_reset(&gGpuTx)", src)
        self.assertIn("malum_gpu_needs_end_encoding_cache_sync(_gpuEpoch, _colorTex->_boHandle)", src)


if __name__ == "__main__":
    unittest.main()
