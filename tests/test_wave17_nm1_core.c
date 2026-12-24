/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave17_nm1_core.c - Wave 17 W17-NM1 (Item 269) offline pure-C contract suite:
 *   1. I-ALIGN: nvmtl_vk_native_buf_create_g2_surface(size, align) accepts any power-of-two align >= 256
 *      (including the 1x color planner's 256 minimum) and always allocates at max(align, 64 KiB);
 *      non-power-of-two and <256 alignments are rejected.
 *   2. _g2NativeBuf linear color texture blit descriptor builder (nvmtl_blit_describe_g2_linear_tex2d) and
 *      planner acceptance/fail-closed rejections for non-2D, non-linear, non-zero level/slice, missing VA,
 *      bad pitch/span, unsupported format/samples.
 *   3. Mixed-encoder (Render G2 -> native MEC blit) CB split decision matrix: supported single-pass and
 *      multipass render chains, blit-only/render-only non-mixed, compute+render, blit->render, interleaved,
 *      prior-RADV, uncommitted, event overflow, and ineligible segment fallbacks.
 *   4. Overwrite-aware desync recovery policy (Clear/DontCare+Store recover with no in-flight RADV ref;
 *      Load/sampled/mixed uses and in-flight RADV refs stay fail-closed).
 *
 * Strictly offline: pure C policy/geometry, zero driver/GPU/Metal calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_native_driver.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void test_ialign_contract(void)
{
    uint32_t eff = 0u;
    /* 1x color planner reports align_bytes = 256: must be accepted and rounded up to 64 KiB. */
    CHECK(nvmtl_g2_surface_align_resolve(256u, &eff) == 0 && eff == 65536u);
    CHECK(nvmtl_g2_surface_align_resolve(65536u, &eff) == 0 && eff == 65536u);
    CHECK(nvmtl_g2_surface_align_resolve(1024u, &eff) == 0 && eff == 65536u);
    CHECK(nvmtl_g2_surface_align_resolve(131072u, &eff) == 0 && eff == 131072u);
    CHECK(nvmtl_g2_surface_align_resolve(1u << 20, &eff) == 0 && eff == (1u << 20));

    /* Non-power-of-two and below the 256 minimum are rejected fail-closed. */
    CHECK(nvmtl_g2_surface_align_resolve(0u, &eff) == -1 && eff == 0u);
    CHECK(nvmtl_g2_surface_align_resolve(64u, &eff) == -1 && eff == 0u);
    CHECK(nvmtl_g2_surface_align_resolve(128u, &eff) == -1 && eff == 0u);
    CHECK(nvmtl_g2_surface_align_resolve(255u, &eff) == -1 && eff == 0u);
    CHECK(nvmtl_g2_surface_align_resolve(768u, &eff) == -1 && eff == 0u);
    CHECK(nvmtl_g2_surface_align_resolve(1000u, &eff) == -1 && eff == 0u);
    CHECK(nvmtl_g2_surface_align_resolve(65535u, &eff) == -1 && eff == 0u);
    CHECK(nvmtl_g2_surface_align_resolve(256u, NULL) == -1);
    CHECK(NVMTL_G2_SURFACE_MIN_ALIGN == 256u && NVMTL_G2_SURFACE_BASE_ALIGN == 65536u);
}

static void test_g2_linear_blit_descriptor(void)
{
    nvmtl_blit_tex2d_info info;
    memset(&info, 0xAA, sizeof info);
    /* 128x128 BGRA8 SW_LINEAR G2 plane: 512-byte pitch, 64 KiB plane. */
    const uint64_t va = 0x0000000200010000ull;
    const uint64_t size = 512ull * 128ull;
    nvmtl_blit_fallback_reason r = nvmtl_blit_describe_g2_linear_tex2d(
        va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u, 0, 0, 1, &info);
    CHECK(r == NVMTL_BLIT_FB_NONE);
    CHECK(info.is_linear == 1 && info.is_2d == 1 && info.gpu_va == va && info.buf_size == size);
    CHECK(info.base_offset == 0ull && info.bytes_per_row == 512u && info.width == 128u && info.height == 128u);

    /* The pure-C planner accepts the descriptor and produces one contiguous 64 KiB copy. */
    nvmtl_blit_2d_span span;
    memset(&span, 0, sizeof span);
    r = nvmtl_blit_plan_tex2d_to_buf(&info, 0u, 0u, 0u, 0u, 0u, 128u, 128u, 1u,
                                     0x0000000200040000ull, size, 0ull, 512ull, size, &span);
    CHECK(r == NVMTL_BLIT_FB_NONE);
    CHECK(span.contiguous == 1 && span.row_bytes == 512u && span.rows == 128u);
    CHECK(span.total_bytes == size && span.src_va == va && span.src_stride == 512ull);

    /* Destination Shared MTLBuffer without a VMID-B VA fails closed. */
    r = nvmtl_blit_plan_tex2d_to_buf(&info, 0u, 0u, 0u, 0u, 0u, 128u, 128u, 1u,
                                     0ull, size, 0ull, 512ull, size, &span);
    CHECK(r == NVMTL_BLIT_FB_MISSING_GPUVA);

    /* Fail-closed descriptor rejections. */
    nvmtl_blit_tex2d_info bad;
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 0, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_TILED);
    CHECK(bad.is_linear == 0);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 0, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_TEXTURE_TYPE);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 1u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_MIP_LEVEL);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 1u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_ARRAY_SLICE);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 2u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_MIP_LEVEL);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 2u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_ARRAY_SLICE);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 4u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_MULTISAMPLE);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              1, 0, 1, &bad) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 1, 1, &bad) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 0, &bad) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(0ull, size, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_MISSING_GPUVA);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 0u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_MISSING_GPUVA);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 256u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_UNALIGNED);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, 1024ull, 512u, 128u, 128u, 4u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_OVERLAP);
    CHECK(nvmtl_blit_describe_g2_linear_tex2d(va, size, 512u, 128u, 128u, 3u, 1, 1, 0u, 0u, 1u, 1u, 1u,
                                              0, 0, 1, &bad) == NVMTL_BLIT_FB_UNSUPPORTED_FMT);
}

static void test_mixed_cb_decision_matrix(void)
{
    /* Encoder sequence helper. */
    uint32_t nrend = 0u;
    const uint8_t s_rb[] = { NVMTL_MIXED_ENC_KIND_RENDER, NVMTL_MIXED_ENC_KIND_BLIT };
    const uint8_t s_rrb[] = { NVMTL_MIXED_ENC_KIND_RENDER, NVMTL_MIXED_ENC_KIND_RENDER, NVMTL_MIXED_ENC_KIND_BLIT };
    const uint8_t s_br[] = { NVMTL_MIXED_ENC_KIND_BLIT, NVMTL_MIXED_ENC_KIND_RENDER };
    const uint8_t s_rob[] = { NVMTL_MIXED_ENC_KIND_RENDER, NVMTL_MIXED_ENC_KIND_OTHER, NVMTL_MIXED_ENC_KIND_BLIT };
    const uint8_t s_rbb[] = { NVMTL_MIXED_ENC_KIND_RENDER, NVMTL_MIXED_ENC_KIND_BLIT, NVMTL_MIXED_ENC_KIND_BLIT };
    const uint8_t s_r[] = { NVMTL_MIXED_ENC_KIND_RENDER };
    CHECK(nvmtl_mixed_cb_seq_render_then_blit(s_rb, 2u, &nrend) == 1 && nrend == 1u);
    CHECK(nvmtl_mixed_cb_seq_render_then_blit(s_rrb, 3u, &nrend) == 1 && nrend == 2u);
    CHECK(nvmtl_mixed_cb_seq_render_then_blit(s_br, 2u, &nrend) == 0);
    CHECK(nvmtl_mixed_cb_seq_render_then_blit(s_rob, 3u, &nrend) == 0);
    CHECK(nvmtl_mixed_cb_seq_render_then_blit(s_rbb, 3u, &nrend) == 0);
    CHECK(nvmtl_mixed_cb_seq_render_then_blit(s_r, 1u, &nrend) == 0);
    CHECK(nvmtl_mixed_cb_seq_render_then_blit(NULL, 2u, &nrend) == 0);

    nvmtl_mixed_cb_inputs base;
    memset(&base, 0, sizeof base);
    base.g2_used = 1;
    base.render_kind = 1;
    base.n_enc = 2;
    base.render_encoders = 1;
    base.blit_used = 1;
    base.blit_after_render = 1;
    base.render_eligible = 1;
    base.blit_eligible = 1;
    CHECK(nvmtl_mixed_cb_decide(&base) == NVMTL_MIXED_CB_RENDER_BLIT_CHAIN);
    CHECK(nvmtl_mixed_cb_decide(NULL) == NVMTL_MIXED_CB_NONE);

    /* Multipass render (2 passes) + blit: supported chain. */
    nvmtl_mixed_cb_inputs mp = base;
    mp.render_kind = 2;
    mp.n_enc = 3;
    mp.render_encoders = 2;
    CHECK(nvmtl_mixed_cb_decide(&mp) == NVMTL_MIXED_CB_RENDER_BLIT_CHAIN);

    /* Non-mixed single-encoder cases. */
    nvmtl_mixed_cb_inputs x = base;
    x.g2_used = 0;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_NONE);
    x = base;
    x.blit_used = 0;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_NONE);
    x = base;
    x.n_enc = 1;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_NONE);

    /* Unsupported patterns fail closed. */
    x = base;
    x.has_compute_rec = 1;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ);
    x = base;
    x.has_other_encoder = 1;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ);
    x = base;
    x.blit_after_render = 0;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ);
    x = base;
    x.n_enc = 3; /* render + blit + extra encoder */
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ);
    x = base;
    x.render_encoders = 0;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_UNSUPPORTED_SEQ);
    x = base;
    x.prior_radv = 1;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_PRIOR_RADV);
    x = base;
    x.uncommitted = 1;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_UNCOMMITTED);
    x = base;
    x.event_overflow = 1;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_EVENT_OVERFLOW);
    x = base;
    x.render_eligible = 0;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_RENDER_INELIGIBLE);
    x = base;
    x.blit_eligible = 0;
    CHECK(nvmtl_mixed_cb_decide(&x) == NVMTL_MIXED_CB_FALLBACK_BLIT_INELIGIBLE);

    /* Blit record eligibility helper. */
    nvmtl_drv_blit_rec rec;
    memset(&rec, 0, sizeof rec);
    CHECK(nvmtl_mixed_cb_blit_rec_eligible(&rec) == 0);
    rec.candidate = 1;
    rec.n_ops = 1u;
    CHECK(nvmtl_mixed_cb_blit_rec_eligible(&rec) == 1);
    rec.has_wait = 1;
    rec.wait_satisfied = 0;
    CHECK(nvmtl_mixed_cb_blit_rec_eligible(&rec) == 0);
    rec.wait_satisfied = 1;
    CHECK(nvmtl_mixed_cb_blit_rec_eligible(&rec) == 1);
    rec.event_overflow = 1;
    CHECK(nvmtl_mixed_cb_blit_rec_eligible(&rec) == 0);
    rec.event_overflow = 0;
    rec.candidate = 0;
    CHECK(nvmtl_mixed_cb_blit_rec_eligible(&rec) == 0);
}

static void test_overwrite_recovery_policy(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;
    /* Latch desync on a VMID-B-only G2 plane. */
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);

    /* Clear plane (full overwrite) recovers with no RADV ref in flight. */
    int plane_clear = 0;
    nvmtl_g2_plane_usage_rec recs[NVMTL_G2_PLANE_MAX_RECS];
    memset(recs, 0, sizeof recs);
    uint32_t n = 0u;
    nvmtl_g2_plane_note(recs, &n, &plane_clear, NVMTL_G2_PLANE_F_OVERWRITE);
    CHECK(nvmtl_g2_plane_overwrite_ok(recs, n, &plane_clear) == 1);
    CHECK(nvmtl_g2_coh_overwrite_recoverable(&c, fail_closed) == 1);
    nvmtl_g2_coh_overwrite_acquire(&c);
    CHECK(fail_closed == 1); /* still latched until overwrite commits */
    nvmtl_g2_coh_overwrite_committed(&c, &fail_closed);
    CHECK(fail_closed == 0 && nvmtl_g2_coh_native_usable(&c, fail_closed) == 1);
    CHECK(c.overwrite_recoveries == 1ull);
    (void)nvmtl_coh_native_release(&c, 1);

    /* LoadActionLoad / sampled plane stays fail-closed. */
    int plane_load = 0, plane_sampled = 0;
    nvmtl_g2_plane_usage_rec bad[NVMTL_G2_PLANE_MAX_RECS];
    memset(bad, 0, sizeof bad);
    uint32_t bn = 0u;
    nvmtl_g2_plane_note(bad, &bn, &plane_load, NVMTL_G2_PLANE_F_UNSAFE);
    nvmtl_g2_plane_note(bad, &bn, &plane_sampled, NVMTL_G2_PLANE_F_OVERWRITE);
    nvmtl_g2_plane_note(bad, &bn, &plane_sampled, NVMTL_G2_PLANE_F_UNSAFE);
    CHECK(nvmtl_g2_plane_overwrite_ok(bad, bn, &plane_load) == 0);
    CHECK(nvmtl_g2_plane_overwrite_ok(bad, bn, &plane_sampled) == 0);

    /* in_flight_radv_refs > 0 blocks recovery even when overwrite would be allowed. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    c.state = NVMTL_COH_RADV;
    fail_closed = 1;
    CHECK(c.in_flight_radv_refs == 1u);
    CHECK(nvmtl_g2_coh_overwrite_recoverable(&c, fail_closed) == 0);
    (void)nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed);
    CHECK(nvmtl_g2_coh_overwrite_recoverable(&c, fail_closed) == 1);
}

int main(void)
{
    test_ialign_contract();
    test_g2_linear_blit_descriptor();
    test_mixed_cb_decision_matrix();
    test_overwrite_recovery_policy();
    printf("test_wave17_nm1_core: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
