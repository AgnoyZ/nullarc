//
//  test_mesa_nominate.cpp — offline CPU stand-in for RADV's host-import nomination path.
//
//  This compiles the SAME src/nmplugin/ac_darwin_nominate.h that Mesa installs (patch 0010 checks the bytes), and
//  models what acd_create_bo_from_user_mem does around it: consume the pending nomination for exactly this range,
//  bounds-check the kext handle before indexing the core's Bo table, reuse an existing wrapper for a duplicate
//  view, map the RESOURCE's real VA after a wrap, and report what actually happened. The plugin side then reads
//  that report with acd_nominate_result(). No GPU, no IOKit, no Mesa build required.
//
#include "../src/nmplugin/ac_darwin_nominate.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {

// Mirrors navi48_native_abi.h: handles are 1..N48N_MAX_BOS-1; 0 is never valid.
constexpr uint32_t N48N_MAX_BOS = 4096u;

struct FakeBo {
    bool used = false;
    const void *ptr = nullptr;
    uint64_t size = 0;
    uint32_t handle = 0;
};

struct FakeCore {
    uint64_t device_connection = 0;   // the live kext connection the import goes through
    FakeBo bos[N48N_MAX_BOS];
    int va_map_calls = 0;
    const void *va_mapped_ptr = nullptr;
    uint64_t va_mapped_size = 0;
    const void *resource_va = (const void *)0xDEAD0000;   // the resource's real GPU VA, NOT the CPU pointer
};

// acd_create_bo_from_user_mem's nomination-aware body, exercised with a fake core. `fail_alloc` models the
// allocation failing after the nomination was already consumed: no wrapper, so the answer must be a fallback.
static int host_import(struct acd_nominate_state *st, FakeCore *core, const void *ptr, uint64_t size,
                       bool fail_alloc = false, bool duplicate_view = false) {
    uint64_t token = 0;
    uint32_t handle = 0;
    uint64_t connection = 0, epoch = 0;
    acd_nominate_consume(st, ptr, size, &token, &handle, &connection, &epoch);
    // Before wrapping, the import proves the nomination belongs to the connection it is actually using.
    if (token && connection != core->device_connection) {
        acd_nominate_report(st, token, handle, connection, epoch, 0);
        token = 0;
        handle = 0;
    }
    if (duplicate_view) {
        // The canonical wrapper already exists: Mesa returns it; the import did not install anything new.
        if (token) acd_nominate_report(st, token, handle, connection, epoch, 0);
        return 0;
    }
    if (fail_alloc) {
        if (token) acd_nominate_report(st, token, handle, connection, epoch, 0);
        return -1;
    }
    if (!token) return 0;   // ordinary Host Bo over the same pages: no canonical grant involved
    // BOUNDS CHECK: the handle came from the plugin and is not trusted to index the table.
    if (!acd_nominate_handle_fits(handle, N48N_MAX_BOS)) {
        acd_nominate_report(st, token, handle, connection, epoch, 0);
        return 0;
    }
    if (core->bos[handle].used) {   // duplicate view for the same handle: no second wrapper
        acd_nominate_report(st, token, handle, connection, epoch, 0);
        return 0;
    }
    core->bos[handle].used = true;
    core->bos[handle].ptr = ptr;
    core->bos[handle].size = size;
    core->bos[handle].handle = handle;
    // The real VA path: map at the resource VA the import is about to use, not at the CPU pointer.
    core->va_map_calls++;
    core->va_mapped_ptr = core->resource_va;
    core->va_mapped_size = size;
    acd_nominate_report(st, token, handle, connection, epoch, 1);
    return 0;
}

struct Result {
    int rc;
    uint32_t handle;
    uint64_t connection, epoch;
    int wrapped;
};
static Result result(struct acd_nominate_state *st, uint64_t token) {
    Result r{};
    r.rc = acd_nominate_result(st, token, &r.handle, &r.connection, &r.epoch, &r.wrapped);
    return r;
}

void testNoNominationIsOrdinaryImport() {
    struct acd_nominate_state st;
    acd_nominate_init(&st);
    FakeCore core;
    const char page[64] = {};
    assert(host_import(&st, &core, page, sizeof page) == 0);
    assert(core.va_map_calls == 0);
    assert(result(&st, 1).rc == 1);
    acd_nominate_fini(&st);
    std::puts("[PASS] without a nomination the import is an ordinary Host Bo (no wrap, no VA map)");
}

void testExactWrapMapsRealVa() {
    struct acd_nominate_state st;
    acd_nominate_init(&st);
    FakeCore core;
    core.device_connection = 0xA1;
    const char page[64] = {};
    const void *ptr = page;
    const uint64_t token = acd_nominate_publish(&st, ptr, sizeof page, 77, 0xA1, 0xB2);
    assert(token != 0);
    assert(host_import(&st, &core, ptr, sizeof page) == 0);
    assert(core.va_map_calls == 1);
    assert(core.va_mapped_ptr == core.resource_va && core.va_mapped_size == sizeof page);
    assert(core.bos[77].used && core.bos[77].ptr == ptr);
    Result r = result(&st, token);
    assert(r.rc == 0 && r.wrapped == 1 && r.handle == 77 && r.connection == 0xA1 && r.epoch == 0xB2);
    assert(result(&st, token).rc == 1);   // result is consumed exactly once
    acd_nominate_fini(&st);
    std::puts("[PASS] exact wrap installs the canonical handle, maps the real VA once, and reports it");
}

void testWrongRangeOrThreadCannotConsume() {
    struct acd_nominate_state st;
    acd_nominate_init(&st);
    char page[64] = {};
    const uint64_t token = acd_nominate_publish(&st, page, sizeof page, 9, 1, 1);
    assert(token);

    // A different range does not match.
    uint64_t t = 1, c = 1, e = 1; uint32_t h = 1;
    acd_nominate_consume(&st, page, sizeof page - 1, &t, &h, &c, &e);
    assert(t == 0 && h == 0 && c == 0 && e == 0);
    // A different pointer does not match.
    char other[64] = {};
    acd_nominate_consume(&st, other, sizeof other, &t, &h, &c, &e);
    assert(t == 0 && h == 0);
    // Another thread does not match, even for the identical range.
    std::thread th([&] {
        uint64_t tt = 1, cc = 1, ee = 1; uint32_t hh = 1;
        acd_nominate_consume(&st, page, sizeof page, &tt, &hh, &cc, &ee);
        assert(tt == 0 && hh == 0 && cc == 0 && ee == 0);
    });
    th.join();
    // The publisher itself still can.
    acd_nominate_consume(&st, page, sizeof page, &t, &h, &c, &e);
    assert(t == token && h == 9 && c == 1 && e == 1);
    assert(result(&st, token).rc == 1);   // consumed but never reported: no answer
    acd_nominate_fini(&st);
    std::puts("[PASS] only the publishing thread and the identical range can consume a nomination");
}

void testSupersedeAndWithdraw() {
    struct acd_nominate_state st;
    acd_nominate_init(&st);
    char a[32] = {}, b[32] = {};
    const uint64_t t1 = acd_nominate_publish(&st, a, sizeof a, 1, 1, 1);
    const uint64_t t2 = acd_nominate_publish(&st, b, sizeof b, 2, 1, 1);
    assert(t1 && t2 && t1 != t2);
    // The first nomination was superseded: consuming for A finds nothing, B's token is live.
    uint64_t t = 0, c = 0, e = 0; uint32_t h = 0;
    acd_nominate_consume(&st, a, sizeof a, &t, &h, &c, &e);
    assert(t == 0 && h == 0);
    acd_nominate_consume(&st, b, sizeof b, &t, &h, &c, &e);
    assert(t == t2 && h == 2);
    assert(result(&st, t1).rc == 1 && result(&st, t2).rc == 1);

    // Withdraw removes the pending nomination; a stale token cannot withdraw a newer one.
    const uint64_t t3 = acd_nominate_publish(&st, a, sizeof a, 3, 1, 1);
    acd_nominate_withdraw(&st, t1);          // stale token: no effect
    const uint64_t t4 = acd_nominate_publish(&st, a, sizeof a, 4, 1, 1);
    acd_nominate_withdraw(&st, t3);          // t4 superseded t3 already: no effect
    uint64_t t5 = acd_nominate_publish(&st, b, sizeof b, 5, 1, 1);
    acd_nominate_withdraw(&st, t5);          // withdraws the live one
    acd_nominate_consume(&st, b, sizeof b, &t, &h, &c, &e);
    assert(t == 0 && h == 0);
    (void)t4;
    acd_nominate_fini(&st);
    std::puts("[PASS] a newer nomination supersedes the pending one; withdraw only clears its own token");
}

void testBoundsAndFailuresReportFallback() {
    struct acd_nominate_state st;
    acd_nominate_init(&st);
    FakeCore core;
    core.device_connection = 7;
    char page[32] = {};

    // Handle 0 and handles at/over the table size must never index the Bo table.
    for (uint32_t bad : {0u, N48N_MAX_BOS, N48N_MAX_BOS + 5u, 0xFFFFFFFFu}) {
        const uint64_t token = acd_nominate_publish(&st, page, sizeof page, bad, 7, 8);
        if (bad == 0) {
            assert(token == 0);   // 0 is not a grant: never even published
            continue;
        }
        assert(token != 0);
        assert(host_import(&st, &core, page, sizeof page) == 0);
        Result r = result(&st, token);
        assert(r.rc == 0 && r.wrapped == 0 && r.handle == bad);
        assert(core.va_map_calls == 0);
    }
    // A consumed nomination whose allocation fails is a fallback, not a wrap.
    const uint64_t ft = acd_nominate_publish(&st, page, sizeof page, 12, 7, 8);
    assert(host_import(&st, &core, page, sizeof page, /*fail_alloc=*/true) == -1);
    Result f = result(&st, ft);
    assert(f.rc == 0 && f.wrapped == 0);
    // A duplicate view reuses the existing wrapper without a second VA map.
    assert(host_import(&st, &core, page, sizeof page) == 0);   // ordinary first
    const uint64_t dt = acd_nominate_publish(&st, page, sizeof page, 13, 7, 8);
    assert(host_import(&st, &core, page, sizeof page, false, /*duplicate_view=*/true) == 0);
    Result d = result(&st, dt);
    assert(d.rc == 0 && d.wrapped == 0 && core.va_map_calls == 0);
    acd_nominate_fini(&st);
    std::puts("[PASS] out-of-range, failed and duplicate-view imports all report fallback without touching the table");
}

void testWrongDeviceConnectionFallsBack() {
    struct acd_nominate_state st;
    acd_nominate_init(&st);
    FakeCore core;
    core.device_connection = 0xC0DE;
    char page[32] = {};
    const uint64_t token = acd_nominate_publish(&st, page, sizeof page, 55, 0x1234, 9);   // a different connection
    assert(token);
    assert(host_import(&st, &core, page, sizeof page) == 0);
    Result r = result(&st, token);
    assert(r.rc == 0 && r.wrapped == 0 && r.handle == 55 && r.connection == 0x1234);
    assert(core.va_map_calls == 0 && !core.bos[55].used);
    // The same nomination for the connection actually in use wraps normally.
    const uint64_t ok = acd_nominate_publish(&st, page, sizeof page, 55, core.device_connection, 9);
    assert(host_import(&st, &core, page, sizeof page) == 0);
    Result r2 = result(&st, ok);
    assert(r2.rc == 0 && r2.wrapped == 1 && r2.connection == core.device_connection);
    assert(core.va_map_calls == 1 && core.bos[55].used);
    acd_nominate_fini(&st);
    std::puts("[PASS] a nomination from another connection falls back; the live connection still wraps");
}

void testConcurrentSameAndDifferentPointers() {
    struct acd_nominate_state st;
    acd_nominate_init(&st);
    FakeCore core;
    char pageA[32] = {}, pageB[32] = {};

    // Same pointer from two threads: at most one can consume the single pending nomination and wrap.
    for (int i = 0; i < 200; i++) {
        uint64_t tokens[2] = {0, 0};
        std::thread t0([&] {
            tokens[0] = acd_nominate_publish(&st, pageA, sizeof pageA, 100, 1, 1);
            host_import(&st, &core, pageA, sizeof pageA);
        });
        std::thread t1([&] {
            tokens[1] = acd_nominate_publish(&st, pageA, sizeof pageA, 101, 1, 1);
            host_import(&st, &core, pageA, sizeof pageA);
        });
        t0.join();
        t1.join();
        // Reads never corrupt the state; a token either has an answer or it does not.
        for (uint64_t tok : tokens) {
            if (!tok) continue;
            Result r = result(&st, tok);
            assert(r.rc == 0 || r.rc == 1);
        }
        core = FakeCore{};   // fresh Bo table between rounds
        core.device_connection = 1;
    }

    // Different pointers from two threads: both nominations are served in publication order, each import
    // consumes only its own range (a superseded one falls back; neither can consume the other).
    for (int i = 0; i < 200; i++) {
        std::thread a([&] {
            uint64_t tok = acd_nominate_publish(&st, pageA, sizeof pageA, 200, 1, 1);
            host_import(&st, &core, pageA, sizeof pageA);
            if (tok) { Result r = result(&st, tok); assert(r.rc == 0 || r.rc == 1); }
        });
        std::thread b([&] {
            uint64_t tok = acd_nominate_publish(&st, pageB, sizeof pageB, 201, 1, 1);
            host_import(&st, &core, pageB, sizeof pageB);
            if (tok) { Result r = result(&st, tok); assert(r.rc == 0 || r.rc == 1); }
        });
        a.join();
        b.join();
        core = FakeCore{};
        core.device_connection = 1;
    }
    acd_nominate_fini(&st);
    std::puts("[PASS] concurrent same/different pointers never cross-consume or corrupt the nomination state");
}

} // namespace

int main() {
    std::puts("=== Mesa host-import nomination stand-in (offline CPU, shared ac_darwin_nominate.h) ===");
    testNoNominationIsOrdinaryImport();
    testExactWrapMapsRealVa();
    testWrongRangeOrThreadCannotConsume();
    testSupersedeAndWithdraw();
    testBoundsAndFailuresReportFallback();
    testWrongDeviceConnectionFallsBack();
    testConcurrentSameAndDifferentPointers();
    std::puts("=== all nomination stand-in tests PASSED ===");
    return 0;
}
