/*
 * Project Malum -- persistent on-disk GPU pipeline cache (MPC1).
 * SPDX-License-Identifier: MIT
 */
#include "malum_pipe_cache.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#elif defined(__linux__)
#include <elf.h>
#endif

/* ---- self-contained SHA-256 (FIPS 180-4) ------------------------------------------------------------------------ */
struct mpc_sha256_ctx {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t buf[64];
    size_t buflen;
};

static const uint32_t mpc_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t mpc_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void mpc_sha256_transform(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (unsigned i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[4 * i] << 24) | ((uint32_t)block[4 * i + 1] << 16) |
               ((uint32_t)block[4 * i + 2] << 8) | (uint32_t)block[4 * i + 3];
    }
    for (unsigned i = 16; i < 64; i++) {
        uint32_t s0 = mpc_rotr32(w[i - 15], 7) ^ mpc_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = mpc_rotr32(w[i - 2], 17) ^ mpc_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (unsigned i = 0; i < 64; i++) {
        uint32_t S1 = mpc_rotr32(e, 6) ^ mpc_rotr32(e, 11) ^ mpc_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + mpc_sha256_k[i] + w[i];
        uint32_t S0 = mpc_rotr32(a, 2) ^ mpc_rotr32(a, 13) ^ mpc_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

static void mpc_sha256_init(struct mpc_sha256_ctx *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0;
    ctx->buflen = 0;
}

static void mpc_sha256_update(struct mpc_sha256_ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    ctx->bitcount += (uint64_t)len * 8u;
    if (ctx->buflen > 0) {
        size_t take = 64u - ctx->buflen;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->buflen, p, take);
        ctx->buflen += take;
        p += take;
        len -= take;
        if (ctx->buflen == 64u) {
            mpc_sha256_transform(ctx->state, ctx->buf);
            ctx->buflen = 0;
        }
    }
    while (len >= 64u) {
        mpc_sha256_transform(ctx->state, p);
        p += 64u;
        len -= 64u;
    }
    if (len > 0) {
        memcpy(ctx->buf, p, len);
        ctx->buflen = len;
    }
}

static void mpc_sha256_final(struct mpc_sha256_ctx *ctx, uint8_t out[32]) {
    uint64_t bits = ctx->bitcount;
    uint8_t pad = 0x80u;
    mpc_sha256_update(ctx, &pad, 1);
    uint8_t zero = 0;
    while (ctx->buflen != 56u) {
        mpc_sha256_update(ctx, &zero, 1);
    }
    uint8_t len_be[8];
    for (unsigned i = 0; i < 8; i++) {
        len_be[7 - i] = (uint8_t)(bits >> (8u * i));
    }
    mpc_sha256_update(ctx, len_be, 8);
    for (unsigned i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(ctx->state[i] >> 24);
        out[4 * i + 1] = (uint8_t)(ctx->state[i] >> 16);
        out[4 * i + 2] = (uint8_t)(ctx->state[i] >> 8);
        out[4 * i + 3] = (uint8_t)(ctx->state[i]);
    }
}

/* ---- IEEE CRC32 ------------------------------------------------------------------------------------------------- */
static uint32_t mpc_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (unsigned b = 0; b < 8; b++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return ~crc;
}

/* ---- on-disk header (64 bytes, little-endian) ------------------------------------------------------------------- */
struct mpc_disk_hdr {
    char magic[4];
    uint32_t version;
    uint32_t payload_len;
    uint32_t payload_crc32;
    uint8_t key[32];
    uint8_t compiler_id_prefix[16];
};

_Static_assert(sizeof(struct mpc_disk_hdr) == 64, "mpc_disk_hdr must be 64 bytes");

/* ---- global state ----------------------------------------------------------------------------------------------- */
static pthread_mutex_t mpc_lock = PTHREAD_MUTEX_INITIALIZER;
static int mpc_enabled = 0;
static char mpc_dir[512];
static uint8_t mpc_compiler_id[32];
static struct malum_pipe_cache_stats mpc_stats;
static atomic_uint_fast64_t mpc_tmp_seq = 0;

static int mpc_env_disabled(void) {
    const char *v = getenv("MALUM_PIPELINE_CACHE_DISABLE");
    if (!v || !*v) return 0;
    return (!strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "yes") || !strcmp(v, "TRUE"));
}

static int mpc_mkdir_p(const char *path, mode_t mode) {
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

/* Extract the running executable's build-id into the SHA-256 context so that any rebuild
 * of malum_gpud, the AIR translator, or Mesa automatically invalidates old cache entries. */
static void mpc_hash_binary_build_id(struct mpc_sha256_ctx *h) {
#ifdef __APPLE__
    const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(0);
    if (mh && mh->magic == MH_MAGIC_64) {
        const uint8_t *cmd_ptr = (const uint8_t *)(mh + 1);
        for (uint32_t i = 0; i < mh->ncmds; i++) {
            const struct load_command *lc = (const struct load_command *)cmd_ptr;
            if (lc->cmdsize < sizeof(*lc)) break;
            if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
                const struct uuid_command *uc = (const struct uuid_command *)lc;
                mpc_sha256_update(h, "macho-uuid:", 11);
                mpc_sha256_update(h, uc->uuid, sizeof(uc->uuid));
                return;
            }
            cmd_ptr += lc->cmdsize;
        }
    }
#elif defined(__linux__)
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd >= 0) {
        Elf64_Ehdr eh;
        if (pread(fd, &eh, sizeof(eh), 0) == (ssize_t)sizeof(eh) &&
            memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 && eh.e_ident[EI_CLASS] == ELFCLASS64 &&
            eh.e_phnum > 0 && eh.e_phnum < 256) {
            for (unsigned i = 0; i < eh.e_phnum; i++) {
                Elf64_Phdr ph;
                off_t off = (off_t)(eh.e_phoff + (uint64_t)i * eh.e_phentsize);
                if (pread(fd, &ph, sizeof(ph), off) != (ssize_t)sizeof(ph)) break;
                if (ph.p_type != PT_NOTE || ph.p_filesz == 0 || ph.p_filesz > 4096) continue;
                uint8_t nbuf[4096];
                if (pread(fd, nbuf, ph.p_filesz, (off_t)ph.p_offset) != (ssize_t)ph.p_filesz) continue;
                size_t pos = 0;
                while (pos + sizeof(Elf64_Nhdr) <= ph.p_filesz) {
                    Elf64_Nhdr nh;
                    memcpy(&nh, nbuf + pos, sizeof(nh));
                    pos += sizeof(nh);
                    size_t rem = ph.p_filesz - pos;
                    if (nh.n_namesz > rem || nh.n_descsz > rem) break;
                    size_t name_aligned = ((size_t)nh.n_namesz + 3u) & ~(size_t)3u;
                    size_t desc_aligned = ((size_t)nh.n_descsz + 3u) & ~(size_t)3u;
                    if (name_aligned > rem || desc_aligned > rem - name_aligned) break;
                    if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 &&
                        memcmp(nbuf + pos, "GNU\0", 4) == 0 && nh.n_descsz > 0) {
                        mpc_sha256_update(h, "elf-build-id:", 13);
                        mpc_sha256_update(h, nbuf + pos + name_aligned, nh.n_descsz);
                        close(fd);
                        return;
                    }
                    pos += name_aligned + desc_aligned;
                }
            }
        }
        struct stat st;
        if (fstat(fd, &st) == 0) {
            uint64_t meta[2] = {(uint64_t)st.st_size, (uint64_t)st.st_mtime};
            mpc_sha256_update(h, "exe-stat:", 9);
            mpc_sha256_update(h, meta, sizeof(meta));
            close(fd);
            return;
        }
        close(fd);
    }
#endif
    static const char fallback[] = "malum-pipe-cache-fallback-build-id";
    mpc_sha256_update(h, fallback, sizeof(fallback) - 1);
}

static void mpc_compute_default_compiler_id(const char *compiler_tag, uint8_t out[32]) {
    struct mpc_sha256_ctx h;
    mpc_sha256_init(&h);
    static const char schema[] = "malum-pipe-cache-v1|";
    mpc_sha256_update(&h, schema, sizeof(schema) - 1);
    mpc_hash_binary_build_id(&h);
    mpc_sha256_update(&h, "|", 1);
    if (compiler_tag && *compiler_tag) {
        mpc_sha256_update(&h, compiler_tag, strlen(compiler_tag));
    }
    mpc_sha256_final(&h, out);
}

int malum_pipe_cache_init(const char *dir, const char *compiler_tag) {
    pthread_mutex_lock(&mpc_lock);
    mpc_enabled = 0;
    mpc_dir[0] = '\0';
    memset(&mpc_stats, 0, sizeof(mpc_stats));
    mpc_compute_default_compiler_id(compiler_tag, mpc_compiler_id);

    if (mpc_env_disabled()) {
        pthread_mutex_unlock(&mpc_lock);
        return 0;
    }

    const char *chosen = dir;
    if (!chosen || !*chosen) chosen = getenv("MALUM_PIPELINE_CACHE_DIR");
    if (!chosen || !*chosen) {
#ifdef __APPLE__
        chosen = "/private/var/malum/pipeline_cache";
#else
        chosen = "/tmp/malum_pipeline_cache";
#endif
    }
    if (strlen(chosen) >= sizeof(mpc_dir) - 80) {
        pthread_mutex_unlock(&mpc_lock);
        return -1;
    }
    if (mpc_mkdir_p(chosen, 0777) != 0) {
        pthread_mutex_unlock(&mpc_lock);
        return -1;
    }
    snprintf(mpc_dir, sizeof(mpc_dir), "%s", chosen);
    mpc_enabled = 1;
    pthread_mutex_unlock(&mpc_lock);
    return 0;
}

void malum_pipe_cache_set_compiler_id(const uint8_t id[32]) {
    pthread_mutex_lock(&mpc_lock);
    memcpy(mpc_compiler_id, id, 32);
    pthread_mutex_unlock(&mpc_lock);
}

void malum_pipe_cache_get_compiler_id(uint8_t out[32]) {
    pthread_mutex_lock(&mpc_lock);
    memcpy(out, mpc_compiler_id, 32);
    pthread_mutex_unlock(&mpc_lock);
}

int malum_pipe_cache_enabled(void) {
    pthread_mutex_lock(&mpc_lock);
    int en = mpc_enabled;
    pthread_mutex_unlock(&mpc_lock);
    return en;
}

const char *malum_pipe_cache_dir(void) {
    return mpc_dir;
}

void malum_pipe_cache_hex(const uint8_t hash[32], char out[65]) {
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; i++) {
        out[2 * i] = hex[hash[i] >> 4];
        out[2 * i + 1] = hex[hash[i] & 0x0fu];
    }
    out[64] = '\0';
}

void malum_pipe_cache_make_key(enum malum_pipe_cache_ns ns, const void *key_material, size_t key_len,
                               uint8_t out_key[32]) {
    uint8_t cid[32];
    malum_pipe_cache_get_compiler_id(cid);

    uint32_t ns_u32 = (uint32_t)ns;
    uint32_t ver_u32 = MALUM_PIPE_CACHE_VERSION;
    struct mpc_sha256_ctx h;
    mpc_sha256_init(&h);
    mpc_sha256_update(&h, MALUM_PIPE_CACHE_MAGIC, 4);
    mpc_sha256_update(&h, &ver_u32, sizeof(ver_u32));
    mpc_sha256_update(&h, cid, sizeof(cid));
    mpc_sha256_update(&h, &ns_u32, sizeof(ns_u32));
    if (key_material && key_len > 0) {
        mpc_sha256_update(&h, key_material, key_len);
    }
    mpc_sha256_final(&h, out_key);
}

static int mpc_build_paths(const uint8_t key[32], char shard_dir[560], char entry_path[640]) {
    char hex[65];
    malum_pipe_cache_hex(key, hex);
    pthread_mutex_lock(&mpc_lock);
    if (!mpc_enabled || !mpc_dir[0]) {
        pthread_mutex_unlock(&mpc_lock);
        return -1;
    }
    int n1 = snprintf(shard_dir, 560, "%s/%.2s", mpc_dir, hex);
    int n2 = snprintf(entry_path, 640, "%s/%.2s/%s.mpc", mpc_dir, hex, hex + 2);
    pthread_mutex_unlock(&mpc_lock);
    if (n1 < 0 || n1 >= 560 || n2 < 0 || n2 >= 640) return -1;
    return 0;
}

static int mpc_read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t r = read(fd, p, len);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        len -= (size_t)r;
    }
    return 0;
}

static int mpc_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t w = write(fd, p, len);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        len -= (size_t)w;
    }
    return 0;
}

int malum_pipe_cache_get(enum malum_pipe_cache_ns ns, const void *key_material, size_t key_len,
                         void **out_buf, size_t *out_len) {
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if ((unsigned)ns >= MPC_NS_COUNT || !out_buf || !out_len) return 0;

    uint8_t key[32];
    malum_pipe_cache_make_key(ns, key_material, key_len, key);

    char shard_dir[560], path[640];
    if (mpc_build_paths(key, shard_dir, path) != 0) return 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        pthread_mutex_lock(&mpc_lock);
        mpc_stats.misses[ns]++;
        pthread_mutex_unlock(&mpc_lock);
        return 0;
    }

    struct stat st;
    struct mpc_disk_hdr hdr;
    int corrupt = 0;
    void *payload = NULL;

    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(hdr) || mpc_read_all(fd, &hdr, sizeof(hdr)) != 0) {
        corrupt = 1;
    } else if (memcmp(hdr.magic, MALUM_PIPE_CACHE_MAGIC, 4) != 0 || hdr.version != MALUM_PIPE_CACHE_VERSION ||
               memcmp(hdr.key, key, sizeof(key)) != 0 || hdr.payload_len > MALUM_PIPE_CACHE_MAX_PAYLOAD ||
               (size_t)st.st_size != sizeof(hdr) + (size_t)hdr.payload_len) {
        corrupt = 1;
    } else {
        payload = malloc(hdr.payload_len ? hdr.payload_len : 1u);
        if (!payload) {
            close(fd);
            pthread_mutex_lock(&mpc_lock);
            mpc_stats.misses[ns]++;
            pthread_mutex_unlock(&mpc_lock);
            return 0;
        }
        if (hdr.payload_len > 0 && mpc_read_all(fd, payload, hdr.payload_len) != 0) {
            corrupt = 1;
        } else if (mpc_crc32(payload, hdr.payload_len) != hdr.payload_crc32) {
            corrupt = 1;
        }
    }
    close(fd);

    if (corrupt) {
        free(payload);
        unlink(path);
        pthread_mutex_lock(&mpc_lock);
        mpc_stats.misses[ns]++;
        mpc_stats.corrupt_evicts[ns]++;
        pthread_mutex_unlock(&mpc_lock);
        return 0;
    }

    *out_buf = payload;
    *out_len = hdr.payload_len;
    pthread_mutex_lock(&mpc_lock);
    mpc_stats.hits[ns]++;
    mpc_stats.bytes_read[ns] += hdr.payload_len;
    pthread_mutex_unlock(&mpc_lock);
    return 1;
}

int malum_pipe_cache_put(enum malum_pipe_cache_ns ns, const void *key_material, size_t key_len,
                         const void *data, size_t len) {
    if ((unsigned)ns >= MPC_NS_COUNT || len > MALUM_PIPE_CACHE_MAX_PAYLOAD || (len > 0 && !data)) return -1;

    uint8_t key[32];
    malum_pipe_cache_make_key(ns, key_material, key_len, key);

    char shard_dir[560], path[640];
    if (mpc_build_paths(key, shard_dir, path) != 0) return -1;

    if (mkdir(shard_dir, 0777) != 0 && errno != EEXIST) return -1;

    uint64_t seq = atomic_fetch_add(&mpc_tmp_seq, 1u);
    char tmp_path[704];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%llu", path, (long)getpid(),
                     (unsigned long long)seq);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) return -1;

    int fd = open(tmp_path, O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (fd < 0) return -1;

    struct mpc_disk_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, MALUM_PIPE_CACHE_MAGIC, 4);
    hdr.version = MALUM_PIPE_CACHE_VERSION;
    hdr.payload_len = (uint32_t)len;
    hdr.payload_crc32 = mpc_crc32(data, len);
    memcpy(hdr.key, key, sizeof(key));
    uint8_t cid[32];
    malum_pipe_cache_get_compiler_id(cid);
    memcpy(hdr.compiler_id_prefix, cid, sizeof(hdr.compiler_id_prefix));

    int ok = (mpc_write_all(fd, &hdr, sizeof(hdr)) == 0 && (len == 0 || mpc_write_all(fd, data, len) == 0));
    if (close(fd) != 0) ok = 0;

    if (!ok || rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }

    pthread_mutex_lock(&mpc_lock);
    mpc_stats.stores[ns]++;
    mpc_stats.bytes_written[ns] += len;
    pthread_mutex_unlock(&mpc_lock);
    return 0;
}

void malum_pipe_cache_get_stats(struct malum_pipe_cache_stats *out) {
    if (!out) return;
    pthread_mutex_lock(&mpc_lock);
    *out = mpc_stats;
    pthread_mutex_unlock(&mpc_lock);
}

void malum_pipe_cache_reset_stats(void) {
    pthread_mutex_lock(&mpc_lock);
    memset(&mpc_stats, 0, sizeof(mpc_stats));
    pthread_mutex_unlock(&mpc_lock);
}
