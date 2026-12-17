/*
 * Project Malum -- persistent on-disk GPU pipeline cache (MPC1).
 *
 * Caches translated AIR->NIR blobs, fragment texture declaration tables, and
 * compiler artifacts across boots, keyed by SHA-256(compiler_id || ns || shader_key).
 * compiler_id incorporates the running binary's Mach-O LC_UUID (macOS) or ELF
 * GNU build-id (Linux) plus an explicit driver/translator tag, so any rebuild
 * of malum_gpud, the AIR translator, or Mesa automatically invalidates stale entries.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef MALUM_PIPE_CACHE_H
#define MALUM_PIPE_CACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MALUM_PIPE_CACHE_MAGIC "MPC1"
#define MALUM_PIPE_CACHE_VERSION 1u
#define MALUM_PIPE_CACHE_MAX_PAYLOAD (64u << 20)

enum malum_pipe_cache_ns {
    MPC_NS_AIR_NIR = 0,
    MPC_NS_TEX_DECL = 1,
    MPC_NS_V3D_NIR = 2,
    MPC_NS_COUNT = 3,
};

struct malum_pipe_cache_stats {
    uint64_t hits[MPC_NS_COUNT];
    uint64_t misses[MPC_NS_COUNT];
    uint64_t stores[MPC_NS_COUNT];
    uint64_t corrupt_evicts[MPC_NS_COUNT];
    uint64_t bytes_read[MPC_NS_COUNT];
    uint64_t bytes_written[MPC_NS_COUNT];
};

/* Initialize the persistent pipeline cache.
 * dir: explicit cache root directory, or NULL to use $MALUM_PIPELINE_CACHE_DIR
 *      (defaulting to /private/var/malum/pipeline_cache on macOS or
 *      /tmp/malum_pipeline_cache on Linux).
 * compiler_tag: extra version/driver string folded into compiler_id (may be NULL).
 * Returns 0 on success (including when disabled via MALUM_PIPELINE_CACHE_DISABLE=1),
 * or -1 if the directory could not be created/accessed. */
int malum_pipe_cache_init(const char *dir, const char *compiler_tag);

/* Override or query the active 32-byte compiler/build fingerprint. */
void malum_pipe_cache_set_compiler_id(const uint8_t id[32]);
void malum_pipe_cache_get_compiler_id(uint8_t out[32]);

/* Returns 1 if initialized and enabled, 0 otherwise. */
int malum_pipe_cache_enabled(void);

/* Returns the active cache root directory (empty string if uninitialized/disabled). */
const char *malum_pipe_cache_dir(void);

/* Compute the 32-byte SHA-256 entry key for (compiler_id, ns, key_material). */
void malum_pipe_cache_make_key(enum malum_pipe_cache_ns ns, const void *key_material, size_t key_len,
                               uint8_t out_key[32]);

/* Look up an entry on disk. On hit, allocates *out_buf with malloc() and sets *out_len,
 * returning 1. On miss or corrupt/truncated file (which is unlinked), returns 0. */
int malum_pipe_cache_get(enum malum_pipe_cache_ns ns, const void *key_material, size_t key_len,
                         void **out_buf, size_t *out_len);

/* Store an entry atomically (write temp file + rename). Returns 0 on success, -1 on error. */
int malum_pipe_cache_put(enum malum_pipe_cache_ns ns, const void *key_material, size_t key_len,
                         const void *data, size_t len);

/* Thread-safe statistics snapshot and reset. */
void malum_pipe_cache_get_stats(struct malum_pipe_cache_stats *out);
void malum_pipe_cache_reset_stats(void);

/* Format a 32-byte digest as 64 lowercase hex characters + NUL. */
void malum_pipe_cache_hex(const uint8_t hash[32], char out[65]);

#ifdef __cplusplus
}
#endif

#endif /* MALUM_PIPE_CACHE_H */
