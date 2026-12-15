// Host ASan/UBSan/TSan state-machine and lifetime tests for the Layer-3 PhxAMDFB asynchronous
// zero-copy flip engine. The engine under test is the exact header compiled into PhxAccel.kext;
// only the Host callback table is mocked. No GPU, MMIO, IOKit or real thread_call is used.
//
// Run the same binary under -fsanitize=thread (test_phx_zc_async_tsan) for the concurrency tests.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "phxaccel/accel/phx_zc_async.h"

using namespace phx::zcasync;

// CHECK can run from the mock worker threads (drain barriers, stress), so the tallies are atomic.
static std::atomic<unsigned> gChecks;
static std::atomic<unsigned> gFailures;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        gChecks.fetch_add(1);                                                             \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            gFailures.fetch_add(1);                                                       \
        }                                                                                 \
    } while (0)

struct Surface {
    unsigned id;
    int refs;
};

enum CallMode { kCallInline = 0, kCallDeferred = 1, kCallThread = 2 };

struct CallToken {
    void (*fn)(void *, void *);
    void *arg;
};

struct Mock {
    std::mutex q;                     // the engine's queue lock (gIopAsLock)
    std::condition_variable_any qcv;  // sleep/wake on the queue lock
    bool real_time = false;

    std::atomic<u64> clock_us{1000};
    std::atomic<u64> vbl{100};
    std::atomic<int> g_async{1}, g_iop_async{1}, g_iop_flip{1}, g_zerocopy{1};
    std::atomic<bool> demoted{false};
    std::atomic<int> ready{1};
    std::atomic<int> flip_rc{0};
    std::atomic<int> flip_status{0};
    std::atomic<bool> front{false};
    std::atomic<int> flip_advance_vbl{0};
    std::atomic<int> flip_block_us{0};
    std::atomic<int> ready_block_us{0};
    std::atomic<int> flip_clear_zerocopy{0};
    std::atomic<int> mode{kCallInline};

    std::atomic<int> flips{0}, homes{0}, signals{0}, programs{0}, wakes{0};
    std::atomic<int> live{0}, retains{0}, releases{0};
    // Lock/alloc instrumentation: alloc_call() may allocate kernel memory and sleep, so it must
    // never run while the queue lock is held.
    std::atomic<int> lock_depth{0};
    std::atomic<int> alloc_calls{0};
    std::atomic<int> alloc_under_lock{0};
    // Runs once on the first sleep inside submit()'s bounded wait (virtual or real clock). It executes
    // while submit holds the queue lock, so it may only touch atomics (used to flip a gate or signal
    // that the waiter has entered the wait).
    void (*sleep_hook)(void *ctx) = nullptr;
    std::atomic<int> sleep_hook_fired{0};
    // Set by a sleep_hook when submit() has reached its bounded wait. A real-time test spins on
    // this instead of sleeping a guessed interval, so a background-QoS timer delay cannot make
    // hold_all() land after the wait already expired.
    std::atomic<int> wait_entered{0};
    std::atomic<long long> cnt[kCounterCount];
    std::atomic<long long> max_wait{0};
    std::atomic<u64> last_program_seq{0};

    std::vector<CallToken *> pending;   // kCallDeferred: one call per submit, FIFO
    std::vector<CallToken *> allocated; // every alloc_call token, freed at teardown
    std::vector<std::thread> threads;

    Mock() {
        for (auto &c : cnt) c.store(0);
    }
    ~Mock() {
        for (auto &t : threads)
            if (t.joinable()) t.join();
        for (auto *t : allocated) delete t;
    }

    long long counter(Counter c) const { return cnt[c].load(); }

    void run_deferred() {
        if (pending.empty()) return;
        CallToken *t = pending.front();
        pending.erase(pending.begin());
        t->fn(t->arg, nullptr);
    }
};

static bool h_enabled(void *ctx) {
    Mock *m = (Mock *)ctx;
    return m->g_async.load() == 1 && m->g_iop_async.load() == 1 && m->g_iop_flip.load() == 1 &&
           m->g_zerocopy.load() == 1;
}
static bool h_zero_copy_on(void *ctx) { return ((Mock *)ctx)->g_zerocopy.load() != 0; }
static void h_lock(void *ctx) {
    Mock *m = (Mock *)ctx;
    m->lock_depth.fetch_add(1);
    m->q.lock();
}
static void h_unlock(void *ctx) {
    Mock *m = (Mock *)ctx;
    m->q.unlock();
    m->lock_depth.fetch_sub(1);
}
static void h_wake(void *ctx, const void *) {
    Mock *m = (Mock *)ctx;
    m->wakes.fetch_add(1);
    m->qcv.notify_all();
}
static u64 h_now_us(void *ctx) {
    Mock *m = (Mock *)ctx;
    if (!m->real_time) return m->clock_us.load();
    return (u64)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
static void h_sleep_us(void *ctx, const void *, u64 us) {
    Mock *m = (Mock *)ctx;
    if (!m->real_time) {
        m->clock_us.fetch_add(us);
        if (m->sleep_hook && m->sleep_hook_fired.exchange(1) == 0) m->sleep_hook(m);
        return;
    }
    if (m->sleep_hook && m->sleep_hook_fired.exchange(1) == 0) m->sleep_hook(m);
    m->qcv.wait_for(m->q, std::chrono::microseconds(us));
}
// Sleep hook for the real-time quiesce tests: submit() has entered its bounded wait (and holds the
// queue lock), so the test may now set the hold deterministically instead of racing a timer.
static void h_note_wait_entered(void *ctx) { ((Mock *)ctx)->wait_entered.store(1); }
static void *h_alloc_call(void *ctx, void (*)(void *, void *), void *) { return ctx; }
static void h_enter_call(void *ctx, void *call) {
    (void)ctx;
    (void)call;
}
static void h_retain(void *ctx, void *s) {
    Mock *m = (Mock *)ctx;
    if (!s) return;
    Surface *sf = (Surface *)s;
    ++sf->refs;
    m->retains.fetch_add(1);
    m->live.fetch_add(1);
}
static void h_release(void *ctx, void *s) {
    Mock *m = (Mock *)ctx;
    if (!s) return;
    Surface *sf = (Surface *)s;
    if (sf->refs <= 0) {
        std::fprintf(stderr, "FAIL: surface %u over-released\n", sf->id);
        gFailures.fetch_add(1);
        return;
    }
    --sf->refs;
    m->releases.fetch_add(1);
    m->live.fetch_sub(1);
}
static u32 h_surface_id(void *, void *s) { return s ? ((Surface *)s)->id : 0u; }
static bool h_wait_ready(void *ctx, u32) {
    Mock *m = (Mock *)ctx;
    const int block = m->ready_block_us.load();
    if (block > 0) std::this_thread::sleep_for(std::chrono::microseconds(block));
    return m->ready.load() != 0;
}
static void h_resolve(void *, void *, PhxZeroCopyFlipRequest *req) {
    req->presentValid = 1;
    req->presentBackingRef = 0x5150u;
    req->presentSeq = 7;
}
static s32 h_flip(void *ctx, void *, PhxZeroCopyFlipRequest *req) {
    Mock *m = (Mock *)ctx;
    m->flips.fetch_add(1);
    const int block = m->flip_block_us.load();
    if (block > 0) std::this_thread::sleep_for(std::chrono::microseconds(block));
    const int advance = m->flip_advance_vbl.load();
    if (advance) m->vbl.fetch_add((u64)advance);
    if (m->flip_clear_zerocopy.load()) m->g_zerocopy.store(0);
    req->status = m->flip_status.load();
    return m->flip_rc.load();
}
static s32 h_home(void *ctx, void *, u32) {
    ((Mock *)ctx)->homes.fetch_add(1);
    return kRCSuccess;
}
static bool h_front(void *ctx, u32) { return ((Mock *)ctx)->front.load(); }
static void h_programmed(void *ctx, u32, u64 vbl_seq, u64) {
    Mock *m = (Mock *)ctx;
    m->programs.fetch_add(1);
    m->last_program_seq.store(vbl_seq);
}
static void h_signal(void *ctx, void *) { ((Mock *)ctx)->signals.fetch_add(1); }
static void h_demote(void *ctx) {
    Mock *m = (Mock *)ctx;
    m->demoted.store(true);
    m->g_async.store(0);
}
static void h_count(void *ctx, s32 counter, s64 delta) {
    Mock *m = (Mock *)ctx;
    if (counter == kCntWaitUsMax) {
        if (delta > m->max_wait.load()) m->max_wait.store(delta);
        return;
    }
    m->cnt[counter].fetch_add(delta);
}
static u64 h_vbl_seq(void *ctx) { return ((Mock *)ctx)->vbl.load(); }

static Host make_host(Mock *m) {
    Host h{};
    h.ctx = m;
    h.enabled = &h_enabled;
    h.zero_copy_on = &h_zero_copy_on;
    h.lock = &h_lock;
    h.unlock = &h_unlock;
    h.wake = &h_wake;
    h.now_us = &h_now_us;
    h.sleep_us = &h_sleep_us;
    h.alloc_call = &h_alloc_call;
    h.enter_call = &h_enter_call;
    h.retain_surface = &h_retain;
    h.release_surface = &h_release;
    h.surface_id = &h_surface_id;
    h.wait_ready = &h_wait_ready;
    h.resolve_present = &h_resolve;
    h.flip = &h_flip;
    h.home = &h_home;
    h.front = &h_front;
    h.programmed = &h_programmed;
    h.signal = &h_signal;
    h.demote = &h_demote;
    h.count = &h_count;
    h.vbl_seq = &h_vbl_seq;
    return h;
}

// alloc_call records the real (fn, arg) pair; enter_call runs it inline, defers it, or starts a
// thread, exactly as the kext adapter's thread_call_allocate/thread_call_enter pair does.
static void *h_alloc_call2(void *ctx, void (*fn)(void *, void *), void *arg) {
    Mock *m = (Mock *)ctx;
    m->alloc_calls.fetch_add(1);
    if (m->lock_depth.load() != 0) m->alloc_under_lock.fetch_add(1);
    CallToken *t = new CallToken{fn, arg};
    m->allocated.push_back(t);
    return t;
}
static void h_enter_call3(void *ctx, void *call) {
    Mock *m = (Mock *)ctx;
    CallToken *t = (CallToken *)call;
    if (m->mode.load() == kCallInline) {
        t->fn(t->arg, nullptr);
    } else if (m->mode.load() == kCallDeferred) {
        m->pending.push_back(t);
    } else {
        m->threads.emplace_back([t] { t->fn(t->arg, nullptr); });
    }
}

struct Rig {
    Mock m;
    Engine e;
    Host h;

    explicit Rig(u32 heads = 1, CallMode mode = kCallInline) {
        m.mode.store(mode);
        h = make_host(&m);
        h.alloc_call = &h_alloc_call2;
        h.enter_call = &h_enter_call3;
        e.init(h, heads);
    }

    Engine::SubmitResult submit(u32 head, Surface &s, void *pipe = (void *)0x1000,
                                void *fb = (void *)0x2000, u64 wait_us = 10000) {
        PhxZeroCopyFlipRequest r{};
        std::memset(&r, 0, sizeof r);
        r.version = PHX_FB_ABI_ZEROCOPY_VERSION;
        r.surfaceID = s.id;
        r.pixelFormat = 0x42475241u;
        r.width = 2560;
        r.height = 1600;
        r.pitch = 2560u * 4u;
        r.surface = &s;
        r.head = head;
        return e.submit(head, pipe, fb, &s, r, wait_us);
    }

    Engine::SubmitResult submit_scaled(u32 head, Surface &s, u64 wait_us = 10000) {
        PhxZeroCopyFlipRequest r{};
        std::memset(&r, 0, sizeof r);
        r.version = PHX_FB_ABI_ZEROCOPY_VERSION;
        r.surfaceID = s.id;
        r.pixelFormat = kPixelFormatBgra;
        r.width = kHidpiBackingW;
        r.height = kHidpiBackingH;
        r.pitch = kHidpiPitchBytes;
        r.surface = &s;
        r.head = head;
        return e.submit(head, pipe_for(), fb_for(), &s, r, wait_us);
    }

    static void *pipe_for() { return (void *)0x1000; }
    static void *fb_for() { return (void *)0x2000; }
};

// ---------------------------------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------------------------------

static void test_default_off_and_gate_and() {
    Rig r;
    Surface s{1, 0};
    r.m.g_async.store(0);
    CHECK(r.submit(0, s) == Engine::kSync);
    CHECK(r.m.flips.load() == 0);
    CHECK(r.m.retains.load() == 0);

    for (int off = 0; off < 4; ++off) {
        r.m.g_async.store(off == 0 ? 0 : 1);
        r.m.g_iop_async.store(off == 1 ? 0 : 1);
        r.m.g_iop_flip.store(off == 2 ? 0 : 1);
        r.m.g_zerocopy.store(off == 3 ? 0 : 1);
        CHECK(r.submit(0, s) == Engine::kSync);
    }
    r.m.g_async.store(1);
    r.m.g_iop_async.store(1);
    r.m.g_iop_flip.store(1);
    r.m.g_zerocopy.store(1);
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.flips.load() == 1);
    CHECK(r.m.live.load() == 0);
    CHECK(r.m.retains.load() == r.m.releases.load());
    CHECK(r.m.counter(kCntFlip) == 1);
    CHECK(r.m.counter(kCntAsyncFlip) == 1);
}

static void test_rejects_bad_head_and_pipe() {
    Rig r(2);
    Surface s{1, 0};
    CHECK(r.e.submit(2, (void *)0x1000, (void *)0x2000, &s, PhxZeroCopyFlipRequest{}, 1000) ==
          Engine::kSync);
    CHECK(r.e.submit(0, nullptr, (void *)0x2000, &s, PhxZeroCopyFlipRequest{}, 1000) ==
          Engine::kSync);
}

static void test_normal_completion_waits_for_next_tick() {
    Rig r;
    Surface s{1, 0};
    r.m.vbl.store(100);
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.last_program_seq.load() == 100);
    CHECK(r.e.owns_pipe((void *)0x1000, nullptr));
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 100) == Engine::kWaitTick);
    CHECK(r.m.counter(kCntVsyncWait) == 1);
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 101) == Engine::kComplete);
    CHECK(!r.e.owns_pipe((void *)0x1000, nullptr));
}

static void test_late_worker_captures_post_programming_seq() {
    Rig r;
    Surface s{1, 0};
    r.m.vbl.store(100);
    r.m.flip_advance_vbl.store(1);   // the VBL tick passes while zcFlip is programming
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.last_program_seq.load() == 101);
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 101) == Engine::kWaitTick);
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 102) == Engine::kComplete);
}

static void test_completion_without_vsync_or_clock_completes() {
    Rig r;
    Surface s{1, 0};
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.e.completion(0, false, true, 8333, 0, 0) == Engine::kComplete);
    CHECK(r.m.counter(kCntVsyncWait) == 0);
}

static void test_busy_wait_is_bounded_and_queue_replaces() {
    Rig r(1, kCallDeferred);
    Surface s1{1, 0}, s2{2, 0}, s3{3, 0};
    r.m.vbl.store(100);
    CHECK(r.submit(0, s1) == Engine::kStarted);
    const u64 before = r.m.clock_us.load();
    CHECK(r.submit(0, s2, (void *)0x1000, (void *)0x2000, 10416) == Engine::kQueued);
    const u64 waited = r.m.clock_us.load() - before;
    CHECK(waited == 10416);
    CHECK(r.m.counter(kCntWait) == 1);
    CHECK(r.m.max_wait.load() == 10416);
    // A third frame replaces the queued one; the replaced surface is released and counted.
    CHECK(r.submit(0, s3) == Engine::kQueued);
    CHECK(r.m.counter(kCntDrop) == 1);
    CHECK(s2.refs == 0);
    CHECK(r.m.retains.load() == 3);
    CHECK(r.m.releases.load() == 1);
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 2);
    CHECK(r.m.live.load() == 0);
    CHECK(r.m.releases.load() == 3);
    CHECK(r.m.signals.load() == 2);
    CHECK(r.m.counter(kCntFlip) == 2);
    CHECK(!r.e.busy((void *)0x1000));
}

static void test_completion_waits_while_busy() {
    Rig r(1, kCallDeferred);
    Surface s{1, 0};
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 100) == Engine::kWaitTick);
    r.m.run_deferred();
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 100) == Engine::kWaitTick);
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 101) == Engine::kComplete);
}

static void test_error_refusal_homes_and_demotes() {
    Rig r;
    Surface s{1, 0};
    r.m.flip_rc.store(kRCError);
    r.m.front.store(true);
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.flips.load() == 1);
    CHECK(r.m.homes.load() == 1);
    CHECK(r.m.counter(kCntRefused) == 1);
    CHECK(r.m.counter(kCntDemote) == 1);
    CHECK(r.m.demoted.load());
    CHECK(r.m.live.load() == 0);
    CHECK(r.submit(0, s) == Engine::kSync);
}

static void test_three_refusals_demote() {
    Rig r;
    Surface s{1, 0};
    r.m.flip_rc.store(kRCBadArgument);
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(!r.m.demoted.load());
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(!r.m.demoted.load());
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.demoted.load());
    CHECK(r.m.counter(kCntRefused) == 3);
    CHECK(r.m.counter(kCntDemote) == 1);
    CHECK(r.m.homes.load() == 0);
}

static void test_fault_clearing_zero_copy_demotes_at_once() {
    Rig r;
    Surface s{1, 0};
    r.m.flip_rc.store(kRCBadArgument);
    r.m.flip_clear_zerocopy.store(1);   // zcFlip's VM-fault handling clears the gate
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.demoted.load());
    CHECK(r.m.counter(kCntDemote) == 1);
    CHECK(r.submit(0, s) == Engine::kSync);
}

static void test_wait_ready_failure_demotes_without_flip() {
    Rig r;
    Surface s{1, 0};
    r.m.ready.store(0);
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.flips.load() == 0);
    CHECK(r.m.homes.load() == 0);
    CHECK(r.m.counter(kCntRefused) == 1);
    CHECK(r.m.demoted.load());
    CHECK(r.m.live.load() == 0);
}

static void test_busy_answer_is_late_not_refused() {
    Rig r;
    Surface s{1, 0};
    r.m.flip_rc.store(kRCBusy);
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.m.flips.load() == 1);
    CHECK(r.m.counter(kCntLate) == 1);
    CHECK(r.m.counter(kCntFlip) == 0);
    CHECK(r.m.counter(kCntRefused) == 0);
    CHECK(!r.m.demoted.load());
    CHECK(!r.e.owns_pipe((void *)0x1000, nullptr));
}

static void test_classify_scaled_and_status() {
    PhxZeroCopyFlipRequest r{};
    std::memset(&r, 0, sizeof r);
    r.width = kHidpiBackingW;
    r.height = kHidpiBackingH;
    r.pitch = kHidpiPitchBytes;
    r.pixelFormat = kPixelFormatBgra;
    CHECK(classify(kRCSuccess, 0, r) == kShown);
    CHECK(classify(kRCBusy, 0, r) == kKept);
    CHECK(classify(kRCNotReady, kStatusScaledWakeDeferred, r) == kDeferred);
    CHECK(classify(kRCNotReady, kStatusDisabled, r) == kDropped);
    CHECK(classify(kRCError, 0, r) == kRefused);
    r.width = 2560;
    CHECK(classify(kRCNotReady, kStatusDisabled, r) == kRefused);
}

static void test_scaled_deferred_and_asleep_dropped() {
    {
        Rig r;
        Surface s{1, 0};
        r.m.flip_rc.store(kRCNotReady);
        r.m.flip_status.store(kStatusScaledWakeDeferred);
        CHECK(r.submit_scaled(0, s) == Engine::kStarted);
        CHECK(r.m.counter(kCntDeferred) == 1);
        CHECK(r.m.counter(kCntRefused) == 0);
        CHECK(!r.m.demoted.load());
        CHECK(!r.e.owns_pipe((void *)0x1000, nullptr));
        CHECK(r.m.live.load() == 0);
    }
    {
        Rig r;
        Surface s{1, 0};
        r.m.flip_rc.store(kRCNotReady);
        r.m.flip_status.store(kStatusDisabled);
        CHECK(r.submit_scaled(0, s) == Engine::kStarted);
        CHECK(r.m.counter(kCntDeferred) == 0);
        CHECK(r.m.counter(kCntRefused) == 0);
        CHECK(!r.m.demoted.load());
        CHECK(r.m.homes.load() == 0);
        CHECK(r.m.live.load() == 0);
    }
}

static void test_drain_aborts_unprogrammed_worker() {
    Rig r(1, kCallDeferred);
    r.m.real_time = true;
    Surface s{1, 0};
    CHECK(r.submit(0, s) == Engine::kStarted);
    r.e.hold_all();   // a quiesce is now pending; the worker must not program
    std::thread drain([&] { CHECK(r.e.drain(0, 200000)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    r.m.run_deferred();
    drain.join();
    CHECK(r.m.flips.load() == 0);
    CHECK(r.m.live.load() == 0);
    CHECK(r.m.signals.load() == 1);
    CHECK(r.m.counter(kCntDrain) == 1);
    CHECK(!r.m.demoted.load());
    CHECK(r.e.active());   // the caller's hold survives the drain
    r.e.resume_all();
    CHECK(!r.e.active());
}

static void test_drain_timeout_is_fail_closed() {
    Rig r(1, kCallDeferred);
    Surface s{1, 0};
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(!r.e.drain(0, 1000));
    CHECK(r.m.demoted.load());
    CHECK(r.m.counter(kCntDrain) == 1);
    CHECK(r.m.counter(kCntDemote) == 1);
    CHECK(r.e.active());                       // the draining mark stays set
    CHECK(r.submit(0, s) == Engine::kSync);    // and the gate is off
    r.m.run_deferred();                        // let the abandoned worker exit
    CHECK(r.m.live.load() == 0);
    CHECK(r.m.flips.load() == 0);
}

static void test_hold_resume_gates_the_worker() {
    Rig r(1, kCallDeferred);
    Surface s1{1, 0}, s2{2, 0};
    CHECK(r.submit(0, s1) == Engine::kStarted);
    r.e.hold_all();
    CHECK(r.submit(0, s2) == Engine::kSync);   // a quiesce routes new frames to the sync path
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 0);
    r.e.resume_all();
    CHECK(r.submit(0, s2) == Engine::kStarted);
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 1);
    CHECK(r.m.live.load() == 0);
}

static void test_drain_preserves_existing_hold() {
    Rig r(1, kCallDeferred);
    Surface s{1, 0};
    r.e.hold_all();
    CHECK(r.e.active());
    CHECK(r.e.drain(0, 1000));    // idle, so the drain itself succeeds
    CHECK(r.e.active());          // ...but the pre-existing hold is still in force
    CHECK(r.submit(0, s) == Engine::kSync);
    r.e.resume_all();
    CHECK(!r.e.active());
    CHECK(r.submit(0, s) == Engine::kStarted);
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 1);
    CHECK(r.m.live.load() == 0);
}

static void test_drain_all_heads() {
    Rig r(2, kCallDeferred);
    r.m.real_time = true;
    Surface s1{1, 0}, s2{2, 0};
    CHECK(r.submit(0, s1) == Engine::kStarted);
    CHECK(r.submit(1, s2) == Engine::kStarted);
    std::thread drain([&] { CHECK(r.e.drain_all(200000)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    r.m.run_deferred();
    r.m.run_deferred();
    drain.join();
    CHECK(r.m.live.load() == 0);
    CHECK(r.m.counter(kCntDrain) == 2);
}

static void test_threaded_stress() {
    Rig r(1, kCallThread);
    r.m.real_time = true;
    r.m.ready_block_us.store(50);
    r.m.flip_block_us.store(30);

    std::atomic<bool> ticker_run{true};
    std::thread ticker([&] {
        while (ticker_run.load()) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            r.m.vbl.fetch_add(1);
        }
    });

    const int kFrames = 40;
    std::vector<Surface> surfaces;
    surfaces.reserve(kFrames);
    for (int i = 0; i < kFrames; ++i) surfaces.push_back(Surface{(unsigned)(i + 1), 0});

    int started = 0, queued = 0, dropped = 0, completed = 0;
    for (int i = 0; i < kFrames; ++i) {
        const Engine::SubmitResult sr = r.submit(0, surfaces[(size_t)i], (void *)0x1000,
                                                 (void *)0x2000, 20000);
        if (sr == Engine::kStarted) ++started;
        else if (sr == Engine::kQueued) ++queued;
        else ++dropped;
        // WindowServer polls isTransactionComplete until it answers.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (std::chrono::steady_clock::now() < deadline) {
            if (r.e.completion(0, true, true, 8333, r.m.clock_us.load(), r.m.vbl.load()) ==
                Engine::kComplete) {
                ++completed;
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    CHECK(r.e.drain_all(200000));
    ticker_run.store(false);
    ticker.join();

    CHECK(started > 0);
    CHECK(queued >= 0);
    CHECK(completed == kFrames);
    CHECK(dropped == 0);
    CHECK(r.m.live.load() == 0);
    CHECK(r.m.retains.load() == r.m.releases.load());
    CHECK(r.m.counter(kCntFlip) == r.m.flips.load());
    CHECK(r.m.counter(kCntRefused) == 0);
    CHECK(!r.m.demoted.load());
    CHECK(!r.e.active());
}

// Bug 2 regression: thread_call_allocate() can sleep, so every call is allocated in init(),
// before the engine is published and outside the queue lock; submit() never allocates.
static void test_alloc_preallocated_outside_lock() {
    Rig r(2);
    CHECK(r.m.alloc_calls.load() == 2);
    CHECK(r.m.alloc_under_lock.load() == 0);
    Surface s{1, 0};
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.submit(1, s) == Engine::kStarted);
    CHECK(r.m.alloc_calls.load() == 2);   // no hot-path allocation
    CHECK(r.m.alloc_under_lock.load() == 0);
    CHECK(r.m.live.load() == 0);
}

// Bug 1 regression: a gate that turns off during submit()'s bounded wait must be seen under the
// lock; the frame must not be queued and no worker may start for it.
static void test_submit_rechecks_gate_after_wait() {
    Rig r(1, kCallDeferred);
    Surface s1{1, 0}, s2{2, 0};
    CHECK(r.submit(0, s1) == Engine::kStarted);
    r.m.sleep_hook = [](void *ctx) { ((Mock *)ctx)->g_async.store(0); };
    CHECK(r.submit(0, s2, (void *)0x1000, (void *)0x2000, 10416) == Engine::kSync);
    CHECK(r.m.sleep_hook_fired.load() == 1);
    CHECK(r.m.retains.load() == 1);          // s2 was never retained or queued
    CHECK(r.m.counter(kCntDrop) == 0);
    r.m.run_deferred();                      // s1 sees the gate off and drops
    CHECK(r.m.flips.load() == 0);
    CHECK(r.m.live.load() == 0);
}

// Bug 1 regression, kQueued branch: hold_all() lands while submit() waits with the worker still
// busy; the locked re-check must return kSync instead of queueing a frame behind the hold.
static void test_submit_quiesce_after_wait_busy() {
    Rig r(1, kCallDeferred);
    r.m.real_time = true;
    Surface s1{1, 0}, s2{2, 0};
    CHECK(r.submit(0, s1) == Engine::kStarted);
    Engine::SubmitResult result = Engine::kStarted;
    r.m.wait_entered.store(0);
    r.m.sleep_hook = h_note_wait_entered;
    std::thread waiter([&] {
        result = r.submit(0, s2, (void *)0x1000, (void *)0x2000, 50000);
    });
    while (!r.m.wait_entered.load()) std::this_thread::yield();
    r.e.hold_all();
    waiter.join();
    CHECK(result == Engine::kSync);
    CHECK(r.m.retains.load() == 1);          // s2 was not queued
    CHECK(r.m.counter(kCntDrop) == 0);
    r.m.run_deferred();                      // s1 aborts under the hold
    CHECK(r.m.flips.load() == 0);
    CHECK(r.m.live.load() == 0);
    r.e.resume_all();
}

// Bug 1 regression, kStarted branch: the hold is set during the wait and the worker then clears
// busy; the locked re-check must still refuse to launch a new worker.
static void test_submit_quiesce_after_wait_idle() {
    Rig r(1, kCallDeferred);
    r.m.real_time = true;
    Surface s1{1, 0}, s2{2, 0};
    CHECK(r.submit(0, s1) == Engine::kStarted);
    Engine::SubmitResult result = Engine::kStarted;
    r.m.wait_entered.store(0);
    r.m.sleep_hook = h_note_wait_entered;
    std::thread waiter([&] {
        result = r.submit(0, s2, (void *)0x1000, (void *)0x2000, 200000);
    });
    while (!r.m.wait_entered.load()) std::this_thread::yield();
    r.e.hold_all();
    r.m.run_deferred();                      // clears busy, wakes the waiter
    waiter.join();
    CHECK(result == Engine::kSync);
    CHECK(r.m.retains.load() == 1);
    CHECK(r.m.flips.load() == 0);
    r.e.resume_all();
    CHECK(r.m.live.load() == 0);
}

// Bug 4 regression: holds are refcounted; one resume releases exactly one hold and a duplicate
// resume is clamped at zero instead of un-quiescing someone else's hold.
static void test_nested_holds_refcount() {
    Rig r(1, kCallDeferred);
    Surface s{1, 0};
    r.e.hold_all();
    r.e.hold_all();
    r.e.resume_all();
    CHECK(r.e.active());                     // one hold remains
    CHECK(r.submit(0, s) == Engine::kSync);
    r.e.resume_all();
    CHECK(!r.e.active());
    CHECK(r.submit(0, s) == Engine::kStarted);
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 1);
    r.e.resume_all();                        // duplicate: clamped at zero
    CHECK(!r.e.active());
    CHECK(r.submit(0, s) == Engine::kStarted);
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 2);
    CHECK(r.m.live.load() == 0);
}

// Bug 4 regression: a fail-closed drain timeout latches; resume_all() must not clear it, and only
// the explicit clear_fault_latch() (debug.phxfb_zc_async=1) restores async eligibility.
static void test_fault_latch_requires_explicit_clear() {
    Rig r(1, kCallDeferred);
    Surface s{1, 0};
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(!r.e.drain(0, 1000));              // timeout: fail-closed
    CHECK(r.m.demoted.load());
    CHECK(r.e.active());
    r.m.run_deferred();                      // the abandoned worker sees the latch and drops
    CHECK(r.m.flips.load() == 0);
    CHECK(r.m.live.load() == 0);
    r.e.resume_all();                        // must NOT release the latch
    CHECK(r.e.active());
    r.m.g_async.store(1);                    // simulate the operator re-opening the gate
    CHECK(r.submit(0, s) == Engine::kSync);  // still latched
    r.e.clear_fault_latch();
    CHECK(!r.e.active());
    CHECK(r.submit(0, s) == Engine::kStarted);
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 1);
    CHECK(r.m.live.load() == 0);
}

// Bug 3 regression: a mode switch holds even when the engine is idle between frames, and a
// concurrent submit cannot start or queue until resume_all().
static void test_mode_switch_quiesce_when_idle() {
    Rig r(1, kCallDeferred);
    Surface s{1, 0};
    CHECK(!r.e.active());
    r.e.hold_all();                          // setDisplayMode: hold FIRST
    CHECK(r.e.active());
    CHECK(r.e.drain(0, 1000));               // clean drain under the hold
    CHECK(r.e.active());
    CHECK(r.submit(0, s) == Engine::kSync);
    r.e.resume_all();
    CHECK(!r.e.active());
    CHECK(r.submit(0, s) == Engine::kStarted);
    r.m.run_deferred();
    CHECK(r.m.flips.load() == 1);
    CHECK(r.m.live.load() == 0);
}

// Bug 4 regression: the late-completion subtraction must not underflow when the caller's clock
// reading is earlier than the worker's.
static void test_completion_no_clock_underflow() {
    Rig r;
    Surface s{1, 0};
    r.m.vbl.store(100);
    CHECK(r.submit(0, s) == Engine::kStarted);
    CHECK(r.e.completion(0, true, true, 8333, 0, 100) == Engine::kWaitTick);
    CHECK(r.m.counter(kCntVsyncLate) == 0);
    CHECK(r.e.completion(0, true, true, 8333, r.m.clock_us.load(), 101) == Engine::kComplete);
}

int main() {
    test_default_off_and_gate_and();
    test_rejects_bad_head_and_pipe();
    test_normal_completion_waits_for_next_tick();
    test_late_worker_captures_post_programming_seq();
    test_completion_without_vsync_or_clock_completes();
    test_busy_wait_is_bounded_and_queue_replaces();
    test_completion_waits_while_busy();
    test_error_refusal_homes_and_demotes();
    test_three_refusals_demote();
    test_fault_clearing_zero_copy_demotes_at_once();
    test_wait_ready_failure_demotes_without_flip();
    test_busy_answer_is_late_not_refused();
    test_classify_scaled_and_status();
    test_scaled_deferred_and_asleep_dropped();
    test_drain_aborts_unprogrammed_worker();
    test_drain_timeout_is_fail_closed();
    test_hold_resume_gates_the_worker();
    test_drain_preserves_existing_hold();
    test_drain_all_heads();
    test_alloc_preallocated_outside_lock();
    test_submit_rechecks_gate_after_wait();
    test_submit_quiesce_after_wait_busy();
    test_submit_quiesce_after_wait_idle();
    test_nested_holds_refcount();
    test_fault_latch_requires_explicit_clear();
    test_mode_switch_quiesce_when_idle();
    test_completion_no_clock_underflow();
    test_threaded_stress();

    const unsigned checks = gChecks.load(), failures = gFailures.load();
    std::printf("phx_zc_async: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
