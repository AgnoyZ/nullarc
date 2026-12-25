/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave16_nm3_coherency.c - Wave 16 W16-NM3 (Item 266) offline coherency / capture-guard suite:
 *   1. G2-surface VMID-B plane RADV <-> native policy: native->RADV, RADV->native (LoadActionLoad),
 *      in-flight native/RADV reference waits, aborted boundaries, deferred free, and the fail-closed
 *      sticky desync latch when no CPU-mappable RADV alias exists (the production G2 surface case).
 *   2. Attachment subresource (level/slice/depthPlane) and sampled-texture metadata guards.
 *   3. CB-level mixed-encoder / uncommitted-enqueue / event-overflow classifier.
 *
 * Strictly offline: pure C policy + state machine, zero driver/GPU/Metal calls.
 * Build: clang -std=c11 ... -Isrc/nmplugin -Isrc/common tests/test_wave16_nm3_coherency.c \
 *        src/common/phx_ctx_recovery.c -o build/tests/test_wave16_nm3_coherency
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_native_driver.h"
#include "nvmtl_ctx_resilience.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void test_native_to_radv_with_alias(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;

    /* Native pass writes the VMID-B copy; release marks B authoritative. */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 1, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.state == NVMTL_COH_NATIVE && c.in_flight_native_refs == 1u);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 1);
    (void)nvmtl_coh_native_release(&c, 1);
    CHECK(c.state == NVMTL_COH_NATIVE && c.in_flight_native_refs == 0u);

    /* RADV boundary: B must be copied to A before the submission. */
    CHECK(nvmtl_g2_coh_radv_before(&c, 1, &fail_closed) == NVMTL_G2_COH_COPY_B_TO_A);
    CHECK(fail_closed == 0 && c.in_flight_radv_refs == 1u);
    CHECK(c.sync_out_copies == 1ull);
    nvmtl_coh_radv_synced(&c);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);

    /* RADV retirement wrote A: A -> B writeback requested, then B authoritative again. */
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 1, &fail_closed) == NVMTL_G2_COH_COPY_A_TO_B);
    CHECK(fail_closed == 0 && c.in_flight_radv_refs == 0u);
    nvmtl_coh_radv_writeback_done(&c);
    CHECK(c.state == NVMTL_COH_NATIVE);

    /* Next native acquire needs no copy (B is authoritative). */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 1, &fail_closed) == NVMTL_G2_COH_OK);
    (void)nvmtl_coh_native_release(&c, 0);
    CHECK(fail_closed == 0);

    /* If A becomes authoritative without a writeback (e.g. a RADV-side modification), the next native
     * acquire must request an A -> B copy before binding B. */
    nvmtl_coh_mark_radv(&c);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 1, &fail_closed) == NVMTL_G2_COH_COPY_A_TO_B);
    nvmtl_coh_native_synced(&c);
    CHECK(c.state == NVMTL_COH_NATIVE && c.sync_in_copies >= 1ull);
    (void)nvmtl_coh_native_release(&c, 1);
    CHECK(fail_closed == 0);
}

static void test_native_to_radv_no_alias_fails_closed(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;

    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    (void)nvmtl_coh_native_release(&c, 1);
    CHECK(c.state == NVMTL_COH_NATIVE && fail_closed == 0);

    /* Dirty B -> A copy impossible without a RADV alias: latch desync (fail closed). */
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1);
    CHECK(c.in_flight_radv_refs == 1u); /* refs stay balanced so after_radv can retire it */

    /* RADV retirement cannot write back A -> B: stays failed closed. */
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && c.in_flight_radv_refs == 0u);

    /* Subsequent native G2 commit refuses to bind the stale VMID-B copy. */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
    (void)nvmtl_coh_native_release(&c, 0); /* caller releases the ref it acquired */

    /* Sticky: never clears itself. */
    CHECK(fail_closed == 1);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
}

static void test_radv_to_native_loadactionload(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;

    /* First RADV pass writes A (e.g. RADV fallback render / resolve). */
    CHECK(nvmtl_g2_coh_radv_before(&c, 1, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 1, &fail_closed) == NVMTL_G2_COH_COPY_A_TO_B);
    nvmtl_coh_radv_writeback_done(&c);
    CHECK(c.state == NVMTL_COH_NATIVE);

    /* Native G2 pass with LoadActionLoad: if A is authoritative (RADV dirty, no writeback yet) it must
     * copy A -> B; when the boundary already wrote back, B is already authoritative. */
    nvmtl_coh_mark_radv(&c);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 1, &fail_closed) == NVMTL_G2_COH_COPY_A_TO_B);
    nvmtl_coh_native_synced(&c);
    CHECK(c.state == NVMTL_COH_NATIVE && c.in_flight_native_refs == 1u);
    CHECK(c.sync_in_copies >= 1ull);
    (void)nvmtl_coh_native_release(&c, 1);

    /* Without a RADV alias the same A -> B transfer is impossible: fail closed. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && c.state == NVMTL_COH_RADV);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
    (void)nvmtl_coh_native_release(&c, 0);
}

static void test_inflight_ref_waits(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;

    /* In-flight native reference blocks a RADV boundary until it drains. */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.in_flight_native_refs == 1u);
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_WAIT_NATIVE_REFS);
    CHECK(c.in_flight_radv_refs == 0u && c.state == NVMTL_COH_NATIVE);

    /* Release: no longer blocked; B->A for a G2-surface plane (no alias) fails closed. */
    (void)nvmtl_coh_native_release(&c, 1);
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(c.in_flight_radv_refs == 1u);

    /* In-flight RADV reference blocks a native acquire until it retires. */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_WAIT_RADV_REFS);
    CHECK(c.in_flight_native_refs == 0u);
    (void)nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed);
    CHECK(c.in_flight_radv_refs == 0u);

    /* Aborted RADV boundary drops the ref without writing back. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.in_flight_radv_refs == 1u);
    nvmtl_g2_coh_radv_abort(&c, &fail_closed);
    CHECK(c.in_flight_radv_refs == 0u && c.state == NVMTL_COH_NATIVE && fail_closed == 0);
    /* A clean aborted boundary leaves native usable. */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    (void)nvmtl_coh_native_release(&c, 0);
}

static void test_deferred_free_and_usable(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;
    CHECK(nvmtl_g2_coh_native_usable(&c, 0) == 1);

    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    /* App releases the texture while the native submit is in flight: free is deferred. */
    CHECK(nvmtl_coh_request_free(&c) == 0);
    CHECK(nvmtl_coh_should_free(&c) == 0);
    (void)nvmtl_coh_native_release(&c, 1);
    CHECK(nvmtl_coh_should_free(&c) == 1);

    /* A RADV-dirty state is not native-usable even if desync is clear. */
    nvmtl_coh_init(&c);
    nvmtl_coh_mark_radv(&c);
    CHECK(nvmtl_g2_coh_native_usable(&c, 0) == 0);
    nvmtl_coh_mark_both_clean(&c);
    CHECK(nvmtl_g2_coh_native_usable(&c, 0) == 1);
}

static void test_capture_guards(void)
{
    /* Attachment subresources: only level 0 / slice 0 / depthPlane 0 are supported. */
    CHECK(nvmtl_g2_attachment_subresource_supported(0u, 0u, 0u) == 1);
    CHECK(nvmtl_g2_attachment_subresource_supported(1u, 0u, 0u) == 0);
    CHECK(nvmtl_g2_attachment_subresource_supported(0u, 1u, 0u) == 0);
    CHECK(nvmtl_g2_attachment_subresource_supported(0u, 0u, 1u) == 0);
    CHECK(nvmtl_g2_attachment_subresource_supported(2u, 3u, 1u) == 0);

    /* Sampled textures: 1-mip, non-array, 1x 2D only. */
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 1u, 1u, 1u) == 1);
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 0u, 0u, 0u) == 1);
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 2u, 1u, 1u) == 0);  /* mip chain */
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 1u, 2u, 1u) == 0);  /* 2D array */
    CHECK(nvmtl_g2_sampled_texture_supported(2u, 1u, 1u, 4u) == 0);  /* MSAA */
    CHECK(nvmtl_g2_sampled_texture_supported(0u, 1u, 1u, 1u) == 0);  /* 1D */
    CHECK(nvmtl_g2_sampled_texture_supported(3u, 1u, 1u, 1u) == 0);  /* 2D array type */
    CHECK(nvmtl_g2_sampled_texture_supported(4u, 1u, 1u, 1u) == 0);  /* 2D MSAA type */
    CHECK(nvmtl_g2_sampled_texture_supported(5u, 1u, 1u, 1u) == 0);  /* cube */
    CHECK(nvmtl_g2_sampled_texture_supported(7u, 1u, 1u, 1u) == 0);  /* 3D */
}

static void test_cb_fallback_classifier(void)
{
    CHECK(nvmtl_native_g2_cb_fallback_reasons(0, 1, 0, 0, 0, 0, 0) == 0u);
    CHECK(nvmtl_native_g2_cb_fallback_reasons(1, 1, 0, 0, 0, 0, 0) == 0u);
    CHECK(nvmtl_native_g2_cb_fallback_reasons(1, 2, 0, 0, 0, 0, 0) == NVMTL_NATIVE_CB_FB_MIXED_ENCODER);
    CHECK(nvmtl_native_g2_cb_fallback_reasons(1, 1, 1, 0, 0, 0, 0) == NVMTL_NATIVE_CB_FB_MIXED_ENCODER);
    CHECK(nvmtl_native_g2_cb_fallback_reasons(1, 1, 0, 1, 0, 0, 0) == NVMTL_NATIVE_CB_FB_MIXED_ENCODER);
    CHECK(nvmtl_native_g2_cb_fallback_reasons(1, 1, 0, 0, 1, 0, 0) == NVMTL_NATIVE_CB_FB_MIXED_ENCODER);
    CHECK(nvmtl_native_g2_cb_fallback_reasons(1, 1, 0, 0, 0, 1, 0) == NVMTL_NATIVE_CB_FB_UNCOMMITTED_ENQUEUE);
    CHECK(nvmtl_native_g2_cb_fallback_reasons(1, 1, 0, 0, 0, 0, 1) == NVMTL_NATIVE_CB_FB_EVENT_OVERFLOW);
    const uint32_t all = nvmtl_native_g2_cb_fallback_reasons(1, 3, 1, 1, 1, 1, 1);
    CHECK(all == (NVMTL_NATIVE_CB_FB_MIXED_ENCODER | NVMTL_NATIVE_CB_FB_UNCOMMITTED_ENQUEUE |
                  NVMTL_NATIVE_CB_FB_EVENT_OVERFLOW));
}

static void test_realapp_mixed_sequence(void)
{
    /* Simulates one texture used by: native G2 depth/color pass -> RADV fallback pass (samples it) ->
     * next native G2 pass (LoadActionLoad). The second native pass must fail closed. */
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;
    uint32_t native_rejects = 0u;

    /* CB1: native pass. */
    if (nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK) {
        (void)nvmtl_coh_native_release(&c, 1);
    } else {
        native_rejects++;
    }
    CHECK(native_rejects == 0u);

    /* CB2: RADV fallback touches the same texture -> boundary latches desync. */
    (void)nvmtl_g2_coh_radv_before(&c, 0, &fail_closed);
    (void)nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed);
    CHECK(fail_closed == 1);

    /* CB3: next native pass refuses to submit natively (native commit coherence check fails). */
    if (nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) != NVMTL_G2_COH_OK) native_rejects++;
    (void)nvmtl_coh_native_release(&c, 0);
    CHECK(native_rejects == 1u);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
}

static void test_overwrite_aware_recovery(void)
{
    /* Wave 17 W17-NM1: a desynced G2 plane (VMID-B-only, no RADV alias) may recover natively ONLY when
     * the capture uses it purely as a full-overwrite attachment, no RADV ref is in flight, and the native
     * clear/overwrite actually executes. Load and sampled uses stay strictly fail-closed. */
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;

    /* Latch sticky desync through a RADV boundary on a VMID-B-only plane. */
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && c.in_flight_radv_refs == 0u);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);

    /* Clear recovers when in_flight_radv_refs == 0. The latch stays set until the overwrite commits. */
    CHECK(nvmtl_g2_coh_overwrite_recoverable(&c, fail_closed) == 1);
    nvmtl_g2_coh_overwrite_acquire(&c);
    CHECK(c.in_flight_native_refs == 1u);
    CHECK(c.overwrite_recoveries == 1ull);
    CHECK(fail_closed == 1 && nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
    nvmtl_g2_coh_overwrite_committed(&c, &fail_closed);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 1);
    (void)nvmtl_coh_native_release(&c, 1);
    CHECK(c.in_flight_native_refs == 0u && fail_closed == 0);

    /* Plane usage classification: Clear and DontCare+Store are full overwrite; Load/sampled stay unsafe. */
    CHECK(nvmtl_g2_plane_action_is_full_overwrite(NVMTL_G2_PLANE_LOAD_CLEAR, NVMTL_G2_PLANE_STORE_DONT_CARE) == 1);
    CHECK(nvmtl_g2_plane_action_is_full_overwrite(NVMTL_G2_PLANE_LOAD_CLEAR, NVMTL_G2_PLANE_STORE_STORE) == 1);
    CHECK(nvmtl_g2_plane_action_is_full_overwrite(NVMTL_G2_PLANE_LOAD_DONT_CARE, NVMTL_G2_PLANE_STORE_STORE) == 1);
    CHECK(nvmtl_g2_plane_action_is_full_overwrite(NVMTL_G2_PLANE_LOAD_DONT_CARE, NVMTL_G2_PLANE_STORE_DONT_CARE) == 0);
    CHECK(nvmtl_g2_plane_action_is_full_overwrite(NVMTL_G2_PLANE_LOAD_LOAD, NVMTL_G2_PLANE_STORE_STORE) == 0);

    nvmtl_g2_plane_usage_rec recs[NVMTL_G2_PLANE_MAX_RECS];
    memset(recs, 0, sizeof recs);
    uint32_t n = 0u;
    int plane_clear = 0, plane_load = 0, plane_sampled = 0, plane_other = 0;
    nvmtl_g2_plane_note(recs, &n, &plane_clear, NVMTL_G2_PLANE_F_OVERWRITE);
    nvmtl_g2_plane_note(recs, &n, &plane_load, NVMTL_G2_PLANE_F_UNSAFE);
    nvmtl_g2_plane_note(recs, &n, &plane_sampled, NVMTL_G2_PLANE_F_OVERWRITE);
    nvmtl_g2_plane_note(recs, &n, &plane_sampled, NVMTL_G2_PLANE_F_UNSAFE);
    nvmtl_g2_plane_note(recs, &n, &plane_other, NVMTL_G2_PLANE_F_OVERWRITE);
    nvmtl_g2_plane_note(recs, &n, &plane_other, NVMTL_G2_PLANE_F_UNSAFE);
    CHECK(n == 4u);
    CHECK(nvmtl_g2_plane_overwrite_ok(recs, n, &plane_clear) == 1);
    CHECK(nvmtl_g2_plane_overwrite_ok(recs, n, &plane_load) == 0);    /* Load stays fail-closed */
    CHECK(nvmtl_g2_plane_overwrite_ok(recs, n, &plane_sampled) == 0); /* sampled stays fail-closed */
    CHECK(nvmtl_g2_plane_overwrite_ok(recs, n, &plane_other) == 0);   /* mixed overwrite+read fails closed */
    int unknown_plane = 0;
    CHECK(nvmtl_g2_plane_overwrite_ok(recs, n, &unknown_plane) == 0);

    /* in_flight_radv_refs > 0 blocks overwrite recovery. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.in_flight_radv_refs == 1u);
    /* Even with fail_closed latched from a prior boundary, an in-flight RADV ref refuses recovery. */
    c.state = NVMTL_COH_RADV;
    fail_closed = 1;
    CHECK(nvmtl_g2_coh_overwrite_recoverable(&c, fail_closed) == 0);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_WAIT_RADV_REFS);
    (void)nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed);
    CHECK(c.in_flight_radv_refs == 0u);
    CHECK(nvmtl_g2_coh_overwrite_recoverable(&c, fail_closed) == 1);

    /* A clear (non-desynced) plane is not a "recovery": overwrite_recoverable requires the desync latch. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_overwrite_recoverable(&c, fail_closed) == 0);

    /* LoadActionLoad stays fail-closed on a desynced plane: no overwrite action -> native acquire refuses. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1);
    nvmtl_g2_plane_usage_rec load_only[NVMTL_G2_PLANE_MAX_RECS];
    uint32_t ln = 0u;
    int load_plane = 0;
    nvmtl_g2_plane_note(load_only, &ln, &load_plane, NVMTL_G2_PLANE_F_UNSAFE);
    CHECK(nvmtl_g2_plane_overwrite_ok(load_only, ln, &load_plane) == 0);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
    (void)nvmtl_coh_native_release(&c, 0);

    /* Plane table overflow fails closed for every plane. */
    nvmtl_g2_plane_usage_rec full[NVMTL_G2_PLANE_MAX_RECS];
    memset(full, 0, sizeof full);
    static uint32_t dummies[NVMTL_G2_PLANE_MAX_RECS + 1];
    memset(dummies, 0, sizeof dummies);
    uint32_t fn = 0u;
    for (uint32_t i = 0u; i < NVMTL_G2_PLANE_MAX_RECS; i++)
        nvmtl_g2_plane_note(full, &fn, &dummies[i], NVMTL_G2_PLANE_F_OVERWRITE);
    CHECK(fn == NVMTL_G2_PLANE_MAX_RECS);
    int overflow_plane = 0;
    nvmtl_g2_plane_note(full, &fn, &overflow_plane, NVMTL_G2_PLANE_F_OVERWRITE);
    CHECK(fn == NVMTL_G2_PLANE_MAX_RECS);
    CHECK(nvmtl_g2_plane_overwrite_ok(full, fn, &overflow_plane) == 0);
    /* Every existing entry was marked unsafe by the overflow: none is recoverable. */
    for (uint32_t i = 0u; i < NVMTL_G2_PLANE_MAX_RECS; i++)
        CHECK(nvmtl_g2_plane_overwrite_ok(full, fn, &dummies[i]) == 0);
}

static void test_auto_demotion_latch(void)
{
    /* G2 transport failures flow into nvmtl_vk_note_native_transport_failure() ->
     * nvmtl_ctx_resilience_note_native_failure(); >= 2 failures in 30 s latches native_fallback_forced
     * so every later command buffer stays on RADV (observable in telemetry). */
    nvmtl_ctx_resilience_t r;
    nvmtl_ctx_resilience_init(&r, "MetalProbe");
    const uint64_t t0 = 1000ull * 1000000000ull;
    CHECK(r.native_fallback_forced == false);
    CHECK(nvmtl_ctx_resilience_note_native_failure(&r, t0, false) == false);
    CHECK(r.native_transport_fails == 1u && r.native_fallback_forced == false);
    CHECK(nvmtl_ctx_resilience_note_native_failure(&r, t0 + 1000ull, false) == true);
    CHECK(r.native_transport_fails == 2u && r.native_fallback_forced == true);

    /* Two failures >30 s apart do not latch; a kernel fail-closed signal does immediately. */
    nvmtl_ctx_resilience_init(&r, "MetalProbe");
    CHECK(nvmtl_ctx_resilience_note_native_failure(&r, t0, false) == false);
    CHECK(nvmtl_ctx_resilience_note_native_failure(&r, t0 + 31ull * 1000000000ull, false) == false);
    CHECK(r.native_transport_fails == 2u && r.native_fallback_forced == false);
    const uint64_t t1 = t0 + 62ull * 1000000000ull;
    CHECK(nvmtl_ctx_resilience_note_native_failure(&r, t1, true) == true);
    CHECK(r.native_fallback_forced == true);
}

/* Wave 18C W18C-NM3 (Item 273): a clean-started native attempt that fails before submitting
 * (gpu_wrote=0) restores BOTH_CLEAN, and a read-only RADV pass on a clean plane does not latch desync. */
static void test_wave18c_clean_failure_and_readonly_radv(void)
{
    nvmtl_buf_coh c;
    int fail_closed = 0;

    nvmtl_coh_init(&c);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.state == NVMTL_COH_NATIVE && c.in_flight_native_refs == 1u);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN && c.in_flight_native_refs == 0u);

    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_BOTH_CLEAN);
    CHECK(nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_BOTH_CLEAN && c.in_flight_radv_refs == 0u);

    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);

    /* Native write then read-only RADV without an alias still fails closed (A is stale). */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_coh_native_release(&c, 1) == 0);
    CHECK(c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
    (void)nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed);
    CHECK(fail_closed == 1);
}

int main(void)
{
    test_native_to_radv_with_alias();
    test_native_to_radv_no_alias_fails_closed();
    test_radv_to_native_loadactionload();
    test_inflight_ref_waits();
    test_deferred_free_and_usable();
    test_capture_guards();
    test_cb_fallback_classifier();
    test_realapp_mixed_sequence();
    test_overwrite_aware_recovery();
    test_auto_demotion_latch();
    test_wave18c_clean_failure_and_readonly_radv();
    printf("test_wave16_nm3_coherency: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
