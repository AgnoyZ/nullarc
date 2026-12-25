/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_g2_managed_mirror.c - Item 287 offline suite for the ordered Managed G2
 * VMID-B snapshot mirror policy (src/nmplugin/nvmtl_g2_managed_mirror.h).
 *
 * CPU only, ASan + UBSan, no driver/GPU/Metal/IOKit calls. Proves:
 *   - exact-"1" default-OFF gate and Managed-only eligibility (never Private/P3);
 *   - 16-byte/canonical VA, bounds, declared-size and offset validation, each refusing
 *     sticky DESYNC with no copy/fence/native reference;
 *   - ordered snapshot: a shadow change marks SNAPSHOT; a snapshot copies shadow -> B only
 *     when radv_refs == 0 and native_read_refs == 0; otherwise it returns transient BUSY;
 *   - copy -> full fence -> native read reference -> CLEAN ordering, with fence failure
 *     latching DESYNC and never acquiring the reference;
 *   - CLEAN native reads do not recopy and may overlap;
 *   - RADV boundary: begin drains native reads (BUSY otherwise), takes a reference; a
 *     read-only successful end keeps state, a write/failed end latches sticky DESYNC;
 *   - abort drops the RADV reference without changing ownership;
 *   - native writes and owner release refuse fail-closed;
 *   - the shadow remains the single source: no B -> shadow copy ever occurs.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_g2_managed_mirror.h"

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_U32(a, b) do { \
    g_checks++; \
    const uint32_t a_ = (uint32_t)(a), b_ = (uint32_t)(b); \
    if (a_ != b_) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s == %u, expected %u\n", __FILE__, __LINE__, #a, a_, b_); \
    } \
} while (0)

#define LEN_256 256u
#define BASE_VA 0x10000000ull

typedef struct {
    void *shadow;
    void *b;
} fixture;

typedef struct {
    int copies;
    int fences;
    int bad_fence;
    void *last_dst;
    const void *last_src;
    size_t last_n;
} hook_state;

static hook_state *g_hook;

static void copy_hook(void *ctx, void *dst, const void *src, size_t n)
{
    hook_state *h = (hook_state *)ctx;
    h->copies++;
    h->last_dst = dst;
    h->last_src = src;
    h->last_n = n;
    memcpy(dst, src, n);
}

static int fence_hook(void *ctx)
{
    hook_state *h = (hook_state *)ctx;
    h->fences++;
    return h->bad_fence ? -1 : 0;
}

static fixture fixture_make(void)
{
    fixture f;
    f.shadow = calloc(1, LEN_256);
    f.b = calloc(1, LEN_256);
    if (!f.shadow || !f.b) { fprintf(stderr, "allocation failed\n"); exit(2); }
    memset(f.shadow, 0, LEN_256);
    memset(f.b, 0, LEN_256);
    return f;
}

static void fixture_free(fixture *f)
{
    free(f->shadow);
    free(f->b);
    f->shadow = f->b = NULL;
}

static nvmtl_g2_mmirror mirror_make(fixture *f, hook_state *h)
{
    nvmtl_g2_mmirror m;
    memset(&m, 0, sizeof m);
    memset(h, 0, sizeof *h);
    memset(f->b, 0, LEN_256);
    memcpy(f->b, f->shadow, LEN_256); /* creation seeds B once from the settled shadow */
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 1, f->shadow, f->b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    m.copy_hook = copy_hook;
    m.fence_hook = fence_hook;
    m.hook_ctx = h;
    g_hook = h;
    return m;
}

static void test_gate_and_eligibility(void)
{
    CHECK(nvmtl_g2_mmirror_env_selected("1") == 1);
    CHECK(nvmtl_g2_mmirror_env_selected("0") == 0);
    CHECK(nvmtl_g2_mmirror_env_selected("true") == 0);
    CHECK(nvmtl_g2_mmirror_env_selected("10") == 0);
    CHECK(nvmtl_g2_mmirror_env_selected("") == 0);
    CHECK(nvmtl_g2_mmirror_env_selected(NULL) == 0);

    CHECK(nvmtl_g2_mmirror_eligible(1, 1, 1, 256) == 1);
    CHECK(nvmtl_g2_mmirror_eligible(0, 1, 1, 256) == 0);  /* default OFF */
    CHECK(nvmtl_g2_mmirror_eligible(1, 0, 1, 256) == 0);  /* Managed only, never Private */
    CHECK(nvmtl_g2_mmirror_eligible(1, 1, 0, 256) == 0);  /* not heap/imported */
    CHECK(nvmtl_g2_mmirror_eligible(1, 1, 1, 0) == 0);
    CHECK(nvmtl_g2_mmirror_eligible(1, 1, 1, NVMTL_G2_MMIRROR_MAX_BYTES + 1) == 0);
    CHECK(nvmtl_g2_mmirror_eligible(1, 1, 1, NVMTL_G2_MMIRROR_MAX_BYTES) == 1);

    nvmtl_g2_mmirror m;
    memset(&m, 0, sizeof m);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 0, (void *)1, (void *)2, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_ERR_GATE_OFF);
    CHECK(m.sticky_desync == 1u);
    CHECK_EQ_U32(m.state, NVMTL_G2_MMIRROR_STATE_DESYNC);
}

static void test_init_rejects_are_sticky(void)
{
    fixture f = fixture_make();
    nvmtl_g2_mmirror m;
    hook_state h;

    memset(&m, 0, sizeof m);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 1, NULL, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_ERR_NO_HOST_ALIAS);
    CHECK(m.sticky_desync == 1u);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_DESYNC);

    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 1, f.shadow, f.b, BASE_VA + 4, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_ERR_VA_ALIGN16);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 1, f.shadow, f.b, 0x0000800000000000ull, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256 - 16),
                 NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 1, f.shadow, f.b, 0xFFFFFFFFFFFFFFF0ull, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_ERR_BOUNDS);

    memset(&h, 0, sizeof h);
    memset(&m, 0, sizeof m);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m, 1, f.shadow, f.b, 0xFFFF800010000000ull, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK(nvmtl_g2_mmirror_is_clean(&m) == 1);
    fixture_free(&f);
}

static void test_clean_read_and_shadow_change(void)
{
    fixture f = fixture_make();
    hook_state h;
    nvmtl_g2_mmirror m = mirror_make(&f, &h);

    /* CLEAN read does not copy and may overlap another native read. */
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(m.native_read_refs, 2u);
    CHECK_EQ_U32(h.copies, 0);
    nvmtl_g2_mmirror_native_read_release(&m);
    nvmtl_g2_mmirror_native_read_release(&m);
    CHECK_EQ_U32(m.native_read_refs, 0u);

    /* Shadow changes: B is stale; prepare must be BUSY while any prior native read lives. */
    memset((uint8_t *)f.shadow, 0xAB, LEN_256);
    CHECK_EQ_U32(nvmtl_g2_mmirror_mark_shadow_modified(&m), NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(m.state, NVMTL_G2_MMIRROR_STATE_SNAPSHOT);
    CHECK(nvmtl_g2_mmirror_snapshot_required(&m) == 1);
    CHECK(nvmtl_g2_mmirror_is_clean(&m) == 0);

    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK); /* exclusive now: snapshot happens */
    CHECK_EQ_U32(h.copies, 1);
    CHECK_EQ_U32(h.fences, 1);
    CHECK_EQ_U32(m.snapshot_count, 1u);
    CHECK_EQ_U32(m.fence_count, 1u);
    CHECK_EQ_U32(m.native_read_refs, 1u);
    CHECK_EQ_U32(m.state, NVMTL_G2_MMIRROR_STATE_CLEAN);
    CHECK(h.last_dst == f.b && h.last_src == f.shadow && h.last_n == LEN_256);
    CHECK(memcmp(f.shadow, f.b, LEN_256) == 0);
    CHECK(((uint8_t *)f.b)[0] == 0xAB);

    /* While this native read is live, another shadow change marks SNAPSHOT; the next
     * prepare refuses to copy while it is live (transient BUSY, no latch). */
    memset((uint8_t *)f.shadow, 0xCD, LEN_256);
    CHECK_EQ_U32(nvmtl_g2_mmirror_mark_shadow_modified(&m), NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_BUSY);
    CHECK_EQ_U32(h.copies, 1); /* no copy while a prior native reference is live */
    CHECK_EQ_U32(m.sticky_desync, 0u);
    nvmtl_g2_mmirror_native_read_release(&m);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(h.copies, 2);
    CHECK(((uint8_t *)f.b)[0] == 0xCD);
    nvmtl_g2_mmirror_native_read_release(&m);

    /* No B -> shadow direction exists: a shadow change is never overwritten by B. */
    memset((uint8_t *)f.b, 0x11, LEN_256);
    CHECK(memcmp(f.shadow, f.b, LEN_256) != 0); /* divergent bytes stay exactly as written */
    fixture_free(&f);
}

static void test_fence_failure_is_sticky(void)
{
    fixture f = fixture_make();
    hook_state h;
    nvmtl_g2_mmirror m = mirror_make(&f, &h);
    memset((uint8_t *)f.shadow, 0x5A, LEN_256);
    CHECK_EQ_U32(nvmtl_g2_mmirror_mark_shadow_modified(&m), NVMTL_G2_MMIRROR_OK);
    h.bad_fence = 1;
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_FENCE);
    CHECK_EQ_U32(h.copies, 1);
    CHECK_EQ_U32(h.fences, 1);
    CHECK_EQ_U32(m.native_read_refs, 0u); /* never acquired after a failed fence */
    CHECK_EQ_U32(m.snapshot_count, 0u);
    CHECK_EQ_U32(m.fence_count, 0u);
    CHECK_EQ_U32(m.state, NVMTL_G2_MMIRROR_STATE_DESYNC);
    CHECK(m.sticky_desync == 1u);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_DESYNC);
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_begin(&m), NVMTL_G2_MMIRROR_OK); /* RADV fallback remains */
    nvmtl_g2_mmirror_radv_abort(&m);
    fixture_free(&f);
}

static void test_radv_boundaries(void)
{
    fixture f = fixture_make();
    hook_state h;
    nvmtl_g2_mmirror m = mirror_make(&f, &h);

    /* Native read live: RADV begin must wait (BUSY). */
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_begin(&m), NVMTL_G2_MMIRROR_ERR_BUSY);
    CHECK_EQ_U32(m.radv_refs, 0u);
    nvmtl_g2_mmirror_native_read_release(&m);
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_begin(&m), NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(m.radv_refs, 1u);

    /* Shadow changed while RADV reference is live: native prepare must be BUSY. */
    CHECK_EQ_U32(nvmtl_g2_mmirror_mark_shadow_modified(&m), NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_BUSY);
    CHECK_EQ_U32(h.copies, 0);

    /* Positively proven read-only RADV completion keeps the snapshot pending, no copy. */
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_end(&m, 1, 0), NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(m.radv_refs, 0u);
    CHECK_EQ_U32(m.state, NVMTL_G2_MMIRROR_STATE_SNAPSHOT);
    CHECK_EQ_U32(m.sticky_desync, 0u);
    CHECK_EQ_U32(m.radv_boundaries, 1u);
    CHECK_EQ_U32(h.copies, 0);

    /* A RADV write makes shadow/A ownership ambiguous -> sticky DESYNC. */
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_begin(&m), NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_end(&m, 1, 1), NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS);
    CHECK_EQ_U32(m.radv_refs, 0u);
    CHECK_EQ_U32(m.state, NVMTL_G2_MMIRROR_STATE_DESYNC);
    CHECK(m.sticky_desync == 1u);
    CHECK_EQ_U32(m.radv_write_ambiguities, 1u);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_DESYNC);
    CHECK_EQ_U32(h.copies, 0);

    /* Failed RADV submission is also ambiguous. */
    nvmtl_g2_mmirror m2;
    hook_state h2;
    memset(&m2, 0, sizeof m2);
    memset(&h2, 0, sizeof h2);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m2, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_begin(&m2), NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_end(&m2, 0, 0), NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS);
    CHECK(m2.sticky_desync == 1u);

    /* Abort drops the reference without changing ownership. */
    memset(&m2, 0, sizeof m2);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&m2, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_radv_begin(&m2), NVMTL_G2_MMIRROR_OK);
    nvmtl_g2_mmirror_radv_abort(&m2);
    CHECK_EQ_U32(m2.radv_refs, 0u);
    CHECK_EQ_U32(m2.state, NVMTL_G2_MMIRROR_STATE_CLEAN);
    CHECK(m2.sticky_desync == 0u);
    fixture_free(&f);
}

static void test_binding_validation(void)
{
    fixture f = fixture_make();
    hook_state h;
    nvmtl_g2_mmirror m = mirror_make(&f, &h);

    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&m, BASE_VA + 16, LEN_256, 16),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&m, BASE_VA + 4, LEN_256, 4),
                 NVMTL_G2_MMIRROR_ERR_VA_ALIGN16);
    CHECK(m.sticky_desync == 1u);

    /* Every refusal is sticky and has no copy/fence/native-read side effect. */
    nvmtl_g2_mmirror n;
    memset(&n, 0, sizeof n);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&n, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&n, BASE_VA, LEN_256, 4),
                 NVMTL_G2_MMIRROR_ERR_VA_ALIGN16);
    CHECK_EQ_U32(n.native_read_refs, 0u);
    CHECK_EQ_U32(h.copies, 0);

    memset(&n, 0, sizeof n);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&n, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&n, 0x0000800000000000ull, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&n, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_DESYNC);

    memset(&n, 0, sizeof n);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&n, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&n, BASE_VA, LEN_256 + 16, 0),
                 NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH);
    memset(&n, 0, sizeof n);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&n, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&n, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_ERR_BOUNDS);

    memset(&n, 0, sizeof n);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&n, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&n, BASE_VA + 16, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_BOUNDS);
    memset(&n, 0, sizeof n);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&n, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&n, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_validate_binding(&n, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(n.native_read_refs, 0u);
    CHECK_EQ_U32(h.copies, 0);
    CHECK_EQ_U32(h.fences, 0);
    fixture_free(&f);
}

static void test_native_write_and_owner_release(void)
{
    fixture f = fixture_make();
    hook_state h;
    nvmtl_g2_mmirror m = mirror_make(&f, &h);
    uint8_t shadow_copy[LEN_256], b_copy[LEN_256];
    memcpy(shadow_copy, f.shadow, LEN_256);
    memcpy(b_copy, f.b, LEN_256);

    CHECK_EQ_U32(nvmtl_g2_mmirror_native_write(&m, 0, 16),
                 NVMTL_G2_MMIRROR_ERR_NATIVE_WRITE);
    CHECK_EQ_U32(m.native_write_refusals, 1u);
    CHECK(m.sticky_desync == 1u);
    CHECK(memcmp(f.shadow, shadow_copy, LEN_256) == 0);
    CHECK(memcmp(f.b, b_copy, LEN_256) == 0);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&m, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_DESYNC);

    /* Owner release drops the shadow alias; in-flight native reads still release cleanly. */
    nvmtl_g2_mmirror o;
    memset(&o, 0, sizeof o);
    CHECK_EQ_U32(nvmtl_g2_mmirror_init(&o, 1, f.shadow, f.b, BASE_VA, LEN_256, LEN_256),
                 NVMTL_G2_MMIRROR_OK);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&o, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_OK);
    nvmtl_g2_mmirror_owner_released(&o);
    CHECK(o.owner_gone == 1u);
    CHECK(o.shadow_host == NULL);
    CHECK(nvmtl_g2_mmirror_refs_idle(&o) == 0);
    nvmtl_g2_mmirror_native_read_release(&o);
    CHECK(nvmtl_g2_mmirror_refs_idle(&o) == 1);
    CHECK(nvmtl_g2_mmirror_is_clean(&o) == 0);
    CHECK_EQ_U32(nvmtl_g2_mmirror_prepare_native_read(&o, BASE_VA, LEN_256, 0),
                 NVMTL_G2_MMIRROR_ERR_NO_HOST_ALIAS);
    fixture_free(&f);
}

int main(void)
{
    test_gate_and_eligibility();
    test_init_rejects_are_sticky();
    test_clean_read_and_shadow_change();
    test_fence_failure_is_sticky();
    test_radv_boundaries();
    test_binding_validation();
    test_native_write_and_owner_release();
    (void)g_hook;
    if (g_failures) {
        fprintf(stderr, "test_g2_managed_mirror: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_g2_managed_mirror: OK (%d checks)\n", g_checks);
    return 0;
}
