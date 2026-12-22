// SPDX-License-Identifier: MIT
/* Host test: the NVMe driver reads the rest of an answer only after a barrier that follows the read of its
 * phase bit. It compiles the driver's own submit_sync_cmd (cut out of the .cpp file by test_nvme_sync.py).
 * The CPU may do two reads in either order, so the model shows the old command id and result until there has
 * been a barrier after a read that saw the new phase bit. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct NvmeSqe {
    uint16_t cid;
};
constexpr uint32_t kDepth = 4u;

bool g_phase_seen;
struct Status {
    uint16_t value;
    operator uint16_t() const volatile {
        if (value & 1u) g_phase_seen = true;
        return value;
    }
};
struct NvmeCqe {
    uint32_t dw0;
    uint16_t cid;
    Status status;
};

NvmeSqe g_sq[kDepth];
NvmeCqe g_cq[kDepth], g_written; /* g_written: what the controller wrote */
bool g_answers = true;

template <typename T> struct Region {
    T *p;
    template <typename U> U *as() { return p; }
};
struct QueuePair {
    Region<NvmeSqe> sq_dma;
    Region<NvmeCqe> cq_dma;
    uint32_t depth;
    uint16_t sq_tail, cq_head, next_cid;
    uint8_t cq_phase;
};
struct NvmeDriver {
    uint32_t io_errors;
    bool needs_reset;
};

void mem_copy(void *to, const void *from, size_t n) {
    std::memcpy(to, from, n);
}
void ring_sq_doorbell(NvmeDriver &, QueuePair &q) {
    if (!g_answers) return;
    g_phase_seen = false;
    g_written = {0x1234u, g_sq[(q.sq_tail + kDepth - 1u) % kDepth].cid, {1u}};
    g_cq[q.cq_head].status.value = 1u;
}
void ring_cq_doorbell(NvmeDriver &, QueuePair &) {}

QueuePair g_q;
namespace platform {
void dsb_st() {}
void dsb_ld() {
    if (!g_phase_seen) return;
    g_cq[g_q.cq_head].dw0 = g_written.dw0;
    g_cq[g_q.cq_head].cid = g_written.cid;
}
template <typename P> bool wait_us_until(uint64_t, uint32_t, P &&done) {
    return done();
}
} // namespace platform

#include "nvme_sync.inc"

} // namespace

int main() {
    NvmeDriver d{};
    g_q = {{g_sq}, {g_cq}, kDepth, 0u, 0u, 7u, 1u};
    uint32_t dw0 = 0u;
    CHECK(submit_sync_cmd(d, g_q, {}, 1000u, &dw0));
    CHECK(dw0 == 0x1234u && !d.needs_reset && d.io_errors == 0u && g_q.cq_head == 1u);
    g_answers = false;
    CHECK(!submit_sync_cmd(d, g_q, {}, 1000u) && d.needs_reset && d.io_errors == 1u);
    if (g_failures) return 1;
    std::puts("nvme answer: OK");
    return 0;
}
