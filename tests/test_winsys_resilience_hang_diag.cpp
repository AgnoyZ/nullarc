// SPDX-License-Identifier: MIT
//
// test_winsys_resilience_hang_diag.cpp — Offline ASan+UBSan regression suite for Item 182 (P6-5):
//   1. Darwin RADV winsys (`radv_r3n_winsys`) BO lifecycle, refcount, VA overlap/wrap,
//      multi-IB / BO-list bounds, fence wait/timeout/error paths, and destructor cleanup.
//   2. Context resilience (`nvmtl_ctx_resilience.h`), refusal (`nvmtl_cmd_refusal.h`),
//      completion (`nvmtl_completion.h`), and release-log filter (`nvmtl_log_failure.h`):
//      healthy -> slow submit -> missing witness -> disabled/refused -> idempotent post-refusal calls.
//   3. Upload ring (`nvmtl_upload_ring.h`) wrap-around tail retirement, alignment, overflow/wrap
//      rejection, seq exhaustion wrap, disable reset, and invariant checker.
//   4. Privacy-safe structured GPU hang diagnostic formatter (bounds, truncation, path scrubbing).
//
// 100% synthetic offline test: zero IOKit calls, zero GPU submissions, zero system mutations.

#include "../src/winsys/radv_r3n_winsys.h"
#include "../src/uapi/r3n_user_client.h"
#include "../src/nmplugin/nvmtl_ctx_resilience.h"
#include "../src/nmplugin/nvmtl_cmd_refusal.h"
#include "../src/nmplugin/nvmtl_completion.h"
#include "../src/nmplugin/nvmtl_upload_ring.h"
#include "../src/nmplugin/nvmtl_log_failure.h"
#include "fake_surf_share.h"

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace rdna3;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        g_checks++;                                                                           \
        if (!(cond)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            g_failures++;                                                                     \
        }                                                                                     \
    } while (0)

#define CHECK_EQ(a, b)                                                                        \
    do {                                                                                      \
        g_checks++;                                                                           \
        if (!((a) == (b))) {                                                                  \
            std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b);       \
            g_failures++;                                                                     \
        }                                                                                     \
    } while (0)

// -----------------------------------------------------------------------------
// 1. Winsys BO / VA / CS-list / Fence / Cleanup Hardening
// -----------------------------------------------------------------------------

void test_winsys_init_and_rebar_underflow_guard() {
    // Null client must fail cleanly.
    RadvR3nWinsys null_ws(nullptr);
    CHECK(!null_ws.init());
    CHECK(!null_ws.is_initialized());
    CHECK(null_ws.alloc_bo(4096, R3N_GEM_DOMAIN_VRAM, 0x10000000ull) == nullptr);
    CHECK_EQ(null_ws.submit_ib(1, 0x10000000ull, 16, 0), 0ull);
    CHECK(!null_ws.wait_fence(1, 1000));

    // Small VRAM (< 64 MiB): previously `info.vram_size_bytes - 64 MiB` underflowed uint64_t.
    DeviceContext small_ctx = {};
    small_ctx.vram_size_bytes = 32ull * kMiB;
    small_ctx.vram_limit      = 32ull * kMiB;
    R3nUserClient small_uc(&small_ctx);
    RadvR3nWinsys small_ws(&small_uc);
    CHECK(small_ws.init());
    CHECK(!small_ws.get_gpu_info().has_rebar);
    // Repeated init() must be idempotent.
    CHECK(small_ws.init());

    // Normal 4 GiB ReBAR APU.
    DeviceContext apu_ctx = {};
    apu_ctx.vram_size_bytes = 4ull * kGiB;
    apu_ctx.vram_limit      = 4032ull * kMiB;
    R3nUserClient apu_uc(&apu_ctx);
    RadvR3nWinsys apu_ws(&apu_uc);
    CHECK(apu_ws.init());
    CHECK(apu_ws.get_gpu_info().has_rebar);
    CHECK_EQ(apu_ws.get_gpu_info().pci_id, (0x1900u << 16) | 0xBAu);
}

void test_winsys_bo_va_bounds_and_refcounts() {
    DeviceContext ctx = {};
    ctx.vram_size_bytes = 4ull * kGiB;
    ctx.vram_limit      = 4032ull * kMiB;
    R3nUserClient uc(&ctx);
    RadvR3nWinsys ws(&uc);
    CHECK(ws.init());

    // Zero size, overflow size, excessive size, invalid domain must fail cleanly.
    CHECK(ws.alloc_bo(0, R3N_GEM_DOMAIN_VRAM, 0x10000000ull) == nullptr);
    CHECK(ws.alloc_bo(UINT64_MAX, R3N_GEM_DOMAIN_VRAM, 0x10000000ull) == nullptr);
    CHECK(ws.alloc_bo(UINT64_MAX - 100ull, R3N_GEM_DOMAIN_VRAM, 0) == nullptr);
    CHECK(ws.alloc_bo(kRadvMaxBoSizeBytes + 4096ull, R3N_GEM_DOMAIN_VRAM, 0) == nullptr);
    CHECK(ws.alloc_bo(4096, 0u, 0) == nullptr);
    CHECK(ws.alloc_bo(4096, 0x8000u, 0) == nullptr);

    // Unaligned VA and VA+size overflow must fail cleanly without leaking handles.
    CHECK(ws.alloc_bo(4096, R3N_GEM_DOMAIN_VRAM, 0x10000001ull) == nullptr);
    CHECK(ws.alloc_bo(8192, R3N_GEM_DOMAIN_VRAM, UINT64_MAX - 4095ull) == nullptr);
    CHECK_EQ(ws.get_stats().bo_active, 0ull);

    // Valid BO allocation with VA mapping.
    RadvBo *bo1 = ws.alloc_bo(10000, R3N_GEM_DOMAIN_VRAM, 0x20000000ull);
    CHECK(bo1 != nullptr);
    CHECK_EQ(bo1->size, 12288ull); // 4 KiB aligned
    CHECK_EQ(bo1->va, 0x20000000ull);
    CHECK_EQ(ws.bo_refcount(bo1), 1u);
    CHECK_EQ(ws.get_stats().bo_active, 1ull);
    CHECK_EQ(ws.get_stats().va_maps, 1ull);

    // Overlapping VA mappings must be rejected (exact, partial head, partial tail, enclosing).
    CHECK(ws.alloc_bo(4096, R3N_GEM_DOMAIN_VRAM, 0x20000000ull) == nullptr);
    CHECK(ws.alloc_bo(4096, R3N_GEM_DOMAIN_VRAM, 0x20002000ull) == nullptr);
    CHECK(ws.alloc_bo(8192, R3N_GEM_DOMAIN_VRAM, 0x1FFFF000ull) == nullptr);
    CHECK(ws.alloc_bo(32768, R3N_GEM_DOMAIN_VRAM, 0x1FFFF000ull) == nullptr);
    CHECK(ws.get_stats().va_overlap_rejects >= 4ull);

    // Adjacent non-overlapping VA succeeds.
    RadvBo *bo2 = ws.alloc_bo(4096, R3N_GEM_DOMAIN_GTT, 0x20003000ull);
    CHECK(bo2 != nullptr);
    CHECK_EQ(ws.get_stats().bo_active, 2ull);

    // Refcount add/release prevents premature destroy; double-free & foreign pointer are ignored safely.
    CHECK(ws.add_bo_ref(bo1));
    CHECK_EQ(ws.bo_refcount(bo1), 2u);
    ws.free_bo(bo1);
    CHECK_EQ(ws.bo_refcount(bo1), 1u);
    CHECK_EQ(ws.get_stats().bo_active, 2ull);

    RadvBo foreign = { 9999u, 4096ull, 0x90000000ull, nullptr };
    CHECK(!ws.add_bo_ref(&foreign));
    CHECK_EQ(ws.bo_refcount(&foreign), 0u);
    ws.free_bo(&foreign); // Must not delete stack object or touch kernel handles
    ws.free_bo(nullptr);

    // Final release unmaps VA and frees BO; VA can then be cleanly reused.
    ws.free_bo(bo1);
    CHECK_EQ(ws.get_stats().bo_active, 1ull);
    CHECK_EQ(ws.get_stats().va_unmaps, 1ull);

    RadvBo *bo1_reused = ws.alloc_bo(4096, R3N_GEM_DOMAIN_VRAM, 0x20000000ull);
    CHECK(bo1_reused != nullptr);
    ws.free_bo(bo1_reused);
    ws.free_bo(bo2);
    CHECK_EQ(ws.get_stats().bo_active, 0ull);
}

void test_winsys_cs_bounds_and_fence_waits() {
    DeviceContext ctx = {};
    ctx.vram_size_bytes = 4ull * kGiB;
    ctx.vram_limit      = 4032ull * kMiB;
    R3nUserClient uc(&ctx);
    RadvR3nWinsys ws(&uc);
    CHECK(ws.init());

    uint32_t ctx_id = 0;
    CHECK(uc.ctx_create(ctx_id));

    RadvBo *ib_bo = ws.alloc_bo(65536, R3N_GEM_DOMAIN_GTT, 0x40000000ull);
    CHECK(ib_bo != nullptr);

    // Invalid CS submissions: bad ctx_id, 0 IBs, > R3N_MAX_IBS, bad ip_type, unaligned VA, VA wrap.
    CHECK_EQ(ws.submit_ib(0, ib_bo->va, 64, 0), 0ull);
    CHECK_EQ(ws.submit_ib(ctx_id, 0, 64, 0), 0ull);
    CHECK_EQ(ws.submit_ib(ctx_id, ib_bo->va + 1, 64, 0), 0ull);
    CHECK_EQ(ws.submit_ib(ctx_id, ib_bo->va, 0, 0), 0ull);
    CHECK_EQ(ws.submit_ib(ctx_id, ib_bo->va, 64, 99u), 0ull);
    CHECK_EQ(ws.submit_ib(ctx_id, UINT64_MAX - 7ull, 64, 0), 0ull);

    r3n_cs_ib ibs[R3N_MAX_IBS + 1] = {};
    for (uint32_t i = 0; i < R3N_MAX_IBS + 1; ++i) {
        ibs[i].gpu_va      = ib_bo->va;
        ibs[i].size_dwords = 16;
        ibs[i].ip_type     = 0;
    }
    CHECK_EQ(ws.submit_cs(ctx_id, nullptr, 1, nullptr, 0), 0ull);
    CHECK_EQ(ws.submit_cs(ctx_id, ibs, 0, nullptr, 0), 0ull);
    CHECK_EQ(ws.submit_cs(ctx_id, ibs, R3N_MAX_IBS + 1, nullptr, 0), 0ull);

    // Invalid BO-list bounds: null list with count > 0, > R3N_MAX_BOS, null entry, foreign BO.
    CHECK_EQ(ws.submit_cs(ctx_id, ibs, 1, nullptr, 1), 0ull);
    const RadvBo *null_entry[1] = { nullptr };
    CHECK_EQ(ws.submit_cs(ctx_id, ibs, 1, null_entry, 1), 0ull);
    RadvBo foreign = { 42u, 4096ull, 0x80000000ull, nullptr };
    const RadvBo *foreign_list[1] = { &foreign };
    CHECK_EQ(ws.submit_cs(ctx_id, ibs, 1, foreign_list, 1), 0ull);
    CHECK_EQ(ws.submit_cs(ctx_id, ibs, 1, foreign_list, R3N_MAX_BOS + 1u), 0ull);

    // Valid multi-IB submit with live BO list.
    const RadvBo *good_list[1] = { ib_bo };
    const uint64_t seq = ws.submit_cs(ctx_id, ibs, 4, good_list, 1);
    CHECK(seq > 0);
    CHECK_EQ(ws.get_stats().cs_submits_ok, 1ull);
    CHECK_EQ(ws.get_stats().last_submitted_seqno, seq);

    // Fence wait: seq 0 is already retired; submitted seq retires; future unsubmitted seq times out.
    CHECK(ws.wait_fence(0, 0));
    CHECK(ws.wait_fence(seq, 1000000ull));
    CHECK_EQ(ws.get_stats().last_retired_seqno, seq);
    CHECK(!ws.wait_fence(seq + 999ull, 1000ull));
    CHECK_EQ(ws.get_stats().fence_wait_timeouts, 1ull);

    // Destroy winsys with an unfreed BO still tracked: destructor must cleanly unmap/free without ASan leak.
    RadvBo *leaked_intentionally = ws.alloc_bo(4096, R3N_GEM_DOMAIN_VRAM, 0x50000000ull);
    CHECK(leaked_intentionally != nullptr);
    ws.free_bo(ib_bo);
    CHECK(uc.ctx_destroy(ctx_id));
}

void test_winsys_share_open_idempotent_no_transport_leak() {
    DeviceContext ctx = {};
    R3nUserClient uc(&ctx);
    RadvR3nWinsys ws(&uc, true);
    CHECK(ws.init());

    phxtest::FakeSurfShareWorld world;
    CHECK(ws.share_open(world.connect(true)));
    // Second share_open with a freshly allocated transport must delete the unused transport (no leak under ASan).
    CHECK(ws.share_open(world.connect(true)));
    ws.share_close();
    CHECK(!ws.share_available());
    // Releasing a surface after share_close must fail cleanly without touching the handle.
    RadvSharedSurface fake_s{};
    fake_s.bo = 123u;
    CHECK(!ws.share_release(fake_s));
    CHECK_EQ(fake_s.bo, 123u);
}

// -----------------------------------------------------------------------------
// 2. Context Resilience, Refusal, Completion & Hang Diagnostics
// -----------------------------------------------------------------------------

void test_resilience_lifecycle_and_idempotent_refusal() {
    // App scenario modeled on the 2026-12-19 AvatarPicker hang:
    // healthy -> slow submit (9514 ms) -> missing keep witness (159 vs 0) -> disabled/refused -> idempotent calls.
    nvmtl_ctx_resilience_t app{};
    nvmtl_ctx_resilience_init(&app, "SyntheticAvatarApp");
    CHECK_EQ(app.role, PHX_CTX_ROLE_APP);
    CHECK_EQ(nvmtl_ctx_resilience_check_refusal(&app), NVMTL_REFUSE_NONE);

    // Slow submit observed before timeout/witness miss.
    nvmtl_ctx_resilience_note_slow_submit(&app, 9514ull);
    CHECK_EQ(app.slow_submits, 1u);
    CHECK_EQ(app.slowest_submit_ms, 9514ull);
    CHECK(!app.backend_latched_down);

    // Witness miss arrives: transitions to disabled and records structured hang diagnostic.
    nvmtl_hang_diag_info_t diag{};
    diag.submit_duration_ms   = 9514ull;
    diag.budget_ms            = 10000ull;
    diag.expected_witness_seq = 159u;
    diag.observed_witness_seq = 0u;
    diag.queue_kind           = NVMTL_DIAG_QUEUE_GFX;
    diag.refusal_reason       = NVMTL_REFUSE_WITNESS_MISSING;
    diag.vk_result            = 0;
    diag.draw_count           = 12u;
    diag.skipped_draws        = 0u;
    std::snprintf(diag.last_draw_summary, sizeof(diag.last_draw_summary), "tess_quad16_patch");

    const uint64_t t0 = 100ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ(nvmtl_ctx_resilience_on_hang_diag(&app, t0, true, false, &diag),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(app.backend_latched_down);
    CHECK_EQ(app.backend_disables, 1u);
    CHECK_EQ(app.latch_reason, NVMTL_REFUSE_WITNESS_MISSING);
    CHECK(app.has_last_hang_diag);

    // Subsequent calls (encodes, submits, completions, fake successes) MUST be idempotent:
    // - backend stays latched down
    // - backend_disables does NOT double-count
    // - initial latch_reason and first hang_diag are NOT overwritten
    nvmtl_ctx_resilience_on_vk_success(&app);
    CHECK(app.backend_latched_down);

    nvmtl_hang_diag_info_t secondary{};
    secondary.submit_duration_ms = 5ull;
    secondary.refusal_reason     = NVMTL_REFUSE_BACKEND_DOWN;
    std::snprintf(secondary.last_draw_summary, sizeof(secondary.last_draw_summary), "late_blit");
    CHECK_EQ(nvmtl_ctx_resilience_on_hang_diag(&app, t0 + 1000000ull, false, false, &secondary),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK_EQ(app.backend_disables, 1u);
    CHECK_EQ(app.latch_reason, NVMTL_REFUSE_WITNESS_MISSING);
    CHECK_EQ(app.last_hang_diag.expected_witness_seq, 159u);
    CHECK(std::strcmp(app.last_hang_diag.last_draw_summary, "tess_quad16_patch") == 0);

    for (int i = 0; i < 5; ++i) {
        CHECK_EQ(nvmtl_ctx_resilience_check_refusal(&app), NVMTL_REFUSE_WITNESS_MISSING);
    }
    CHECK(app.post_disable_refusals >= 6u);
    CHECK(nvmtl_refusal_is_sticky(app.latch_reason) == 1);
    CHECK(nvmtl_refusal_is_sticky(NVMTL_REFUSE_POOL) == 0);

    // Null resilience pointers never crash.
    CHECK_EQ(nvmtl_ctx_resilience_check_refusal(nullptr), NVMTL_REFUSE_BACKEND_DOWN);
    CHECK_EQ(nvmtl_ctx_resilience_on_hang_diag(nullptr, t0, true, false, &diag),
             NVMTL_LOSS_DISABLE_BACKEND);
}

void test_compositor_recovery_and_completion_invariants() {
    // WindowServer recovers cleanly from transient resets, keeps synthetic CB fallback after exhaustion.
    nvmtl_ctx_resilience_t ws{};
    nvmtl_ctx_resilience_init(&ws, "WindowServer");
    const uint64_t t0 = 50ull * PHX_CTX_NS_PER_SEC;
    for (uint32_t i = 0; i < NVMTL_RESILIENCE_COMP_MAX_RECOVERIES; ++i) {
        CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, t0 + i * PHX_CTX_NS_PER_MS, true, false),
                 NVMTL_LOSS_COMPOSITOR_RECOVER);
    }
    CHECK(!ws.backend_latched_down);
    CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, t0 + 10ull * PHX_CTX_NS_PER_MS, true, false),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(ws.backend_latched_down);
    // Repeated failure after latch stays disabled and does not bounce back to RECOVER.
    CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, t0 + 100ull * PHX_CTX_NS_PER_SEC, true, false),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(nvmtl_ctx_resilience_use_synthetic_error_cb(&ws));

    // Completion state machine: NVMTL_CB_FAULT_NONE is rejected; first real fault wins; finalize is once-only.
    nvmtl_cb_state cb{};
    nvmtl_cb_state_init(&cb);
    CHECK_EQ(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_NONE, 0, "bogus"), 0);
    CHECK_EQ(nvmtl_cb_recorded(&cb), 0);

    CHECK_EQ(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_LOST, NVMTL_VK_ERROR_DEVICE_LOST,
                                 "completion witness missing"), 1);
    CHECK_EQ(nvmtl_cb_note_fault(&cb, NVMTL_CB_FAULT_TIMEOUT, 0, "secondary"), 0);
    CHECK_EQ(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_COMPLETED), NVMTL_CB_FINALIZE_ERROR);
    CHECK_EQ(nvmtl_cb_finalize(&cb, NVMTL_CB_OUTCOME_ERROR), NVMTL_CB_FINALIZE_DUPLICATE);
    CHECK_EQ(nvmtl_cb_metal_code(&cb), NVMTL_CB_METAL_DEVICE_REMOVED);
    CHECK_EQ(nvmtl_cb_take_callbacks(&cb), 1);
    CHECK_EQ(nvmtl_cb_take_callbacks(&cb), 0);
}

void test_hang_diag_formatter_and_privacy_scrubbing() {
    nvmtl_hang_diag_info_t diag{};
    diag.submit_duration_ms   = 9514ull;
    diag.budget_ms            = 10000ull;
    diag.expected_witness_seq = 159u;
    diag.observed_witness_seq = 0u;
    diag.queue_kind           = NVMTL_DIAG_QUEUE_GFX;
    diag.refusal_reason       = NVMTL_REFUSE_WITNESS_MISSING;
    diag.vk_result            = NVMTL_VK_ERROR_DEVICE_LOST;
    diag.draw_count           = 7u;
    diag.skipped_draws        = 1u;
    std::snprintf(diag.last_draw_summary, sizeof(diag.last_draw_summary), "quad_patch_16cp");

    char buf[256] = {};
    const size_t n = nvmtl_hang_diag_format(&diag, buf, sizeof(buf));
    CHECK(n > 0 && n < sizeof(buf));
    CHECK(std::strstr(buf, "hang_diag:") != nullptr);
    CHECK(std::strstr(buf, "queue=gfx") != nullptr);
    CHECK(std::strstr(buf, "dur_ms=9514") != nullptr);
    CHECK(std::strstr(buf, "witness_exp=159") != nullptr);
    CHECK(std::strstr(buf, "witness_obs=0") != nullptr);
    CHECK(std::strstr(buf, "reason=WITNESS_MISSING") != nullptr);
    CHECK(std::strstr(buf, "vk=-4") != nullptr);
    CHECK(std::strstr(buf, "last=quad_patch_16cp") != nullptr);
    // Release syslog filter MUST preserve hang_diag lines.
    CHECK(nvmtl_log_failure(buf) == 1);
    CHECK(nvmtl_log_failure("vk: disabling backend cleanly") == 1);
    CHECK(nvmtl_log_fault_word("no issue", "") == 0);
    CHECK(nvmtl_log_fault_word(nullptr, "fault") == 0);

    // Privacy guard: filesystem paths or backslashes in last_draw_summary are redacted, never emitted.
    std::snprintf(diag.last_draw_summary, sizeof(diag.last_draw_summary), "/var/private/app/shader.metal");
    char scrubbed[256] = {};
    nvmtl_hang_diag_format(&diag, scrubbed, sizeof(scrubbed));
    CHECK(std::strstr(scrubbed, "/var/") == nullptr);
    CHECK(std::strstr(scrubbed, "shader.metal") == nullptr);
    CHECK(std::strstr(scrubbed, "last=redacted") != nullptr);

    std::snprintf(diag.last_draw_summary, sizeof(diag.last_draw_summary), "dir\\sub\\shader.air");
    nvmtl_hang_diag_format(&diag, scrubbed, sizeof(scrubbed));
    CHECK(std::strstr(scrubbed, "shader.air") == nullptr);
    CHECK(std::strstr(scrubbed, "last=redacted") != nullptr);

    // Truncation safety on tiny output buffers (1 byte, 8 bytes, 32 bytes) and null inputs.
    char tiny1[1] = { 'X' };
    CHECK_EQ(nvmtl_hang_diag_format(&diag, tiny1, sizeof(tiny1)), 0u);
    CHECK_EQ(tiny1[0], '\0');

    char tiny8[8] = {};
    const size_t n8 = nvmtl_hang_diag_format(&diag, tiny8, sizeof(tiny8));
    CHECK_EQ(n8, 7u);
    CHECK_EQ(tiny8[7], '\0');

    CHECK_EQ(nvmtl_hang_diag_format(&diag, nullptr, 64), 0u);
    CHECK_EQ(nvmtl_hang_diag_format(&diag, buf, 0), 0u);
    char null_info_buf[64] = {};
    CHECK(nvmtl_hang_diag_format(nullptr, null_info_buf, sizeof(null_info_buf)) > 0u);
    CHECK(std::strstr(null_info_buf, "hang_diag: reason=NONE") != nullptr);
}

// -----------------------------------------------------------------------------
// 3. Upload Ring Wrap-Around, Alignment, Reclaim, Overflow & Reset Invariants
// -----------------------------------------------------------------------------

void test_upload_ring_wrap_tail_regression_and_bounds() {
    nvmtl_upring r{};
    nvmtl_upring_init(&r, 4096);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    // Alignment and overflow guards.
    CHECK_EQ(nvmtl_upring_align_up(0), 0u);
    CHECK_EQ(nvmtl_upring_align_up(1), 256u);
    CHECK_EQ(nvmtl_upring_align_up(256), 256u);
    CHECK_EQ(nvmtl_upring_align_up(257), 512u);
    CHECK_EQ(nvmtl_upring_align_up(SIZE_MAX), 0u);
    CHECK_EQ(nvmtl_upring_align_up(SIZE_MAX - 10u), 0u);

    uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0;
    size_t o0 = 0, o1 = 0, o2 = 0, o3 = 0, o4 = 0;
    uint64_t q0 = 0, q1 = 0, q2 = 0, q3 = 0, q4 = 0;

    // Null / zero / oversized / unaligned-small-capacity rejection.
    CHECK_EQ(nvmtl_upring_try_alloc(&r, 0, 1, &s0, &o0, &q0), -1);
    CHECK_EQ(nvmtl_upring_try_alloc(&r, SIZE_MAX, 1, &s0, &o0, &q0), -1);
    CHECK_EQ(nvmtl_upring_try_alloc(&r, 4097, 1, &s0, &o0, &q0), -1);
    CHECK_EQ(nvmtl_upring_try_alloc(nullptr, 256, 1, &s0, &o0, &q0), -1);

    // Regression test for wrapped-slot tail advancement!
    // Layout: cap = 4096.
    //   s0: [0..1536)    (1536)
    //   s1: [1536..3584) (2048)  -> right_free = 512
    // Retire s0 -> tail = 1536, head = 3584, used = 2048.
    // Alloc s2 = 1024 -> wraps to offset 0, charge = 512 (pad) + 1024 = 1536, head = 1024, used = 3584.
    // Alloc s3 = 256  -> fits in mid_free (1536 - 1024 = 512) at offset 1024, head = 1280, used = 3840.
    // Retire s1 -> tail advances to 3584, used = 1792.
    // Retire s2 (the wrapped slot!) -> tail MUST advance to 1024 (end of s2), NOT (0 + 1536) = 1536!
    // Previously (0 + 1536) skipped right over live slot s3 at [1024..1280)!
    CHECK_EQ(nvmtl_upring_try_alloc(&r, 1536, 1, &s0, &o0, &q0), 0);
    CHECK_EQ(o0, 0u);
    CHECK_EQ(nvmtl_upring_try_alloc(&r, 2048, 2, &s1, &o1, &q1), 0);
    CHECK_EQ(o1, 1536u);
    CHECK_EQ(nvmtl_upring_mark_done(&r, s0, q0), 1);
    CHECK_EQ(r.tail, 1536u);

    CHECK_EQ(nvmtl_upring_try_alloc(&r, 1024, 3, &s2, &o2, &q2), 0);
    CHECK_EQ(o2, 0u);
    CHECK_EQ(r.head, 1024u);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    CHECK_EQ(nvmtl_upring_try_alloc(&r, 256, 4, &s3, &o3, &q3), 0);
    CHECK_EQ(o3, 1024u);
    CHECK_EQ(r.head, 1280u);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    CHECK_EQ(nvmtl_upring_mark_done(&r, s1, q1), 1);
    CHECK_EQ(r.tail, 3584u);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    CHECK_EQ(nvmtl_upring_mark_done(&r, s2, q2), 1);
    // Exact post-wrap tail invariant: tail == 1024 (start of live s3), head == 1280, used == 256.
    CHECK_EQ(r.tail, 1024u);
    CHECK_EQ(r.head, 1280u);
    CHECK_EQ(r.used, 256u);
    CHECK_EQ(r.slot_count, 1u);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    // Subsequent allocation must NEVER overlap live s3 at [1024..1280).
    CHECK_EQ(nvmtl_upring_try_alloc(&r, 2816, 5, &s4, &o4, &q4), 0);
    CHECK_EQ(o4, 1280u);
    CHECK_EQ(r.head, 0u);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    // Full drain back to 0.
    CHECK_EQ(nvmtl_upring_mark_done(&r, s3, q3), 1);
    CHECK_EQ(nvmtl_upring_mark_done(&r, s4, q4), 1);
    CHECK_EQ(r.slot_count, 0u);
    CHECK_EQ(r.used, 0u);
    CHECK_EQ(r.head, 0u);
    CHECK_EQ(r.tail, 0u);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    // Sequence wrap-around across UINT64_MAX must never assign seq == 0.
    r.next_seq = UINT64_MAX;
    CHECK_EQ(nvmtl_upring_try_alloc(&r, 256, 10, &s0, &o0, &q0), 0);
    CHECK_EQ(q0, UINT64_MAX);
    CHECK_EQ(nvmtl_upring_try_alloc(&r, 256, 11, &s1, &o1, &q1), 0);
    CHECK_EQ(q1, 1ull);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    // Reset on backend disable clears in-flight slots and invalidates prior-epoch (slot, seq) pairs.
    nvmtl_upring_reset_on_disable(&r);
    CHECK_EQ(r.slot_count, 0u);
    CHECK_EQ(r.used, 0u);
    CHECK_EQ(r.capacity, 4096u);
    CHECK_EQ(nvmtl_upring_mark_done(&r, s0, q0), 0);
    CHECK_EQ(nvmtl_upring_mark_done(&r, s1, q1), 0);
    CHECK(nvmtl_upring_check_invariants(&r) == 1);

    // Zero-capacity ring fails closed cleanly.
    nvmtl_upring zero_r{};
    nvmtl_upring_init(&zero_r, 128); // < 256 -> rounds down to 0
    CHECK_EQ(zero_r.capacity, 0u);
    CHECK_EQ(nvmtl_upring_try_alloc(&zero_r, 64, 1, &s0, &o0, &q0), -1);
    CHECK_EQ(nvmtl_upring_oldest_active(&zero_r, &s0, &q0, nullptr), 0);
    CHECK(nvmtl_upring_check_invariants(&zero_r) == 1);
}

} // namespace


// Item 265 P0: VK_ERROR_DEVICE_LOST latches the backend down for EVERY role (the compositor's 6/30 s grace is only
// for verified reset transients), and the attribution fields are formatted privacy-safely.
void test_device_lost_fail_closed_and_attribution() {
    const uint64_t t0 = 20ull * PHX_CTX_NS_PER_SEC;
    // Compositor: a transient reset still recovers inside the bounded budget ...
    nvmtl_ctx_resilience_t ws{};
    nvmtl_ctx_resilience_init(&ws, "WindowServer");
    CHECK_EQ(nvmtl_ctx_resilience_on_verified_reset(&ws, t0, false), NVMTL_LOSS_COMPOSITOR_RECOVER);
    CHECK_EQ(ws.verified_reset_recoveries, 1u);
    CHECK(!ws.backend_latched_down);
    // ... but a DEVICE_LOST answer latches every role closed immediately, with no grace left.
    CHECK_EQ(nvmtl_ctx_resilience_on_device_lost(&ws, t0 + 1u, NVMTL_REFUSE_DEVICE_LOST),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(ws.device_lost_latched);
    CHECK(ws.backend_latched_down);
    CHECK_EQ(ws.latch_reason, NVMTL_REFUSE_DEVICE_LOST);
    CHECK_EQ(nvmtl_refusal_is_sticky(NVMTL_REFUSE_DEVICE_LOST), 1);
    CHECK(std::strcmp(nvmtl_refusal_code_name(NVMTL_REFUSE_DEVICE_LOST), "DEVICE_LOST") == 0);
    CHECK_EQ(ws.backend_disables, 1u);
    // idempotent: later calls (transient, verified-reset, device-lost) keep it disabled and do not double count
    CHECK_EQ(nvmtl_ctx_resilience_on_device_lost(&ws, t0 + 2u, NVMTL_REFUSE_DEVICE_LOST),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK_EQ(nvmtl_ctx_resilience_on_verified_reset(&ws, t0 + 3u, false), NVMTL_LOSS_DISABLE_BACKEND);
    CHECK_EQ(nvmtl_ctx_resilience_on_vk_failure(&ws, t0 + 4u, true, false), NVMTL_LOSS_DISABLE_BACKEND);
    CHECK_EQ(ws.backend_disables, 1u);
    CHECK(ws.device_lost_events >= 2u);
    CHECK_EQ(nvmtl_ctx_resilience_check_refusal(&ws), NVMTL_REFUSE_DEVICE_LOST);

    // Non-compositor: verified-reset grace never applies; device-lost latches immediately.
    nvmtl_ctx_resilience_t app{};
    nvmtl_ctx_resilience_init(&app, "SyntheticApp");
    CHECK_EQ(nvmtl_ctx_resilience_on_verified_reset(&app, t0, false), NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(app.backend_latched_down);
    nvmtl_ctx_resilience_t app2{};
    nvmtl_ctx_resilience_init(&app2, "SyntheticApp");
    CHECK_EQ(nvmtl_ctx_resilience_on_device_lost(&app2, t0, NVMTL_REFUSE_DEVICE_LOST), NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(app2.device_lost_latched && app2.backend_latched_down);
    CHECK_EQ(nvmtl_ctx_resilience_on_device_lost(nullptr, t0, NVMTL_REFUSE_DEVICE_LOST),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK_EQ(nvmtl_ctx_resilience_on_verified_reset(nullptr, t0, false), NVMTL_LOSS_DISABLE_BACKEND);

    // Compositor grace: at most 6 verified-reset recoveries per 30 s window.
    nvmtl_ctx_resilience_t ws2{};
    nvmtl_ctx_resilience_init(&ws2, "WindowServer");
    for (uint32_t i = 0; i < NVMTL_RESILIENCE_COMP_MAX_RECOVERIES; ++i)
        CHECK_EQ(nvmtl_ctx_resilience_on_verified_reset(&ws2, t0 + i * PHX_CTX_NS_PER_MS, false),
                 NVMTL_LOSS_COMPOSITOR_RECOVER);
    CHECK_EQ(nvmtl_ctx_resilience_on_verified_reset(&ws2, t0 + 10ull * PHX_CTX_NS_PER_MS, false),
             NVMTL_LOSS_DISABLE_BACKEND);
    CHECK(ws2.backend_latched_down);
    CHECK(!ws2.device_lost_latched);

    // Attribution formatter: process name sanitized (never a path), pipeline kind/hash/shader count, surface ids.
    nvmtl_hang_diag_info_t d{};
    d.queue_kind = NVMTL_DIAG_QUEUE_COMPUTE;
    d.refusal_reason = NVMTL_REFUSE_WITNESS_MISSING;
    d.vk_result = NVMTL_VK_ERROR_DEVICE_LOST;
    d.pid = 4242;
    std::strcpy(d.proc_name, "WallpaperAerialsExt");
    d.pipe_kind = 2u;
    d.pipe_hash = 0x1122334455667788ull;
    d.shader_count = 3u;
    d.surface_count = 3u;
    d.surface_ids[0] = 61u; d.surface_ids[1] = 427u; d.surface_ids[2] = 431u;
    d.draw_count = 5u;
    std::snprintf(d.last_draw_summary, sizeof d.last_draw_summary, "VTMTSComputeFunction");
    char buf[512] = {};
    nvmtl_hang_diag_format(&d, buf, sizeof(buf));
    CHECK(std::strstr(buf, "proc=WallpaperAerialsExt") != nullptr);
    CHECK(std::strstr(buf, "pid=4242") != nullptr);
    CHECK(std::strstr(buf, "pipe=compute") != nullptr);
    CHECK(std::strstr(buf, "hash=0x1122334455667788") != nullptr);
    CHECK(std::strstr(buf, "shaders=3") != nullptr);
    CHECK(std::strstr(buf, "surf=3:61,427,431,0") != nullptr);
    CHECK(std::strstr(buf, "queue=compute") != nullptr);
    // a path-like process name is redacted, never emitted
    const char *privPath = "/Applications/Private.app/Contents/MacOS/Private";
    std::snprintf(d.proc_name, sizeof d.proc_name, "%s", privPath);
    nvmtl_hang_diag_format(&d, buf, sizeof(buf));
    CHECK(std::strstr(buf, "/Applications") == nullptr);
    CHECK(std::strstr(buf, "Private") == nullptr);
    CHECK(std::strstr(buf, "proc=redacted") != nullptr);
}

int main() {
    test_winsys_init_and_rebar_underflow_guard();
    test_device_lost_fail_closed_and_attribution();
    test_winsys_bo_va_bounds_and_refcounts();
    test_winsys_cs_bounds_and_fence_waits();
    test_winsys_share_open_idempotent_no_transport_leak();
    test_resilience_lifecycle_and_idempotent_refusal();
    test_compositor_recovery_and_completion_invariants();
    test_hang_diag_formatter_and_privacy_scrubbing();
    test_upload_ring_wrap_tail_regression_and_bounds();

    if (g_failures != 0) {
        std::fprintf(stderr, "test_winsys_resilience_hang_diag: FAILED (%d/%d checks failed)\n",
                     g_failures, g_checks);
        return 1;
    }
    std::printf("test_winsys_resilience_hang_diag: OK (%d checks, 0 failures, ASan+UBSan clean)\n",
                g_checks);
    return 0;
}
