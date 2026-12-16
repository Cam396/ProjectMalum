// SPDX-License-Identifier: MIT
// Host unit tests for V3D kernel helpers and MIT-clean userspace GPU helpers.
// Kernel helper test cases adapted from Pectin by Cosmo (github.com/Cosmo/pectin), used with permission.

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

#include "gpu/address_index.hpp"
#include "gpu/completion.hpp"
#include "gpu/conversion.hpp"
#include "gpu/diagnostics.hpp"
#include "gpu/display_mapping.hpp"
#include "gpu/page_arena.hpp"
#include "gpu/page_table.hpp"
#include "gpu/recovery.hpp"
#include "gpu/submission.hpp"
#include "metal/pixels.h"
#include "v3d/grid.h"
#include "v3d/stage_damage.h"

using namespace ravyn;
using namespace ravyn::v3d;

static void test_diagnostics() {
    using namespace ravyn::v3d::diagnostics;
    for (unsigned fail = 0; fail <= 9; ++fail) {
        unsigned calls = 0, stamps = 0;
        auto submit = [&](uint64_t *dt) {
            assert((dt != nullptr) == (calls == 0));
            if (dt) *dt = 31;
            return calls++ != fail;
        };
        auto clock = [&] { return ++stamps * 32u; };
        auto t = measure(submit, clock, true);
        assert(t.started == (fail > 0) && t.complete == (fail == 9));
        assert(t.first_us == 31 && t.series_us == (fail ? 32 : 0));
        assert(calls == (fail < 9 ? fail + 1 : 9) && stamps == (fail ? 2 : 0));
        auto zero = [](uint64_t *) { return true; };
        assert(!measure(zero, clock, true).started);
        assert(measure(zero, clock, false).complete);
    }

    static uint32_t src[copy::pixels], dst[copy::pixels];
    copy::prepare(src, dst);
    assert(src[0] == 0xff000000u && dst[0] == 0xdeadbeefu);
    std::memcpy(dst, src, sizeof(src));
    assert(copy::mismatches(src, dst) == 0);
    ++dst[1];
    ++dst[copy::pixels - 1];
    assert(copy::mismatches(src, dst) == 2);
    constexpr auto job = copy::request(0x10000, 0x20000);
    constexpr uint32_t expected_tfu[] = {0x650000,   65536,     1024, 0, 0, 131072,
                                         0x03000400, 0x4000000, 0,    0, 0, 0};
    assert(std::memcmp(expected_tfu, &job, sizeof(job)) == 0);
    static_assert(copy::megabytes_per_second(1024) == 49152);

    uint64_t program[compute::words]{};
    compute::prepare(program);
    const uint64_t banks[] = {0x5400008005083001ull, 0x5400018405187105ull, 0x540002880528b209ull,
                              0x5400038c0538f30dull};
    for (unsigned i = 0; i < 512; ++i)
        assert(program[i] == banks[i % 4]);
    for (unsigned i = 512; i < 518; ++i)
        assert(program[i] == (i < 514 ? 0x38200000bb03f000ull : 0x38000000bb03f000ull));
    static_assert(compute::request(5, 0, 0).cfg[4] == 16383);
    static_assert(compute::rate(32768, 16, 800000000).measured == 655);
    static_assert(compute::rate(32768, 16, 800000000).peak == 1024);
    static_assert(!compute::rate(1, 16, 800000000).plausible());
    static_assert(compute::rate(1, 16, 0).plausible());
}

static void test_page_arena_and_table() {
    using Arena = PageArena<1u << 20, 64>;
    PageRange holes[64]{};
    Arena arena{};
    arena.reset(holes);

    auto a = arena.take(1);
    auto b = arena.take(17);
    auto c = arena.take(16);
    assert(a.first == Arena::base && a.count() == 16);
    assert(b.first == a.end && b.count() == 32);
    assert(c.first == b.end && c.count() == 16);

    arena.give(b);
    assert(arena.used == 1);
    auto b1 = arena.take(16);
    assert(b1.first == b.first && b1.count() == 16);
    arena.give(b1);
    arena.give(c);
    assert(arena.used == 0 && arena.frontier == a.end);
    arena.give(a);
    assert(arena.used == 0 && arena.frontier == Arena::base);
    assert(arena.take(0).count() == 0);

    uint32_t values[] = {99, 0, 0, 0, 77};
    PageTable table{values};
    const PageRange span{1, 4};
    const auto untouched = [&] {
        assert(values[0] == 99 && !values[1] && !values[2] && !values[3] && values[4] == 77);
    };
    const auto empty = [](uint64_t) -> PhysicalRun {
        assert(false);
        return {};
    };
    assert(!table.populate(span, 0, empty));
    assert(!table.populate(span, 12289, empty));
    assert(!table.populate({}, 4096, empty));
    untouched();

    assert(table.populate(span, 8193, [](uint64_t at) -> PhysicalRun {
        if (at == 0) return {0x4000, 1024};
        if (at == 1024) return {0x4400, 7168};
        return {PageTable::limit - 4096, 4096};
    }));
    assert(values[1] == 0x30000004u && values[2] == 0x30000005u && values[3] == 0x30ffffffu);
    table.clear(1, 3);
    untouched();

    assert(!table.populate(span, 4096,
                           [](uint64_t at) -> PhysicalRun { return {at ? 0x20800u : 0x10000u, 2048}; }));
    untouched();
}

static void test_address_index_and_spans() {
    using Arena = PageArena<1u << 20, 64>;
    static AddressIndex<Arena, 8192> index{};
    struct MockBo {
        bool used;
        uint32_t gpu_va;
        uint64_t size_bytes;
    };
    MockBo bos[4]{};
    const PageRange r{Arena::base, Arena::base + 32};
    bos[2] = {true, r.first * 4096u, 10000u};
    index.assign(r, 2);
    assert(index.resolve(bos, bos[2].gpu_va, 10000u) == &bos[2]);
    assert(index.resolve(bos, bos[2].gpu_va + 9999u, 1u) == &bos[2]);
    assert(index.resolve(bos, bos[2].gpu_va, 10001u) == nullptr);
    assert(index.resolve(bos, 0, 4) == nullptr);
    index.retire(r);
    assert(index.resolve(bos, bos[2].gpu_va, 4) == nullptr);

    PectinClJob cl{};
    auto has_all = [](uint64_t, uint64_t) { return true; };
    assert(!command_spans(cl, has_all));
    cl.rcl_start = 0x1000;
    cl.rcl_end = 0x1040;
    assert(command_spans(cl, has_all));
    cl.bcl_start = 0x2000;
    cl.bcl_end = 0x1ff0;
    assert(!command_spans(cl, has_all));
    cl.bcl_end = 0x2080;
    cl.qma = 0x3000;
    cl.qms = 0x1000;
    assert(command_spans(cl, has_all));
    assert(!command_spans(cl, [](uint64_t a, uint64_t) { return a != 0x3000; }));
}

static void test_completion_and_recovery() {
    CompletionHistory<4> hist{};
    assert(hist.result(0) == JobOutcome::Succeeded);
    assert(hist.result(1) == JobOutcome::Pending);
    hist.retire(1, true, false);
    hist.retire(2, false, false);
    hist.retire(3, false, true);
    hist.retire(4, true, false);
    assert(hist.result(1) == JobOutcome::Succeeded);
    assert(hist.result(2) == JobOutcome::Failed);
    assert(hist.result(3) == JobOutcome::Cancelled);
    assert(hist.result(4) == JobOutcome::Succeeded);
    assert(hist.result(5) == JobOutcome::Pending);
    // Overflow exception ring to verify expiration
    hist.retire(5, false, false);
    hist.retire(6, false, false);
    hist.retire(7, false, false);
    assert(hist.result(2) == JobOutcome::Expired);
    assert(hist.result(7) == JobOutcome::Failed);

    MappingChanges mc{};
    assert(mc.idle());
    unsigned flushes = 0;
    assert(mc.synchronize([&] {
        ++flushes;
        return true;
    }));
    assert(flushes == 0);
    mc.publish();
    assert(!mc.idle());
    assert(!mc.synchronize([&] {
        ++flushes;
        return false;
    }));
    assert(flushes == 1 && !mc.idle());
    assert(mc.synchronize([&] {
        ++flushes;
        return true;
    }));
    assert(flushes == 2 && mc.idle());

    Recovery rec{};
    uint64_t now = 100;
    assert(!rec.attempt([] { return false; }, [] { return true; }, [&] { return now; }));
    assert(rec.blocked() && rec.failed == 1 && rec.completed == 0);
    assert(!rec.ready([&] { return now + 500; }, [] { return true; }));
    assert(rec.ready([&] { return now + 1000000; }, [] { return true; }));
    assert(rec.attempt([] { return true; }, [] { return true; }, [&] { return now + 2000000; }));
    assert(!rec.blocked() && rec.completed == 1);

    TileReserve pool{TileReserve::State::Free, 0x100000, 0x200000};
    TileOverflow ov{};
    assert(ov.borrow(pool));
    assert(pool.state == TileReserve::State::InUse && ov.regions() == 1);
    ov.handles[0] = 42;
    ov.count = 1;
    unsigned freed = 0;
    assert(ov.retire(pool, false, [&](uint32_t *, unsigned n) { freed += n; }) == 1);
    assert(pool.state == TileReserve::State::Quarantined && freed == 0 && ov.count == 0);
}

static void test_display_conversion_and_submission() {
    DisplayMapping dm{};
    BoCreateResult out{};
    struct FakeBo {
        uint32_t handle, gpu_va;
        uint64_t size_bytes;
    };
    FakeBo fb{7, 0x02000000u, 0x800000u};
    unsigned map_calls = 0;
    assert(dm.resolve(0x10000000ULL, 0x400000u, out, [&](uint64_t, size_t) {
        ++map_calls;
        return &fb;
    }));
    assert(map_calls == 1 && out.handle == 7 && dm.owns(7) && dm.contains(0x02001000u));
    assert(dm.resolve(0x10000000ULL, 0x400000u, out, [&](uint64_t, size_t) {
        ++map_calls;
        return &fb;
    }));
    assert(map_calls == 1);

    static_assert(needs_conversion(kScanoutRgbaHalf));
    static_assert(!needs_conversion(kScanoutBgra));
    struct ConvBo {
        bool used;
        void *scanout_source;
        uintptr_t owner;
        uint32_t scanout_pitch;
        uint64_t size_bytes;
    };
    int surf = 0;
    ConvBo tbl[2] = {
        {true, &surf, 11, 128, 128 * 16},
        {true, &surf, 11, 256, 256 * 32},
    };
    assert(find_conversion(tbl, 2, &surf, 11, 64, 32) == &tbl[1]);
    assert(find_conversion(tbl, 2, &surf, 12, 64, 32) == nullptr);

    const uint32_t a[] = {1, 2, 3};
    const uint32_t b[] = {4, 5};
    const uint32_t c[] = {3, 6};
    assert(pectin_disjoint_jobs(a, 3, b, 2) == 1);
    assert(pectin_disjoint_jobs(a, 3, c, 2) == 0);
    assert(pectin_disjoint_jobs(a, 0, b, 2) == 0);

    using namespace ravyn::v3d_svc;
    assert(completion(V2Result::kOk) == kIOReturnSuccess);
    assert(completion(V2Result::kQueueFull) == kIOReturnBusy);
    assert(completion(V2Result::kOffline) == kIOReturnNotReady);
    assert(completion(V2Result::kBadArgs) == kIOReturnBadArgument);

    ravyn::IOExternalMethodArguments args{};
    uint64_t sout[3]{};
    args.scalarOutput = sout;
    args.scalarOutputCount = 3;
    assert(publish_buffer(args, kIOReturnNoMemory, [](BoCreateResult &r) {
               r = {9, 0x01000000u, 0x10000u};
               return true;
           }) == kIOReturnSuccess);
    assert(sout[0] == 9 && sout[1] == 0x01000000u && sout[2] == 0x10000u);
}

static void test_userspace_helpers() {
    // grid.h
    PectinGrid g = pectin_grid(60, 34, 512);
    assert(g.width >= 1 && g.height >= g.width);
    assert(g.columns <= 255 && g.rows <= 255 && g.columns * g.rows <= 512);
    assert(g.columns * g.width >= 60 && g.rows * g.height >= 34);

    // pixels.h
    assert(pectin_bpp(80) == 4 && pectin_bpp(115) == 8 && pectin_bpp(10) == 1);
    assert(pectin_can_read(80) && pectin_can_read(115));
    assert(pectin_half_byte(0x0000) == 0 && pectin_half_byte(0x3c00) == 255);
    assert(pectin_half_byte(pectin_byte_half(128)) == 128);
    assert(pectin_swap_rb(0x11223344u) == 0x11443322u);

    uint8_t row[16]{};
    pectin_write(row, 0, 80, 0xff112233u);
    assert(pectin_read(row, 0, 80) == 0xff112233u);
    pectin_write(row, 0, 115, 0xff804020u);
    assert(pectin_read(row, 0, 115) == 0xff804020u);

    // stage_damage.h
    int rects[RV_SD_MAX_RECTS][4]{};
    assert(rv_sd_take(101, 1920, 1080, 1, 1, rects) == -1);
    rv_sd_region(101, 1920, 1080, 10, 10, 100, 50);
    const float tri[6] = {200.0f, 10.0f, 220.0f, 10.0f, 210.0f, 30.0f};
    rv_sd_draw(101, 1920, 1080, tri, 2, nullptr, 3, 0, 0, 0, 1920, 1080);
    int n = rv_sd_take(101, 1920, 1080, 1, 0, rects);
    assert(n == 1 && rects[0][0] == 0 && rects[0][1] == 0 && rects[0][2] == 256 && rects[0][3] == 64);
    rv_sd_break(101);
    assert(rv_sd_take(101, 1920, 1080, 1, 0, rects) == -1);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const std::string tc = argv[1];
    if (tc == "diagnostics")
        test_diagnostics();
    else if (tc == "page_arena_and_table")
        test_page_arena_and_table();
    else if (tc == "address_index_and_spans")
        test_address_index_and_spans();
    else if (tc == "completion_and_recovery")
        test_completion_and_recovery();
    else if (tc == "display_conversion_and_submission")
        test_display_conversion_and_submission();
    else if (tc == "userspace_helpers")
        test_userspace_helpers();
    else
        return 2;
    return 0;
}
