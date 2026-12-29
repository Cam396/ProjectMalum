// SPDX-License-Identifier: MIT
/* Host test: MaliScheduler<Model, N> + TilerHeapPool<MockAlloc> against a hostile multi-slot model GPU.
 *
 * Verifies:
 *   - Hardware AS/CSG isolation across 1-slot and multi-slot configurations (no cross-client memory access,
 *     no stale TLB/cache access after revoke/evict).
 *   - Unforgeable completion (a shader writing its fence page early is caught by MCU rb_out->extract).
 *   - Multi-slot concurrent execution (slow/hung client on slot 1 does NOT block WindowServer on slot 0).
 *   - LRU slot eviction + high-priority slot preservation when active clients exceed hardware slots.
 *   - Level-1 per-slot containment (Fault / PageFault / TimedOut tears down ONLY the offending slot;
 *     PageFault unloads AS before stopping CSG).
 *   - Live CS_TILER_OOM growth (valid -> grows & continues; invalid -> contained as Fault).
 *   - Level-2 GPU reset & FW reload (recovers stuck CSG / stuck AS / GpuFault and restores full service;
 *     if reset itself fails, latches lost() and keeps unreleased memory quarantined via DeviceDone).
 *   - TilerHeapPool create/link/grow/exhaust/invalid/destroy/rollback/DeviceDone invariants.
 */

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_heap.hpp"
#include "rk3588_mali_queue.hpp"

using namespace malum;
using namespace malum::rk3588_mali;

namespace {

std::atomic<int> g_failures{0};
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            g_failures.fetch_add(1, std::memory_order_relaxed);                                              \
        }                                                                                                    \
    } while (0)

struct Memory {
    std::mutex mu;
    std::map<int, uintptr_t> owner;
    std::map<uint64_t, std::map<uint64_t, int>> tables;
};
Memory g_memory;

enum class Kind : uint64_t {
    Good = 1,
    Endless,
    Faulty,
    PageFaulty,
    FakesItsFence,
    TilerOomValid,
    TilerOomInvalid,
    GpuFaulty,
    Render,
    ShortGood,         /* 3 steps of 10 us, below the 40 us model status interval */
    SlowGood,          /* 15 compute steps (~300 us) */
    SlowCompute,       /* 6 compute steps (~120 us) */
    FragThenCompute,   /* holds Frag on step 0, then requests 0xF (WindowServer inversion repro) */
    MutualHoldFrag,    /* holds Frag on step 0, then requests Compute|Frag (AB-BA deadlock) */
    MutualHoldCompute, /* holds Compute on step 0, then requests Compute|Frag (AB-BA deadlock) */
};

struct ModelSlot {
    bool started = false;
    uint64_t root = 0;
    std::map<uint64_t, int> translations;
    std::set<int> dirty;
    std::vector<std::pair<uintptr_t, Kind>> jobs;
    int steps = 0;
    uint64_t ring_insert = 0;
    uint64_t ring_extract = 0;
    uint64_t job_ring_end = 0;
    uint32_t req_res = 0u;
    uint32_t granted_res = 0u;
    bool oom_raised = false;
    bool oom_handled = false;
};

struct Model {
    bool never_ends = false, never_suspends = false, never_unloads = false, never_flushes = false,
         never_loads = false, never_starts = false, reset_fails = false;
    bool full = false;
    bool clock_stands = false;
    bool single_compute_iter = false;
    bool status_unresponsive = false;
    int iter_owner[4] = {-1, -1, -1, -1}; /* bit 0=Compute, 1=Frag, 2=Tiler, 3=IDVS */
    std::function<void(uint32_t)> on_query, on_wake;
    bool refreshed[7]{}; // ACK recheck observes the same GPU step.

    std::mutex sched_mu;
    std::mutex space_mu;
    std::mutex hw_mu;
    bool space_locked = false;

    ModelSlot slots[7]{};
    std::map<uintptr_t, volatile uint64_t *> fence_of;
    std::map<uintptr_t, uint64_t> suspended_cs_state;
    uint64_t active_cs_state[7]{};

    static constexpr uint32_t kRelaxUs = 20u;
    static constexpr uint32_t kStatusPollIntervalUs = 40u;
    static constexpr uint32_t kMaxResourceWaitUs = 2000u;
    std::atomic<int> starts{0}, resumes{0}, suspends{0}, ends{0}, unloads_before_end{0}, reports{0},
        resets{0}, ooms{0}, status_queries{0};
    std::atomic<uint64_t> time{0};
    std::function<void()> meanwhile;
    std::function<void()> on_report;
    std::function<void(uint32_t)> on_wait_step;

    void release_iters_locked(uint32_t s) {
        for (int b = 0; b < 4; ++b)
            if (iter_owner[b] == static_cast<int>(s)) iter_owner[b] = -1;
        slots[s].req_res = slots[s].granted_res = 0u;
    }

    bool acquire_resources_locked(uint32_t s, uint32_t want) {
        auto &sl = slots[s];
        sl.req_res = want;
        for (int b = 0; b < 4; ++b) {
            const uint32_t bit = 1u << b;
            if ((want & bit) == 0u && iter_owner[b] == static_cast<int>(s)) {
                iter_owner[b] = -1;
                sl.granted_res &= ~bit;
            } else if ((want & bit) != 0u) {
                if (iter_owner[b] < 0) iter_owner[b] = static_cast<int>(s);
                if (iter_owner[b] == static_cast<int>(s)) sl.granted_res |= bit;
            }
        }
        return (want & ~sl.granted_res) == 0u;
    }

    bool any_other_unblocked_locked(uint32_t self) const {
        for (uint32_t i = 0u; i < 7u; ++i) {
            if (i == self || !slots[i].started || slots[i].jobs.empty()) continue;
            if ((slots[i].req_res & ~slots[i].granted_res) == 0u) return true;
        }
        return false;
    }

    bool query_waiting_for_resource(uint32_t s, bool &waiting) {
        refreshed[s] = true;
        if (on_query) on_query(s);
        status_queries.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (status_unresponsive) return false;
        const uint32_t word =
            (slots[s].req_res & kCsStatusReqResourceMask) |
            ((slots[s].granted_res & kCsStatusReqResourceMask) << kCsStatusGrantedResourceShift);
        waiting = cs_waiting_for_resource(word);
        return true;
    }

    void use_locked(int page, uintptr_t client) {
        std::lock_guard<std::mutex> g(g_memory.mu);
        if (g_memory.owner[page] != client) {
            std::fprintf(stderr, "client %lu's job reached page %d of %lu [%s]\n", (unsigned long)client,
                         page, (unsigned long)g_memory.owner[page], g_case);
            g_failures.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void write_back_slot_locked(ModelSlot &sl) {
        std::lock_guard<std::mutex> g(g_memory.mu);
        for (const int page : sl.dirty) {
            CHECK(g_memory.owner[page] != 0u);
        }
        sl.dirty.clear();
    }

    void step_slot(uint32_t s) {
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        if (!sl.started || sl.jobs.empty()) {
            time.fetch_add(20, std::memory_order_relaxed);
            return;
        }
        const Kind kind = sl.jobs.front().second;
        if (single_compute_iter && kind != Kind::PageFaulty && kind != Kind::Faulty &&
            kind != Kind::GpuFaulty) {
            uint32_t want = kind == Kind::Render ? 0xfu : 0x1u;
            if (kind == Kind::FragThenCompute)
                want = (sl.steps == 0) ? 0x2u : 0xFu;
            else if (kind == Kind::MutualHoldFrag)
                want = (sl.steps == 0) ? 0x2u : 0x3u;
            else if (kind == Kind::MutualHoldCompute)
                want = (sl.steps == 0) ? 0x1u : 0x3u;
            if (!acquire_resources_locked(s, want)) {
                /* Only advance simulated time if no other job can progress (mutual deadlock). */
                if (!any_other_unblocked_locked(s)) time.fetch_add(20, std::memory_order_relaxed);
                return;
            }
        }
        time.fetch_add(kind == Kind::ShortGood ? 10 : 20, std::memory_order_relaxed);
        const uintptr_t client = sl.jobs.front().first;
        if (sl.root != 0u) {
            std::lock_guard<std::mutex> mg(g_memory.mu);
            for (const auto &[va, page] : g_memory.tables[sl.root])
                sl.translations.emplace(va, page);
        }
        for (const auto &[va, page] : sl.translations) {
            use_locked(page, client);
            sl.dirty.insert(page);
        }
        ++sl.steps;
        if (kind == Kind::FakesItsFence) {
            /* Malicious shader writes client fence early WITHOUT retiring MCU extract! */
            *fence_of[client] = 1;
            return;
        }
        if ((kind == Kind::TilerOomValid || kind == Kind::TilerOomInvalid) && sl.steps == 2 &&
            !sl.oom_raised) {
            sl.oom_raised = true;
            return;
        }
        const int need_steps = (kind == Kind::SlowGood) ? 15 : (kind == Kind::SlowCompute) ? 6 : 3;
        const bool completable =
            (kind == Kind::Good || kind == Kind::Render || kind == Kind::ShortGood ||
             kind == Kind::SlowGood || kind == Kind::SlowCompute || kind == Kind::FragThenCompute ||
             kind == Kind::MutualHoldFrag || kind == Kind::MutualHoldCompute ||
             (kind == Kind::TilerOomValid && sl.oom_handled));
        if (sl.steps >= need_steps && completable) {
            write_back_slot_locked(sl);
            sl.jobs.erase(sl.jobs.begin());
            sl.steps = 0;
            sl.ring_extract = sl.job_ring_end;
            // Model persistent grants. Only an explicit empty request drops them at job end.
            for (uint64_t word : cs_job_epilogue(92, 94).words)
                if (word == (34ULL << 56)) release_iters_locked(s);
            *fence_of[client] = 1;
        }
    }

    void lock_sched() { sched_mu.lock(); }
    void unlock_sched() { sched_mu.unlock(); }
    void lock_space() {
        space_mu.lock();
        CHECK(!space_locked);
        space_locked = true;
    }
    void unlock_space() {
        CHECK(space_locked);
        space_locked = false;
        space_mu.unlock();
    }
    void wake_slot(uint32_t s) {
        if (on_wake) on_wake(s);
    }

    bool start_group(uint32_t s, const Space &space) {
        starts.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_starts) return false;
        CHECK(slots[s].root != 0u && slots[s].jobs.empty());
        slots[s].started = true;
        auto it = suspended_cs_state.find(space.owner);
        if (it != suspended_cs_state.end()) {
            resumes.fetch_add(1, std::memory_order_relaxed);
            active_cs_state[s] = it->second;
            suspended_cs_state.erase(it);
        } else {
            active_cs_state[s] = 0xCAFE0000ULL | space.owner;
            slots[s].ring_insert = 0;
            slots[s].ring_extract = 0;
            slots[s].job_ring_end = 0;
        }
        return true;
    }

    bool suspend_group(uint32_t s, uintptr_t owner) {
        suspends.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_suspends || never_ends) return false;
        if (!slots[s].started) return true;
        suspended_cs_state[owner] = active_cs_state[s];
        active_cs_state[s] = 0ULL;
        slots[s].started = false;
        slots[s].jobs.clear();
        slots[s].steps = 0;
        slots[s].oom_raised = false;
        slots[s].oom_handled = false;
        release_iters_locked(s);
        return true;
    }

    void drop_suspended(uintptr_t owner) {
        std::lock_guard<std::mutex> hg(hw_mu);
        suspended_cs_state.erase(owner);
    }

    bool stop_group(uint32_t s) {
        ends.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_ends) return false;
        if (!slots[s].started) return true;
        active_cs_state[s] = 0ULL;
        slots[s].started = false;
        slots[s].jobs.clear();
        slots[s].steps = 0;
        slots[s].oom_raised = false;
        slots[s].oom_handled = false;
        release_iters_locked(s);
        return true;
    }

    bool load_space(uint32_t s, uint64_t root_pa) {
        CHECK(space_locked);
        std::lock_guard<std::mutex> hg(hw_mu);
        CHECK(!slots[s].started);
        write_back_slot_locked(slots[s]);
        slots[s].translations.clear();
        slots[s].root = root_pa; /* even on failure, HW may have latched it */
        return !never_loads;
    }

    bool unload_space(uint32_t s) {
        CHECK(space_locked);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (slots[s].started) unloads_before_end.fetch_add(1, std::memory_order_relaxed);
        if (never_unloads) return false;
        write_back_slot_locked(slots[s]);
        slots[s].translations.clear();
        slots[s].root = 0;
        return true;
    }

    bool flush_space(uint32_t s) {
        CHECK(space_locked);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (never_flushes) return false;
        write_back_slot_locked(slots[s]);
        slots[s].translations.clear();
        return true;
    }

    bool ring_has_room(uint32_t s, const JobPayload &) {
        std::lock_guard<std::mutex> hg(hw_mu);
        return !full || slots[s].jobs.empty();
    }

    void submit(uint32_t s, const Space &space, const JobPayload &job) {
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        CHECK(sl.started && sl.root == space.root_pa);
        CHECK((job.cmds != nullptr && job.cmd_count == 1u) || (job.cmds == nullptr && job.call_va != 0ULL));
        refreshed[s] = false;
        *space.fence = 0;
        fence_of[space.owner] = space.fence;
        const Kind kind = (job.cmds != nullptr) ? static_cast<Kind>(job.cmds[0]) : Kind::Good;
        sl.ring_insert += 64u;
        sl.job_ring_end = sl.ring_insert;
        sl.oom_raised = false;
        sl.oom_handled = false;
        sl.jobs.push_back({space.owner, kind});
    }

    JobState poll(uint32_t s, const Space &space) {
        if (!refreshed[s]) step_slot(s);
        refreshed[s] = false;
        if (meanwhile) meanwhile();
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        if (!sl.jobs.empty()) {
            const Kind kind = sl.jobs.front().second;
            if (sl.steps >= 2) {
                if (kind == Kind::Faulty) return JobState::Fault;
                if (kind == Kind::PageFaulty) return JobState::PageFault;
                if (kind == Kind::GpuFaulty) return JobState::GpuFault;
            }
            if (sl.oom_raised && !sl.oom_handled) return JobState::TilerOom;
        }
        return (*space.fence != 0u && sl.ring_extract >= sl.job_ring_end) ? JobState::Done
                                                                          : JobState::Running;
    }

    bool handle_tiler_oom(uint32_t s, const Space &) {
        ooms.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        auto &sl = slots[s];
        if (sl.jobs.empty()) return false;
        if (sl.jobs.front().second == Kind::TilerOomInvalid) return false;
        sl.oom_handled = true;
        return true;
    }

    uint32_t wait_step(uint32_t s, const Space &, uint32_t) {
        if (on_wait_step) on_wait_step(s);
        std::this_thread::yield();
        return kRelaxUs;
    }

    void report(uint32_t s, JobState state, uint32_t) {
        {
            std::lock_guard<std::mutex> hg(hw_mu);
            CHECK(state != JobState::Done && slots[s].started);
            reports.fetch_add(1, std::memory_order_relaxed);
        }
        if (on_report) on_report();
    }

    bool reset_gpu() {
        resets.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> hg(hw_mu);
        if (reset_fails) return false;
        /* Full hardware reset stops all groups and wipes all AS bindings. */
        never_ends = false;
        never_suspends = false;
        never_unloads = false;
        never_flushes = false;
        never_loads = false;
        never_starts = false;
        suspended_cs_state.clear();
        for (int b = 0; b < 4; ++b)
            iter_owner[b] = -1;
        for (uint32_t i = 0u; i < 7u; ++i) {
            write_back_slot_locked(slots[i]);
            slots[i] = {};
            active_cs_state[i] = 0ULL;
        }
        return true;
    }

    uint64_t now_us() { return clock_stands ? frozen_time : time.load(std::memory_order_relaxed); }
    uint64_t frozen_time = 0;
    void relax() { std::this_thread::yield(); }
};

template <uint32_t N> struct Client {
    MaliScheduler<Model, N> &sched;
    uintptr_t id;
    uint32_t prio = 0;
    uint8_t ring[kGpuCs0RingBytes]{};
    volatile uint64_t fence = 0;

    uint64_t root() const { return id * 0x1000u; }
    void map(uint64_t va, int page) {
        {
            std::lock_guard<std::mutex> g(g_memory.mu);
            g_memory.owner[page] = id;
            g_memory.tables[root()][va] = page;
        }
        sched.tables_changed(id);
    }
    bool free(uint64_t va) {
        int page = 0;
        {
            std::lock_guard<std::mutex> g(g_memory.mu);
            auto &tbl = g_memory.tables[root()];
            page = tbl.at(va);
            tbl.erase(va);
        }
        const bool done = static_cast<bool>(sched.revoke(id));
        if (done) {
            std::lock_guard<std::mutex> g(g_memory.mu);
            g_memory.owner[page] = 0;
        }
        return done;
    }
    bool close() {
        const bool done = static_cast<bool>(sched.evict(id));
        if (done) {
            std::lock_guard<std::mutex> g(g_memory.mu);
            for (auto &[page, owner] : g_memory.owner)
                if (owner == id) owner = 0;
            g_memory.tables[root()].clear();
        }
        return done;
    }
    JobResult run(Kind kind, uint32_t timeout_us = 1000u, uint32_t *out_elapsed = nullptr) {
        const uint64_t cmd = static_cast<uint64_t>(kind);
        const JobPayload job{&cmd, 1u, 0ULL, 0u};
        uint32_t elapsed = 0;
        const JobResult r = sched.run({id, root(), ring, &fence, false, prio}, job, timeout_us, elapsed);
        if (out_elapsed) *out_elapsed = elapsed;
        return r;
    }
    JobResult run_call(uint64_t call_va, uint32_t call_size, uint32_t timeout_us = 1000u) {
        const JobPayload job{nullptr, 0u, call_va, call_size};
        uint32_t elapsed = 0;
        return sched.run({id, root(), ring, &fence, false, prio}, job, timeout_us, elapsed);
    }
};

template <uint32_t N> struct Bench {
    MaliScheduler<Model, N> sched{};
    Client<N> a{sched, 1, 1}, b{sched, 2, 0}, c{sched, 3, 0}, d{sched, 4, 0};

    explicit Bench(const char *name) {
        g_case = name;
        {
            std::lock_guard<std::mutex> g(g_memory.mu);
            g_memory.owner.clear();
            g_memory.tables.clear();
        }
        sched.configure_slots(N);
        a.map(0x40000000u, 10);
        a.map(0x40004000u, 11);
        b.map(0x40000000u, 20);
        b.map(0x40008000u, 21);
        c.map(0x40000000u, 30);
        d.map(0x40000000u, 40);
    }
    Model &gpu() { return sched.hw(); }
    void settle() {
        for (int i = 0; i < 20; ++i)
            for (uint32_t s = 0; s < N; ++s)
                gpu().step_slot(s);
    }
    ~Bench() {
        settle();
        CHECK(!gpu().space_locked);
    }
};

void single_slot_invariants() {
    {
        Bench<1> t("1-slot good + CS_CALL");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run_call(0x40000000ULL, 64u) == JobResult::Done);
        CHECK(t.gpu().starts == 1);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 3 && t.gpu().reports == 0 && !t.sched.lost());
    }
    for (const Kind kind : {Kind::Endless, Kind::Faulty, Kind::PageFaulty}) {
        Bench<1> t("1-slot bad jobs");
        const JobResult want = kind == Kind::Endless ? JobResult::TimedOut : JobResult::Faulted;
        CHECK(t.a.run(kind) == want);
        CHECK(!t.gpu().slots[0].started && t.gpu().slots[0].root == 0u && t.gpu().reports == 1);
        CHECK(t.gpu().unloads_before_end == (kind == Kind::PageFaulty ? 1 : 0));
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.a.close());
        CHECK(t.b.run(Kind::Good) == JobResult::Done && !t.sched.lost());
    }
    {
        Bench<1> t("faked fence caught by MCU extract");
        /* Shader writes fence=1 early, but rb_out->extract stays behind -> times out & contained! */
        CHECK(t.a.run(Kind::FakesItsFence, 400u) == JobResult::TimedOut);
        CHECK(!t.gpu().slots[0].started && t.gpu().slots[0].root == 0u);
        CHECK(t.a.free(0x40000000u));
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<1> t("free while running + stopped clock");
        int calls = 0;
        t.gpu().meanwhile = [&] {
            if (++calls == 2) {
                CHECK(t.a.free(0x40004000u) && t.b.free(0x40008000u));
                t.a.map(0x40004000u, 12);
            }
        };
        t.gpu().clock_stands = true;
        CHECK(t.a.run(Kind::Endless, 400u) == JobResult::TimedOut && calls > 10);
        t.gpu().meanwhile = nullptr;
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
    }
}

void busy_time() {
    Bench<2> t("busy time is a union, not a sum");
    auto &m = t.gpu();
    m.time += 5000;
    CHECK(t.sched.busy_us() == 0);
    CHECK(t.a.run(Kind::Good) == JobResult::Done);
    const uint64_t one = t.sched.busy_us();
    CHECK(one > 0 && one < 5000);
    m.time += 5000;
    CHECK(t.sched.busy_us() == one);

    uint64_t during = 0;
    const uint64_t begin = m.time;
    m.meanwhile = [&] {
        if (during) return;
        m.time += 300;
        during = t.sched.busy_us();
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.sched.busy_us() > during); // b is done, a still runs
    };
    CHECK(t.a.run(Kind::SlowGood) == JobResult::Done);
    const uint64_t end = m.time;
    CHECK(during >= one + 300 && during <= one + (end - begin));
    CHECK(t.sched.busy_us() >= one + 300 && t.sched.busy_us() <= one + (end - begin));

    // A job that is thrown off the GPU closes the stretch too.
    CHECK(t.a.run(Kind::Endless) == JobResult::TimedOut);
    const uint64_t after = t.sched.busy_us();
    m.time += 5000;
    CHECK(t.sched.busy_us() == after && after >= one + 1300);
}

void multi_slot_isolation_and_lru() {
    {
        Bench<3> t("multi-slot parallel + LRU + priority preservation");
        /* Fill all 3 slots: a (prio 1), b (prio 0), c (prio 0). Zero restarts on reuse! */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.c.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 3);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 3); /* stayed resident in their own slots! */

        /* 4th client d arrives: must evict lowest-priority LRU (c), NOT high-priority a! */
        CHECK(t.d.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 4);
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == 4); /* a (WindowServer) was NOT evicted! */
    }
    {
        Bench<3> t("Level-1 fault in B does NOT disturb A");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        const int starts_before = t.gpu().starts;
        CHECK(t.b.run(Kind::PageFaulty) == JobResult::Faulted);
        CHECK(t.gpu().unloads_before_end == 1);
        /* A's slot was never stopped or unloaded! */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().starts == starts_before);
        CHECK(t.gpu().resets == 0 && !t.sched.lost());
    }
    {
        Bench<3> t("concurrent threads: hung app on slot 1 does NOT stall WindowServer on slot 0");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        /* The model's clock runs with every poll of any thread. So the app hangs until WindowServer is done, and only
         * then does the clock jump past the app's limit. Behind the app, WindowServer would reach its own limit. */
        std::atomic<bool> ws_ok{true}, ws_done{false};
        t.gpu().meanwhile = [&] {
            if (ws_done.exchange(false)) t.gpu().time.fetch_add(1000000000u);
        };
        std::thread bad_app([&] {
            const JobResult r = t.b.run(Kind::Endless, 1000000000u);
            if (r != JobResult::TimedOut) ws_ok = false;
        });
        while (t.gpu().starts < 2)
            std::this_thread::yield();
        for (int i = 0; i < 8; ++i) {
            if (t.a.run(Kind::Good, 100000000u) != JobResult::Done) ws_ok = false;
        }
        ws_done = true;
        bad_app.join();
        CHECK(ws_ok.load());
        CHECK(!t.sched.lost() && t.gpu().resets == 0);
    }
    {
        Bench<3> t("live CS_TILER_OOM growth & invalid OOM containment");
        CHECK(t.a.run(Kind::TilerOomValid) == JobResult::Done);
        CHECK(t.gpu().ooms == 1 && !t.sched.lost());
        CHECK(t.b.run(Kind::TilerOomInvalid) == JobResult::Faulted);
        CHECK(t.gpu().ooms == 2 && !t.sched.lost());
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<2> t("CSG suspend/resume preserves CS0 state across slot eviction");
        /* a (prio 1) and b (prio 0) occupy both slots; mark b's CS0 state (simulating HEAP_SET). */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        t.gpu().active_cs_state[1] = 0xBEEF1234ULL;
        /* c arrives -> evicts b via CSG SUSPEND (NOT Terminate!). */
        CHECK(t.c.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().suspends == 1 && t.gpu().ends == 0);
        CHECK(t.gpu().suspended_cs_state[t.b.id] == 0xBEEF1234ULL);
        /* b returns -> evicts c via SUSPEND and resumes b with its CS0 state intact! */
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().resumes == 1 && t.gpu().active_cs_state[1] == 0xBEEF1234ULL);
        /* Closing suspended c drops its saved suspend state cleanly. */
        CHECK(t.c.close());
        CHECK(t.gpu().suspended_cs_state.count(t.c.id) == 0u);
        /* Fault on b uses Terminate (NOT Suspend) so next b submit starts fresh. */
        CHECK(t.b.run(Kind::Faulty) == JobResult::Faulted);
        CHECK(t.gpu().suspended_cs_state.count(t.b.id) == 0u);
        const int resumes_before = t.gpu().resumes;
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
        CHECK(t.gpu().resumes == resumes_before);
    }
}

void single_compute_iterator_timeout_fairness() {
    struct OverlapGate {
        std::mutex mu;
        std::condition_variable cv;
        int steps[2]{};
        bool done = false;

        void attach(Model &m) {
            m.on_wait_step = [this](uint32_t s) {
                std::unique_lock<std::mutex> lk(mu);
                ++steps[s];
                cv.notify_all();
                cv.wait(lk, [&] { return done || (s == 0 ? steps[0] <= steps[1] : steps[1] < steps[0]); });
            };
        }
        void wait_slot0() {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [&] { return steps[0] > 0; });
        }
        void release_all() {
            std::lock_guard<std::mutex> lk(mu);
            done = true;
            cv.notify_all();
        }
    };

    {
        Bench<3> t("single busy slot never polls CSG_STATUS_UPDATE");
        t.gpu().single_compute_iter = true;
        CHECK(t.a.run(Kind::SlowGood, 2000u) == JobResult::Done &&
              t.b.run(Kind::Endless, 200u) == JobResult::TimedOut);
        CHECK(t.gpu().status_queries.load() == 0);
    }
    {
        Bench<2> t("short job under contention finishes before first status update");
        auto &m = t.gpu();
        m.on_wait_step = [&](uint32_t s) {
            if (s != 0 || m.slots[s].steps != 1) return;
            uint32_t elapsed = 0;
            CHECK(t.b.run(Kind::ShortGood, 200, &elapsed) == JobResult::Done);
            CHECK(elapsed == 30 && m.status_queries == 0);
        };
        CHECK(t.a.run(Kind::Good) == JobResult::Done && m.status_queries == 0);
    }
    for (bool call : {false, true}) {
        Bench<2> t("compute then render must not retain Compute against another renderer");
        auto &m = t.gpu();
        m.single_compute_iter = true;
        CHECK((call ? t.a.run_call(0x40000000, 64) : t.a.run(Kind::Good)) == JobResult::Done);
        // B requests all four first. Without a release it owns E and A still owns 1.
        bool submitted = false;
        m.on_wait_step = [&](uint32_t s) {
            if (s == 1 && !submitted) {
                submitted = true;
                CHECK(t.a.run(Kind::Render, 200) == JobResult::Done);
            } else if (s == 0)
                m.step_slot(1);
        };
        CHECK(t.b.run(Kind::Render, 200) == JobResult::Done);
        CHECK(submitted && m.reports == 0 && m.resets == 0);
    }
    {
        /* WindowServer inversion: older slot 0 holds Frag then requests
         * 0xF (req_res=0xe000f) while younger slot 1 hangs holding Compute (req_res=0x10001). */
        Bench<3> t("older waits on younger hung job (WindowServer inversion)");
        t.gpu().single_compute_iter = true;
        OverlapGate gate;
        gate.attach(t.gpu());
        JobResult r0 = JobResult::TimedOut;
        std::thread ws([&] {
            r0 = t.a.run(Kind::FragThenCompute, 200u);
            gate.release_all();
        });
        gate.wait_slot0();
        const JobResult r1 = t.b.run(Kind::Endless, 500u);
        gate.release_all();
        ws.join();
        CHECK(r1 == JobResult::TimedOut && r0 == JobResult::Done);
        CHECK(t.gpu().status_queries.load() > 0 && t.gpu().resets == 0 && !t.sched.lost());
    }
    for (bool stopped : {false, true}) {
        Bench<3> t("younger waits on older hung job (multi)");
        t.gpu().single_compute_iter = true;
        t.gpu().clock_stands = stopped;
        OverlapGate gate;
        gate.attach(t.gpu());
        JobResult r0 = JobResult::Done;
        std::thread hung([&] {
            r0 = t.b.run(Kind::Endless, stopped ? 200u : 500u);
            gate.release_all();
        });
        gate.wait_slot0();
        const JobResult r1 = t.c.run(Kind::Good, stopped ? 100u : 200u);
        gate.release_all();
        hung.join();
        CHECK(r0 == JobResult::TimedOut && r1 == JobResult::Done && t.gpu().resets == 0 && !t.sched.lost());
        t.gpu().on_wait_step = nullptr;
        const int starts_after_first = t.gpu().starts.load();
        for (int i = 0; i < 4; ++i)
            CHECK(t.c.run(Kind::Good, 200u) == JobResult::Done);
        CHECK(t.gpu().starts.load() == starts_after_first);
    }
    {
        /* Mutual AB-BA deadlock (0x20003 vs 0x10003): total-wait cap breaks the cycle cleanly. */
        Bench<3> t("mutual resource deadlock breaks via total-wait cap");
        t.gpu().single_compute_iter = true;
        OverlapGate gate;
        gate.attach(t.gpu());
        JobResult r0 = JobResult::Refused;
        std::thread s0([&] {
            r0 = t.a.run(Kind::MutualHoldFrag, 2000u);
            gate.release_all();
        });
        gate.wait_slot0();
        uint32_t elapsed = 0;
        const JobResult r1 = t.b.run(Kind::MutualHoldCompute, 200u, &elapsed);
        CHECK(elapsed >= 2200 && elapsed <= 2240);
        gate.release_all();
        s0.join();
        CHECK(r0 == JobResult::Done && r1 == JobResult::TimedOut);
        CHECK(t.gpu().status_queries.load() > 0 && t.gpu().resets == 0 && !t.sched.lost() &&
              t.c.run(Kind::Good, 200u) == JobResult::Done);
    }
    {
        /* Nested submissions keep two siblings busy without depending on host scheduling.
         * The third client can finish during ACK, stall after one tick, or get a late grant. */
        enum Case { Complete, Frozen, Grant, SlowAck, Limit, FailedAck };
        for (Case scenario : {Complete, Frozen, Grant, SlowAck, Limit, FailedAck}) {
            Bench<3> t("three busy slots: completion, frozen tick, grant, ACK cost, deadline");
            auto &m = t.gpu();
            int waits = 0, queries = 0;
            uint32_t elapsed = 0;
            m.on_query = [&](uint32_t s) {
                if (s != 2) return;
                ++queries;
                if (scenario == Complete && waits == 1) {
                    m.step_slot(s);
                }
                if (scenario == Grant) m.slots[s].req_res = waits == 0 ? 1 : 0;
                if (scenario == SlowAck) m.time += 200;
                if (scenario == FailedAck) {
                    m.slots[s].req_res = 1;
                    m.status_unresponsive = queries > 1;
                }
                if (scenario == Limit && waits == 8) m.slots[s].req_res = 1;
            };
            m.on_wait_step = [&](uint32_t s) {
                if (s == 0 && m.slots[s].steps == 1) CHECK(t.b.run(Kind::Good, 5000) == JobResult::Done);
                if (s == 1 && m.slots[s].steps == 1) {
                    const Kind kind = scenario == Complete ? Kind::Good
                                      : scenario == Grant  ? Kind::SlowCompute
                                                           : Kind::Endless;
                    const uint32_t budget = scenario == Grant ? 80 : scenario == Limit ? 180 : 200;
                    CHECK(
                        t.c.run(kind, budget, &elapsed) ==
                        (scenario == Complete || scenario == Grant ? JobResult::Done : JobResult::TimedOut));
                }
                if (s != 2) return;
                ++waits;
                if (scenario == Complete && waits == 1) m.time += 160;
                if (scenario == Frozen) {
                    m.clock_stands = waits < 130;
                    m.frozen_time = 60;
                    m.slots[s].req_res = 1;
                }
                if (scenario == Limit && waits == 9) m.slots[s].req_res = 0;
            };
            CHECK(t.a.run(Kind::Good, 10000) == JobResult::Done);
            CHECK(queries > 0 && m.resets == 0);
            if (scenario == Frozen) CHECK(waits == 109 && elapsed == 2200);
            if (scenario == Grant) CHECK(elapsed == 120 && queries == 5);
            if (scenario == SlowAck) CHECK(waits == 1 && queries == 1 && elapsed == 240);
            if (scenario == FailedAck) CHECK(elapsed == 240);
            if (scenario == Limit) CHECK(elapsed == 240);
        }
    }
    for (Kind first : {Kind::SlowGood, Kind::Endless}) {
        Bench<3> t("iterator holder retires before a second endless job times out");
        t.gpu().single_compute_iter = true;
        OverlapGate gate;
        gate.attach(t.gpu());
        JobResult r0 = JobResult::Refused;
        std::thread holder([&] {
            r0 = t.b.run(first, first == Kind::SlowGood ? 2000 : 500);
            gate.release_all();
        });
        gate.wait_slot0();
        uint32_t elapsed = 0;
        const JobResult r1 = t.c.run(Kind::Endless, first == Kind::SlowGood ? 120 : 200, &elapsed);
        gate.release_all();
        holder.join();
        CHECK(r0 == (first == Kind::SlowGood ? JobResult::Done : JobResult::TimedOut));
        CHECK(r1 == JobResult::TimedOut && elapsed >= (first == Kind::SlowGood ? 400u : 680u));
        t.gpu().on_wait_step = nullptr;
        CHECK(t.gpu().resets == 0 && !t.sched.lost() && t.a.run(Kind::Good, 200) == JobResult::Done);
    }
    for (Kind second : {Kind::Good, Kind::PageFaulty}) {
        Bench<3> t("page fault or missing status ACK while older hangs");
        t.gpu().single_compute_iter = true;
        t.gpu().status_unresponsive = second == Kind::Good;
        OverlapGate gate;
        gate.attach(t.gpu());
        JobResult r0 = JobResult::Done;
        std::thread hung([&] {
            r0 = t.b.run(Kind::Endless, 1000);
            gate.release_all();
        });
        gate.wait_slot0();
        uint32_t elapsed = 0;
        const JobResult r1 = t.c.run(second, 200, &elapsed);
        gate.release_all();
        hung.join();
        CHECK(r0 == JobResult::TimedOut && t.gpu().resets == 0 && !t.sched.lost());
        if (second == Kind::Good)
            CHECK(r1 == JobResult::TimedOut && elapsed >= 200 && elapsed < 500);
        else
            CHECK(r1 == JobResult::Faulted && elapsed < 200);
    }
}

void level2_gpu_reset_and_quarantine() {
    {
        Bench<1> t("OOM at deadline must not restart the job");
        CHECK(t.a.run(Kind::TilerOomValid, 40) == JobResult::TimedOut && t.gpu().ooms == 0);
    }
    {
        Bench<2> t("GPU fault drains a sibling inside status update before firmware reload");
        std::atomic<bool> ready{false}, querying{false}, aborted{false};
        auto &m = t.gpu();
        m.on_wait_step = [&](uint32_t s) {
            if (s == 1) {
                CHECK(!aborted.load());
                return;
            }
            ready = true;
            while (!querying.load())
                std::this_thread::yield();
        };
        m.on_wake = [&](uint32_t s) {
            if (s == 1) aborted = true;
        };
        m.on_query = [&](uint32_t s) {
            CHECK(s == 1);
            querying = true;
            while (!aborted.load())
                std::this_thread::yield();
            CHECK(m.resets == 0 && !t.sched.force_reset());
        };
        std::thread fault([&] { CHECK(t.a.run(Kind::GpuFaulty) == JobResult::Faulted); });
        while (!ready.load())
            std::this_thread::yield();
        CHECK(t.b.run(Kind::Endless) == JobResult::Reset);
        fault.join();
        CHECK(m.resets == 1 && !t.sched.lost() && m.reports == 1);
    }
    {
        Bench<3> t("Level-2 GPU reset recovers stuck CSG and restores service");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        t.gpu().never_ends = true;
        CHECK(t.b.run(Kind::Endless, 400u) == JobResult::TimedOut);
        /* Containment failed -> Level-2 reset succeeded -> GPU back online! */
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<3> t("Level-2 GPU reset on GpuFault");
        CHECK(t.a.run(Kind::GpuFaulty) == JobResult::Faulted);
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
        CHECK(t.b.run(Kind::Good) == JobResult::Done);
    }
    {
        /* A GPU fault is global: every client that waits sees the same one. Hold both until both have seen it. */
        Bench<3> t("one GpuFault seen by two clients resets the GPU once");
        std::atomic<int> seen{0};
        t.gpu().on_report = [&] {
            seen.fetch_add(1);
            while (seen.load() < 2)
                std::this_thread::yield();
        };
        JobResult rb = JobResult::Done;
        std::thread other([&] { rb = t.b.run(Kind::GpuFaulty, 1000000u); });
        const JobResult ra = t.a.run(Kind::GpuFaulty, 1000000u);
        other.join();
        CHECK((ra == JobResult::Faulted && rb == JobResult::Reset) ||
              (ra == JobResult::Reset && rb == JobResult::Faulted));
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
        CHECK(t.a.run(Kind::Good) == JobResult::Done && t.b.run(Kind::Good) == JobResult::Done);
    }
    {
        Bench<2> t("failed Level-2 reset latches lost() and quarantines loaded AS memory");
        t.gpu().never_ends = true;
        t.gpu().never_unloads = true;
        t.gpu().reset_fails = true;
        CHECK(t.a.run(Kind::Endless, 400u) == JobResult::TimedOut);
        CHECK(t.sched.lost());
        CHECK(t.b.run(Kind::Good) == JobResult::Refused);
        CHECK(!t.a.close()); /* a's AS never unloaded and reset failed -> quarantined! */
        CHECK(t.b.free(0x40000000u) && t.b.close()); /* b was never loaded -> safe to free */
    }
    {
        Bench<2> t("flush failure during revoke quarantines page until next submit resets");
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        t.gpu().never_flushes = true;
        CHECK(!t.a.free(0x40000000u)); /* flush failed -> page NOT freed */
        CHECK(t.b.free(0x40000000u));  /* b not loaded -> safe */
        /* Next submit of a detects flush_failed -> escalates to Level-2 reset -> recovers! */
        CHECK(t.a.run(Kind::Good) == JobResult::Done);
        CHECK(t.sched.reset_count() == 1u && !t.sched.lost());
    }
}

struct MockHeapAlloc {
    struct ChunkMem {
        uint64_t gpu_va;
        void *kvaddr;
        void *backing;
    };
    uint32_t max_allocs = 100u;
    uint32_t allocs = 0u;
    uint32_t frees = 0u;
    uint32_t unmaps = 0u;
    bool revoke_ok = true;
    std::map<uint64_t, uint64_t> header_next;
    std::set<uint32_t> zeroed_ctxs;
    std::set<uint64_t> live_chunks;

    bool alloc_chunk(uint32_t chunk_size, uint64_t &io_va_cursor, ChunkMem &out) {
        if (allocs >= max_allocs) return false;
        const uint64_t span = static_cast<uint64_t>(chunk_size) + kHeapVaGuard;
        if (io_va_cursor + span > kHeapVaLimit) return false;
        out = {io_va_cursor, nullptr, nullptr};
        io_va_cursor += span;
        ++allocs;
        live_chunks.insert(out.gpu_va);
        return true;
    }
    void zero_and_link_header(const ChunkMem &cm, uint64_t next_encoded) {
        header_next[cm.gpu_va] = next_encoded;
    }
    void zero_heap_ctx(uint32_t slot) { zeroed_ctxs.insert(slot); }
    void unmap_chunk(const ChunkMem &, uint32_t) { ++unmaps; }
    void free_chunk(const ChunkMem &cm, uint32_t) {
        ++frees;
        live_chunks.erase(cm.gpu_va);
    }
    DeviceDone revoke_for_destroy() { return DeviceDone::when(revoke_ok); }
};

void tiler_heap_pool_tests() {
    g_case = "tiler heap pool";
    TilerHeapPool<MockHeapAlloc> pool{};
    MockHeapAlloc alloc{};
    HeapCreateOut out{};

    /* Reject invalid chunk sizes, alignments, and counts. */
    CHECK(pool.create(alloc, 64u * 1024u, 1u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 16u * 1024u * 1024u, 1u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 128u * 1024u + 4096u, 1u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 256u * 1024u, 0u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 256u * 1024u, 5u, 4u, 5u, out) == HeapCreateStatus::BadArg);
    CHECK(pool.create(alloc, 256u * 1024u, 1u, MALUM_MALI_HEAP_MAX_CHUNKS + 1u, 5u, out) ==
          HeapCreateStatus::BadArg);
    CHECK(alloc.allocs == 0u);

    /* Create heap with 2 initial chunks of 256 KiB (max 3, target_in_flight 2). */
    CHECK(pool.create(alloc, 256u * 1024u, 2u, 3u, 2u, out) == HeapCreateStatus::Ok);
    CHECK(out.handle == kHeapHandleBase && out.heap_ctx_gpu_va == kGpuHeapCtxVa);
    CHECK(alloc.allocs == 2u && alloc.zeroed_ctxs.count(0u) == 1u);
    CHECK(pool.chunk_count_for(out.handle) == 2u);
    /* Head chunk links to tail chunk with (tail_va & ~0xFFF) | (256K >> 12). */
    const uint64_t tail_va = kHeapVaBase;
    const uint64_t head_va = kHeapVaBase + 256u * 1024u + kHeapVaGuard;
    CHECK(out.first_chunk_gpu_va == head_va);
    CHECK(alloc.header_next[tail_va] == 0ULL);
    CHECK(alloc.header_next[head_va] == (tail_va | (256u * 1024u >> 12)));

    /* Grow via valid CS_TILER_OOM counters (frag_end <= vt_end < vt_start). */
    uint64_t grown = 0ULL;
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 2u, 1u, 0u, grown) == HeapGrowStatus::Grew);
    CHECK((grown & 0xFFFULL) == (256u * 1024u >> 12) && pool.chunk_count_for(out.handle) == 3u);

    /* Max chunks reached -> Exhausted (0, NOT Invalid!). */
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 2u, 1u, 0u, grown) == HeapGrowStatus::Exhausted &&
          grown == 0ULL);

    /* Invalid counters or invalid heap ctx -> Invalid. */
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 2u, 2u, 0u, grown) == HeapGrowStatus::Invalid);
    CHECK(pool.grow(alloc, out.heap_ctx_gpu_va, 3u, 1u, 2u, grown) == HeapGrowStatus::Invalid);
    CHECK(pool.grow(alloc, kGpuHeapCtxVa + 32u, 2u, 1u, 0u, grown) == HeapGrowStatus::Invalid);
    CHECK(pool.grow(alloc, kGpuHeapCtxVa + 64u, 2u, 1u, 0u, grown) == HeapGrowStatus::Invalid);

    /* Target in-flight limit check. */
    HeapCreateOut out2{};
    CHECK(pool.create(alloc, 128u * 1024u, 1u, 4u, 1u, out2) == HeapCreateStatus::Ok);
    CHECK(pool.grow(alloc, out2.heap_ctx_gpu_va, 3u, 2u, 0u, grown) == HeapGrowStatus::Exhausted &&
          grown == 0ULL);
    CHECK(pool.grow(alloc, out2.heap_ctx_gpu_va, 2u, 1u, 1u, grown) == HeapGrowStatus::Grew && grown != 0ULL);

    /* Rollback on mid-create allocation failure frees already-allocated chunks. */
    alloc.max_allocs = alloc.allocs + 1u;
    HeapCreateOut out_fail{};
    CHECK(pool.create(alloc, 128u * 1024u, 2u, 4u, 5u, out_fail) == HeapCreateStatus::NoMemory);
    CHECK(alloc.frees == 1u);

    /* Destroy with DeviceDone(false) quarantines chunks (does NOT free!). */
    alloc.revoke_ok = false;
    const uint32_t frees_before = alloc.frees;
    CHECK(pool.destroy(alloc, out2.handle));
    CHECK(alloc.frees == frees_before);

    /* Destroy with DeviceDone(true) frees all chunks cleanly. */
    alloc.revoke_ok = true;
    CHECK(pool.destroy(alloc, out.handle));
    CHECK(alloc.frees == frees_before + 3u && pool.active_heap_count() == 0u);
}

void words() {
    g_case = "words";
    const uint32_t cs = kCsStateStart | kCsIdleSyncWait | kCsIdleEmpty | kCsExtractEvent;
    CHECK(make_cs_start_req(0u) == cs);
    CHECK(make_csg_start_req(0u) == (kCsgStateStart | kCsgEndpointConfig));
    for (const uint32_t ack : {kCsFault, kCsFatal, kCsFault | kCsFatal | kCsStateStart, kCsTilerOom}) {
        CHECK(!cs_fault_pending(make_cs_start_req(ack), ack));
        CHECK(((make_cs_start_req(ack) ^ ack) & kCsEventMask) == 0u);
        CHECK((make_cs_start_req(ack) & ~kCsEventMask) == cs);
    }
    CHECK(cs_fault_pending(cs, cs | kCsFault) && cs_fault_pending(cs | kCsFatal, cs));
    CHECK(cs_tiler_oom_pending(cs, cs | kCsTilerOom) && !cs_fault_pending(cs, cs | kCsTilerOom));
    CHECK(csg_progress_timeout_pending(0u, kCsgProgressTimerEvent));
    CHECK(cs_call(92u, 94u) == ((32ULL << 56) | (92ULL << 40) | (94ULL << 32)));
    CHECK(cs_error_barrier() == (47ULL << 56));
    CHECK(cs_sync_add64(0u, 0u, 94u, 92u, 0u, true) ==
          ((51ULL << 56) | (92ULL << 40) | (94ULL << 32) | 1ULL));
    for (uint32_t word : {0xe000fu, 0x1000fu, 0x10001u}) {
        const auto sample = cs_resource_sample(0x123456789ULL, 5, word);
        CHECK(cs_sample_word(sample) == word && (sample >> 8) == 0x1234567895ULL);
    }
    constexpr auto tail = cs_job_epilogue(92, 94);
    CHECK(kEpilogueWords == 10 && tail.words[3] == cs_wait(2) && tail.words[4] == 0x2200000000000000ULL);
    CHECK(tail.words[8] == cs_sync_add64(0, 0, 94, 92, 0, true) && tail.words[9] == cs_error_barrier());
    CHECK(cs_padded_bytes(kCallPrefixWords) == 128 && cs_padded_bytes(7) == 192 &&
          cs_padded_bytes(256) == 2176);
    CHECK(ring_has_room(4096, 192, cs_padded_bytes(7)) && !ring_has_room(4096, 128, cs_padded_bytes(7)));
    CHECK(ring_has_room(0u, 0u, kGpuCs0RingBytes) && !ring_has_room(0u, 0u, kGpuCs0RingBytes + 64u));
    CHECK(ring_has_room(8192u, 6144u, 2048u) && !ring_has_room(8192u, 6144u, 2112u));
    CHECK(!ring_has_room(64u, 128u, 64u));
}

} // namespace

int main() {
    single_slot_invariants();
    busy_time();
    multi_slot_isolation_and_lru();
    single_compute_iterator_timeout_fairness();
    level2_gpu_reset_and_quarantine();
    tiler_heap_pool_tests();
    words();
    if (g_failures.load() != 0) return 1;
    std::puts("PASS rk3588 mali scheduler & tiler heap");
    return 0;
}
