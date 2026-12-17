/*
 * Project Malum -- freestanding write-batching buffer and endEncoding cache-sync predicate
 * for the WindowServer Metal plug-in (RavynV3DMetal) -> malum_gpud FIFO transport.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef MALUM_GPU_TXBUF_H
#define MALUM_GPU_TXBUF_H

#include <stddef.h>
#include <stdint.h>

#include "malum_gpu_proto.h"

typedef int (*mg_tx_write_fn)(void *ctx, const void *buf, size_t len);

struct mg_txbuf {
    uint8_t *buf;
    size_t cap;
    size_t len;
    mg_tx_write_fn write_fn;
    void *write_ctx;
};

static inline void mg_txbuf_init(struct mg_txbuf *tx, uint8_t *buf, size_t cap, mg_tx_write_fn write_fn,
                                 void *write_ctx) {
    if (!tx) return;
    tx->buf = buf;
    tx->cap = buf ? cap : 0u;
    tx->len = 0u;
    tx->write_fn = write_fn;
    tx->write_ctx = write_ctx;
}

static inline void mg_txbuf_reset(struct mg_txbuf *tx) {
    if (tx) tx->len = 0u;
}

static inline int mg_txbuf_flush(struct mg_txbuf *tx) {
    if (!tx || !tx->write_fn) return -1;
    if (tx->len == 0u) return 0;
    size_t n = tx->len;
    tx->len = 0u;
    return tx->write_fn(tx->write_ctx, tx->buf, n);
}

static inline int mg_txbuf_append(struct mg_txbuf *tx, const void *data, size_t n) {
    if (n == 0u) return 0;
    if (!tx || !data || !tx->write_fn) return -1;
    if (!tx->buf || tx->cap == 0u) return tx->write_fn(tx->write_ctx, data, n);
    if (n > tx->cap) {
        if (mg_txbuf_flush(tx) != 0) return -1;
        return tx->write_fn(tx->write_ctx, data, n);
    }
    if (n > tx->cap - tx->len) {
        if (mg_txbuf_flush(tx) != 0) return -1;
    }
    memcpy(tx->buf + tx->len, data, n);
    tx->len += n;
    return 0;
}

static inline int mg_txbuf_msg(struct mg_txbuf *tx, uint32_t type, uint32_t *seq_inout, const void *a,
                               size_t alen, const void *b, size_t blen) {
    if (!tx || !seq_inout) return -1;
    if ((alen != 0u && !a) || (blen != 0u && !b)) return -1;
    if (alen > UINT32_MAX || blen > (size_t)UINT32_MAX - alen) return -1;
    struct mg_hdr h = {MG_MAGIC, type, (uint32_t)(alen + blen), ++(*seq_inout)};
    if (mg_txbuf_append(tx, &h, sizeof h) != 0) return -1;
    if (alen != 0u && mg_txbuf_append(tx, a, alen) != 0) return -1;
    if (blen != 0u && mg_txbuf_append(tx, b, blen) != 0) return -1;
    return 0;
}

/* Skip the per-pass kernel BO cache clean (selector 7) when the render pass was executed
 * remotely on V3D by malum_gpud (gpu_epoch != 0), because the CPU never dirtied the target
 * buffer during that pass. Keep the clean for local CPU fallback passes (gpu_epoch == 0). */
static inline int malum_gpu_needs_end_encoding_cache_sync(uint32_t gpu_epoch, uint32_t bo_handle) {
    return gpu_epoch == 0u && bo_handle != 0u;
}

#endif
