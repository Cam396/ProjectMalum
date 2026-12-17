/*
 * Host test driver for malum-kext/aes_accel.cpp.
 *
 * Verifies:
 *   1. NIST FIPS-197 & SP 800-38A known-answer vectors (AES-128/192/256 ECB/CBC/CTR)
 *   2. Byte-for-byte match against the existing software path (wifi_native_wpa2.cpp
 *      aes128_decrypt_block and hw_crypt.S UID AES-256-CBC key)
 *   3. IOAESAccelerator vtable dispatch (performImmediateAES, performAESQuantum,
 *      multi-quantum IV chaining, UID/GID/wrapped/disabled keys, malum_aes=0)
 */

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "aes_accel.hpp"
#include "aes_kpi_slots.hpp"
#include "vma2_kpi.hpp"

using namespace ravyn;

namespace {

char g_boot_args[256] = {};
void *g_last_completed_cmd = nullptr;
int g_complete_calls = 0;
int g_start_calls = 0;
int g_register_calls = 0;
void *g_registered_svc = nullptr;
bool g_fail_premodload = false;
int g_postmodload_rc = 0;
int g_kext_lock_depth = 0;
std::vector<std::string> g_lock_events;
uint64_t g_alloc_buf[4096];
size_t g_alloc_pos = 0;

struct FakeMD {
    uint8_t *buf;
    size_t len;
};

struct FakeCmd {
    uint8_t pad[0x90];
};

struct FakeKeyData {
    uint8_t pad[0x40];
};

template <typename T>
T &cmd_field(FakeCmd &c, size_t off) {
    return *reinterpret_cast<T *>(c.pad + off);
}

template <typename T>
T &kd_field(FakeKeyData &k, size_t off) {
    return *reinterpret_cast<T *>(k.pad + off);
}

void reset_mocks(const char *boot_args = "") {
    std::memset(g_boot_args, 0, sizeof(g_boot_args));
    std::strncpy(g_boot_args, boot_args, sizeof(g_boot_args) - 1);
    g_last_completed_cmd = nullptr;
    g_complete_calls = 0;
    g_start_calls = 0;
    g_register_calls = 0;
    g_registered_svc = nullptr;
    g_fail_premodload = false;
    g_postmodload_rc = 0;
    g_kext_lock_depth = 0;
    g_lock_events.clear();
    g_alloc_pos = 0;
}

}  // namespace

/* Stubs for kpi_* symbols used by aes_accel.cpp */
extern "C" {

extern const uint64_t kpi_aes_vtable[kpi::kVtableSlotsIOAESAccelerator + 8] = {};
extern const uint8_t kpi_aes_gMetaClass[64] = {1};
extern const uint8_t kpi_aes_seed_table[24 * 16] = {};
extern const uint64_t kpi_vtable_OSMetaClass[32] = {};

void ravyn_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}

int kpi_PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len) {
    if (!arg_string || !arg_ptr || max_len <= 0) return 0;
    const size_t n = std::strlen(arg_string);
    const char *p = g_boot_args;
    while (*p) {
        while (*p == ' ') ++p;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ' ') ++p;
        const size_t len = static_cast<size_t>(p - tok);
        if (len > n && std::memcmp(tok, arg_string, n) == 0 && tok[n] == '=') {
            const char *val = tok + n + 1;
            const size_t vlen = len - n - 1;
            if (max_len == 4) {
                uint32_t v = 0;
                for (size_t i = 0; i < vlen; ++i) {
                    if (val[i] >= '0' && val[i] <= '9') v = v * 10u + static_cast<uint32_t>(val[i] - '0');
                }
                std::memcpy(arg_ptr, &v, 4);
                return 1;
            }
            const size_t copy = vlen < static_cast<size_t>(max_len - 1) ? vlen : static_cast<size_t>(max_len - 1);
            std::memcpy(arg_ptr, val, copy);
            static_cast<char *>(arg_ptr)[copy] = '\0';
            return 1;
        }
    }
    return 0;
}

void *kpi_IOMallocData(uint64_t size) {
    const size_t words = (static_cast<size_t>(size) + 7u) / 8u;
    assert(g_alloc_pos + words <= sizeof(g_alloc_buf) / sizeof(g_alloc_buf[0]));
    void *p = &g_alloc_buf[g_alloc_pos];
    std::memset(p, 0, words * 8u);
    g_alloc_pos += words;
    return p;
}

static uint64_t g_fake_kext_lock_storage = 0;
IORecursiveLock *kpi_OSKext_sKextLock = reinterpret_cast<IORecursiveLock *>(&g_fake_kext_lock_storage);
void kpi_IORecursiveLockLock(IORecursiveLock *lock) {
    assert(lock == kpi_OSKext_sKextLock);
    ++g_kext_lock_depth;
    g_lock_events.emplace_back("lock");
}
void kpi_IORecursiveLockUnlock(IORecursiveLock *lock) {
    assert(lock == kpi_OSKext_sKextLock);
    assert(g_kext_lock_depth > 0);
    --g_kext_lock_depth;
    g_lock_events.emplace_back("unlock");
}
void *kpi_OSMetaClass_preModLoad_raw(const char *) {
    assert(g_kext_lock_depth == 1);
    g_lock_events.emplace_back("preModLoad_raw");
    if (g_fail_premodload) return nullptr;
    static uint64_t tok = 1;
    return &tok;
}
int kpi_OSMetaClass_postModLoad_raw(void *handle) {
    if (handle) assert(g_kext_lock_depth == 1);
    g_lock_events.emplace_back("postModLoad_raw");
    return g_postmodload_rc;
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, uint32_t) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
int kpi_OSKextLoadKextWithIdentifier(const char *) { return 0; }
IOService *kpi_IOService_getResourceService() {
    static uint64_t res[4] = {};
    return reinterpret_cast<IOService *>(res);
}
bool kpi_IOService_init(IOService *, OSDictionary *) { return true; }
bool kpi_IOService_attach(IOService *, IOService *) { return true; }
void kpi_IORegistryEntry_setName(void *, const char *, const IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) { return true; }
void kpi_IOService_registerService(IOService *svc, uint32_t) {
    ++g_register_calls;
    g_registered_svc = svc;
}
void *kpi_IOCreateThread(void (*fn)(void *), void *arg) {
    if (fn) fn(arg);
    return reinterpret_cast<void *>(1);
}
void kpi_aes_ctor(void *, const OSMetaClass *) {}
bool kpi_aes_start(void *svc, IOService *) { g_registered_svc = svc;
    ++g_start_calls;
    return true;
}
void kpi_aes_completeAESQuantum(void *, void *cmd) {
    ++g_complete_calls;
    g_last_completed_cmd = cmd;
}

uint64_t kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *md, uint64_t off, void *buf, uint64_t len) {
    auto *f = reinterpret_cast<FakeMD *>(md);
    if (!f || off >= f->len) return 0;
    const uint64_t avail = f->len - off;
    const uint64_t n = len < avail ? len : avail;
    std::memcpy(buf, f->buf + off, static_cast<size_t>(n));
    return n;
}

uint64_t kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *md, uint64_t off, const void *buf, uint64_t len) {
    auto *f = reinterpret_cast<FakeMD *>(md);
    if (!f || off >= f->len) return 0;
    const uint64_t avail = f->len - off;
    const uint64_t n = len < avail ? len : avail;
    std::memcpy(f->buf + off, buf, static_cast<size_t>(n));
    return n;
}

}  // extern "C"

namespace {

void test_nist_fips197_ecb() {
    /* FIPS-197 Appendix C.1 AES-128 */
    const uint8_t k128[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                            0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    const uint8_t ct128[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                               0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    uint8_t out[16] = {}, dec[16] = {};
    assert(ravyn::aes::crypt_ecb(k128, 128, true, pt, out, 16));
    assert(std::memcmp(out, ct128, 16) == 0);
    assert(ravyn::aes::crypt_ecb(k128, 128, false, out, dec, 16));
    assert(std::memcmp(dec, pt, 16) == 0);
    ravyn::aes::aes128_decrypt_block(k128, ct128, dec);
    assert(std::memcmp(dec, pt, 16) == 0);

    /* FIPS-197 Appendix C.2 AES-192 */
    const uint8_t k192[24] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
                              0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17};
    const uint8_t ct192[16] = {0xdd, 0xa9, 0x7c, 0xa4, 0x86, 0x4c, 0xdf, 0xe0,
                               0x6e, 0xaf, 0x70, 0xa0, 0xec, 0x0d, 0x71, 0x91};
    assert(ravyn::aes::crypt_ecb(k192, 192, true, pt, out, 16));
    assert(std::memcmp(out, ct192, 16) == 0);
    assert(ravyn::aes::crypt_ecb(k192, 192, false, ct192, dec, 16));
    assert(std::memcmp(dec, pt, 16) == 0);

    /* FIPS-197 Appendix C.3 AES-256 */
    const uint8_t k256[32] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
                              0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                              0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
    const uint8_t ct256[16] = {0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf,
                               0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89};
    assert(ravyn::aes::crypt_ecb(k256, 256, true, pt, out, 16));
    assert(std::memcmp(out, ct256, 16) == 0);
    assert(ravyn::aes::crypt_ecb(k256, 256, false, ct256, dec, 16));
    assert(std::memcmp(dec, pt, 16) == 0);
}

void test_nist_sp800_38a_cbc_ctr() {
    /* SP 800-38A F.2.1 CBC-AES128.Encrypt */
    const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                             0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    const uint8_t iv0[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                             0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    const uint8_t pt[64] = {
        0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
        0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
        0x30, 0xc8, 0x1c, 0x46, 0xa3, 0x5c, 0xe4, 0x11, 0xe5, 0xfb, 0xc1, 0x19, 0x1a, 0x0a, 0x52, 0xef,
        0xf6, 0x9f, 0x24, 0x45, 0xdf, 0x4f, 0x9b, 0x17, 0xad, 0x2b, 0x41, 0x7b, 0xe6, 0x6c, 0x37, 0x10,
    };
    const uint8_t ct[64] = {
        0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46, 0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d,
        0x50, 0x86, 0xcb, 0x9b, 0x50, 0x72, 0x19, 0xee, 0x95, 0xdb, 0x11, 0x3a, 0x91, 0x76, 0x78, 0xb2,
        0x73, 0xbe, 0xd6, 0xb8, 0xe3, 0xc1, 0x74, 0x3b, 0x71, 0x16, 0xe6, 0x9e, 0x22, 0x22, 0x95, 0x16,
        0x3f, 0xf1, 0xca, 0xa1, 0x68, 0x1f, 0xac, 0x09, 0x12, 0x0e, 0xca, 0x30, 0x75, 0x86, 0xe1, 0xa7,
    };
    uint8_t iv[16], out[64] = {}, dec[64] = {};
    std::memcpy(iv, iv0, 16);
    assert(ravyn::aes::crypt_cbc(key, 128, true, iv, pt, out, 64));
    assert(std::memcmp(out, ct, 64) == 0);
    assert(std::memcmp(iv, ct + 48, 16) == 0);

    std::memcpy(iv, iv0, 16);
    assert(ravyn::aes::crypt_cbc(key, 128, false, iv, out, dec, 64));
    assert(std::memcmp(dec, pt, 64) == 0);

    /* SP 800-38A F.5.1 CTR-AES128.Encrypt */
    const uint8_t ctr0[16] = {0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
                              0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff};
    const uint8_t ctr_ct[64] = {
        0x87, 0x4d, 0x61, 0x91, 0xb6, 0x20, 0xe3, 0x26, 0x1b, 0xef, 0x68, 0x64, 0x99, 0x0d, 0xb6, 0xce,
        0x98, 0x06, 0xf6, 0x6b, 0x79, 0x70, 0xfd, 0xff, 0x86, 0x17, 0x18, 0x7b, 0xb9, 0xff, 0xfd, 0xff,
        0x5a, 0xe4, 0xdf, 0x3e, 0xdb, 0xd5, 0xd3, 0x5e, 0x5b, 0x4f, 0x09, 0x02, 0x0d, 0xb0, 0x3e, 0xab,
        0x1e, 0x03, 0x1d, 0xda, 0x2f, 0xbe, 0x03, 0xd1, 0x79, 0x21, 0x70, 0xa0, 0xf3, 0x00, 0x9c, 0xee,
    };
    uint8_t ctr[16];
    std::memcpy(ctr, ctr0, 16);
    assert(ravyn::aes::crypt_ctr(key, 128, ctr, pt, out, 64));
    assert(std::memcmp(out, ctr_ct, 64) == 0);
    std::memcpy(ctr, ctr0, 16);
    assert(ravyn::aes::crypt_ctr(key, 128, ctr, out, dec, 64));
    assert(std::memcmp(dec, pt, 64) == 0);

    /* Non-block-aligned CTR length must be rejected (matches IOAESAccelerator contract) */
    std::memcpy(ctr, ctr0, 16);
    assert(!ravyn::aes::crypt_ctr(key, 128, ctr, pt, out, 37));
}

void test_vtable_dispatch_and_uid_key() {
    reset_mocks("");
    ravyn::aes::register_service();
    assert(g_start_calls == 1);
    assert(g_registered_svc != nullptr);
    assert(g_registered_svc != nullptr);

    void **vptr = *reinterpret_cast<void ***>(g_registered_svc);
    using IsKeyFn = bool (*)(void *, uint32_t);
    using OptsFn = uint32_t (*)(void *);
    using ImmFn = IOReturn (*)(void *, void *);
    using QuantFn = IOReturn (*)(void *, void *);
    using DisableFn = IOReturn (*)(void *, uint32_t);

    auto is_key = reinterpret_cast<IsKeyFn>(vptr[kpi::kSlotAesIsKeySupported]);
    auto get_opts = reinterpret_cast<OptsFn>(vptr[kpi::kSlotAesGetSupportedOptions]);
    auto do_imm = reinterpret_cast<ImmFn>(vptr[kpi::kSlotAesPerformImmediateAES]);
    auto do_q = reinterpret_cast<QuantFn>(vptr[kpi::kSlotAesPerformAESQuantum]);
    auto dis_key = reinterpret_cast<DisableFn>(vptr[kpi::kSlotAesDisableHardwareKey]);

    assert(!is_key(g_registered_svc, 0x0u));     // raw key
    assert(!is_key(g_registered_svc, 0x7D0u));   // UID
    assert(!is_key(g_registered_svc, 0x3E8u));  // GID0 not fused on Pi 5
    assert(!is_key(g_registered_svc, 0x3E9u));  // GID1 not fused on Pi 5
    assert(!is_key(g_registered_svc, 0x100u));  // wrapped
    assert((get_opts(g_registered_svc) & 0x7u) != 0u);

    /* UID key AES-256-CBC through performImmediateAES must match crypt_cbc(kAesUidKey, 256) */
    uint8_t pt[48], ct[48] = {}, ref_ct[48] = {}, dec[48] = {};
    uint8_t iv_init[16], iv_work[16], iv_ref[16];
    for (size_t i = 0; i < sizeof(pt); ++i) pt[i] = static_cast<uint8_t>((i * 19u + 7u) & 0xFFu);
    for (size_t i = 0; i < 16; ++i) iv_init[i] = static_cast<uint8_t>(0xA0u + i);

    std::memcpy(iv_ref, iv_init, 16);
    assert(ravyn::aes::crypt_cbc(kpi::kAesUidKey, 256, true, iv_ref, pt, ref_ct, sizeof(pt)));

    FakeMD plain_md{pt, sizeof(pt)};
    FakeMD cipher_md{ct, sizeof(ct)};
    FakeKeyData kd{};
    kd_field<uint32_t>(kd, 0x24) = 0x7D0u;  // kHandleUid

    FakeCmd cmd{};
    std::memcpy(iv_work, iv_init, 16);
    cmd_field<IOMemoryDescriptor *>(cmd, 0x20) = reinterpret_cast<IOMemoryDescriptor *>(&plain_md);
    cmd_field<IOMemoryDescriptor *>(cmd, 0x28) = reinterpret_cast<IOMemoryDescriptor *>(&cipher_md);
    cmd_field<uint64_t>(cmd, 0x30) = sizeof(pt);
    cmd_field<uint8_t *>(cmd, 0x38) = iv_work;
    cmd_field<uint32_t>(cmd, 0x40) = 0u;  // CBC encrypt
    cmd_field<const uint8_t *>(cmd, 0x48) = kd.pad;

    assert(do_imm(g_registered_svc, &cmd) == kIOReturnSuccess);
    assert(std::memcmp(ct, ref_ct, sizeof(pt)) == 0);
    assert(std::memcmp(iv_work, iv_ref, 16) == 0);

    /* Multi-quantum CBC decrypt: 16B + 32B via performAESQuantum */
    FakeMD dec_md{dec, sizeof(dec)};
    FakeCmd qcmd{};
    std::memcpy(iv_work, iv_init, 16);
    cmd_field<IOMemoryDescriptor *>(qcmd, 0x20) = reinterpret_cast<IOMemoryDescriptor *>(&dec_md);
    cmd_field<IOMemoryDescriptor *>(qcmd, 0x28) = reinterpret_cast<IOMemoryDescriptor *>(&cipher_md);
    cmd_field<uint64_t>(qcmd, 0x30) = sizeof(pt);
    cmd_field<uint8_t *>(qcmd, 0x38) = iv_work;
    cmd_field<uint32_t>(qcmd, 0x40) = 1u;  // CBC decrypt
    cmd_field<const uint8_t *>(qcmd, 0x48) = kd.pad;
    cmd_field<uint64_t>(qcmd, 0x68) = 0;    // done = 0
    cmd_field<uint64_t>(qcmd, 0x70) = 16;   // qlen = 16
    assert(do_q(g_registered_svc, &qcmd) == kIOReturnSuccess);
    assert(g_complete_calls == 1);
    assert(g_last_completed_cmd == &qcmd);

    cmd_field<uint64_t>(qcmd, 0x68) = 16;   // done = 16
    cmd_field<uint64_t>(qcmd, 0x70) = 32;   // qlen = 32
    assert(do_q(g_registered_svc, &qcmd) == kIOReturnSuccess);
    assert(g_complete_calls == 2);
    assert(std::memcmp(dec, pt, sizeof(pt)) == 0);

    /* Error paths: op=6 (unimplemented), bad length, wrapped key */
    cmd_field<uint32_t>(cmd, 0x40) = 6u;
    assert(do_imm(g_registered_svc, &cmd) == static_cast<IOReturn>(0xe00002c7u));
    cmd_field<uint32_t>(cmd, 0x40) = 0u;
    cmd_field<uint64_t>(cmd, 0x30) = 15;
    assert(do_imm(g_registered_svc, &cmd) == kIOReturnBadArgument);
    cmd_field<uint64_t>(cmd, 0x30) = 16;
    /* Bit 31 marks a wrapped key; test both a wrapped UID handle and an unknown handle. */
    kd_field<uint32_t>(kd, 0x24) = 0x80000000u | 0x7D0u;
    assert(do_imm(g_registered_svc, &cmd) == static_cast<IOReturn>(0xe00002c7u));
    kd_field<uint32_t>(kd, 0x24) = 0x100u;
    assert(do_imm(g_registered_svc, &cmd) == static_cast<IOReturn>(0xe00002c7u));

    /* Note 3: null-IV CBC and CTR in performAESQuantum must fail upfront at done=0 without writing output. */
    kd_field<uint32_t>(kd, 0x24) = 0x7D0u;
    for (uint32_t op : {0u, 1u, 4u, 5u}) {
        uint8_t sentinel[48];
        std::memset(sentinel, 0xA5, sizeof(sentinel));
        uint8_t out_buf[48];
        std::memcpy(out_buf, sentinel, sizeof(out_buf));
        FakeMD src_md{pt, sizeof(pt)};
        FakeMD dst_md{out_buf, sizeof(out_buf)};
        FakeCmd ncmd{};
        cmd_field<IOMemoryDescriptor *>(ncmd, 0x18) =
            reinterpret_cast<IOMemoryDescriptor *>((op & 1u) == 0u ? &src_md : &dst_md);
        cmd_field<IOMemoryDescriptor *>(ncmd, 0x28) =
            reinterpret_cast<IOMemoryDescriptor *>((op & 1u) == 0u ? &dst_md : &src_md);
        cmd_field<uint64_t>(ncmd, 0x30) = sizeof(pt);
        cmd_field<uint8_t *>(ncmd, 0x38) = nullptr;  // null IV
        cmd_field<uint32_t>(ncmd, 0x40) = op;
        cmd_field<const uint8_t *>(ncmd, 0x48) = kd.pad;
        cmd_field<uint64_t>(ncmd, 0x68) = 0;   // done = 0 (first quantum)
        cmd_field<uint64_t>(ncmd, 0x70) = 16;  // qlen = 16
        assert(do_q(g_registered_svc, &ncmd) == kIOReturnSuccess);
        assert(cmd_field<uint32_t>(ncmd, 0x78) == static_cast<uint32_t>(kIOReturnBadArgument));
        assert(std::memcmp(out_buf, sentinel, sizeof(out_buf)) == 0);
    }

    /* Disable UID key -> further UID requests rejected with kIOReturnNotPermitted */
    assert(dis_key(g_registered_svc, 0x7D0u) == kIOReturnSuccess);
    assert(!is_key(g_registered_svc, 0x7D0u));
    kd_field<uint32_t>(kd, 0x24) = 0x7D0u;
    assert(do_imm(g_registered_svc, &cmd) == static_cast<IOReturn>(0xe00002e2u));
}

void test_dump_uid_cbc_for_python() {
    uint8_t pt[48], iv[16], ct[48];
    for (size_t i = 0; i < sizeof(pt); ++i) pt[i] = static_cast<uint8_t>(i);
    for (size_t i = 0; i < 16; ++i) iv[i] = static_cast<uint8_t>(i);
    assert(ravyn::aes::crypt_cbc(kpi::kAesUidKey, 256, true, iv, pt, ct, sizeof(pt)));
    for (uint8_t b : ct) std::printf("%02x", b);
    std::printf("\n");
}

void test_disable_boot_arg() {
    reset_mocks("malum_aes=0");
    ravyn::aes::register_service();
    assert(g_start_calls == 0);
    assert(g_register_calls == 0);
}

void test_metaclass_failure() {
    reset_mocks();
    g_fail_premodload = true;
    assert(!ravyn::aes::register_service());
    assert(g_start_calls == 0 && g_register_calls == 0);
    assert(g_kext_lock_depth == 0);

    reset_mocks();
    g_postmodload_rc = -1;
    assert(!ravyn::aes::register_service());
    assert(g_start_calls == 0 && g_register_calls == 0);
    assert(g_kext_lock_depth == 0);
}

void test_osmetaclass_lock_order() {
    /* 1. preModLoad_raw failure must still unlock OSKext::sKextLock */
    reset_mocks();
    g_fail_premodload = true;
    assert(!ravyn::aes::register_service());
    assert(g_kext_lock_depth == 0);
    assert((g_lock_events == std::vector<std::string>{"lock", "preModLoad_raw", "unlock"}));

    /* 2. postModLoad_raw error must still unlock OSKext::sKextLock after postModLoad_raw */
    reset_mocks();
    g_postmodload_rc = -1;
    assert(!ravyn::aes::register_service());
    assert(g_kext_lock_depth == 0);
    assert((g_lock_events == std::vector<std::string>{"lock", "preModLoad_raw", "postModLoad_raw", "unlock"}));

    /* 3. Direct postModLoad(nullptr) must not spuriously unlock OSKext::sKextLock */
    reset_mocks();
    assert(kpi_OSMetaClass_postModLoad(nullptr) == 0);
    assert(g_kext_lock_depth == 0);
    assert((g_lock_events == std::vector<std::string>{"postModLoad_raw"}));

    /* 4. Normal Stage 0b aes::register_service() holds sKextLock across preModLoad..postModLoad */
    reset_mocks();
    assert(ravyn::aes::register_service());
    assert(g_kext_lock_depth == 0);
    assert((g_lock_events == std::vector<std::string>{"lock", "preModLoad_raw", "postModLoad_raw", "unlock"}));
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const std::string mode = argv[1];
    if (mode == "nist_ecb") {
        test_nist_fips197_ecb();
    } else if (mode == "nist_cbc_ctr") {
        test_nist_sp800_38a_cbc_ctr();
    } else if (mode == "vtable_uid") {
        test_vtable_dispatch_and_uid_key();
    } else if (mode == "dump_uid_cbc") {
        test_dump_uid_cbc_for_python();
    } else if (mode == "disable_boot_arg") {
        test_disable_boot_arg();
    } else if (mode == "metaclass_failure") {
        test_metaclass_failure();
    } else if (mode == "osmetaclass_lock_order") {
        test_osmetaclass_lock_order();
    } else {
        std::fprintf(stderr, "unknown mode: %s\n", argv[1]);
        return 2;
    }
    return 0;
}
