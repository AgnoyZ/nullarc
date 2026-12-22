// SPDX-License-Identifier: MIT
// Copyright (c) 2026 NullArc Contributors
//
// test_surf_share_lifecycle.cpp — Wave 11 (W11-NM1 / Item 235) offline ASan/UBSan lifecycle regression.
//
// Exercises the real production src/nmplugin/nvmtl_surf_share.c + src/uapi/phx_surf_share_c.cpp +
// src/uapi/phx_surf_share_client.cpp against FakeSurfShareWorld with the real kernel 64-entry cap enabled
// (`setMaxLiveEntries(64)`). No GPU, IOKit, Metal or Vulkan object is created.
//
// Pinned invariants:
//   1. Churning >64 distinct surfaces (256 across sliding batches & sequential churn) through bind -> claim ->
//      retire never hits NoResources (reason=1, used=64, cap=64), keeps liveEntryCount() == live_count() <= 64,
//      leaves 0 live kernel entries at completion, and issues 0 invalid/double releases.
//   2. Unowned exports (import failure or owns == 0 fallback) released via nvmtl_surf_share_release_if_unowned()
//      never leak slots across >64 surfaces, never double-release on repeat calls, and NEVER disturb an active
//      owner (refs > 0).
//   3. VRAM direct grants via nvmtl_surf_share_acquire_direct_grant() refcount cleanly across multiple wrappers,
//      release once on the last retire, and churn >64 surfaces with 0 leaks and 0 double-releases.
//   4. Teardown via nvmtl_surf_share_close() releases live bindings on the open connection with 0 leaks and 0
//      double-releases when stale grants are retired later (even across numeric BO handle reuse on a reopened
//      connection).
//   5. Process-level scoping (nvmtl_surf_share_process_eligible + nvmtl_surf_share_note_conf_default) keeps
//      ordinary desktop apps off global selector-23 when NVMTL_PHX_SURFSHARE=1 comes only from nvrm610.conf,
//      while preserving WindowServer, native-render/G2/present/bus opt-in, NVMTL_PHX_SS_EVIDENCE=1,
//      NVMTL_PHX_SURFSHARE=all, and explicit per-process NVMTL_PHX_SURFSHARE=1.
//   6. Surface-usage eligibility (nvmtl_surf_share_usage_eligible) skips explicit read-only sampled surfaces
//      while admitting writable, render-target, FBO, drawable, Unknown, and on-demand promoted surfaces.
//
#include "fake_surf_share.h"
#include "../src/nmplugin/nvmtl_surf_share.h"
#include "../src/uapi/phx_surf_share_c.h"
#include "../src/uapi/phx_surf_share_client.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>
#include <vector>

extern "C" {
struct nvmtl_ss_provider {
    uint32_t version;
    void *(*adopt_connection)(uint64_t, uint64_t, int *);
    void (*clear_registration)(uint64_t, uint64_t);
    void (*note_submit)(uint64_t, uint32_t, uint32_t, uint32_t);
    uint64_t (*registration_epoch)(uint64_t, uint64_t);
    int (*authorized)(uint64_t, uint64_t);
};
uint64_t nvmtl_ss_connection(void);
uint64_t nvmtl_ss_epoch(void);
void *nvmtl_ss_provider_adopt_for_test(uint64_t connection, int *capable_out);
void nvmtl_ss_provider_clear_for_test(uint64_t connection, uint64_t registration);
}

extern phx::share::Transport *(*gPhxSsTransportFactory)();

namespace {

constexpr size_t kKernelShareCap = 64;

phxtest::FakeSurfShareWorld *gWorld = nullptr;
phxtest::FakeSurfShareTransport *gNext = nullptr;
uint64_t gConn = 0;

static struct nvmtl_ss_provider *gInstalled = nullptr;

static int fakeAvailable(void) { return 3; }
static void fakeSetProvider(const struct nvmtl_ss_provider *p) {
    gInstalled = const_cast<struct nvmtl_ss_provider *>(p);
}
static void fakeDeclareTarget(uint64_t, uint32_t, uint32_t, uint32_t) {}
static void fakeClearTarget(uint64_t) {}
static int fakeSubmitReceipt(uint64_t, uint32_t *, uint32_t *, uint32_t *, uint64_t *) { return 0; }

struct FakeNom {
    bool used = false;
    uint64_t token = 0;
    const void *ptr = nullptr;
    uint64_t size = 0;
    uint32_t handle = 0;
    uint64_t connection = 0, epoch = 0;
};
struct FakeAnswer {
    bool used = false;
    uint64_t token = 0;
    uint32_t handle = 0;
    uint64_t connection = 0, epoch = 0;
    uint32_t wrapped = 0;
};

static pthread_mutex_t gNomLock = PTHREAD_MUTEX_INITIALIZER;
static FakeNom gNom;
static FakeAnswer gAnswers[16];
static unsigned gAnswerPos = 0, gNomToken = 0;

static uint64_t fakeNominateV2(const void *ptr, uint64_t size, uint32_t handle, uint64_t connection,
                               uint64_t epoch) {
    if (!ptr || !size || !handle) return 0;
    pthread_mutex_lock(&gNomLock);
    const uint64_t token = ++gNomToken;
    gNom = FakeNom{true, token, ptr, size, handle, connection, epoch};
    pthread_mutex_unlock(&gNomLock);
    return token;
}

static void fakeClearNominateV2(uint64_t token) {
    pthread_mutex_lock(&gNomLock);
    if (gNom.used && gNom.token == token) gNom = FakeNom{};
    pthread_mutex_unlock(&gNomLock);
}

static int fakeImportResult(uint64_t token, uint32_t *handle, uint64_t *connection, uint64_t *epoch,
                            uint32_t *wrapped) {
    if (handle) *handle = 0;
    if (connection) *connection = 0;
    if (epoch) *epoch = 0;
    if (wrapped) *wrapped = 0;
    if (!token) return -1;
    pthread_mutex_lock(&gNomLock);
    for (auto &a : gAnswers) {
        if (a.used && a.token == token) {
            if (handle) *handle = a.handle;
            if (connection) *connection = a.connection;
            if (epoch) *epoch = a.epoch;
            if (wrapped) *wrapped = a.wrapped;
            a.used = false;
            pthread_mutex_unlock(&gNomLock);
            return 0;
        }
    }
    pthread_mutex_unlock(&gNomLock);
    return -1;
}

struct FakeImportCtx {
    int wrap = 1;       // 1 = exact wrap (owns=1); 0 = Host BO fallback (owns=0)
    int fail = 0;       // 1 = import callback fails
};

static int fakeImportCb(void *raw, const void *base, uint64_t span) {
    auto *ctx = static_cast<FakeImportCtx *>(raw);
    pthread_mutex_lock(&gNomLock);
    if (gNom.used && gNom.ptr == base && gNom.size == span) {
        FakeNom n = gNom;
        gNom = FakeNom{};
        gAnswers[gAnswerPos++ % 16] = FakeAnswer{
            true, n.token, n.handle, n.connection, n.epoch,
            (!ctx->fail && ctx->wrap) ? 1u : 0u
        };
    }
    pthread_mutex_unlock(&gNomLock);
    return ctx->fail ? -1 : 0;
}

phx::share::Transport *fakeFactory() { return gNext; }

void ensureProviderRegistered() {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    nvmtl_surf_share_note_conf_default(0);
    if (!gInstalled) {
        nvmtl_surf_share_register_provider(RTLD_DEFAULT);
        assert(gInstalled && gInstalled->version == 3);
    }
    nvmtl_ss_test_set_nominate_available(1);
}

void resetNomState() {
    pthread_mutex_lock(&gNomLock);
    gNom = FakeNom{};
    for (auto &a : gAnswers) a = FakeAnswer{};
    gAnswerPos = 0;
    pthread_mutex_unlock(&gNomLock);
}

phx_ss_client *adoptFresh(phxtest::FakeSurfShareWorld &world, phxtest::FakeSurfShareTransport **connOut,
                          uint64_t *idOut) {
    phxtest::FakeSurfShareTransport *conn = world.connect(true);
    const uint64_t cid = world.idOf(conn);
    gWorld = &world;
    gNext = conn;
    gConn = cid;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    assert(c && capable);
    phx_ss_adopt_process_client(c);
    void *borrowed = nvmtl_ss_provider_adopt_for_test(cid, &capable);
    assert(borrowed == c && capable);
    if (connOut) *connOut = conn;
    if (idOut) *idOut = cid;
    return c;
}

// 1. Churn >64 distinct surfaces under the real 64-entry kernel table cap.
void testChurnOver64NoResources() {
    ensureProviderRegistered();
    resetNomState();
    phxtest::FakeSurfShareWorld world;
    world.setMaxLiveEntries(kKernelShareCap);
    phxtest::FakeSurfShareTransport *conn = nullptr;
    uint64_t cid = 0;
    phx_ss_client *c = adoptFresh(world, &conn, &cid);

    constexpr unsigned kTotalSurfaces = 256;
    constexpr size_t kWindow = 48;
    std::vector<nvmtl_ss_grant> liveGrants;
    liveGrants.reserve(kWindow);

    for (unsigned i = 0; i < kTotalSurfaces; ++i) {
        const uint32_t sid = 0x1000u + i;
        assert(nvmtl_surf_share_bind(sid, 0, 1, 1280, 720, 5120, 3686400ull) == 0);
        FakeImportCtx ctx{1, 0};
        nvmtl_ss_grant grant{};
        int owns = 0;
        const void *base = reinterpret_cast<const void *>(0x200000ull + static_cast<uintptr_t>(i) * 0x10000ull);
        assert(nvmtl_surf_share_import_host(sid, base, 3686400ull, fakeImportCb, &ctx, &grant, &owns) == 0);
        assert(owns == 1 && grant.bo != 0 && grant.surfaceID == sid && grant.connection == cid);
        liveGrants.push_back(grant);

        assert(world.liveEntryCount() <= kKernelShareCap);
        assert(nvmtl_surf_share_live_count() == world.liveEntryCount());

        if (liveGrants.size() >= kWindow) {
            // Retire oldest grant in sliding window: frees 1 kernel entry & 1 plugin binding slot.
            nvmtl_ss_grant oldest = liveGrants.front();
            liveGrants.erase(liveGrants.begin());
            assert(nvmtl_surf_share_retire_grant(&oldest) == 0);
            // Repeat retire of the same grant must be a no-op with zero invalid releases.
            assert(nvmtl_surf_share_retire_grant(&oldest) == -1);
            assert(nvmtl_surf_share_live_count() == world.liveEntryCount());
        }
    }

    for (const auto &g : liveGrants) {
        assert(nvmtl_surf_share_retire_grant(&g) == 0);
        assert(nvmtl_surf_share_retire_grant(&g) == -1);
    }
    liveGrants.clear();

    assert(world.liveEntryCount() == 0);
    assert(nvmtl_surf_share_live_count() == 0);
    assert(conn->liveBoCount() == 0);
    assert(conn->invalidReleases() == 0);
    assert(world.entryCount() == kTotalSurfaces);

    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] churn 256 surfaces under 64-entry kernel cap: 0 NoResources, 0 leaks, 0 double-releases");
}

// 2. Unowned export cleanup across >64 failed / owns==0 imports, while preserving active refs>0 owners.
void testUnownedCleanupAndOwnerProtection() {
    ensureProviderRegistered();
    resetNomState();
    phxtest::FakeSurfShareWorld world;
    world.setMaxLiveEntries(kKernelShareCap);
    phxtest::FakeSurfShareTransport *conn = nullptr;
    phx_ss_client *c = adoptFresh(world, &conn, nullptr);

    // (a) 128 distinct surfaces whose imports either fall back (owns==0) or fail outright:
    //     calling nvmtl_surf_share_release_if_unowned() frees every unclaimed slot immediately.
    for (unsigned i = 0; i < 128; ++i) {
        const uint32_t sid = 0x2000u + i;
        assert(nvmtl_surf_share_bind(sid, 0, 1, 640, 480, 2560, 1228800ull) == 0);
        FakeImportCtx ctx{0, (i % 2 == 1) ? 1 : 0};
        nvmtl_ss_grant grant{};
        int owns = 1;
        const void *base = reinterpret_cast<const void *>(0x400000ull + static_cast<uintptr_t>(i) * 0x10000ull);
        const int rc = nvmtl_surf_share_import_host(sid, base, 1228800ull, fakeImportCb, &ctx, &grant, &owns);
        if (ctx.fail) {
            assert(rc != 0);
        } else {
            assert(rc == 0 && owns == 0);
        }
        assert(nvmtl_surf_share_release_if_unowned(sid) == 0);
        // Repeat call is a clean no-op (no double release).
        assert(nvmtl_surf_share_release_if_unowned(sid) == -1);
        assert(world.liveEntryCount() == 0);
        assert(nvmtl_surf_share_live_count() == 0);
    }

    // (b) Owner protection: a surface with a live refs>0 owner must NOT be released by release_if_unowned().
    const uint32_t kOwnedSid = 0x2F01u;
    assert(nvmtl_surf_share_bind(kOwnedSid, 0, 1, 1920, 1080, 7680, 8294400ull) == 0);
    FakeImportCtx wrapCtx{1, 0};
    nvmtl_ss_grant ownerGrant{};
    int owns = 0;
    assert(nvmtl_surf_share_import_host(kOwnedSid, reinterpret_cast<const void *>(0x600000ull), 8294400ull,
                                        fakeImportCb, &wrapCtx, &ownerGrant, &owns) == 0);
    assert(owns == 1 && ownerGrant.bo != 0);

    // Second view falls back (owns==0) and tries release_if_unowned -> must refuse and keep owner intact.
    const int callsBefore = conn->calls();
    assert(nvmtl_surf_share_release_if_unowned(kOwnedSid) == -1);
    assert(conn->calls() == callsBefore);
    assert(world.liveEntryCount() == 1);
    assert(nvmtl_surf_share_live_count() == 1);
    nvmtl_ss_grant still{};
    assert(nvmtl_surf_share_grant(kOwnedSid, &still) == 0 && still.bo == ownerGrant.bo);

    // Real owner retires -> single RELEASE.
    assert(nvmtl_surf_share_retire_grant(&ownerGrant) == 0);
    assert(world.liveEntryCount() == 0);
    assert(nvmtl_surf_share_live_count() == 0);
    assert(conn->invalidReleases() == 0);

    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] unowned export cleanup frees 128 unclaimed slots and never disturbs live refs>0 owners");
}

// 3. Direct VRAM grant refcounting & >64 churn.
void testDirectVramGrantLifecycle() {
    ensureProviderRegistered();
    resetNomState();
    phxtest::FakeSurfShareWorld world;
    world.setMaxLiveEntries(kKernelShareCap);
    phxtest::FakeSurfShareTransport *conn = nullptr;
    phx_ss_client *c = adoptFresh(world, &conn, nullptr);

    // Two VRAM wrappers share one bound surface: first retire drops refs 2->1, second drops 1->0 and RELEASEs.
    const uint32_t kSharedSid = 0x3000u;
    assert(nvmtl_surf_share_bind(kSharedSid, 0, 1, 1024, 1024, 4096, 4194304ull) == 0);
    nvmtl_ss_grant g1{}, g2{};
    assert(nvmtl_surf_share_acquire_direct_grant(kSharedSid, &g1) == 0 && g1.bo != 0);
    assert(nvmtl_surf_share_acquire_direct_grant(kSharedSid, &g2) == 0 && g2.bo == g1.bo);
    assert(nvmtl_surf_share_release_if_unowned(kSharedSid) == -1);
    assert(nvmtl_surf_share_retire_grant(&g1) == 0);
    assert(world.liveEntryCount() == 1);
    assert(nvmtl_surf_share_live_count() == 1);
    assert(nvmtl_surf_share_retire_grant(&g2) == 0);
    assert(world.liveEntryCount() == 0);
    assert(nvmtl_surf_share_live_count() == 0);
    assert(nvmtl_surf_share_retire_grant(&g2) == -1);

    // Churn 128 VRAM surfaces sequentially under the 64-entry cap.
    for (unsigned i = 0; i < 128; ++i) {
        const uint32_t sid = 0x3100u + i;
        assert(nvmtl_surf_share_bind(sid, 0, 1, 512, 512, 2048, 1048576ull) == 0);
        nvmtl_ss_grant vg{};
        assert(nvmtl_surf_share_acquire_direct_grant(sid, &vg) == 0 && vg.bo != 0);
        assert(nvmtl_surf_share_retire_grant(&vg) == 0);
        assert(world.liveEntryCount() == 0);
    }
    assert(conn->invalidReleases() == 0);

    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] VRAM direct grants refcount cleanly and churn 128 surfaces with 0 leaks/double-releases");
}

// 4. Provider clear / close teardown releases live slots with zero double-release across numeric handle reuse.
void testCloseTeardownAndReopenNoDoubleRelease() {
    ensureProviderRegistered();
    resetNomState();
    phxtest::FakeSurfShareWorld world;
    world.setMaxLiveEntries(kKernelShareCap);
    phxtest::FakeSurfShareTransport *conn1 = nullptr;
    phx_ss_client *c1 = adoptFresh(world, &conn1, nullptr);
    conn1->setNextBo(500);

    std::vector<nvmtl_ss_grant> oldGrants;
    for (unsigned i = 0; i < 32; ++i) {
        const uint32_t sid = 0x4000u + i;
        assert(nvmtl_surf_share_bind(sid, 0, 1, 800, 600, 3200, 1920000ull) == 0);
        nvmtl_ss_grant g{};
        assert(nvmtl_surf_share_acquire_direct_grant(sid, &g) == 0);
        oldGrants.push_back(g);
    }
    assert(world.liveEntryCount() == 32);
    assert(nvmtl_surf_share_live_count() == 32);

    // Close tears down all 32 live bindings on conn1 while conn1 is still open.
    nvmtl_surf_share_close();
    assert(world.liveEntryCount() == 0);
    assert(nvmtl_surf_share_live_count() == 0);
    assert(conn1->liveBoCount() == 0);
    assert(conn1->releaseCalls() == 32);
    assert(conn1->invalidReleases() == 0);

    // Late retire of old grants after close must be a no-op (zero selector calls, zero double-release).
    const int c1CallsAfterClose = conn1->calls();
    for (const auto &g : oldGrants) {
        assert(nvmtl_surf_share_retire_grant(&g) == -1);
    }
    assert(conn1->calls() == c1CallsAfterClose);
    assert(conn1->invalidReleases() == 0);

    // Reopen a new connection reusing the exact same numeric BO handles (500..531).
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c1);

    phxtest::FakeSurfShareTransport *conn2 = nullptr;
    phx_ss_client *c2 = adoptFresh(world, &conn2, nullptr);
    conn2->setNextBo(500);

    std::vector<nvmtl_ss_grant> newGrants;
    for (unsigned i = 0; i < 32; ++i) {
        const uint32_t sid = 0x4000u + i;
        assert(nvmtl_surf_share_bind(sid, 0, 1, 800, 600, 3200, 1920000ull) == 0);
        nvmtl_ss_grant g{};
        assert(nvmtl_surf_share_acquire_direct_grant(sid, &g) == 0);
        assert(g.bo == oldGrants[i].bo);
        assert(g.epoch != oldGrants[i].epoch);
        newGrants.push_back(g);
    }
    // Stale old grants must NEVER touch conn2's identically numbered handles!
    const int c2CallsBeforeStale = conn2->calls();
    for (const auto &g : oldGrants) {
        assert(nvmtl_surf_share_retire_grant(&g) == -1);
    }
    assert(conn2->calls() == c2CallsBeforeStale);
    assert(world.liveEntryCount() == 32);

    nvmtl_surf_share_close();
    assert(world.liveEntryCount() == 0);
    assert(conn2->releaseCalls() == 32);
    assert(conn2->invalidReleases() == 0);
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c2);
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] teardown close releases all live slots with 0 leaks and 0 double-releases across handle reuse");
}

// 4b. Wave 14E (Item 259): process-exit release-all closes remaining live bindings (including refs > 0 grants
// held by the final drawables' keep entries) exactly once, leaves surfshare_live_end == 0, and never double-releases.
void testExitReleaseAllClosesLiveBindingsOnce() {
    ensureProviderRegistered();
    resetNomState();
    phxtest::FakeSurfShareWorld world;
    world.setMaxLiveEntries(kKernelShareCap);
    phxtest::FakeSurfShareTransport *conn = nullptr;
    phx_ss_client *c = adoptFresh(world, &conn, nullptr);

    nvmtl_surf_share_stats_reset();
    std::vector<nvmtl_ss_grant> grants;
    for (unsigned i = 0; i < 3; ++i) {
        const uint32_t sid = 0x5000u + i;
        assert(nvmtl_surf_share_bind(sid, 0, 1, 640, 360, 2560, 921600ull) == 0);
        if (i < 2) {
            nvmtl_ss_grant g{};
            assert(nvmtl_surf_share_acquire_direct_grant(sid, &g) == 0);
            grants.push_back(g);
        }
    }
    nvmtl_surf_share_stats before{};
    nvmtl_surf_share_stats_get(&before);
    assert(before.exports == 3 && before.releases == 0 && before.live == 3);

    // Normal runtime safety is unchanged: an owned (refs > 0) grant is never released by the unowned-cleanup path.
    assert(nvmtl_surf_share_release_if_unowned(0x5000u) == -1);
    assert(world.liveEntryCount() == 3);
    assert(nvmtl_surf_share_live_count() == 3);

    // Exit teardown releases every live binding exactly once, including refs > 0 and unowned entries.
    const int callsBefore = conn->calls();
    assert(nvmtl_surf_share_release_all_for_exit() == 3u);
    assert(world.liveEntryCount() == 0);
    assert(nvmtl_surf_share_live_count() == 0);
    assert(conn->liveBoCount() == 0);
    assert(conn->releaseCalls() == 3);
    assert(conn->invalidReleases() == 0);
    assert(conn->calls() == callsBefore + 3);
    nvmtl_surf_share_stats after{};
    nvmtl_surf_share_stats_get(&after);
    assert(after.exports == 3 && after.releases == 3 && after.live == 0);

    // Idempotent: a second exit call issues zero selector calls.
    assert(nvmtl_surf_share_release_all_for_exit() == 0u);
    assert(conn->calls() == callsBefore + 3);

    // Late wrapper destructors see no binding and never double-release.
    for (const auto &g : grants) assert(nvmtl_surf_share_retire_grant(&g) == -1);
    assert(conn->invalidReleases() == 0);
    assert(conn->calls() == callsBefore + 3);

    nvmtl_surf_share_close();
    assert(conn->releaseCalls() == 3);
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gWorld = nullptr;
    std::puts("[PASS] process-exit release-all closes remaining live bindings once (live_end=0, 0 double-releases)");
}

// 5. Process scoping & surface-usage eligibility policy.
void testProcessAndUsageEligibilityPolicy() {
    // (a) Global nvrm610.conf default (`from_conf_default=1`, `NVMTL_PHX_SURFSHARE=1`):
    const char *ordinaryApps[] = {
        "Dock", "Finder", "ControlCenter", "SystemUIServer", "NotificationCenter",
        "WallpaperAgent", "Terminal", "Orca", "Safari", "Spotlight"
    };
    for (const char *app : ordinaryApps) {
        nvmtl_ss_proc_policy_input in{"1", app, 1, 0, 0};
        assert(nvmtl_surf_share_process_eligible(&in) == 0);
    }
    // WindowServer stays eligible under global conf default.
    {
        nvmtl_ss_proc_policy_input in{"1", "WindowServer", 1, 0, 0};
        assert(nvmtl_surf_share_process_eligible(&in) == 1);
    }
    // Native render / G2 / present / bus opt-in stays eligible under global conf default.
    {
        nvmtl_ss_proc_policy_input in{"1", "metal_native_present_probe", 1, 1, 0};
        assert(nvmtl_surf_share_process_eligible(&in) == 1);
    }
    // Explicit evidence opt-in stays eligible under global conf default.
    {
        nvmtl_ss_proc_policy_input in{"1", "phx_surface_accept", 1, 0, 1};
        assert(nvmtl_surf_share_process_eligible(&in) == 1);
    }
    // Explicit NVMTL_PHX_SURFSHARE=all opts in any process.
    {
        nvmtl_ss_proc_policy_input in{"all", "Terminal", 1, 0, 0};
        assert(nvmtl_surf_share_process_eligible(&in) == 1);
    }
    // Explicit per-process env (not from global conf) opts in any process.
    {
        nvmtl_ss_proc_policy_input in{"1", "custom_probe", 0, 0, 0};
        assert(nvmtl_surf_share_process_eligible(&in) == 1);
    }
    // Off / unset / 0 refuses even WindowServer and native opt-in.
    {
        nvmtl_ss_proc_policy_input off0{"0", "WindowServer", 0, 1, 1};
        nvmtl_ss_proc_policy_input offNull{nullptr, "WindowServer", 0, 1, 1};
        nvmtl_ss_proc_policy_input offEmpty{"", "WindowServer", 0, 1, 1};
        assert(nvmtl_surf_share_process_eligible(&off0) == 0);
        assert(nvmtl_surf_share_process_eligible(&offNull) == 0);
        assert(nvmtl_surf_share_process_eligible(&offEmpty) == 0);
    }

    // (b) Live nvmtl_surf_share_on() honours nvmtl_surf_share_note_conf_default(1) for non-WindowServer tests.
    {
        phxtest::FakeSurfShareWorld world;
        phxtest::FakeSurfShareTransport *conn = world.connect(true);
        gWorld = &world;
        gNext = conn;
        gPhxSsTransportFactory = &fakeFactory;
        int capable = 0;
        phx_ss_client *c = phx_ss_open(&capable);
        assert(c && capable);
        phx_ss_adopt_process_client(c);

        setenv("NVMTL_PHX_SURFSHARE", "1", 1);
        unsetenv("NVMTL_PHX_SS_EVIDENCE");
        unsetenv("NVMTL_RENDER_BACKEND");
        unsetenv("NVMTL_RENDER_ALLOW_PROC");
        unsetenv("NVMTL_RENDER_G2");
        unsetenv("NVMTL_RENDER_G2_ENABLE");
        unsetenv("NVMTL_RENDER_PRESENT");
        unsetenv("NVMTL_BACKEND");

        nvmtl_surf_share_note_conf_default(1);
        assert(nvmtl_surf_share_on() == 0);
        assert(nvmtl_surf_share_bind(0x5001u, 0, 1, 640, 480, 2560, 1228800ull) == -1);
        assert(world.entryCount() == 0);

        // Opting in via native G2 / present enables it even when NVMTL_PHX_SURFSHARE came from conf.
        setenv("NVMTL_RENDER_G2", "1", 1);
        assert(nvmtl_surf_share_on() == 1);
        nvmtl_surf_share_close();
        unsetenv("NVMTL_RENDER_G2");

        // Re-adopt and check explicit NVMTL_PHX_SURFSHARE=all.
        phx_ss_adopt_process_client(c);
        setenv("NVMTL_PHX_SURFSHARE", "all", 1);
        assert(nvmtl_surf_share_on() == 1);
        nvmtl_surf_share_close();

        // Restore clean defaults for any subsequent test.
        nvmtl_surf_share_note_conf_default(0);
        setenv("NVMTL_PHX_SURFSHARE", "1", 1);
        phx_ss_adopt_process_client(nullptr);
        phx_ss_close(c);
        gPhxSsTransportFactory = nullptr;
        gWorld = nullptr;
    }

    // (c) Surface-usage eligibility: read-only sampled surfaces skipped; writable/drawable/Unknown/promoted eligible.
    constexpr uint32_t kUsageUnknown = 0u;
    constexpr uint32_t kUsageShaderRead = 1u;
    constexpr uint32_t kUsageShaderWrite = 2u;
    constexpr uint32_t kUsageRenderTarget = 4u;
    constexpr uint32_t kUsagePixelFormatView = 16u;

    assert(nvmtl_surf_share_usage_eligible(kUsageShaderRead, 0, 0, 0) == 0);
    assert(nvmtl_surf_share_usage_eligible(kUsageShaderRead | kUsagePixelFormatView, 0, 0, 0) == 0);
    assert(nvmtl_surf_share_usage_eligible(kUsagePixelFormatView, 0, 0, 0) == 0);
    assert(nvmtl_surf_share_usage_eligible(kUsageRenderTarget, 0, 0, 0) == 1);
    assert(nvmtl_surf_share_usage_eligible(kUsageShaderRead | kUsageRenderTarget, 0, 0, 0) == 1);
    assert(nvmtl_surf_share_usage_eligible(kUsageShaderWrite, 0, 0, 0) == 1);
    assert(nvmtl_surf_share_usage_eligible(kUsageUnknown, 0, 0, 0) == 1);
    assert(nvmtl_surf_share_usage_eligible(kUsageShaderRead, 1, 0, 0) == 1);   // fbo
    assert(nvmtl_surf_share_usage_eligible(kUsageShaderRead, 0, 1, 0) == 1);   // drawable
    assert(nvmtl_surf_share_usage_eligible(kUsageShaderRead, 0, 0, 1) == 1);   // promoted on demand
    std::puts("[PASS] process scoping and surface-usage eligibility filter non-consumers and read-only textures");
}

} // namespace

// Export the v3 provider + v2 nomination symbols so dlsym(RTLD_DEFAULT, ...) binds the real plugin code.
extern "C" {
__attribute__((visibility("default"))) int radv_darwin_surf_share_available(void) { return fakeAvailable(); }
__attribute__((visibility("default"))) void radv_darwin_surf_share_set_provider(const struct nvmtl_ss_provider *p) { fakeSetProvider(p); }
__attribute__((visibility("default"))) void radv_darwin_surf_share_declare_target(uint64_t c, uint32_t s, uint32_t p, uint32_t g) { fakeDeclareTarget(c, s, p, g); }
__attribute__((visibility("default"))) void radv_darwin_surf_share_clear_target(uint64_t c) { fakeClearTarget(c); }
__attribute__((visibility("default"))) int radv_darwin_surf_share_submit_receipt(uint64_t c, uint32_t *s, uint32_t *p, uint32_t *g, uint64_t *q) { return fakeSubmitReceipt(c, s, p, g, q); }
__attribute__((visibility("default"))) uint64_t radv_darwin_surf_share_nominate_host_bo_v2(const void *ptr, uint64_t sz, uint32_t h, uint64_t c, uint64_t e) { return fakeNominateV2(ptr, sz, h, c, e); }
__attribute__((visibility("default"))) void radv_darwin_surf_share_clear_host_bo_v2(uint64_t tok) { fakeClearNominateV2(tok); }
__attribute__((visibility("default"))) int radv_darwin_surf_share_host_import_result(uint64_t tok, uint32_t *h, uint64_t *c, uint64_t *e, uint32_t *w) { return fakeImportResult(tok, h, c, e, w); }
}

int main() {
    std::puts("=== Wave 11 W11-NM1 surf-share lifecycle suite (offline, ASan/UBSan, 64-entry cap) ===");
    phx_ss_clear_submits();
    testChurnOver64NoResources();
    testUnownedCleanupAndOwnerProtection();
    testDirectVramGrantLifecycle();
    testCloseTeardownAndReopenNoDoubleRelease();
    testExitReleaseAllClosesLiveBindingsOnce();
    testProcessAndUsageEligibilityPolicy();
    std::puts("=== all W11-NM1 surf-share lifecycle tests PASSED ===");
    return 0;
}
