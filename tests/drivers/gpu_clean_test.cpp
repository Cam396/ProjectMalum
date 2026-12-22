// The range a MALUM_SYNC_BUFFER request names, against a byte by byte reference.
#include "v3d_jobs.h"
#include <cstdio>
#include <cstdlib>
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                     \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

int main() {
    constexpr uint64_t va = 0x40000, size = 1024;
    uint64_t first = 0, count = 0;
    for (uint64_t at = 0; at <= size + 2; ++at)
        for (uint64_t n = 0; n <= size + 2; ++n) {
            const bool inside = n && at + n <= size;
            CHECK(bool(malum_sync_range(va, size, va + at, n, &first, &count)) == inside);
            if (!inside) continue;
            CHECK(first % MALUM_CACHE_LINE == 0 && count % MALUM_CACHE_LINE == 0 && first + count <= size);
            // outwards to whole lines, and no further
            CHECK(first <= at && at - first < MALUM_CACHE_LINE);
            CHECK(first + count >= at + n && first + count - (at + n) < MALUM_CACHE_LINE);
        }
    // sums that wrap, and places outside
    CHECK(!malum_sync_range(va, size, va - 1, 1, &first, &count));
    CHECK(!malum_sync_range(va, size, 0, 64, &first, &count));
    CHECK(!malum_sync_range(va, size, va + 64, UINT64_MAX, &first, &count));
    CHECK(!malum_sync_range(va, size, va + 64, UINT64_MAX - 63, &first, &count));
    CHECK(!malum_sync_range(va, size, UINT64_MAX, 1, &first, &count));
    CHECK(!malum_sync_range(va, size, UINT64_MAX, UINT64_MAX, &first, &count));
    CHECK(!malum_sync_range(va, size, va + size, 1, &first, &count));
    // a buffer that does not end on a line: never past its end
    CHECK(malum_sync_range(va, 100, va + 90, 10, &first, &count) && first == 64 && count == 36);
    // a mark in a handle leaves the number readable
    CHECK(((1234u | MALUM_JOB_READS) & ~MALUM_JOB_READS) == 1234u &&
          (MALUM_JOB_MARKS_READS & MALUM_JOB_CACHE_SYNC) == 0);
    std::puts("cleaning ranges: PASS");
}
