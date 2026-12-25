/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_g2_private_mirror.c - Item 275 offline suite for the G2 Private fragment-buffer
 * mirror policy (src/nmplugin/nvmtl_g2_private_mirror.h).
 *
 * What is proved (CPU only, ASan + UBSan, no driver/GPU/Metal/IOKit calls):
 *   - default-OFF exact-"1" gate parsing and Private-only eligibility (never P3);
 *   - A authority: RADV writes dirty the mirror; the only data movement is one-way A -> B;
 *     B is never copied back to A and native read release leaves A untouched;
 *   - mirror refresh: dirty -> single copy + fence, clean/read-only RADV -> no copy;
 *   - fence/visibility order: copy hook -> fence hook -> native read ref acquired -> CLEAN;
 *     a fence failure refuses and latches without acquiring the native ref;
 *   - reject paths are sticky fail-closed (DESYNC): missing host alias, invalid 16-byte VA
 *     alignment (offsets 4/8/12 and misaligned bases), non-canonical VAs, overflowing or
 *     out-of-bounds ranges, declared-size mismatch, unresolved dirty/coherency state;
 *   - no copy, fence or native-read reference occurs on any refused bound;
 *   - native writes are refused and sticky; A and B stay byte-identical.
 *
 * Build: clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *        -fno-sanitize-recover=all -Isrc/nmplugin tests/test_g2_private_mirror.c \
 *        -o build/tests/test_g2_private_mirror
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_g2_private_mirror.h"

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
    void   *a;
    void   *b;
    uint64_t b_va;
    uint64_t len;
    uint64_t cap;
} fixture;

static fixture fixture_make(void)
{
    fixture f;
    f.a = calloc(1, LEN_256);
    f.b = calloc(1, LEN_256);
    f.b_va = BASE_VA;
    f.len = LEN_256;
    f.cap = LEN_256;
    if (!f.a || !f.b) { fprintf(stderr, "allocation failed\n"); exit(2); }
    memset(f.a, 0, LEN_256);
    memset(f.b, 0, LEN_256);
    return f;
}

static void fixture_free(fixture *f)
{
    free(f->a);
    free(f->b);
    f->a = f->b = NULL;
}

static void sync_ab(fixture *f)
{
    memcpy(f->b, f->a, (size_t)f->len);
}

static void fill_pattern(void *p, uint64_t len, uint8_t seed)
{
    uint8_t *q = (uint8_t *)p;
    for (uint64_t i = 0; i < len; i++) q[i] = (uint8_t)(seed + (uint8_t)(i * 3u));
}

static int bytes_equal(const void *x, const void *y, uint64_t len)
{
    return memcmp(x, y, (size_t)len) == 0;
}

static nvmtl_g2_pmirror make_mirror(fixture *f)
{
    nvmtl_g2_pmirror m;
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f->a, f->b, f->b_va, f->len, f->cap) == NVMTL_G2_PMIRROR_OK);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN);
    return m;
}

static void test_gate_and_eligibility(void)
{
    CHECK(nvmtl_g2_pmirror_env_selected("1") == 1);
    CHECK(nvmtl_g2_pmirror_env_selected("0") == 0);
    CHECK(nvmtl_g2_pmirror_env_selected("true") == 0);
    CHECK(nvmtl_g2_pmirror_env_selected("1 ") == 0);
    CHECK(nvmtl_g2_pmirror_env_selected(" 1") == 0);
    CHECK(nvmtl_g2_pmirror_env_selected("10") == 0);
    CHECK(nvmtl_g2_pmirror_env_selected("") == 0);
    CHECK(nvmtl_g2_pmirror_env_selected(NULL) == 0);

    CHECK(nvmtl_g2_pmirror_eligible(1, 1, 1, LEN_256) == 1);
    CHECK(nvmtl_g2_pmirror_eligible(1, 1, 1, NVMTL_G2_PMIRROR_MAX_BYTES) == 1);
    CHECK(nvmtl_g2_pmirror_eligible(0, 1, 1, LEN_256) == 0);   /* default OFF */
    CHECK(nvmtl_g2_pmirror_eligible(1, 0, 1, LEN_256) == 0);   /* not Private */
    CHECK(nvmtl_g2_pmirror_eligible(1, 1, 0, LEN_256) == 0);   /* heap/imported/alias */
    CHECK(nvmtl_g2_pmirror_eligible(1, 1, 1, 0) == 0);
    CHECK(nvmtl_g2_pmirror_eligible(1, 1, 1, NVMTL_G2_PMIRROR_MAX_BYTES + 1u) == 0);
}

static void test_init_rejections_latch(void)
{
    fixture f = fixture_make();
    nvmtl_g2_pmirror m;

    /* Valid init. */
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, f.b_va, f.len, f.cap) == NVMTL_G2_PMIRROR_OK);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN && m.sticky_desync == 0u);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);

    /* Gate off. */
    CHECK(nvmtl_g2_pmirror_init(&m, 0, f.a, f.b, f.b_va, f.len, f.cap) == NVMTL_G2_PMIRROR_ERR_GATE_OFF);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK(m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_GATE_OFF);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DESYNC);

    /* Missing host aliases. */
    CHECK(nvmtl_g2_pmirror_init(&m, 1, NULL, f.b, f.b_va, f.len, f.cap) == NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, NULL, f.b_va, f.len, f.cap) == NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);

    /* Invalid 16-byte base VA alignment / zero VA. */
    for (uint64_t delta = 1u; delta < NVMTL_G2_PMIRROR_VA_ALIGN; delta++) {
        CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, f.b_va + delta, f.len, f.cap) ==
              NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    }
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, 0ull, f.len, f.cap) == NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);

    /* Non-canonical base VAs (both non-canonical holes) are refused; both canonical halves pass. */
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, 0x0000800000000000ull, f.len, f.cap) ==
          NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, 0xFFFF000000000000ull, f.len, f.cap) ==
          NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, 0xFFFF800000000000ull, f.len, f.cap) ==
          NVMTL_G2_PMIRROR_OK);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN && m.sticky_desync == 0u);

    /* Overflowing base+capacity ranges are refused (wrap and canonical-boundary crossing). */
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, 0xFFFFFFFFFFFFFF00ull, f.len, f.cap) ==
          NVMTL_G2_PMIRROR_ERR_BOUNDS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, 0x00007FFFFFFFFFF0ull, f.len, f.cap) ==
          NVMTL_G2_PMIRROR_ERR_BOUNDS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, f.b_va, NVMTL_G2_PMIRROR_MAX_BYTES,
                               UINT64_MAX - f.b_va + 1ull) == NVMTL_G2_PMIRROR_ERR_BOUNDS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);

    /* Size / capacity mismatch. */
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, f.b_va, 0u, f.cap) == NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, f.b_va, NVMTL_G2_PMIRROR_MAX_BYTES + 1u,
                               NVMTL_G2_PMIRROR_MAX_BYTES + 1u) == NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    CHECK(nvmtl_g2_pmirror_init(&m, 1, f.a, f.b, f.b_va, f.len, f.len - 1u) == NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);

    fixture_free(&f);
}

static void test_a_authority_mirror_refresh(void)
{
    fixture f = fixture_make();
    fill_pattern(f.a, f.len, 0x11u);
    sync_ab(&f);
    nvmtl_g2_pmirror m = make_mirror(&f);
    uint8_t a_before[LEN_256];
    memcpy(a_before, f.a, LEN_256);

    /* A clean native read copies nothing and fences nothing. */
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK(m.native_read_refs == 1u);
    CHECK_EQ_U32(m.refresh_count, 0u);
    CHECK_EQ_U32(m.fence_count, 0u);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN);
    nvmtl_g2_pmirror_native_read_release(&m);
    CHECK_EQ_U32(m.native_read_refs, 0u);

    /* RADV writes A (authoritative). B stays stale until a native read refresh. */
    fill_pattern(f.a, f.len, 0x77u);
    CHECK(memcmp(a_before, f.a, LEN_256) != 0);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.radv_refs, 1u);
    CHECK(nvmtl_g2_pmirror_radv_end(&m, 1, 1) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.radv_refs, 0u);
    CHECK_EQ_U32(m.radv_write_groups, 1u);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DIRTY);
    CHECK(!bytes_equal(f.a, f.b, f.len));

    /* Native read at a non-zero 4-byte-aligned offset refreshes A -> B once. */
    memcpy(a_before, f.a, LEN_256);
    const uint64_t off = 16u;
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va + off, f.len, off) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.refresh_count, 1u);
    CHECK_EQ_U32(m.fence_count, 1u);
    CHECK(bytes_equal(f.a, f.b, f.len));
    CHECK(bytes_equal(f.a, a_before, f.len));  /* A never overwritten from B */
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN && m.native_read_refs == 1u);
    nvmtl_g2_pmirror_native_read_release(&m);
    CHECK_EQ_U32(m.native_read_refs, 0u);

    /* A read-only RADV boundary keeps CLEAN -> no refresh, and never copies B -> A. */
    memcpy(a_before, f.a, LEN_256);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_end(&m, 1, 0) == NVMTL_G2_PMIRROR_OK);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.refresh_count, 1u);
    CHECK(bytes_equal(f.a, a_before, f.len));
    nvmtl_g2_pmirror_native_read_release(&m);

    /* Prove one-way: make B differ and start a new RADV write; A stays authoritative. */
    ((uint8_t *)f.b)[0] ^= 0xFFu;
    fill_pattern(f.a, f.len, 0x33u);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_end(&m, 1, 1) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.refresh_count, 2u);
    CHECK(bytes_equal(f.a, f.b, f.len));
    CHECK(((uint8_t *)f.a)[0] == (uint8_t)(0x33u + 0u));
    nvmtl_g2_pmirror_native_read_release(&m);

    fixture_free(&f);
}

typedef struct {
    nvmtl_g2_pmirror *m;
    char order[8];
    int  n;
    int  copy_count;
    int  fence_count;
    int  copy_refs;
    int  fence_refs;
    uint8_t copy_state;
    uint8_t fence_state;
    int  fence_rc;
    int  bad_args;
} hook_log;

static void test_copy_hook(void *ctx, void *dst, const void *src, size_t n)
{
    hook_log *h = (hook_log *)ctx;
    if (h->n < (int)sizeof h->order - 1) h->order[h->n++] = 'C';
    h->copy_count++;
    h->copy_refs = (int)h->m->native_read_refs;
    h->copy_state = h->m->state;
    if (dst != h->m->b_host || src != h->m->a_host || n != (size_t)h->m->len) h->bad_args = 1;
    memcpy(dst, src, n);
}

static int test_fence_hook(void *ctx)
{
    hook_log *h = (hook_log *)ctx;
    if (h->n < (int)sizeof h->order - 1) h->order[h->n++] = 'F';
    h->fence_count++;
    h->fence_refs = (int)h->m->native_read_refs;
    h->fence_state = h->m->state;
    return h->fence_rc;
}

static void test_fence_visibility_contract(void)
{
    fixture f = fixture_make();
    fill_pattern(f.a, f.len, 0x22u);
    sync_ab(&f);
    nvmtl_g2_pmirror m = make_mirror(&f);
    hook_log h;
    memset(&h, 0, sizeof h);
    h.m = &m;
    m.copy_hook = test_copy_hook;
    m.fence_hook = test_fence_hook;
    m.hook_ctx = &h;

    /* Clean read: no copy, no fence. */
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(h.n, 0u);
    CHECK_EQ_U32(h.copy_count, 0u);
    CHECK_EQ_U32(h.fence_count, 0u);
    nvmtl_g2_pmirror_native_read_release(&m);

    /* Dirty read: copy then fence, then the native read reference is acquired. */
    fill_pattern(f.a, f.len, 0x55u);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_end(&m, 1, 1) == NVMTL_G2_PMIRROR_OK);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DIRTY);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK(h.n == 2 && h.order[0] == 'C' && h.order[1] == 'F');
    CHECK_EQ_U32(h.copy_count, 1u);
    CHECK_EQ_U32(h.fence_count, 1u);
    CHECK(h.bad_args == 0);
    CHECK_EQ_U32(h.copy_refs, 0u);   /* no native ref before the copy */
    CHECK_EQ_U32(h.fence_refs, 0u);  /* no native ref before the fence completes */
    CHECK(h.copy_state == (uint8_t)NVMTL_G2_PMIRROR_STATE_DIRTY);
    CHECK(h.fence_state == (uint8_t)NVMTL_G2_PMIRROR_STATE_DIRTY);
    CHECK_EQ_U32(m.native_read_refs, 1u);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN);
    CHECK(bytes_equal(f.a, f.b, f.len));
    nvmtl_g2_pmirror_native_read_release(&m);

    /* Fence failure: sticky DESYNC, no native read reference, no refresh/fence success count. */
    nvmtl_g2_pmirror m2 = make_mirror(&f);
    hook_log h2;
    memset(&h2, 0, sizeof h2);
    h2.m = &m2;
    h2.fence_rc = 1; /* fail */
    m2.copy_hook = test_copy_hook;
    m2.fence_hook = test_fence_hook;
    m2.hook_ctx = &h2;
    fill_pattern(f.a, f.len, 0x99u);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m2) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_end(&m2, 1, 1) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m2, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_FENCE);
    CHECK(m2.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m2.sticky_desync == 1u);
    CHECK(m2.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_FENCE);
    CHECK_EQ_U32(m2.native_read_refs, 0u);
    CHECK_EQ_U32(m2.refresh_count, 0u);
    CHECK_EQ_U32(m2.fence_count, 0u);
    CHECK_EQ_U32(h2.copy_count, 1u);
    CHECK_EQ_U32(h2.fence_count, 1u);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m2, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DESYNC);
    CHECK(nvmtl_g2_pmirror_check_ready(&m2) == NVMTL_G2_PMIRROR_ERR_DESYNC);

    fixture_free(&f);
}

static void test_ref_serialization_and_busy(void)
{
    fixture f = fixture_make();
    nvmtl_g2_pmirror m = make_mirror(&f);

    /* Native read held: RADV begin is busy (no latch). */
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_ERR_BUSY);
    CHECK_EQ_U32(m.radv_refs, 0u);
    CHECK(m.sticky_desync == 0u && m.state == NVMTL_G2_PMIRROR_STATE_CLEAN);
    nvmtl_g2_pmirror_native_read_release(&m);

    /* RADV read held on a CLEAN mirror: prepare is transient BUSY, no latch. */
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_BUSY);
    CHECK_EQ_U32(m.native_read_refs, 0u);
    CHECK(m.sticky_desync == 0u && m.state == NVMTL_G2_PMIRROR_STATE_CLEAN);
    nvmtl_g2_pmirror_radv_abort(&m);
    CHECK_EQ_U32(m.radv_refs, 0u);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    nvmtl_g2_pmirror_native_read_release(&m);

    /* RADV abort does not dirty A. */
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    nvmtl_g2_pmirror_radv_abort(&m);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_CLEAN && m.sticky_desync == 0u);

    /* RADV write in flight + DIRTY mirror: prepare must not refresh; it latches DIRTY_STATE. */
    CHECK(nvmtl_g2_pmirror_mark_dirty(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK_EQ_U32(m.native_read_refs, 0u);
    CHECK_EQ_U32(m.refresh_count, 0u);

    fixture_free(&f);
}

static void test_unresolved_dirty_state_sticky(void)
{
    fixture f = fixture_make();
    nvmtl_g2_pmirror m = make_mirror(&f);
    fill_pattern(f.a, f.len, 0x42u);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_end(&m, 1, 1) == NVMTL_G2_PMIRROR_OK);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DIRTY);
    /* Pre-submit readiness requires CLEAN; DIRTY latches sticky DESYNC. */
    CHECK(nvmtl_g2_pmirror_check_ready(&m) == NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK(m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DESYNC);
    CHECK_EQ_U32(m.refresh_count, 0u);

    /* Unknown/corrupt state is also unresolved: sticky DIRTY_STATE. */
    nvmtl_g2_pmirror m2 = make_mirror(&f);
    m2.state = 0x7Fu;
    CHECK(nvmtl_g2_pmirror_validate_binding(&m2, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
    CHECK(m2.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m2.sticky_desync == 1u);

    fixture_free(&f);
}

static void test_reject_paths_are_sticky(void)
{
    fixture f = fixture_make();
    nvmtl_g2_pmirror m;

    /* Invalid 16-byte binding VA alignment (+1..+15, with offsets 4/8/12 explicitly covered)
     * and zero VA. */
    for (uint64_t delta = 1u; delta < NVMTL_G2_PMIRROR_VA_ALIGN; delta++) {
        m = make_mirror(&f);
        CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va + delta, f.len, 0u) ==
              NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
        CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DESYNC);
        CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DESYNC);
    }
    for (uint64_t delta = 4u; delta <= 12u; delta += 4u) {
        m = make_mirror(&f);
        CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va + delta, f.len, delta) ==
              NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
        /* A 16-aligned bound VA paired with a 4-byte offset is still refused. */
        m = make_mirror(&f);
        CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va + 16u, f.len, delta) ==
              NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);
    }
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, 0ull, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);

    /* Valid 16-byte offsets 0 and 16 are accepted for CLEAN and DIRTY (refresh) reads. */
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.native_read_refs, 1u);
    nvmtl_g2_pmirror_native_read_release(&m);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va + 16u, f.len, 16u) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va + 16u, f.len, 16u) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.native_read_refs, 1u);
    nvmtl_g2_pmirror_native_read_release(&m);
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_mark_dirty(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va + 16u, f.len, 16u) == NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.refresh_count, 1u);
    CHECK_EQ_U32(m.fence_count, 1u);
    CHECK_EQ_U32(m.native_read_refs, 1u);
    nvmtl_g2_pmirror_native_read_release(&m);

    /* Misaligned base stored in the mirror is refused on validation. */
    m = make_mirror(&f);
    m.b_va += 8u;
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, m.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);

    /* Non-canonical base/bound VAs latch on validation. */
    m = make_mirror(&f);
    m.b_va = 0x0000800000000000ull;
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, m.b_va, f.len, 0u) ==
          NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, 0x0000800000000000ull, f.len, 0u) ==
          NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);

    /* Overflowing declared ranges latch as bounds on validation. */
    m = make_mirror(&f);
    m.b_va = 0xFFFFFFFFFFFFFF00ull;
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, m.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_BOUNDS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_OK);
    /* Corrupt the mirror capacity to a wrapping range after init. */
    m.b_capacity = UINT64_MAX - m.b_va + 1ull;
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_BOUNDS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);

    /* Size mismatch: zero, short, long, capacity shrunk after init. */
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, 0u, 0u) == NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len - 4u, 0u) == NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len + 4u, 0u) == NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);
    m = make_mirror(&f);
    m.b_capacity = f.len - 1u;
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);

    /* Bounds: offset >= size, VA != base + offset, VA below base, spill past the backing. */
    static const struct { uint64_t va_off; uint64_t offset; } bad_bounds[] = {
        { 0u, LEN_256 },                /* offset == size */
        { 32u, 16u },                   /* VA != base + offset */
        { 0u, 16u },                    /* VA base but nonzero offset */
        { (uint64_t)-16, 0u },          /* VA below base (wrap) */
        { LEN_256 - 16u, LEN_256 - 32u }, /* mismatch near the end */
    };
    for (size_t i = 0; i < sizeof bad_bounds / sizeof bad_bounds[0]; i++) {
        m = make_mirror(&f);
        CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va + bad_bounds[i].va_off, f.len,
                                                bad_bounds[i].offset) == NVMTL_G2_PMIRROR_ERR_BOUNDS);
        CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
        CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DESYNC);
    }
    /* Last valid 16-byte-aligned slice (offset size-16, span 16) is accepted. */
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va + f.len - 16u, f.len, f.len - 16u) ==
          NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va + f.len - 16u, f.len, f.len - 16u) ==
          NVMTL_G2_PMIRROR_OK);
    CHECK_EQ_U32(m.native_read_refs, 1u);
    nvmtl_g2_pmirror_native_read_release(&m);

    /* The next 4-byte-aligned slice is not a 16-byte slice: refused without side effects. */
    m = make_mirror(&f);
    hook_log h;
    memset(&h, 0, sizeof h);
    h.m = &m;
    m.copy_hook = test_copy_hook;
    m.fence_hook = test_fence_hook;
    m.hook_ctx = &h;
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va + f.len - 4u, f.len, f.len - 4u) ==
          NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK_EQ_U32(h.copy_count, 0u);
    CHECK_EQ_U32(h.fence_count, 0u);
    CHECK_EQ_U32(m.native_read_refs, 0u);
    CHECK_EQ_U32(m.refresh_count, 0u);
    CHECK_EQ_U32(m.fence_count, 0u);

    /* Invalid bound on a DIRTY mirror refuses before any refresh copy/fence/ref. */
    m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_mark_dirty(&m) == NVMTL_G2_PMIRROR_OK);
    memset(&h, 0, sizeof h);
    h.m = &m;
    m.copy_hook = test_copy_hook;
    m.fence_hook = test_fence_hook;
    m.hook_ctx = &h;
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va + 4u, f.len, 4u) ==
          NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK_EQ_U32(h.copy_count, 0u);
    CHECK_EQ_U32(h.fence_count, 0u);
    CHECK_EQ_U32(m.native_read_refs, 0u);
    CHECK_EQ_U32(m.refresh_count, 0u);
    CHECK_EQ_U32(m.fence_count, 0u);

    /* Missing host alias after init is sticky. */
    m = make_mirror(&f);
    m.a_host = NULL;
    CHECK(nvmtl_g2_pmirror_validate_binding(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    m = make_mirror(&f);
    m.b_host = NULL;
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC);

    fixture_free(&f);
}

static void test_native_writes_refused(void)
{
    fixture f = fixture_make();
    fill_pattern(f.a, f.len, 0x61u);
    sync_ab(&f);
    nvmtl_g2_pmirror m = make_mirror(&f);
    uint8_t a0[LEN_256], b0[LEN_256];
    memcpy(a0, f.a, LEN_256);
    memcpy(b0, f.b, LEN_256);

    CHECK(nvmtl_g2_pmirror_native_write(&m, 0u, f.len) == NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE);
    CHECK(m.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m.sticky_desync == 1u);
    CHECK(m.last_error == (uint8_t)NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE);
    CHECK_EQ_U32(m.native_write_refusals, 1u);
    CHECK(bytes_equal(f.a, a0, f.len));
    CHECK(bytes_equal(f.b, b0, f.len));
    CHECK(nvmtl_g2_pmirror_prepare_native_read(&m, f.b_va, f.len, 0u) == NVMTL_G2_PMIRROR_ERR_DESYNC);
    CHECK(nvmtl_g2_pmirror_check_ready(&m) == NVMTL_G2_PMIRROR_ERR_DESYNC);
    CHECK(!nvmtl_g2_pmirror_is_clean(&m));

    /* A second refusal stays sticky and counts; no native reference is acquired. */
    CHECK(nvmtl_g2_pmirror_native_write(&m, 4u, 8u) == NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE);
    CHECK_EQ_U32(m.native_write_refusals, 2u);
    CHECK_EQ_U32(m.native_read_refs, 0u);
    CHECK_EQ_U32(m.refresh_count, 0u);

    /* Native write attempt on a dirty mirror: no refresh/copy, sticky. */
    nvmtl_g2_pmirror m2 = make_mirror(&f);
    fill_pattern(f.a, f.len, 0x12u);
    CHECK(nvmtl_g2_pmirror_radv_begin(&m2) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_radv_end(&m2, 1, 1) == NVMTL_G2_PMIRROR_OK);
    CHECK(nvmtl_g2_pmirror_native_write(&m2, 0u, f.len) == NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE);
    CHECK(m2.state == NVMTL_G2_PMIRROR_STATE_DESYNC && m2.sticky_desync == 1u);
    CHECK_EQ_U32(m2.native_write_refusals, 1u);
    CHECK_EQ_U32(m2.refresh_count, 0u);

    fixture_free(&f);
}

static void test_names_and_clean_checks(void)
{
    fixture f = fixture_make();
    nvmtl_g2_pmirror m = make_mirror(&f);
    CHECK(nvmtl_g2_pmirror_is_clean(&m) == 1);
    CHECK(nvmtl_g2_pmirror_refs_idle(&m) == 1);
    CHECK(nvmtl_g2_pmirror_check_ready(&m) == NVMTL_G2_PMIRROR_OK);
    CHECK(strcmp(nvmtl_g2_pmirror_state_name(NVMTL_G2_PMIRROR_STATE_CLEAN), "clean") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_state_name(NVMTL_G2_PMIRROR_STATE_DIRTY), "dirty") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_state_name(NVMTL_G2_PMIRROR_STATE_DESYNC), "desync") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_status_name(NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS), "missing_host_alias") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_status_name(NVMTL_G2_PMIRROR_ERR_VA_ALIGN16), "va_align16") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_status_name(NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL), "va_noncanonical") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_status_name(NVMTL_G2_PMIRROR_ERR_BOUNDS), "bounds") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_status_name(NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH), "size_mismatch") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_status_name(NVMTL_G2_PMIRROR_ERR_DIRTY_STATE), "dirty_state") == 0);
    CHECK(strcmp(nvmtl_g2_pmirror_status_name(NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE), "native_write") == 0);
    fixture_free(&f);
}

int main(void)
{
    test_gate_and_eligibility();
    test_init_rejections_latch();
    test_a_authority_mirror_refresh();
    test_fence_visibility_contract();
    test_ref_serialization_and_busy();
    test_unresolved_dirty_state_sticky();
    test_reject_paths_are_sticky();
    test_native_writes_refused();
    test_names_and_clean_checks();

    if (g_failures) {
        fprintf(stderr, "test_g2_private_mirror: FAILED (%d failures / %d checks)\n", g_failures, g_checks);
        return 1;
    }
    printf("test_g2_private_mirror: OK (%d checks)\n", g_checks);
    return 0;
}
